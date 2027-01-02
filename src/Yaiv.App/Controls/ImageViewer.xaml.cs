// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Numerics;
using System.Runtime.InteropServices;
using Microsoft.UI.Composition;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using System.Runtime.InteropServices.WindowsRuntime;
using Windows.Foundation;
using Windows.Media.Core;
using Windows.Media.Playback;
using Windows.UI.ViewManagement;
using WinRT;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;
using Yaiv.App.Rendering;
using Yaiv.App.Settings;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;

namespace Yaiv.App.Controls;

/// <summary>Request to re-rasterise a vector image (SVG) at a higher density.</summary>
/// <param name="Generation">Image generation the request belongs to (stale results are dropped).</param>
/// <param name="Scale">Raster scale relative to the intrinsic size.</param>
/// <param name="Region">Region in intrinsic units, or null for the whole image.</param>
internal sealed record VectorRasterRequest(int Generation, double Scale, NativeRectF? Region);

/// <summary>Live Photo playback flavours (iPhone Live Photo effects, except Long Exposure which is a still).</summary>
internal enum LivePhotoPlayMode
{
    Once,
    Loop,
    /// <summary>Pre-rendered forward+reverse clip: plain native loop, no cross-fade/seek logic.</summary>
    BounceLoop,
}

/// <summary>
/// Zoom / pan canvas. All math (fit, 100 %, pointer-anchored zoom, pan clamping,
/// wheel snapping) lives in Yaiv.Core and is reached through the C ABI; this
/// control only feeds it physical-pixel coordinates.
/// Phase 3A: the picture is drawn by the native Direct3D 11 FP16 scRGB renderer
/// into a SwapChainPanel (no per-frame UI-thread bitmap copies): base layer =
/// screen-sized preview / animation frame, detail layer = full resolution or a
/// re-rasterised SVG region; HDR output, tone mapping, nearest-neighbour from
/// 200 % and the transparency background run in the pixel shader. When no D3D11
/// device can be created at all the Phase 1 WriteableBitmap path takes over.
/// </summary>
public sealed partial class ImageViewer : UserControl
{
    /// <summary>Time constant of the exponential smooth wheel zoom (seconds).</summary>
    private const double ZoomTimeConstant = 0.065;

    /// <summary>Duration of the non-linear ease-out transition for double-click / Fit / 100% (seconds).</summary>
    private const double TransitionDuration = 0.24;
    private const double AstroGridTransitionSeconds = 0.25;

    /// <summary>Checkerboard cell size in DIPs.</summary>
    private const double CheckerSizeDips = 8.0;

    /// <summary>Largest whole-image SVG raster before switching to visible-region rasterisation.</summary>
    private const double VectorWholeImageMaxPixels = 4096.0 * 4096.0;

    private static readonly TimeSpan VectorDwell = TimeSpan.FromMilliseconds(120);
    private static readonly TimeSpan DisplayPollInterval = TimeSpan.FromSeconds(2);

    private readonly InputCursor _handCursor = InputSystemCursor.Create(InputSystemCursorShape.Hand);
    private readonly InputCursor _arrowCursor = InputSystemCursor.Create(InputSystemCursorShape.Arrow);
    private readonly object _rendererGate = new();
    // Live Photo overlay (paired QuickTime movie or its Long Exposure still).
    private MediaPlayer? _liveMediaPlayer;
    private string? _bounceFallback;
    private bool _liveVisible;
    private LivePhotoPlayMode _liveMode;
    private WriteableBitmap? _liveStillBitmap;
    private MediaPlayer? _liveMediaPlayerB;   // Loop cross-fade partner (always muted)
    private bool _liveActiveIsB;
    private bool _liveCrossfadeActive;
    private long _liveCrossfadeStart;
    private DispatcherQueueTimer? _liveLoopTimer;
    private const double LiveLoopFadeMs = 400.0;

    private NativeViewport _viewport;
    internal Action<ViewAction>? MouseAction { get; set; }
    internal ViewerBindings Bindings { get; set; } = new();
    private bool _leftMouse;
    private bool _enlargeSmall;
    internal bool EnlargeSmall
    {
        get => _enlargeSmall;
        set
        {
            if (_enlargeSmall == value) return;
            _enlargeSmall = value;
            _viewport.Reserved = _beforeAstroGrid.Reserved = value ? 1 : 0;
            if (_hasImage && !_astroGrid && !_fitWidth && !ViewLocked && _viewport.Mode == Interop.ZoomMode.Fit)
                FitToWindow(false);
        }
    }

    private void ApplySmallFit()
    {
        if (!EnlargeSmall) return;
        _viewport.Reserved = 1;
        NativeMethods.ViewportFit(ref _viewport);
    }

    private bool _hasImage;
    private bool _basePresented;
    private double _sourceWidth;
    private double _sourceHeight;
    private bool _fullWantedRaised;

    // Per-image properties (both paths).
    private double _previewPixelWidth;   // width of the base layer (0 = none yet)
    private bool _fullLoaded;
    private bool _cameraPreview;
    private bool _rawActualSizeRequested;
    private bool _isVector;
    private bool _hasAlpha;
    private bool _hdrContent;
    private float _contentPeakNits;
    private int _imageGeneration;

    // Direct3D 11 renderer (Phase 3A).
    private D3DRenderer? _renderer;
    private bool _rendererStarting;
    private bool _useFallback;
    private bool _unloaded;
    private bool _renderHooked;
    private bool _renderDirty;
    private float _compositionScaleX = 1f;
    private float _compositionScaleY = 1f;
    private RendererTexture? _baseTexture;
    private RendererTexture? _detailTexture;
    private NativeRectF? _detailRect;    // image space; null = whole image
    private bool _detailIsVector;
    private double _detailScale;         // detail texels per image pixel
    private bool _detailVisible;
    private NativeImage? _pendingBase;   // waiting for the renderer to come up
    private NativeAnimation? _pendingAnimation;  // borrowed on the UI thread until the first upload
    private NativeImage? _pendingFull;
    private NativeImage? _baseSource;    // shared pixels of the base layer (re-shown by the software fallback)
    private NativeDisplayInfo _display;
    private CompositionRoundedRectangleGeometry? _sdrClipGeometry;
    private CompositionGeometricClip? _sdrClip;
    private BackgroundMode _background = BackgroundMode.Checkerboard;
    private bool _hdrOutput = true;
    private DispatcherQueueTimer? _displayTimer;
    private DispatcherQueueTimer? _vectorTimer;

    // Software fallback (Phase 1 path).
    private WriteableBitmap? _previewBitmap;
    private WriteableBitmap? _fullBitmap;
    private WriteableBitmap? _recycledPreview;

    private bool _animating;
    private bool _transitionActive;
    private double _transitionElapsed;
    private double _transStartScale;
    private double _transStartOffsetX;
    private double _transStartOffsetY;
    private NativeViewport _transTargetViewport;

    private double _targetScale = 1.0;
    private double _frameZoomVelocity;
    private Point _zoomAnchor;
    private TimeSpan _lastFrameTime;

    private bool _panning;
    private Point _lastPanPoint;
    private Point? _lastCanvasPointer;
    private TouchpadGestureInput? _touchpad;

    public ImageViewer()
    {
        InitializeComponent();

        Host.SizeChanged += OnHostSizeChanged;
        Host.PointerWheelChanged += OnPointerWheelChanged;
        Host.PointerEntered += (_, e) => _lastCanvasPointer = e.GetCurrentPoint(Host).Position;
        Host.PointerPressed += OnPointerPressed;
        Host.PointerMoved += OnPointerMoved;
        Host.PointerReleased += OnPointerReleased;
        Host.PointerCaptureLost += OnPointerCaptureLost;
        Host.PointerCanceled += OnPointerCaptureLost;
        Host.DoubleTapped += OnDoubleTapped;
        RenderPanel.SizeChanged += (_, _) => ResizeRenderer();
        RenderPanel.CompositionScaleChanged += (_, _) => ResizeRenderer();
        ActualThemeChanged += (_, _) => RequestRender();
        Loaded += (_, _) =>
        {
            _unloaded = false;
            if (XamlRoot is not null)
            {
                XamlRoot.Changed += OnXamlRootChanged;
            }
            _touchpad ??= TouchpadGestureInput.TryCreate(Host, ApplyTouchpadDelta);
            WarmUpRenderer();
        };
        Unloaded += (_, _) =>
        {
            EndHoldZoom();
            _unloaded = true;
            _touchpad?.Dispose();
            _touchpad = null;
            _lastCanvasPointer = null;
            StopAnimation();
            StopLivePhoto();
            if (XamlRoot is not null)
            {
                XamlRoot.Changed -= OnXamlRootChanged;
            }
            ShutdownRenderer();
        };
    }

    /// <summary>Raised whenever scale / offset / mode changed (zoom label, etc.).</summary>
    public event EventHandler? ViewChanged;

    /// <summary>Raised when the Live Photo movie reaches its end (on the UI thread).</summary>
    internal event Action? LivePlaybackEnded;

    /// <summary>Raised when the Live Photo movie cannot be opened or decoded (UI thread).</summary>
    internal event Action<string>? LivePlaybackFailed;

    private void EnsureLiveCanvas()
    {
        if (LiveCanvas != null) return;
        _ = FindName("LiveCanvas");
        LiveCanvas!.Clip = new RectangleGeometry { Rect = new Rect(0, 0, Host.ActualWidth, Host.ActualHeight) };
    }

    internal bool IsLivePhotoPlaying => _liveVisible;
    internal bool HoldLiveEnd { get; set; }
    internal bool LivePaused { get; private set; }
    private long _livePausedAt, _bouncePeriod;

    internal double LiveProgress
    {
        get
        {
            try
            {
                var session = (_liveActiveIsB ? _liveMediaPlayerB : _liveMediaPlayer)?.PlaybackSession;
                if (session == null) return 0;
                long ticks = session.Position.Ticks;
                if (_bouncePeriod > 0) return (ticks % _bouncePeriod) / (double)_bouncePeriod;
                return Math.Clamp(ticks / (double)Math.Max(1, session.NaturalDuration.Ticks), 0, 1);
            }
            catch (Exception ex) when (ex is COMException or InvalidOperationException) { return 0; }
        }
    }

    internal bool ToggleLivePause()
    {
        var active = _liveActiveIsB ? _liveMediaPlayerB : _liveMediaPlayer;
        if (active == null) return false;
        var partner = _liveCrossfadeActive ? (_liveActiveIsB ? _liveMediaPlayer : _liveMediaPlayerB) : null;
        try
        {
            if (LivePaused)
            {
                if (_liveCrossfadeActive) _liveCrossfadeStart += Stopwatch.GetTimestamp() - _livePausedAt;
                active.Play();
                partner?.Play();
            }
            else
            {
                _livePausedAt = Stopwatch.GetTimestamp();
                active.Pause();
                partner?.Pause();
            }
            LivePaused = !LivePaused;
            return true;
        }
        catch (Exception ex) when (ex is COMException or InvalidOperationException) { return false; }
    }

    /// <summary>
    /// Plays the paired Live Photo movie over the still image.
    /// <see cref="LivePhotoPlayMode.Once"/> stops and raises <see cref="LivePlaybackEnded"/> at the end;
    /// <see cref="LivePhotoPlayMode.Loop"/> repeats with a tail-to-head cross-fade;
    /// <see cref="LivePhotoPlayMode.BounceLoop"/> loops a pre-rendered forward+reverse clip natively.
    /// The overlay is laid out at the still's logical size (DIPs)
    /// and transformed with the same viewport mapping as the software fallback image, so it stays
    /// aligned with the current zoom / pan / rotation. Returns false when the player cannot be created.
    /// </summary>
    internal bool PlayLivePhoto(string moviePath, bool muted, LivePhotoPlayMode mode, MediaStreamSource? stream = null, long period = 0)
    {
        StopLivePhoto();
        try
        {
            EnsureLiveCanvas();
            var uri = new Uri(moviePath);
            // Loop is driven by _liveLoopTimer so the clip's tail can cross-dissolve into its
            // head with the second player; native looping (IsLoopingEnabled) would cut hard.
            var player = new MediaPlayer
            {
                AutoPlay = false,
                IsMuted = muted || mode != LivePhotoPlayMode.Once,  // only the one-shot Live effect has sound
                Volume = 1.0,
                IsLoopingEnabled = mode == LivePhotoPlayMode.BounceLoop && stream == null,
            };
            player.MediaEnded += OnLiveMediaEnded;
            player.MediaFailed += OnLiveMediaFailed;
            _liveMediaPlayer = player;
            _bounceFallback = stream == null ? null : moviePath;
            _bouncePeriod = period;
            _liveMode = mode;
            _liveActiveIsB = false;
            _liveCrossfadeActive = false;
            LiveLayer.Width = LivePlayer.Width = _sourceWidth;
            LiveLayer.Height = LivePlayer.Height = _sourceHeight;
            LiveLayerB.Width = LivePlayerB.Width = _sourceWidth;
            LiveLayerB.Height = LivePlayerB.Height = _sourceHeight;
            LiveStillImage.Width = _sourceWidth;
            LiveStillImage.Height = _sourceHeight;
            LiveLayer.Visibility = Visibility.Visible;
            LiveLayer.Opacity = 1;
            LiveLayerB.Visibility = Visibility.Collapsed;
            LiveLayerB.Opacity = 0;
            LiveStillImage.Visibility = Visibility.Collapsed;
            _frontSurface = new LiveSurface(this, player, false);
            _frontSurface.Prepare();
            player.Source = new MediaPlaybackItem(stream == null ? MediaSource.CreateFromUri(uri) : MediaSource.CreateFromMediaStreamSource(stream));
            LiveCanvas.Visibility = Visibility.Visible;
            _liveVisible = true;
            UpdateLiveTransform();
            if (mode == LivePhotoPlayMode.Loop)
            {
                if (TryCreateLiveLoopBackup(uri))
                {
                    StartLiveLoopTimer();
                }
                else
                {
                    player.IsLoopingEnabled = true;  // cross-fade unavailable: plain hard loop
                }
            }
            return true;
        }
        catch (Exception ex) when (ex is COMException
            or ArgumentException or InvalidOperationException or NotImplementedException)
        {
            Debug.WriteLine($"[ImageViewer] Live Photo player failed: {ex.Message}");
            StopLivePhoto();
            return stream != null && PlayLivePhoto(moviePath, muted, mode);
        }
    }

    /// <summary>
    /// Shows a pre-rendered 8-bit still (the Long Exposure effect) in the Live overlay,
    /// stretched over the still's logical bounds and transformed with the live viewport.
    /// </summary>
    internal bool ShowLiveStill(byte[] bgra, int width, int height)
    {
        if (width <= 0 || height <= 0 || bgra.Length != width * height * 4)
        {
            return false;
        }
        StopLivePhoto();
        try
        {
            EnsureLiveCanvas();
            if (_liveStillBitmap is null || _liveStillBitmap.PixelWidth != width || _liveStillBitmap.PixelHeight != height)
            {
                _liveStillBitmap = new WriteableBitmap(width, height);
            }
            using (Stream stream = _liveStillBitmap.PixelBuffer.AsStream())
            {
                stream.Write(bgra, 0, bgra.Length);
            }
            _liveStillBitmap.Invalidate();
            LiveStillImage.Source = _liveStillBitmap;
            LiveStillImage.Width = _sourceWidth;
            LiveStillImage.Height = _sourceHeight;
            LiveLayer.Visibility = Visibility.Collapsed;
            LiveStillImage.Visibility = Visibility.Visible;
            LiveCanvas.Visibility = Visibility.Visible;
            _liveVisible = true;
            UpdateLiveTransform();
            return true;
        }
        catch (Exception ex) when (ex is COMException or ArgumentException or InvalidOperationException or NotSupportedException)
        {
            Debug.WriteLine($"[ImageViewer] Live still failed: {ex.Message}");
            StopLivePhoto();
            return false;
        }
    }

    /// <summary>Stops and releases the Live Photo overlay; the still stays on screen.</summary>
    internal void StopLivePhoto()
    {
        MediaPlayer? player = _liveMediaPlayer;
        MediaPlayer? backup = _liveMediaPlayerB;
        _liveMediaPlayer = null;
        _bounceFallback = null;
        HoldLiveEnd = LivePaused = false;
        _bouncePeriod = 0;
        _liveMediaPlayerB = null;
        _liveVisible = false;
        _liveMode = LivePhotoPlayMode.Once;
        _liveActiveIsB = false;
        _liveCrossfadeActive = false;
        _liveLoopTimer?.Stop();
        if (LiveCanvas == null) return;
        LiveCanvas.Visibility = Visibility.Collapsed;
        LiveStillImage.Visibility = Visibility.Collapsed;
        LiveStillImage.Source = null;
        _liveStillBitmap = null;
        LiveLayer.Opacity = 1;
        LiveLayerB.Opacity = 0;
        LiveLayerB.Visibility = Visibility.Collapsed;
        ReleaseLivePlayer(LivePlayer, player, detachEnded: true);
        ReleaseLivePlayer(LivePlayerB, backup, detachEnded: false);
    }

    private void ReleaseLivePlayer(MediaPlayerElement element, MediaPlayer? player, bool detachEnded)
    {
        if (player is null)
        {
            return;
        }
        if (detachEnded)
        {
            player.MediaEnded -= OnLiveMediaEnded;
            _frontSurface?.Dispose();
            _frontSurface = null;
        }
        else
        {
            _backSurface?.Dispose();
            _backSurface = null;
        }
        player.MediaFailed -= OnLiveMediaFailed;
        try { player.Pause(); } catch (Exception ex) when (ex is COMException or ObjectDisposedException) { }
        try { element.SetMediaPlayer(null); } catch (Exception ex) when (ex is COMException or ArgumentException) { }
        try { player.Source = null; } catch (Exception ex) when (ex is COMException or ObjectDisposedException) { }
        try { player.Dispose(); } catch (Exception ex) when (ex is COMException or ObjectDisposedException) { }
    }

    internal void SetLiveMuted(bool muted)
    {
        MediaPlayer? player = _liveMediaPlayer;
        if (player is null)
        {
            return;
        }
        try { player.IsMuted = muted; } catch (Exception ex) when (ex is COMException or ObjectDisposedException) { }
    }

    private void OnLiveMediaEnded(MediaPlayer sender, object args)
    {
        DispatcherQueue.TryEnqueue(() => HandleLiveMediaEnded(sender));
    }

    private void HandleLiveMediaEnded(MediaPlayer sender)
    {
        if (_liveMode == LivePhotoPlayMode.Loop)
        {
            // The loop timer cross-fades the tail into the head well before the clip runs
            // out. If the active clip still ends (timer stalled, or no cross-fade backup),
            // restart it from the head instead of stopping.
            MediaPlayer? active = _liveActiveIsB ? _liveMediaPlayerB : _liveMediaPlayer;
            if (LivePaused || _liveMediaPlayerB is null || _liveCrossfadeActive || !ReferenceEquals(sender, active))
            {
                return;
            }
            try
            {
                sender.PlaybackSession.Position = TimeSpan.Zero;
                sender.Play();
            }
            catch (Exception ex) when (ex is COMException or ArgumentException or InvalidOperationException or ObjectDisposedException)
            {
                FallbackToHardLoop();
            }
            return;
        }
        if (!ReferenceEquals(_liveMediaPlayer, sender))
        {
            return;
        }
        if (_liveMode == LivePhotoPlayMode.Once)
        {
            if (HoldLiveEnd) return;
            StopLivePhoto();
            LivePlaybackEnded?.Invoke();
            return;
        }
    }

    private void OnLiveMediaFailed(MediaPlayer sender, MediaPlayerFailedEventArgs args)
    {
        string message = args.ErrorMessage ?? string.Empty;
        DispatcherQueue.TryEnqueue(() =>
        {
            if (ReferenceEquals(_liveMediaPlayerB, sender) && _liveMode == LivePhotoPlayMode.Loop)
            {
                FallbackToHardLoop();
                return;
            }
            if (!ReferenceEquals(_liveMediaPlayer, sender))
            {
                return;
            }
            if (_bounceFallback is { } movie && PlayLivePhoto(movie, true, LivePhotoPlayMode.BounceLoop)) return;
            StopLivePhoto();
            LivePlaybackFailed?.Invoke(message);
        });
    }

    /// <summary>
    /// Creates the silent Loop cross-fade partner player bound to <c>LivePlayerB</c>.
    /// Returns false when it cannot be created; the caller then loops natively instead.
    /// </summary>
    private bool TryCreateLiveLoopBackup(Uri uri)
    {
        try
        {
            var backup = new MediaPlayer
            {
                AutoPlay = false,
                IsMuted = true,
                Volume = 1.0,
                IsLoopingEnabled = false,
            };
            _liveMediaPlayerB = backup;
            backup.MediaFailed += OnLiveMediaFailed;
            _backSurface = new LiveSurface(this, backup, true);
            _backSurface.Prepare();
            backup.Source = new MediaPlaybackItem(MediaSource.CreateFromUri(uri));
            LiveLayerB.Opacity = 0;
            LiveLayerB.Visibility = Visibility.Visible;
            return true;
        }
        catch (Exception ex) when (ex is COMException or ArgumentException or InvalidOperationException or NotImplementedException)
        {
            Debug.WriteLine($"[ImageViewer] Live loop backup player failed: {ex.Message}");
            ReleaseLivePlayer(LivePlayerB, _liveMediaPlayerB, detachEnded: false);
            _liveMediaPlayerB = null;
            LiveLayerB.Visibility = Visibility.Collapsed;
            return false;
        }
    }

    private void StartLiveLoopTimer()
    {
        if (_liveLoopTimer is null)
        {
            _liveLoopTimer = DispatcherQueue.CreateTimer();
            _liveLoopTimer.Interval = TimeSpan.FromMilliseconds(15);
            _liveLoopTimer.IsRepeating = true;
            _liveLoopTimer.Tick += (_, _) => OnLiveLoopTick();
        }
        _liveLoopTimer.Start();
    }

    private Canvas LiveLayerOf(MediaPlayer player) =>
        ReferenceEquals(player, _liveMediaPlayerB) ? LiveLayerB : LiveLayer;

    /// <summary>
    /// Loop cross-fade clock. Once the active clip is within <c>LiveLoopFadeMs</c> of its
    /// end, the idle player restarts from the head and the two elements cross-dissolve
    /// (outgoing 1 → 0, incoming 0 → 1) over that window; roles then swap for the next cycle.
    /// </summary>
    private void OnLiveLoopTick()
    {
        if (LivePaused || !_liveVisible || _liveMode != LivePhotoPlayMode.Loop)
        {
            return;
        }
        MediaPlayer? primary = _liveMediaPlayer;
        MediaPlayer? backup = _liveMediaPlayerB;
        if (primary is null || backup is null)
        {
            return;
        }
        MediaPlayer active = _liveActiveIsB ? backup : primary;
        MediaPlayer incoming = _liveActiveIsB ? primary : backup;
        try
        {
            MediaPlaybackSession session = active.PlaybackSession;
            double durationMs = session.NaturalDuration.TotalMilliseconds;
            if (durationMs <= 0)
            {
                return;
            }
            double fadeMs = Math.Min(LiveLoopFadeMs, durationMs * 0.4);
            if (!_liveCrossfadeActive)
            {
                if (session.Position.TotalMilliseconds < durationMs - fadeMs)
                {
                    return;
                }
                // Tail is within the fade window: the idle player was parked at its head when
                // the previous cross-fade ended, so just restart it and dissolve toward it.
                LiveLayerOf(active).Opacity = 1;
                LiveLayerOf(incoming).Opacity = 0;
                incoming.Play();
                _liveCrossfadeStart = Stopwatch.GetTimestamp();
                _liveCrossfadeActive = true;
                return;
            }
            double elapsedMs = (Stopwatch.GetTimestamp() - _liveCrossfadeStart) * 1000.0 / Stopwatch.Frequency;
            double progress = Math.Clamp(elapsedMs / fadeMs, 0.0, 1.0);
            // B is above A. Fading both lets the static picture bleed through.
            LiveLayer.Opacity = 1;
            LiveLayerB.Opacity = _liveActiveIsB ? 1.0 - progress : progress;
            if (progress >= 1.0)
            {
                // Park the finished clip at its head for the next round and hide it. It can sit
                // above the incoming element in z-order (LivePlayerB is declared after LivePlayer),
                // so an opaque paused surface left on top would freeze the picture.
                active.Pause();
                active.PlaybackSession.Position = TimeSpan.Zero;
                LiveLayerOf(active).Opacity = 0;
                LiveLayerOf(incoming).Opacity = 1;
                _liveActiveIsB = !_liveActiveIsB;
                _liveCrossfadeActive = false;
            }
        }
        catch (Exception ex) when (ex is COMException or ArgumentException or InvalidOperationException or ObjectDisposedException)
        {
            Debug.WriteLine($"[ImageViewer] Live loop cross-fade failed: {ex.Message}");
            FallbackToHardLoop();
        }
    }

    /// <summary>Cross-fade unavailable or broken: drop the backup player and hard-loop the primary.</summary>
    private void FallbackToHardLoop()
    {
        _liveCrossfadeActive = false;
        _liveActiveIsB = false;
        LiveLayer.Opacity = 1;
        LiveLayerB.Opacity = 0;
        LiveLayerB.Visibility = Visibility.Collapsed;
        MediaPlayer? primary = _liveMediaPlayer;
        MediaPlayer? backup = _liveMediaPlayerB;
        _liveMediaPlayerB = null;
        ReleaseLivePlayer(LivePlayerB, backup, detachEnded: false);
        if (primary is null || _liveMode != LivePhotoPlayMode.Loop)
        {
            return;
        }
        try
        {
            primary.IsLoopingEnabled = true;
            primary.PlaybackSession.Position = TimeSpan.Zero;
            primary.Play();
        }
        catch (Exception ex) when (ex is COMException or ArgumentException or InvalidOperationException or ObjectDisposedException)
        {
            Debug.WriteLine($"[ImageViewer] Live loop fallback failed: {ex.Message}");
            StopLivePhoto();
            LivePlaybackFailed?.Invoke(ex.Message);
        }
    }

    private void UpdateLiveTransform()
    {
        double r = RasterScale;
        if (r <= 0 || !_liveVisible)
        {
            return;
        }
        double scale = _viewport.Scale / r;
        double tx = _viewport.OffsetX / r;
        double ty = _viewport.OffsetY / r;
        LiveTransform.ScaleX = LiveTransformB.ScaleX = LiveStillTransform.ScaleX = scale;
        LiveTransform.ScaleY = LiveTransformB.ScaleY = LiveStillTransform.ScaleY = scale;
        LiveTransform.TranslateX = LiveTransformB.TranslateX = LiveStillTransform.TranslateX = tx;
        LiveTransform.TranslateY = LiveTransformB.TranslateY = LiveStillTransform.TranslateY = ty;
    }

    /// <summary>Raised once per image when the zoom exceeds the preview resolution and no full-resolution frame is loaded.</summary>
    public event EventHandler? FullResolutionWanted;
    internal event EventHandler? AstroGridDetailReady;
    private bool _astroGrid;
    private NativeViewport _beforeAstroGrid;
    private long _astroGridTransitionStart;
    private double _astroGridTransitionFrom;

    internal bool SupportsAstroGrid => !_useFallback;
    internal NativeImage? RetainBaseImage() => (_baseSource ?? _pendingBase)?.Retain();
    internal NativeViewport CurrentView => _viewport;
    internal WriteableBitmap? SoftwarePreview => _useFallback ? _previewBitmap : null;
    internal event Action? OverviewSourceChanged;
    internal bool AstroGridIsSharp => _previewPixelWidth == _sourceWidth ||
        (_detailTexture is not null && _detailTexture.Width == _sourceWidth && _detailTexture.Height == _sourceHeight);

    internal void SetAstroGrid(bool enabled, bool newImage = false, bool animate = false)
    {
        double previousProgress = GetAstroGridProgress();
        if (newImage || !animate)
        {
            _astroGridTransitionStart = 0;
        }
        if (_astroGrid == enabled)
        {
            return;
        }
        if (animate)
        {
            StopAnimation();
            _targetScale = _viewport.Scale;
        }
        if (enabled && !newImage)
        {
            _beforeAstroGrid = _viewport;
        }
        else if (!enabled && !newImage && _hasImage && _beforeAstroGrid.Scale > 0)
        {
            double width = _viewport.ViewWidth;
            double height = _viewport.ViewHeight;
            _viewport = _beforeAstroGrid;
            var mode = _viewport.Mode;
            if (FrameReference.HasValue) _viewport.Mode = Interop.ZoomMode.Custom;
            NativeMethods.ViewportSetViewSize(ref _viewport, width, height);
            _viewport.Mode = mode;
            _targetScale = _viewport.Scale;
        }
        _astroGrid = enabled;
        if (!enabled && !newImage && _hasImage && RegionLocked) RestoreRegion();
        if (FrameReference.HasValue) FrameLayoutChanged?.Invoke();
        if (!newImage && animate && _hasImage && _renderer is not null && !_useFallback &&
            previousProgress != (enabled ? 1.0 : 0.0) && new UISettings().AnimationsEnabled)
        {
            _astroGridTransitionFrom = previousProgress;
            _astroGridTransitionStart = Stopwatch.GetTimestamp();
        }
        else
        {
            _astroGridTransitionStart = 0;
        }
        if (_hasImage && !newImage)
        {
            ApplyView(remember: false);
        }
    }

    private double GetAstroGridProgress()
    {
        if (_astroGridTransitionStart == 0)
        {
            return _astroGrid ? 1.0 : 0.0;
        }
        double elapsed = Stopwatch.GetElapsedTime(_astroGridTransitionStart).TotalSeconds / AstroGridTransitionSeconds;
        return Math.Clamp(_astroGridTransitionFrom + (_astroGrid ? elapsed : -elapsed), 0.0, 1.0);
    }

    /// <summary>Mouse side buttons: -1 = back (previous image), +1 = forward (next image).</summary>
    public event EventHandler<int>? NavigateRequested;

    /// <summary>Monitor HDR state / SDR white level changed (window moved, HDR toggled).</summary>
    public event EventHandler? DisplayChanged;

    /// <summary>The SVG on screen needs a sharper raster for the current zoom (after a short dwell).</summary>
    internal event EventHandler<VectorRasterRequest>? VectorRasterWanted;

    /// <summary>Raised when the D3D11 renderer becomes ready or falls back to software.</summary>
    public event EventHandler? RendererStateChanged;
    internal event EventHandler<string>? DisplayIssue;

    public bool HasImage => _hasImage;
    internal bool HasPresentedImage => _hasImage && (_useFallback ? PictureImage.Source is not null : _basePresented);
    internal event Action? FirstFramePresented;

    /// <summary>
    /// Phase 4 (decision Q10 setting): the wheel switches images instead of zooming;
    /// Ctrl + wheel still zooms around the pointer.
    /// </summary>
    public bool WheelNavigates { get; set; }

    private int _wheelAccumulator;

    public double ZoomScale => _hasImage ? _viewport.Scale : 1.0;

    /// <summary>Logical (source) size of the picture on screen, 0 when none.</summary>
    public double SourceWidth => _hasImage ? _sourceWidth : 0;

    public double SourceHeight => _hasImage ? _sourceHeight : 0;

    public double FitScale => _hasImage ? NativeMethods.ViewportFitScale(in _viewport) : 1.0;

    internal Interop.ZoomMode Mode => _viewport.Mode;

    public bool HasFullResolution => _fullLoaded || (!_cameraPreview && !PreviewIsDownscaled);

    /// <summary>True while only a reduced-size raster preview is loaded for the current image.</summary>
    public bool NeedsFullResolution => _hasImage && !_fullLoaded && !_isVector && (_cameraPreview || PreviewIsDownscaled);

    /// <summary>Generation of the image on screen (bumped by every <see cref="BeginImage"/>).</summary>
    public int ImageGeneration => _imageGeneration;

    /// <summary>Window handle used to find the monitor (HDR state). Set by the window.</summary>
    public nint WindowHandle { get; set; }

    public bool ImageHasAlpha => _hasImage && _hasAlpha;

    public bool ImageIsHdr => _hasImage && _hdrContent;

    public bool DisplayIsHdr => _display.HdrEnabled != 0;

    public float DisplaySdrWhiteNits => _display.SdrWhiteNits;

    /// <summary>True when the GPU renderer is active (false: software fallback / starting).</summary>
    public bool IsGpuRendering => _renderer is not null && !_useFallback;

    /// <summary>SwapChainPanel element used as the coordinate target for GPU frosted-glass circles.</summary>
    internal UIElement SwapChainPanelElement => RenderPanel;

    internal (float ScaleX, float ScaleY) CompositionScale => (_compositionScaleX, _compositionScaleY);

    internal void SetFrostedCircles(ReadOnlySpan<NativeFrostedCircle> circles, bool renderImmediately)
    {
        if (_renderer is null || _useFallback)
        {
            return;
        }
        _renderer.SetFrostedCircles(circles);
        if (renderImmediately)
        {
            RenderNow();
        }
        else
        {
            RequestRender();
        }
    }

    internal void SetFrostedPanels(ReadOnlySpan<NativeFrostedPanel> panels, bool renderImmediately)
    {
        if (_renderer is null || _useFallback)
        {
            return;
        }
        _renderer.SetFrostedPanels(panels);
        if (renderImmediately)
        {
            RenderNow();
        }
        else
        {
            RequestRender();
        }
    }

    internal void SetFrostedStyle(NativeFrostedStyle style, bool renderImmediately)
    {
        if (_renderer is null || _useFallback)
        {
            return;
        }
        _renderer.SetFrostedStyle(style);
        if (renderImmediately)
        {
            RenderNow();
        }
        else
        {
            RequestRender();
        }
    }

    internal BackgroundMode CanvasBackground
    {
        get => _background;
        set
        {
            if (_background != value)
            {
                _background = value;
                RequestRender();
            }
        }
    }

    /// <summary>User HDR / SDR comparison toggle (HDR images on an HDR display).</summary>
    public bool HdrOutputEnabled
    {
        get => _hdrOutput;
        set
        {
            if (_hdrOutput != value)
            {
                _hdrOutput = value;
                RequestRender();
            }
        }
    }

    private bool PreviewIsDownscaled => _previewPixelWidth > 0 && _previewPixelWidth + 0.5 < _sourceWidth;

    private double RasterScale => XamlRoot?.RasterizationScale ?? 1.0;

    /// <summary>Canvas size in physical pixels (0 before the first layout pass).</summary>
    public (uint Width, uint Height) PhysicalViewSize
    {
        get
        {
            double r = RasterScale;
            return ((uint)Math.Ceiling(Host.ActualWidth * r), (uint)Math.Ceiling(Host.ActualHeight * r));
        }
    }

    // ------------------------------------------------------------------ content

    // Store the requested view, not a view clamped to an intervening small photo.
    private NativeViewport? _lockedView;
    internal bool ViewLocked => _lockedView.HasValue;
    private Rect? _lockedRegion; // Normalized in the picture's displayed orientation.
    private Rect? _regionClip;    // Source pixels on the current picture.
    internal Rect? RegionClip => _astroGrid ? null : _regionClip;
    internal bool RegionLocked => _lockedRegion.HasValue;
    internal double DisplayWidth => !_astroGrid && _regionClip is { } crop ? crop.Width : _sourceWidth;
    internal double DisplayHeight => !_astroGrid && _regionClip is { } crop ? crop.Height : _sourceHeight;

    internal void LockView(bool enabled)
    {
        if (enabled && RegionLocked) LockRegion(false);
        _lockedView = enabled && _hasImage ? (_transitionActive ? _transTargetViewport : _viewport) : null;
    }

    internal void LockRegion(bool enabled)
    {
        if (enabled)
        {
            var view = _transitionActive ? _transTargetViewport : _viewport;
            if (CaptureRegion(view) is not { } region) return;
            _lockedView = null;
            _lockedRegion = region;
        }
        else
        {
            _lockedRegion = null;
            _regionClip = null;
            ApplyView(remember: false);
        }
    }

    private Rect? CaptureRegion(NativeViewport view)
    {
        if (!_hasImage || view.Scale <= 0 || view.ImageWidth <= 0 || view.ImageHeight <= 0) return null;
        double width = view.ImageWidth * view.Scale, height = view.ImageHeight * view.Scale;
        double left = Math.Clamp(-view.OffsetX / width, 0, 1);
        double top = Math.Clamp(-view.OffsetY / height, 0, 1);
        double right = Math.Clamp((view.ViewWidth - view.OffsetX) / width, 0, 1);
        double bottom = Math.Clamp((view.ViewHeight - view.OffsetY) / height, 0, 1);
        return right > left && bottom > top
            ? RotateRegion(new Rect(left, top, right - left, bottom - top), Turns)
            : null;
    }

    private static Rect RotateRegion(Rect r, int turns) => (turns & 3) switch
    {
        1 => new Rect(1 - r.Bottom, r.X, r.Height, r.Width),
        2 => new Rect(1 - r.Right, 1 - r.Bottom, r.Width, r.Height),
        3 => new Rect(r.Y, 1 - r.Right, r.Height, r.Width),
        _ => r,
    };

    internal void RotateLockedRegion(int turns)
    {
        if (_lockedRegion is { } region) _lockedRegion = RotateRegion(region, turns);
    }

    private bool RestoreRegion()
    {
        if (_astroGrid || _lockedRegion is not { } region) return false;
        Rect r = RotateRegion(region, -Turns);
        _regionClip = new Rect(r.X * _sourceWidth, r.Y * _sourceHeight,
            r.Width * _sourceWidth, r.Height * _sourceHeight);
        FitRegion();
        return true;
    }

    private void FitRegion()
    {
        if (_regionClip is not { Width: > 0, Height: > 0 } crop ||
            _viewport.ViewWidth <= 0 || _viewport.ViewHeight <= 0) return;
        // Fit both normalized bounds without distorting the picture. The
        // renderer masks the extra area on an axis when the aspect differs.
        double scale = Math.Min(_viewport.ViewWidth / crop.Width, _viewport.ViewHeight / crop.Height);
        if (!EnlargeSmall && crop.Width == _sourceWidth && crop.Height == _sourceHeight)
            scale = Math.Min(1, scale);
        _viewport.Scale = Math.Min(64, scale);
        _viewport.OffsetX = _viewport.ViewWidth / 2 - (crop.X + crop.Width / 2) * _viewport.Scale;
        _viewport.OffsetY = _viewport.ViewHeight / 2 - (crop.Y + crop.Height / 2) * _viewport.Scale;
        _viewport.Mode = Interop.ZoomMode.Custom;
        _targetScale = _viewport.Scale;
    }

    private void RestoreView(NativeViewport previous, double scale)
    {
        if (previous.Scale <= 0 || previous.ImageWidth <= 0 || previous.ImageHeight <= 0) return;
        double centerX = (previous.ViewWidth / 2 - previous.OffsetX) / (previous.Scale * previous.ImageWidth);
        double centerY = (previous.ViewHeight / 2 - previous.OffsetY) / (previous.Scale * previous.ImageHeight);
        double x = _viewport.ViewWidth / 2, y = _viewport.ViewHeight / 2;
        NativeMethods.ViewportZoomTo(ref _viewport, scale, x, y);
        NativeMethods.ViewportPan(ref _viewport,
            x - centerX * _viewport.ImageWidth * _viewport.Scale - _viewport.OffsetX,
            y - centerY * _viewport.ImageHeight * _viewport.Scale - _viewport.OffsetY);
    }

    internal bool WheelScroll, AutoWidth;
    internal int Turns;
    private bool _fitWidth;
    internal bool FittingWidth => _fitWidth;
    internal Windows.Graphics.SizeInt32? FrameReference { get; set; }
    internal event Action? FrameZoomChanged;
    internal event Action? FrameLayoutChanged;
    internal bool ShowingAstroGrid => _astroGrid;
    private bool FollowsImage => FrameReference.HasValue && !_astroGrid;

    // A moving window is not a stable "fit" target. Use the entry size for
    // Fit, double tap and wheel detents so rounding cannot trap the next step.
    private NativeViewport ReferenceView()
    {
        var view = _viewport;
        if (FollowsImage && FrameReference is { } size)
        {
            bool swapped = (Turns & 1) != 0;
            view.ViewWidth = swapped ? size.Height : size.Width;
            view.ViewHeight = swapped ? size.Width : size.Height;
        }
        return view;
    }

    private double WheelTarget(double from, int delta)
    {
        var view = ReferenceView();
        return NativeMethods.ViewportWheelTarget(in view, from, delta);
    }

    internal void SetFrameScale(double scale, bool fit = false)
    {
        if (!_hasImage || !FollowsImage) return;
        StopAnimation();
        _fitWidth = false;
        // The first decoded frame can precede WinUI's initial arrange.
        if (_viewport.ViewWidth <= 0 || _viewport.ViewHeight <= 0)
        {
            var view = ReferenceView();
            NativeMethods.ViewportSetViewSize(ref _viewport, view.ViewWidth, view.ViewHeight);
        }
        NativeMethods.ViewportZoomTo(ref _viewport, scale, _viewport.ViewWidth / 2, _viewport.ViewHeight / 2);
        if (fit) _viewport.Mode = Interop.ZoomMode.Fit;
        _targetScale = _viewport.Scale;
        ApplyView(remember: false);
    }

    private void FitTarget(ref NativeViewport target)
    {
        if (!FollowsImage) { NativeMethods.ViewportFit(ref target); return; }
        var view = ReferenceView();
        NativeMethods.ViewportZoomTo(ref target, NativeMethods.ViewportFitScale(in view),
            target.ViewWidth / 2, target.ViewHeight / 2);
        target.Mode = Interop.ZoomMode.Fit;
    }
    internal void ReleasePan() { _panning = false; Host.ReleasePointerCaptures(); }
    internal UIElement PictureSurface => Host;
    internal bool Pannable => _hasImage && NativeMethods.ViewportCanPan(in _viewport) != 0;
    internal bool ContainsImagePoint(Point p)
    {
        double x = p.X * RasterScale - _viewport.OffsetX;
        double y = p.Y * RasterScale - _viewport.OffsetY;
        if (_hasImage && !_astroGrid && _regionClip is { } crop)
            return crop.Contains(new Point(x / _viewport.Scale, y / _viewport.Scale));
        return _hasImage && x >= 0 && y >= 0 && x < _viewport.ImageWidth * _viewport.Scale &&
            y < _viewport.ImageHeight * _viewport.Scale;
    }
    internal void FitWidth(bool animate = true, bool top = true)
    {
        if (!_hasImage || _astroGrid) return;
        _fitWidth = true;
        if (FollowsImage && (_viewport.ViewWidth <= 0 || _viewport.ViewHeight <= 0))
        {
            var reference = ReferenceView();
            NativeMethods.ViewportSetViewSize(ref _viewport, reference.ViewWidth, reference.ViewHeight);
        }
        if (_viewport.ViewWidth <= 0 || _viewport.ViewHeight <= 0) return;
        var t = _viewport;
        bool swapped = (Turns & 1) != 0;
        double width = swapped ? t.ViewHeight : t.ViewWidth;
        double scale = width / (swapped ? t.ImageHeight : t.ImageWidth);
        NativeMethods.ViewportZoomTo(ref t, scale, t.ViewWidth / 2, t.ViewHeight / 2);
        if (top)
        {
            double extent = (swapped ? t.ImageWidth : t.ImageHeight) * t.Scale;
            NativeMethods.ViewportPan(ref t, Turns == 1 ? extent : Turns == 3 ? -extent : 0,
                Turns == 0 ? extent : Turns == 2 ? -extent : 0);
        }
        if (animate) BeginTransitionTo(t);
        else { StopAnimation(); _viewport = t; _targetScale = t.Scale; ApplyView(); }
    }

    public void BeginImage(double sourceWidth, double sourceHeight, bool restoreLock = false)
    {
        StopAnimation();
        ResetImageContent();
        _recycledPreview = _previewBitmap ?? _recycledPreview;
        _previewBitmap = null;
        _fullBitmap = null;

        _fitWidth = false;
        _regionClip = null;
        _sourceWidth = sourceWidth;
        _sourceHeight = sourceHeight;
        _hasImage = true;
        ErrorPanel.Visibility = Visibility.Collapsed;
        PictureCanvas.Visibility = _useFallback ? Visibility.Visible : Visibility.Collapsed;

        double r = RasterScale;
        NativeMethods.ViewportInit(ref _viewport, sourceWidth, sourceHeight, Host.ActualWidth * r, Host.ActualHeight * r);
        ApplySmallFit();
        if (restoreLock && !RestoreRegion())
        {
            if (_lockedView is { } locked)
                RestoreView(locked, locked.Scale);
            else if (AutoWidth && WheelScroll && !_astroGrid && ((Turns & 1) == 0 ? _sourceHeight > _sourceWidth * 1.55 : _sourceWidth > _sourceHeight * 1.55))
                FitWidth(false);
        }
        if (_astroGrid)
        {
            _beforeAstroGrid = _viewport;
        }
        _targetScale = _viewport.Scale;

        PictureImage.Width = sourceWidth;
        PictureImage.Height = sourceHeight;
        ApplyView(remember: false);
    }

    /// <summary>Screen-sized preview (base layer). Copies / uploads immediately; the caller keeps ownership.</summary>
    internal void SetPreview(NativeImage image)
    {
        if (!_hasImage)
        {
            return;
        }
        NativeImageInfo info = image.Info;
        _previewPixelWidth = info.Width;
        _cameraPreview = image.IsEmbeddedPreview && !image.IsDocumentPreview;
        _hasAlpha = image.HasAlpha;
        _isVector = image.IsVector;
        _hdrContent = image.IsHdr;
        _contentPeakNits = info.ContentPeakNits;
        SetBaseImage(image);
        UpdateSource();
        RequestRender();
        OverviewSourceChanged?.Invoke();
    }

    /// <summary>
    /// Phase 3B: replaces the pixels of the current picture (same source size) while keeping
    /// zoom and pan — the FITS Auto-STF / linear toggle. The detail layer of the previous
    /// rendition is dropped first (and in-flight uploads of it are discarded) so it can never
    /// cover the new base; the caller hands the full-resolution rendition over through
    /// <see cref="SetFull"/> afterwards.
    /// </summary>
    internal void ReplaceRendition(NativeImage preview)
    {
        if (!_hasImage)
        {
            return;
        }
        _imageGeneration++;
        _fullWantedRaised = false;
        _fullLoaded = false;
        _pendingFull?.Dispose();
        _pendingFull = null;
        _fullBitmap = null;
        ClearDetailLayer();
        SetPreview(preview);
    }

    internal void SetTextureView(NativeImage image, bool wasCross, bool cross, ref NativeViewport? faceView)
    {
        if (cross == wasCross)
        {
            ReplaceRendition(image);
            return;
        }
        if (cross) faceView = _viewport;
        BeginImage(image.Info.SourceWidth, image.Info.SourceHeight);
        if (!cross && faceView is { } saved)
        {
            double width = _viewport.ViewWidth, height = _viewport.ViewHeight;
            _viewport = saved;
            _viewport.Reserved = EnlargeSmall ? 1 : 0;
            NativeMethods.ViewportSetViewSize(ref _viewport, width, height);
            _targetScale = _viewport.Scale;
            ApplyView();
            faceView = null;
        }
        SetPreview(image);
    }

    /// <summary>Next composited animation frame (replaces the base layer, keeps the view).</summary>
    internal void SetAnimationFrame(NativeImage frame, NativeAnimation animation)
    {
        if (!_hasImage)
        {
            return;
        }
        _previewPixelWidth = frame.Info.Width;
        _hasAlpha = frame.HasAlpha;
        _hdrContent = frame.IsHdr;
        _contentPeakNits = frame.Info.ContentPeakNits;
        if (_detailTexture is not null && !_detailIsVector)
        {
            ClearDetailLayer();  // a static full-resolution frame must not cover the animation
        }
        SetBaseImage(frame, animation);
        UpdateSource();
        // Playback already runs on the composition tick. A deferred draw can
        // be replaced by the next frame before it reaches the swap chain.
        RenderNow();
    }

    /// <summary>Full-resolution raster (detail layer). Uploaded off the UI thread.</summary>
    internal void SetFull(NativeImage image)
    {
        if (!_hasImage)
        {
            return;
        }
        if (_cameraPreview && image.Info.SourceWidth > 0 && image.Info.SourceHeight > 0 &&
            (_sourceWidth != image.Info.SourceWidth || _sourceHeight != image.Info.SourceHeight))
        {
            CorrectRawDimensions(image.Info.SourceWidth, image.Info.SourceHeight);
        }
        if (_useFallback)
        {
            _fullBitmap = SoftwareBitmap(image, null);
            _fullLoaded = _fullBitmap is not null;
            if (!_fullLoaded)
            {
                DisplayIssue?.Invoke(this, "原图显示资源不足，已保留预览图");
            }
            UpdateSource();
            return;
        }
        if (_renderer is null)
        {
            _pendingFull?.Dispose();
            _pendingFull = image.Retain();
            return;
        }
        UploadDetailAsync(image, null, isVector: false, scale: 0);
    }

    // The camera JPEG can have a different crop and size. Preserve the point
    // in the middle of the viewport when the true RAW canvas becomes known.
    private void CorrectRawDimensions(uint width, uint height)
    {
        if (HoldingZoom) _viewport = _beforeHold;
        NativeViewport previous = _transitionActive ? _transTargetViewport : _viewport;
        StopAnimation();
        _sourceWidth = PictureImage.Width = width;
        _sourceHeight = PictureImage.Height = height;
        NativeMethods.ViewportInit(ref _viewport, width, height, previous.ViewWidth, previous.ViewHeight);
        ApplySmallFit();
        if (!RestoreRegion())
        {
            if (_lockedView is { } locked)
                RestoreView(locked, locked.Scale);
            else if (AutoWidth && WheelScroll && !_astroGrid && ((Turns & 1) == 0 ? _sourceHeight > _sourceWidth * 1.55 : _sourceWidth > _sourceHeight * 1.55))
                FitWidth(false);
            else if (_rawActualSizeRequested || previous.Mode != Interop.ZoomMode.Fit)
                RestoreView(previous, _rawActualSizeRequested ? 1.0 : previous.Scale);
        }
        if (HoldingZoom)
        {
            _beforeHold = _viewport;
            _holdArea = _viewport.VisiblePart(_holdArea.ViewWidth, _holdArea.ViewHeight);
            FollowHoldZoom(_holdPoint);
            return;
        }
        _targetScale = _viewport.Scale;
        ApplyView(remember: false);
    }

    /// <summary>Re-rasterised SVG (whole image or a region, intrinsic units) at <paramref name="scale"/>.</summary>
    internal void SetVectorDetail(NativeImage image, NativeRectF? region, double scale, int generation)
    {
        if (!_hasImage || generation != _imageGeneration || _useFallback || _renderer is null)
        {
            return;
        }
        // Actual density (the decoder may cap huge rasters below the requested scale).
        double covered = region is NativeRectF r ? r.Width : _sourceWidth;
        double actual = covered > 0 ? image.Info.Width / covered : scale;
        UploadDetailAsync(image, region, isVector: true, Math.Min(scale, actual));
    }

    public void ShowError(string title, string detail)
    {
        StopAnimation();
        _hasImage = false;
        ResetImageContent();
        _recycledPreview = _previewBitmap ?? _recycledPreview;
        _previewBitmap = null;
        _fullBitmap = null;
        PictureImage.Source = null;
        PictureCanvas.Visibility = Visibility.Collapsed;
        ErrorTitle.Text = title;
        ErrorDetail.Text = detail;
        ErrorPanel.Visibility = Visibility.Visible;
        ProtectedCursor = _arrowCursor;
        RequestRender();
        ViewChanged?.Invoke(this, EventArgs.Empty);
    }

    public void Clear()
    {
        _lockedView = null;
        _lockedRegion = null;
        _regionClip = null;
        StopAnimation();
        _hasImage = false;
        ResetImageContent();
        _previewBitmap = null;
        _fullBitmap = null;
        _recycledPreview = null;
        PictureImage.Source = null;
        ErrorPanel.Visibility = Visibility.Collapsed;
        RequestRender();
        ViewChanged?.Invoke(this, EventArgs.Empty);
    }

    private void ResetImageContent()
    {
        EndHoldZoom();
        _basePresented = false;
        _astroGridTransitionStart = 0;
        _imageGeneration++;
        _fullWantedRaised = false;
        _previewPixelWidth = 0;
        _cameraPreview = false;
        _rawActualSizeRequested = false;
        _fullLoaded = false;
        _isVector = false;
        _hasAlpha = false;
        _hdrContent = false;
        _contentPeakNits = 0;
        _vectorTimer?.Stop();
        _pendingBase?.Dispose();
        _pendingBase = null;
        _pendingAnimation = null;
        _pendingFull?.Dispose();
        _pendingFull = null;
        _baseSource?.Dispose();
        _baseSource = null;
        ClearDetailLayer();
        if (_renderer is not null)
        {
            _renderer.SetLayer(NativeMethods.LayerBase, null, null, false);
        }
        _baseTexture?.Dispose();
        _baseTexture = null;
    }

    private void ClearDetailLayer()
    {
        _renderer?.SetLayer(NativeMethods.LayerDetail, null, null, false);
        _detailTexture?.Dispose();
        _detailTexture = null;
        _detailRect = null;
        _detailIsVector = false;
        _detailScale = 0;
        _detailVisible = false;
    }

    private static NativeImage? ToBgra8(NativeImage image) =>
        image.Info.PixelFormat == NativePixelFormat.Bgra8Premultiplied ? null : image.ConvertToBgra8();

    private static WriteableBitmap? SoftwareBitmap(NativeImage image, WriteableBitmap? reuse)
    {
        try
        {
            using NativeImage? sdr = ToBgra8(image);
            return BitmapBridge.ToWriteableBitmap(sdr ?? image, reuse);
        }
        catch (Exception ex) when (ex is OutOfMemoryException or OverflowException or
                                   System.Runtime.InteropServices.COMException or ArgumentException)
        {
            return null;
        }
    }

    private void SetBaseImage(NativeImage image, NativeAnimation? animation = null)
    {
        if (_useFallback)
        {
            WriteableBitmap? reuse = _previewBitmap ?? _recycledPreview;
            _recycledPreview = null;
            _previewBitmap = SoftwareBitmap(image, reuse);
            if (_previewBitmap is null)
            {
                ShowError("无法显示图片", "显示资源不足，请关闭其他图片窗口后重试");
            }
            return;
        }
        if (_renderer is null)
        {
            _pendingBase?.Dispose();
            _pendingBase = image.Retain();
            _pendingAnimation = image.IsHdr && _pendingBase is not null ? animation : null;
            if (_pendingBase is null)
            {
                ShowError("无法显示图片", "内存不足，请关闭其他图片窗口后重新打开此图片");
                return;
            }
            EnsureRenderer();
            return;
        }
        // Screen-sized frames upload synchronously (a few ms, like the old bitmap copy).
        RendererTexture? texture = _renderer.CreateTexture(image, out int status);
        if (texture is null)
        {
            Debug.WriteLine($"[ImageViewer] texture upload failed: {NativeMethods.StatusMessage(status)} {_renderer.LastError}");
            // Use the live frame even if there is not enough memory to retain
            // another handle. A previous animation frame must not take its place.
            SwitchToFallback(NativeMethods.StatusMessage(status), image);
            if (_hasImage)
            {
                DisplayIssue?.Invoke(this, "显卡无法加载图片，已切换到普通显示模式");
            }
            return;
        }
        _renderer.SetLayer(NativeMethods.LayerBase, texture, null, _isVector);
        _baseTexture?.Dispose();
        _baseTexture = texture;
        NativeImage? retained = image.Retain();  // retain before releasing the previous handle
        _baseSource?.Dispose();
        _baseSource = retained;
    }

    private void UploadDetailAsync(NativeImage image, NativeRectF? region, bool isVector, double scale)
    {
        NativeImage? clone = image.Retain();
        D3DRenderer? renderer = _renderer;
        if (clone is null || renderer is null)
        {
            clone?.Dispose();
            DisplayIssue?.Invoke(this, "暂时无法加载高清图，已保留预览图");
            return;
        }
        int generation = _imageGeneration;
        NativeImage source = clone;
        D3DRenderer target = renderer;
        _ = Task.Run(() =>
        {
            RendererTexture? texture = null;
            try
            {
                // Full-resolution uploads (up to 16K) happen here, never on the UI thread.
                lock (_rendererGate)
                {
                    if (!target.IsDisposed)
                    {
                        texture = target.CreateTexture(source, out _);
                    }
                }
            }
            catch (Exception ex) when (ex is ObjectDisposedException or DllNotFoundException or EntryPointNotFoundException or OutOfMemoryException)
            {
                texture = null;
            }
            finally
            {
                source.Dispose();
            }
            if (texture is null)
            {
                DispatcherQueue.TryEnqueue(() =>
                {
                    if (generation == _imageGeneration && _hasImage && !_fullLoaded && ReferenceEquals(_renderer, target))
                    {
                        DisplayIssue?.Invoke(this, "无法显示高清图，已保留预览图。请关闭其他窗口后重新打开此图片");
                    }
                });
            }
            else if (!DispatcherQueue.TryEnqueue(() => ApplyDetail(texture, generation, region, isVector, scale)))
            {
                texture.Dispose();
            }
        });
    }

    private void ApplyDetail(RendererTexture texture, int generation, NativeRectF? region, bool isVector, double scale)
    {
        if (generation != _imageGeneration || _renderer is null || !_hasImage)
        {
            texture.Dispose();
            return;
        }
        ClearDetailLayer();
        _detailTexture = texture;
        _detailRect = region;
        _detailIsVector = isVector;
        _detailScale = isVector ? scale : texture.Width / Math.Max(_sourceWidth, 1.0);
        _renderer.SetLayer(NativeMethods.LayerDetail, texture, region, isVector);
        _detailVisible = true;
        if (!isVector)
        {
            _fullLoaded = true;
            if (_astroGrid)
            {
                AstroGridDetailReady?.Invoke(this, EventArgs.Empty);
            }
        }
        UpdateSource();
        RequestRender();
    }

    // ------------------------------------------------------------------ commands

    public void FitToWindow(bool animate = true)
    {
        _rawActualSizeRequested = false;
        if (!_hasImage)
        {
            return;
        }
        NativeViewport target = _viewport;
        _fitWidth = false;
        FitTarget(ref target);
        if (animate)
        {
            BeginTransitionTo(target);
        }
        else
        {
            StopAnimation();
            _viewport = target;
            _targetScale = _viewport.Scale;
            ApplyView();
        }
    }

    public void ZoomToActualSize(bool animate = true)
    {
        _rawActualSizeRequested = _cameraPreview && !_fullLoaded;
        if (!_hasImage)
        {
            return;
        }
        NativeViewport target = _viewport;
        _fitWidth = false;
        NativeMethods.ViewportActualSize(ref target, _viewport.ViewWidth / 2, _viewport.ViewHeight / 2);
        if (animate)
        {
            BeginTransitionTo(target);
        }
        else
        {
            StopAnimation();
            _viewport = target;
            _targetScale = _viewport.Scale;
            ApplyView();
        }
    }

    /// <summary>Sets zoom directly from the bottom slider, anchored at the viewport center.</summary>
    public void ZoomToScale(double targetScale, bool animate = false)
    {
        _fitWidth = false;
        _rawActualSizeRequested = false;
        if (!_hasImage || targetScale <= 0)
        {
            return;
        }
        if (animate)
        {
            NativeViewport target = _viewport;
            NativeMethods.ViewportZoomTo(ref target, targetScale, _viewport.ViewWidth / 2, _viewport.ViewHeight / 2);
            BeginTransitionTo(target);
            return;
        }
        StopAnimation();
        NativeMethods.ViewportZoomTo(ref _viewport, targetScale, _viewport.ViewWidth / 2, _viewport.ViewHeight / 2);
        _targetScale = _viewport.Scale;
        ApplyView();
    }

    // ------------------------------------------------------------------ Phase 5: editor overlays

    /// <summary>Logical image pixel (BeginImage units) -> DIPs relative to this viewer.</summary>
    internal Point ImageToView(double x, double y)
    {
        double r = RasterScale;
        return new Point((_viewport.OffsetX + x * _viewport.Scale) / r, (_viewport.OffsetY + y * _viewport.Scale) / r);
    }

    /// <summary>DIPs relative to this viewer -> logical image pixel.</summary>
    internal Point ViewToImage(Point dips)
    {
        double r = RasterScale;
        double s = _viewport.Scale > 0 ? _viewport.Scale : 1.0;
        return new Point((dips.X * r - _viewport.OffsetX) / s, (dips.Y * r - _viewport.OffsetY) / s);
    }

    /// <summary>DIPs per logical image pixel at the current zoom.</summary>
    internal double ViewScaleDips => _hasImage ? _viewport.Scale / RasterScale : 1.0;

    /// <summary>Wheel zoom forwarded by an overlay (always zooms, never navigates).</summary>
    internal void ZoomByWheel(int wheelDelta, Point dips)
    {
        if (!_hasImage || wheelDelta == 0)
        {
            return;
        }
        double r = RasterScale;
        _transitionActive = false;
        _zoomAnchor = new Point(dips.X * r, dips.Y * r);
        double from = _animating ? _targetScale : _viewport.Scale;
        _targetScale = WheelTarget(from, wheelDelta);
        StartAnimation();
    }

    /// <summary>Pan forwarded by an overlay (middle / right button drag).</summary>
    internal void PanByDips(double dx, double dy)
    {
        if (!_hasImage)
        {
            return;
        }
        StopAnimation();
        _targetScale = _viewport.Scale;
        double r = RasterScale;
        NativeMethods.ViewportPan(ref _viewport, dx * r, dy * r);
        ApplyView();
    }

    private void ApplyTouchpadDelta(double scaleFactor, double dx, double dy)
    {
        if (!_hasImage || _unloaded || HoldingZoom)
        {
            return;
        }

        StopAnimation();
        double r = RasterScale;
        NativeViewport next = _viewport;
        if (scaleFactor != 1)
        {
            double x = Math.Clamp(_lastCanvasPointer?.X ?? Host.ActualWidth / 2, 0, Host.ActualWidth);
            double y = Math.Clamp(_lastCanvasPointer?.Y ?? Host.ActualHeight / 2, 0, Host.ActualHeight);
            _fitWidth = false;
            NativeMethods.ViewportZoomTo(ref next, next.Scale * scaleFactor, x * r, y * r);
        }
        if (dx != 0 || dy != 0)
        {
            NativeMethods.ViewportPan(ref next, dx * r, dy * r);
        }
        _targetScale = next.Scale;
        if (next.Scale != _viewport.Scale || next.OffsetX != _viewport.OffsetX || next.OffsetY != _viewport.OffsetY)
        {
            _viewport = next;
            ApplyView();
        }
    }

    private void BeginTransitionTo(NativeViewport target)
    {
        if (Math.Abs(target.Scale - _viewport.Scale) < 1e-4 &&
            Math.Abs(target.OffsetX - _viewport.OffsetX) < 0.5 &&
            Math.Abs(target.OffsetY - _viewport.OffsetY) < 0.5)
        {
            StopAnimation();
            _viewport = target;
            _targetScale = _viewport.Scale;
            ApplyView();
            return;
        }
        _transitionActive = true;
        _transitionElapsed = 0;
        _transStartScale = _viewport.Scale;
        _transStartOffsetX = _viewport.OffsetX;
        _transStartOffsetY = _viewport.OffsetY;
        _transTargetViewport = target;
        if (ViewLocked && !_astroGrid) _lockedView = target;
        _targetScale = target.Scale;
        StartAnimation();
    }

    // ------------------------------------------------------------------ view

    private void ApplyView(bool remember = true)
    {
        if (!_hasImage)
        {
            return;
        }
        if (remember && RegionLocked && !_astroGrid) _regionClip = null;
        if (FollowsImage && _viewport.ViewWidth > 0 && _viewport.ViewHeight > 0)
        {
            // Leave room for the caption buttons at the smallest zoom.
            bool swapped = (Turns & 1) != 0;
            double minimum = RasterScale * Math.Max(138 / (swapped ? _sourceHeight : _sourceWidth),
                40 / (swapped ? _sourceWidth : _sourceHeight));
            if (_viewport.Scale < minimum)
            {
                NativeMethods.ViewportZoomTo(ref _viewport, minimum, _viewport.ViewWidth / 2, _viewport.ViewHeight / 2);
                if (_targetScale < minimum && !_transitionActive) { StopAnimation(); _targetScale = _viewport.Scale; }
            }
            if (remember) FrameZoomChanged?.Invoke();
        }
        if (remember && ViewLocked && !_astroGrid)
        {
            _lockedView = _transitionActive ? _transTargetViewport : _viewport;
        }
        if (remember && RegionLocked && !_astroGrid &&
            CaptureRegion(_transitionActive ? _transTargetViewport : _viewport) is { } region)
        {
            _lockedRegion = region;
        }
        if (_useFallback)
        {
            double r = RasterScale;
            PictureImage.Clip = !_astroGrid && _regionClip is { } crop ? new RectangleGeometry { Rect = crop } : null;
            PictureTransform.ScaleX = _viewport.Scale / r;
            PictureTransform.ScaleY = _viewport.Scale / r;
            PictureTransform.TranslateX = _viewport.OffsetX / r;
            PictureTransform.TranslateY = _viewport.OffsetY / r;
        }
        if (_liveVisible)
        {
            UpdateLiveTransform();
        }
        UpdateSource();
        RequestRender();
        ProtectedCursor = HoldingZoom ? HoldCursor
            : NativeMethods.ViewportCanPan(in _viewport) != 0 ? _handCursor : _arrowCursor;
        ViewChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>
    /// The screen-sized preview (high quality WIC down-scale) is used while it has
    /// enough resolution; the full-resolution layer only when zoomed in further.
    /// SVG: schedules a sharper raster of the visible area after a short dwell.
    /// </summary>
    private void UpdateSource()
    {
        bool beyondPreview = _previewPixelWidth > 0 && _viewport.Scale * _sourceWidth > _previewPixelWidth * 1.01;
        if (_useFallback)
        {
            WriteableBitmap? choice = _previewBitmap;
            if (_fullBitmap is not null && (_cameraPreview || _previewBitmap is null || beyondPreview))
            {
                choice = _fullBitmap;
            }
            if (!ReferenceEquals(PictureImage.Source, choice))
            {
                PictureImage.Source = choice;
            }
        }
        else if (_detailTexture is not null && !_detailIsVector)
        {
            // Once the full-resolution GPU texture (with full mipmap chain +
            // anisotropic filtering) arrives after the 150 ms dwell, show it at
            // every zoom ratio — including fit-to-window — so fast linear previews
            // never leave moiré on fine patterns like star trails.
            if (!_detailVisible)
            {
                _detailVisible = true;
                _renderer?.SetLayerVisible(NativeMethods.LayerDetail, true);
            }
        }
        if (_isVector)
        {
            UpdateVectorRaster();
            return;
        }
        if ((beyondPreview || _rawActualSizeRequested || (HoldingZoom && _cameraPreview)) &&
            NeedsFullResolution && !_fullWantedRaised)
        {
            _fullWantedRaised = true;
            FullResolutionWanted?.Invoke(this, EventArgs.Empty);
        }
    }

    // ------------------------------------------------------------------ SVG re-rasterisation

    private Rect VisibleImageRect()
    {
        if (!_astroGrid && _regionClip is { } crop) return crop;
        double s = Math.Max(_viewport.Scale, 1e-9);
        double x0 = Math.Max(0, -_viewport.OffsetX / s);
        double y0 = Math.Max(0, -_viewport.OffsetY / s);
        double x1 = Math.Min(_sourceWidth, (_viewport.ViewWidth - _viewport.OffsetX) / s);
        double y1 = Math.Min(_sourceHeight, (_viewport.ViewHeight - _viewport.OffsetY) / s);
        return new Rect(x0, y0, Math.Max(0, x1 - x0), Math.Max(0, y1 - y0));
    }

    private bool DetailCovers(Rect visible, double neededScale)
    {
        if (_detailTexture is null || !_detailIsVector || _detailScale < neededScale * 0.99)
        {
            return false;
        }
        if (_detailRect is not NativeRectF r)
        {
            return true;
        }
        return visible.X >= r.X - 0.5 && visible.Y >= r.Y - 0.5 &&
               visible.X + visible.Width <= r.X + r.Width + 0.5 && visible.Y + visible.Height <= r.Y + r.Height + 0.5;
    }

    private void UpdateVectorRaster()
    {
        if (_useFallback || _renderer is null || _sourceWidth <= 0 || _previewPixelWidth <= 0)
        {
            return;
        }
        double needed = _viewport.Scale;
        double baseDensity = _previewPixelWidth / _sourceWidth;
        if (baseDensity >= needed * 0.99 || DetailCovers(VisibleImageRect(), needed))
        {
            _vectorTimer?.Stop();
            return;
        }
        if (_vectorTimer is null)
        {
            _vectorTimer = DispatcherQueue.CreateTimer();
            _vectorTimer.Interval = VectorDwell;
            _vectorTimer.IsRepeating = false;
            _vectorTimer.Tick += (_, _) => OnVectorDwell();
        }
        _vectorTimer.Stop();
        _vectorTimer.Start();  // re-rasterise once the zoom settles
    }

    private void OnVectorDwell()
    {
        if (!_hasImage || !_isVector || _animating)
        {
            if (_animating && _hasImage && _isVector)
            {
                _vectorTimer?.Start();  // still zooming: wait for it to settle
            }
            return;
        }
        double scale = _viewport.Scale;
        Rect visible = VisibleImageRect();
        if (DetailCovers(visible, scale) || visible.Width <= 0 || visible.Height <= 0)
        {
            return;
        }
        NativeRectF? region = null;
        if (_sourceWidth * scale * _sourceHeight * scale > VectorWholeImageMaxPixels)
        {
            // Visible area plus a 25 % margin so short pans stay sharp.
            double mx = visible.Width * 0.25;
            double my = visible.Height * 0.25;
            double x0 = Math.Max(0, visible.X - mx);
            double y0 = Math.Max(0, visible.Y - my);
            double x1 = Math.Min(_sourceWidth, visible.X + visible.Width + mx);
            double y1 = Math.Min(_sourceHeight, visible.Y + visible.Height + my);
            region = new NativeRectF { X = (float)x0, Y = (float)y0, Width = (float)(x1 - x0), Height = (float)(y1 - y0) };
        }
        VectorRasterWanted?.Invoke(this, new VectorRasterRequest(_imageGeneration, scale, region));
    }

    // ------------------------------------------------------------------ renderer lifecycle

    internal void WarmUpRenderer()
    {
        if (IsLoaded && Visibility == Visibility.Visible)
        {
            EnsureRenderer();
        }
    }

    // A command-line photo can start device creation in parallel with the
    // window's XAML. Only a verified file open may take ownership. Missing
    // paths, directories and early errors must not pin an unused device.
    internal sealed class StartupDevice : IDisposable
    {
        private Task<D3DRenderer?>? _pending;

        internal StartupDevice(string? path)
        {
            if (string.IsNullOrWhiteSpace(path) || !Path.HasExtension(path)) return;
            _pending = Task.Run(() =>
            {
                try
                {
                    if (NativeMethods.AbiVersion() == NativeMethods.ExpectedAbiVersion &&
                        NativeMethods.IsSupportedPath(path) != 0)
                        return D3DRenderer.TryCreate(forceWarp: false, out _);
                }
                catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
                {
                    // The normal open path reports the precise native error.
                }
                return null;
            });
        }

        internal Task<D3DRenderer?>? Take() => Interlocked.Exchange(ref _pending, null);

        public void Dispose()
        {
            if (Take() is { } unused)
                _ = unused.ContinueWith(t => t.Result?.Dispose(), TaskScheduler.Default);
        }
    }

    internal void EnsureRenderer(StartupDevice? startup = null)
    {
        if (_renderer is not null || _rendererStarting || _useFallback || _unloaded)
        {
            return;
        }
        _rendererStarting = true;
        var pending = startup?.Take();
        var queue = DispatcherQueue;
        _ = Task.Run(async () =>
        {
            D3DRenderer? renderer = null;
            string? error = null;
            try
            {
                if (pending != null) renderer = await pending.ConfigureAwait(false);
                renderer ??= D3DRenderer.TryCreate(forceWarp: false, out error);
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
            {
                error = ex.Message;
            }
            if (!queue.TryEnqueue(() => OnRendererCreated(renderer, error)))
            {
                renderer?.Dispose();
            }
        });
    }

    private void OnRendererCreated(D3DRenderer? renderer, string? error)
    {
        _rendererStarting = false;
        if (renderer is null)
        {
            SwitchToFallback(error);
            return;
        }
        if (_unloaded)
        {
            renderer.Dispose();
            return;
        }
        renderer.TryUpdateDisplay(WindowHandle, out _, out _);
        // WinUI 3 SwapChainPanel -> native ISwapChainPanelNative {63AAD0B8-...} (QI in Yaiv.Native).
        nint panel = ((IWinRTObject)RenderPanel).NativeObject.ThisPtr;
        int status = renderer.AttachPanel(panel);
        if (status != NativeStatus.Ok)
        {
            string message = renderer.LastError;
            renderer.Dispose();
            SwitchToFallback(message);
            return;
        }
        _renderer = renderer;
        NativeRendererInfo info = renderer.Info;
        Debug.WriteLine($"[ImageViewer] D3D11 renderer ready (feature level 0x{info.FeatureLevel:X}, WARP={info.IsWarp != 0})");
        ResizeRenderer();
        RefreshDisplay();
        UpdateSdrCompositionClip();
        StartDisplayPolling();

        if (_pendingBase is NativeImage pendingBase)
        {
            _pendingBase = null;
            NativeAnimation? animation = _pendingAnimation;
            _pendingAnimation = null;
            using (pendingBase)
            {
                if (_hasImage)
                {
                    // The next frame may have become available during renderer
                    // initialization. Refresh the upload hint without ticking.
                    using NativeImage? refreshed = animation is { IsClosed: false } ? animation.RenderFrame() : null;
                    unsafe
                    {
                        SetBaseImage(refreshed is not null && refreshed.Pixels == pendingBase.Pixels
                            ? refreshed : pendingBase);
                    }
                }
            }
        }
        if (_pendingFull is NativeImage pendingFull)
        {
            _pendingFull = null;
            using (pendingFull)
            {
                if (_hasImage)
                {
                    UploadDetailAsync(pendingFull, null, isVector: false, scale: 0);
                }
            }
        }
        UpdateSource();
        RequestRender();
        RendererStateChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>No Direct3D 11 device (not even WARP): Phase 1 WriteableBitmap path.</summary>
    private void SwitchToFallback(string? reason, NativeImage? borrowedFrame = null)
    {
        Debug.WriteLine($"[ImageViewer] software fallback: {reason}");
        _useFallback = true;
        ShutdownRenderer();
        RenderPanel.Visibility = Visibility.Collapsed;
        PictureCanvas.Visibility = _hasImage ? Visibility.Visible : Visibility.Collapsed;
        using NativeImage? pending = _pendingBase;
        _pendingAnimation = null;
        using NativeImage? previous = _baseSource;
        NativeImage? current = borrowedFrame ?? pending ?? previous;
        _pendingBase = null;
        _baseSource = null;
        if (_hasImage && current is not null)
        {
            SetBaseImage(current);
        }
        if (_pendingFull is NativeImage pendingFull)
        {
            _pendingFull = null;
            using (pendingFull)
            {
                SetFull(pendingFull);
            }
        }
        ApplyView(remember: false);
        RendererStateChanged?.Invoke(this, EventArgs.Empty);
    }

    private void ShutdownRenderer()
    {
        _displayTimer?.Stop();
        _vectorTimer?.Stop();
        UnhookRender();
        _baseTexture?.Dispose();
        _baseTexture = null;
        _detailTexture?.Dispose();
        _detailTexture = null;
        _detailVisible = false;
        D3DRenderer? renderer = _renderer;
        _renderer = null;
        if (renderer is not null)
        {
            lock (_rendererGate)  // waits for an in-flight background upload
            {
                renderer.DetachPanel();
                renderer.Dispose();
            }
        }
    }

    private bool _resizePending;

    private void ResizeRenderer()
    {
        TryResizeRenderer();
        RequestRender();
    }

    private void TryResizeRenderer()
    {
        if (_renderer is null)
        {
            return;
        }
        _compositionScaleX = RenderPanel.CompositionScaleX > 0 ? RenderPanel.CompositionScaleX : 1f;
        _compositionScaleY = RenderPanel.CompositionScaleY > 0 ? RenderPanel.CompositionScaleY : 1f;
        uint width = (uint)Math.Max(1, Math.Round(RenderPanel.ActualWidth * _compositionScaleX));
        uint height = (uint)Math.Max(1, Math.Round(RenderPanel.ActualHeight * _compositionScaleY));
        _resizePending = _renderer.Resize(width, height, _compositionScaleX, _compositionScaleY) != NativeStatus.Ok;
    }

    private void StartDisplayPolling()
    {
        if (_displayTimer is null)
        {
            _displayTimer = DispatcherQueue.CreateTimer();
            _displayTimer.Interval = DisplayPollInterval;
            _displayTimer.IsRepeating = true;
            _displayTimer.Tick += (_, _) => RefreshDisplay();
        }
        _displayTimer.Start();
    }

    /// <summary>Updates the dominant monitor's output mode, brightness and calibration.</summary>
    public void RefreshDisplay()
    {
        if (_renderer is null)
        {
            return;
        }
        if (_resizePending)
        {
            RequestRender();
        }
        if (!_renderer.TryUpdateDisplay(WindowHandle, out NativeDisplayInfo info, out bool changed))
        {
            return;
        }
        // Renderer setup may have queried the monitor before the panel was attached.
        changed |= _display.HdrEnabled != info.HdrEnabled;
        _display = info;
        UpdateSdrCompositionClip();
        if (changed)
        {
            // The image may be idle when Windows changes its display mode.
            RenderNow();
            DisplayChanged?.Invoke(this, EventArgs.Empty);
        }
    }

    /// <summary>
    /// On SDR displays, applies a subtle GPU geometric clip to RenderPanel so Windows 11 DWM
    /// always composites it through the standard desktop compositor (preventing NVIDIA/WDDM 3.2
    /// opaque MPO idle-demotion brightness shifts). On HDR displays, clears the clip so FP16
    /// HDR MPO direct scanout stays completely unclamped.
    /// </summary>
    private void UpdateSdrCompositionClip()
    {
        if (_useFallback)
        {
            return;
        }
        Visual visual = ElementCompositionPreview.GetElementVisual(RenderPanel);
        if (DisplayIsHdr)
        {
            if (visual.Clip is not null)
            {
                visual.Clip = null;
            }
            return;
        }
        float w = (float)Math.Max(Host.ActualWidth, RenderPanel.ActualWidth);
        float h = (float)Math.Max(Host.ActualHeight, RenderPanel.ActualHeight);
        if (w <= 0f || h <= 0f)
        {
            return;
        }
        if (_sdrClipGeometry is null || _sdrClip is null)
        {
            Compositor compositor = visual.Compositor;
            _sdrClipGeometry = compositor.CreateRoundedRectangleGeometry();
            _sdrClip = compositor.CreateGeometricClip(_sdrClipGeometry);
        }
        _sdrClipGeometry.Offset = Vector2.Zero;
        _sdrClipGeometry.Size = new Vector2(w, h);
        _sdrClipGeometry.CornerRadius = new Vector2(0.5f, 0.5f);
        if (!ReferenceEquals(visual.Clip, _sdrClip))
        {
            visual.Clip = _sdrClip;
        }
    }

    // ------------------------------------------------------------------ rendering

    private void RequestRender()
    {
        _renderDirty = true;
        if (_renderer is not null && !_renderHooked)
        {
            _renderHooked = true;
            CompositionTarget.Rendering += OnRenderTick;
        }
    }

    private void UnhookRender()
    {
        if (_renderHooked)
        {
            _renderHooked = false;
            CompositionTarget.Rendering -= OnRenderTick;
        }
    }

    /// <summary>One GPU frame per UI frame at most, then idle (no continuous rendering).</summary>
    private void OnRenderTick(object? sender, object e)
    {
        if (_renderDirty || _astroGridTransitionStart != 0)
        {
            RenderNow();
        }
        if (_astroGridTransitionStart == 0 || _renderer is null || _useFallback)
        {
            UnhookRender();
        }
    }

    private void RenderNow()
    {
        _renderDirty = false;
        // A hidden swap chain may still be on screen until XAML commits
        // the gallery. Do not replace its last picture with a clear frame.
        if (_renderer is null || _useFallback || Visibility == Visibility.Collapsed)
        {
            return;
        }
        if (_resizePending)
        {
            TryResizeRenderer();
        }
        var parameters = FrameParameters();
        int status = _renderer.Render(in parameters);
        if (status == NativeStatus.Ok && _baseTexture is not null && !_basePresented)
        {
            _basePresented = true;
            FirstFramePresented?.Invoke();
        }
        if (status == NativeStatus.DeviceLost)
        {
            // The native side already tried to recreate the device once.
            Debug.WriteLine($"[ImageViewer] render failed: {_renderer.LastError}");
            SwitchToFallback("device lost");
        }
    }

    internal bool HoldFrame(nint window)
    {
        if (_renderer == null || _useFallback || !_basePresented || _resizePending) return false;
        var parameters = FrameParameters();
        return _renderer.HoldFrame(in parameters, window, Turns & 3);
    }

    internal void ReleaseFrame() => _renderer?.ReleaseFrame();

    private NativeRenderParams FrameParameters()
    {
        double gridProgress = GetAstroGridProgress();
        NativeViewport view = _viewport;
        if (_astroGridTransitionStart != 0)
        {
            if (gridProgress == (_astroGrid ? 1.0 : 0.0))
            {
                _astroGridTransitionStart = 0;
            }
            else if (_astroGrid && _beforeAstroGrid.Scale > 0)
            {
                view = _beforeAstroGrid;
                if (view.ViewWidth != _viewport.ViewWidth || view.ViewHeight != _viewport.ViewHeight)
                {
                    NativeMethods.ViewportSetViewSize(ref view, _viewport.ViewWidth, _viewport.ViewHeight);
                }
            }
        }
        double easedGridProgress = gridProgress * gridProgress * (3.0 - 2.0 * gridProgress);
        // Viewport math is in XAML physical pixels; the swap chain uses the panel's composition scale.
        double r = RasterScale;
        double f = r > 0 ? _compositionScaleX / r : 1.0;
        return new NativeRenderParams
        {
            StructSize = (uint)System.Runtime.InteropServices.Marshal.SizeOf<NativeRenderParams>(),
            Background = _background,
            Scale = _hasImage && view.Scale > 0 ? view.Scale * f : 1.0,
            OffsetX = _hasImage ? view.OffsetX * f : 0,
            OffsetY = _hasImage ? view.OffsetY * f : 0,
            ImageWidth = _hasImage ? _sourceWidth : 0,
            ImageHeight = _hasImage ? _sourceHeight : 0,
            DarkTheme = ActualTheme == ElementTheme.Dark ? 1 : 0,
            HdrOutput = _hdrOutput ? 1 : 0,
            CheckerSizePx = (float)(CheckerSizeDips * _compositionScaleX),
            NearestMagnification = 2.0f,
            HdrContent = _hdrContent ? 1 : 0,
            ContentPeakNits = _contentPeakNits,
            AstroGrid = _astroGrid ? 1 : 0,
            AstroGridProgress = (float)easedGridProgress,
            ImageClip = !_astroGrid && _regionClip is { } crop
                ? new NativeRectF { X = (float)crop.X, Y = (float)crop.Y, Width = (float)crop.Width, Height = (float)crop.Height }
                : default,
        };
    }

    private void StartAnimation()
    {
        if (_animating)
        {
            return;
        }
        _animating = true;
        _lastFrameTime = TimeSpan.Zero;
        CompositionTarget.Rendering += OnRendering;
    }

    private void StopAnimation()
    {
        _frameZoomVelocity = 0;
        _transitionActive = false;
        if (!_animating)
        {
            return;
        }
        _animating = false;
        CompositionTarget.Rendering -= OnRendering;
    }

    private void OnRendering(object? sender, object e)
    {
        double current = _viewport.Scale;
        if (!_hasImage || current <= 0 || _targetScale <= 0)
        {
            StopAnimation();
            return;
        }
        TimeSpan now = e is RenderingEventArgs args ? args.RenderingTime : TimeSpan.Zero;
        double dt = _lastFrameTime == TimeSpan.Zero ? 1.0 / 60.0 : (now - _lastFrameTime).TotalSeconds;
        _lastFrameTime = now;
        dt = Math.Clamp(dt, 0.0, 0.1);

        if (_transitionActive)
        {
            _transitionElapsed += dt;
            double u = Math.Clamp(_transitionElapsed / TransitionDuration, 0.0, 1.0);
            // Smooth non-linear cubic ease-out: fast responsive launch, silky deceleration.
            double inv = 1.0 - u;
            double ease = 1.0 - inv * inv * inv;

            if (u >= 1.0)
            {
                _viewport = _transTargetViewport;
                StopAnimation();
                ApplyView();
                RenderNowIfDirty();
                return;
            }

            double s0 = _transStartScale;
            double s1 = _transTargetViewport.Scale;
            double nextScale = Math.Exp(Math.Log(s0) + (Math.Log(s1) - Math.Log(s0)) * ease);
            // Linear-in-scale offset keeps the zoom anchor strictly stationary with zero curved drift.
            double tLin = Math.Abs(s1 - s0) > 1e-6 ? (nextScale - s0) / (s1 - s0) : ease;

            _viewport.Scale = nextScale;
            _viewport.OffsetX = _transStartOffsetX + (_transTargetViewport.OffsetX - _transStartOffsetX) * tLin;
            _viewport.OffsetY = _transStartOffsetY + (_transTargetViewport.OffsetY - _transStartOffsetY) * tLin;
            _viewport.Mode = _transTargetViewport.Mode;
            ApplyView();
            RenderNowIfDirty();
            return;
        }

        // Exponential approach in log space: wheel zoom speed feels uniform at any scale.
        double k = 1.0 - Math.Exp(-dt / ZoomTimeConstant);
        double next = Math.Exp(Math.Log(current) + (Math.Log(_targetScale) - Math.Log(current)) * k);
        if (FollowsImage)
        {
            // Critically damped response in log-scale space. Carry velocity
            // across wheel ticks, without a large first-frame size jump.
            const double rate = 24;
            dt = Math.Min(dt, 1.0 / 30);
            double gap = Math.Log(current / _targetScale);
            if (_frameZoomVelocity * gap > 0) _frameZoomVelocity = 0;
            double decay = Math.Exp(-rate * dt);
            double slope = _frameZoomVelocity + rate * gap;
            double remaining = (gap + slope * dt) * decay;
            _frameZoomVelocity = (_frameZoomVelocity - rate * slope * dt) * decay;
            next = gap * remaining <= 0 ? _targetScale : _targetScale * Math.Exp(remaining);
        }
        if (Math.Abs(Math.Log(_targetScale / next)) < (FollowsImage ? 0.0007 : 0.003))
        {
            next = _targetScale;
            StopAnimation();
        }
        NativeMethods.ViewportZoomTo(ref _viewport, next, _zoomAnchor.X, _zoomAnchor.Y);
        ApplyView();
        RenderNowIfDirty();
    }

    /// <summary>Animation ticks draw in the same UI frame (no one-frame lag behind the transform).</summary>
    private void RenderNowIfDirty()
    {
        if (_renderDirty)
        {
            RenderNow();
        }
    }

    // ------------------------------------------------------------------ input

    private void ResizeView(double width, double height)
    {
        if (_viewport.ViewWidth != width || _viewport.ViewHeight != height) EndHoldZoom();
        if (_hasImage && !_astroGrid && _regionClip.HasValue)
        {
            _viewport.ViewWidth = width;
            _viewport.ViewHeight = height;
            FitRegion();
            return;
        }
        bool initial = _viewport.ViewWidth <= 0 || _viewport.ViewHeight <= 0;
        if (!FollowsImage || initial || !_hasImage)
        {
            if (_transitionActive && (_viewport.ViewWidth != width || _viewport.ViewHeight != height)) StopAnimation();
            NativeMethods.ViewportSetViewSize(ref _viewport, width, height);
            if (_fitWidth && !_astroGrid) FitWidth(false, initial);
            return;
        }
        if (width <= 0 || height <= 0) return;
        // Resizing is a consequence of zoom. Preserve the scale and rebase both
        // ends of an in-flight animation rather than cancelling it on frame one.
        static void Resize(ref NativeViewport view, double w, double h)
        {
            var mode = view.Mode;
            view.Mode = Interop.ZoomMode.Custom;
            NativeMethods.ViewportSetViewSize(ref view, w, h);
            view.Mode = mode;
        }
        if (_transitionActive)
        {
            _transStartOffsetX += (width - _viewport.ViewWidth) / 2;
            _transStartOffsetY += (height - _viewport.ViewHeight) / 2;
            Resize(ref _transTargetViewport, width, height);
        }
        Resize(ref _viewport, width, height);
    }

    private void OnHostSizeChanged(object sender, SizeChangedEventArgs e)
    {
        // Only clip the software fallback Canvas; setting UIElement.Clip on the
        // parent of a SwapChainPanel can force an 8-bit intermediate surface in
        // WinUI 3 composition (clamping FP16 HDR output). SwapChainPanel clips
        // itself to its own bounds natively.
        PictureCanvas.Clip = new RectangleGeometry { Rect = new Rect(0, 0, e.NewSize.Width, e.NewSize.Height) };
        if (LiveCanvas != null) LiveCanvas.Clip = new RectangleGeometry { Rect = new Rect(0, 0, e.NewSize.Width, e.NewSize.Height) };
        UpdateSdrCompositionClip();
        double r = RasterScale;
        ResizeView(e.NewSize.Width * r, e.NewSize.Height * r);
        if (!_animating)
        {
            _targetScale = _viewport.Scale;
        }
        ApplyView(remember: false);
    }

    private void OnXamlRootChanged(XamlRoot sender, XamlRootChangedEventArgs args)
    {
        // DPI change (window moved to another monitor): physical view size changes.
        double r = sender.RasterizationScale;
        ResizeView(Host.ActualWidth * r, Host.ActualHeight * r);
        ApplyView(remember: false);
        RefreshDisplay();
    }

    private void OnPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        if (HoldingZoom) { e.Handled = true; return; }
        var point = e.GetCurrentPoint(Host);
        if (!_hasImage || point.Properties.IsHorizontalMouseWheel)
        {
            return;
        }
        int delta = point.Properties.MouseWheelDelta;
        if (delta == 0)
        {
            return;
        }
        bool ctrl = (e.KeyModifiers & Windows.System.VirtualKeyModifiers.Control) != 0;
        if (WheelScroll && !ctrl)
        {
            e.Handled = true;
            if (_astroGrid) return;
            var t = _transitionActive ? _transTargetViewport : _viewport;
            double dy = delta * RasterScale * 0.8;
            NativeMethods.ViewportPan(ref t, Turns == 1 ? dy : Turns == 3 ? -dy : 0,
                Turns == 0 ? dy : Turns == 2 ? -dy : 0);
            BeginTransitionTo(t);
            return;
        }
        if (WheelNavigates && !ctrl)
        {
            // One image per wheel notch (120); precision touchpads send smaller steps.
            _wheelAccumulator += delta;
            while (Math.Abs(_wheelAccumulator) >= 120)
            {
                int step = _wheelAccumulator > 0 ? -1 : +1;  // wheel up = previous
                _wheelAccumulator -= Math.Sign(_wheelAccumulator) * 120;
                NavigateRequested?.Invoke(this, step);
            }
            e.Handled = true;
            return;
        }
        _fitWidth = false;
        _wheelAccumulator = 0;
        double r = RasterScale;
        _transitionActive = false;
        _zoomAnchor = new Point(point.Position.X * r, point.Position.Y * r);
        double from = _animating ? _targetScale : _viewport.Scale;
        _targetScale = WheelTarget(from, delta);
        StartAnimation();
        e.Handled = true;
    }

    private void OnPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        if (HoldingZoom) { e.Handled = true; return; }
        var point = e.GetCurrentPoint(Host);
        Focus(FocusState.Pointer);
        _leftMouse = point.Properties.IsLeftButtonPressed;
        int slot = point.Properties.PointerUpdateKind switch
        {
            PointerUpdateKind.MiddleButtonPressed => 1,
            PointerUpdateKind.XButton1Pressed => 2,
            PointerUpdateKind.XButton2Pressed => 3,
            _ => -1
        };
        if (slot >= 0)
        {
            // The window starts hold gestures using the unobscured image area.
            if (slot != ViewerBindings.Middle || !Bindings.MiddleHoldZoom) RunMouse(slot, point.Position);
            e.Handled = true;
            return;
        }
        if (!_hasImage || !point.Properties.IsLeftButtonPressed || NativeMethods.ViewportCanPan(in _viewport) == 0)
        {
            return;
        }
        StopAnimation();
        _targetScale = _viewport.Scale;
        _panning = Host.CapturePointer(e.Pointer);
        _lastPanPoint = point.Position;
        e.Handled = true;
    }

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        var point = e.GetCurrentPoint(Host);
        Point position = point.Position;
        if (_holdPointer is { } pointer)
        {
            if (e.Pointer.PointerId != pointer.PointerId) return;
            if (!(_middleHold ? point.Properties.IsMiddleButtonPressed : point.Properties.IsLeftButtonPressed)) EndHoldZoom();
            else if (position != _holdPoint) FollowHoldZoom(position);
            e.Handled = true;
            return;
        }
        _lastCanvasPointer = position;
        if (!_panning)
        {
            return;
        }
        double r = RasterScale;
        NativeMethods.ViewportPan(ref _viewport, (position.X - _lastPanPoint.X) * r, (position.Y - _lastPanPoint.Y) * r);
        _lastPanPoint = position;
        ApplyView();
    }

    private void OnPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (_holdPointer?.PointerId == e.Pointer.PointerId)
        {
            EndHoldZoom();
            e.Handled = true;
            return;
        }
        if (_panning)
        {
            _panning = false;
            Host.ReleasePointerCapture(e.Pointer);
        }
    }

    private void OnPointerCaptureLost(object sender, PointerRoutedEventArgs e)
    {
        _panning = false;
        if (_holdPointer?.PointerId == e.Pointer.PointerId) EndHoldZoom(release: false);
    }

    private void OnDoubleTapped(object sender, DoubleTappedRoutedEventArgs e)
    {
        if (!_hasImage) return;
        if (e.PointerDeviceType != PointerDeviceType.Mouse) ToggleZoom(e.GetPosition(Host));
        else if (_leftMouse && Bindings.Mouse[ViewerBindings.SingleClick] == ViewAction.None)
            RunMouse(0, e.GetPosition(Host));
        e.Handled = true;
    }

    private void RunMouse(int slot, Point position)
    {
        var action = Bindings.Mouse[slot];
        if (action == ViewAction.ToggleZoom) ToggleZoom(position);
        else MouseAction?.Invoke(action);
    }

    internal void ToggleZoom(Point? anchor = null)
    {
        if (!_hasImage || _astroGrid) return;
        Point position = anchor ?? new Point(Host.ActualWidth / 2, Host.ActualHeight / 2);
        double r = RasterScale;
        NativeViewport target = _viewport;
        _fitWidth = false;
        if (FollowsImage && target.Mode != Interop.ZoomMode.Fit) FitTarget(ref target);
        else NativeMethods.ViewportToggleFitActual(ref target, position.X * r, position.Y * r);
        _rawActualSizeRequested = _cameraPreview && !_fullLoaded && target.Scale == 1.0;
        BeginTransitionTo(target);
    }
}
