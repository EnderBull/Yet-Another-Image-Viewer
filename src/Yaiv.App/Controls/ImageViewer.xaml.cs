// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.Foundation;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

/// <summary>
/// Zoom / pan canvas. All math (fit, 100 %, pointer-anchored zoom, pan clamping,
/// wheel snapping) lives in Yaiv.Core and is reached through the C ABI; this
/// control only feeds it physical-pixel coordinates and maps the result onto a
/// XAML CompositeTransform.
/// </summary>
public sealed partial class ImageViewer : UserControl
{
    /// <summary>Time constant of the exponential smooth wheel zoom (seconds).</summary>
    private const double ZoomTimeConstant = 0.065;

    /// <summary>Duration of the non-linear ease-out transition for double-click / Fit / 100% (seconds).</summary>
    private const double TransitionDuration = 0.24;

    private readonly InputCursor _handCursor = InputSystemCursor.Create(InputSystemCursorShape.Hand);
    private readonly InputCursor _arrowCursor = InputSystemCursor.Create(InputSystemCursorShape.Arrow);

    private NativeViewport _viewport;
    private bool _hasImage;
    private double _sourceWidth;
    private double _sourceHeight;

    private WriteableBitmap? _previewBitmap;
    private WriteableBitmap? _fullBitmap;
    private WriteableBitmap? _recycledPreview;
    private byte[]? _backdropPixels;
    private int _backdropWidth;
    private int _backdropHeight;
    private int _backdropStride;
    private bool _fullWantedRaised;

    private bool _animating;
    private bool _transitionActive;
    private double _transitionElapsed;
    private double _transStartScale;
    private double _transStartOffsetX;
    private double _transStartOffsetY;
    private NativeViewport _transTargetViewport;

    private double _targetScale = 1.0;
    private Point _zoomAnchor;
    private TimeSpan _lastFrameTime;

    private bool _panning;
    private Point _lastPanPoint;

    public ImageViewer()
    {
        InitializeComponent();

        Host.SizeChanged += OnHostSizeChanged;
        Host.PointerWheelChanged += OnPointerWheelChanged;
        Host.PointerPressed += OnPointerPressed;
        Host.PointerMoved += OnPointerMoved;
        Host.PointerReleased += OnPointerReleased;
        Host.PointerCaptureLost += OnPointerCaptureLost;
        Host.DoubleTapped += OnDoubleTapped;
        Loaded += (_, _) =>
        {
            if (XamlRoot is not null)
            {
                XamlRoot.Changed += OnXamlRootChanged;
            }
        };
        Unloaded += (_, _) =>
        {
            StopAnimation();
            if (XamlRoot is not null)
            {
                XamlRoot.Changed -= OnXamlRootChanged;
            }
        };
    }

    /// <summary>Raised whenever scale / offset / mode changed (zoom label, etc.).</summary>
    public event EventHandler? ViewChanged;

    /// <summary>Raised once per image when the zoom exceeds the preview resolution and no full-resolution frame is loaded.</summary>
    public event EventHandler? FullResolutionWanted;

    /// <summary>Mouse side buttons: -1 = back (previous image), +1 = forward (next image).</summary>
    public event EventHandler<int>? NavigateRequested;

    public bool HasImage => _hasImage;

    public double ZoomScale => _hasImage ? _viewport.Scale : 1.0;

    public double FitScale => _hasImage ? NativeMethods.ViewportFitScale(in _viewport) : 1.0;

    internal Interop.ZoomMode Mode => _viewport.Mode;

    public bool HasFullResolution => _fullBitmap is not null || !PreviewIsDownscaled;

    /// <summary>True while only a reduced-size preview is loaded for the current image.</summary>
    public bool NeedsFullResolution => _hasImage && _fullBitmap is null && PreviewIsDownscaled;

    private bool PreviewIsDownscaled =>
        _previewBitmap is not null && _previewBitmap.PixelWidth + 0.5 < _sourceWidth;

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

    internal GlassBackdropSnapshot GetBackdropSnapshot(bool isDarkTheme)
    {
        // Window canvas base behind transparent or letterboxed regions
        float bg = isDarkTheme ? (32f / 255f) : (243f / 255f);
        return new GlassBackdropSnapshot
        {
            Pixels = _hasImage ? _backdropPixels : null,
            PixelWidth = _backdropWidth,
            PixelHeight = _backdropHeight,
            Stride = _backdropStride,
            SourceWidth = _sourceWidth,
            SourceHeight = _sourceHeight,
            Scale = _viewport.Scale,
            OffsetX = _viewport.OffsetX,
            OffsetY = _viewport.OffsetY,
            RasterScale = RasterScale,
            BgR = bg,
            BgG = bg,
            BgB = bg,
            IsDarkTheme = isDarkTheme,
        };
    }

    /// <summary>Starts a new image of the given full (display-orientation) size; resets to "fit".</summary>
    public void BeginImage(double sourceWidth, double sourceHeight)
    {
        StopAnimation();
        _recycledPreview = _previewBitmap ?? _recycledPreview;
        _previewBitmap = null;
        _fullBitmap = null;
        _fullWantedRaised = false;

        _sourceWidth = sourceWidth;
        _sourceHeight = sourceHeight;
        _hasImage = true;
        ErrorPanel.Visibility = Visibility.Collapsed;
        PictureCanvas.Visibility = Visibility.Visible;

        double r = RasterScale;
        NativeMethods.ViewportInit(ref _viewport, sourceWidth, sourceHeight, Host.ActualWidth * r, Host.ActualHeight * r);
        _targetScale = _viewport.Scale;

        PictureImage.Width = sourceWidth;
        PictureImage.Height = sourceHeight;
        ApplyView();
    }

    internal void SetPreview(NativeImage image)
    {
        if (!_hasImage)
        {
            return;
        }
        WriteableBitmap? reuse = _previewBitmap ?? _recycledPreview;
        _recycledPreview = null;
        _previewBitmap = BitmapBridge.ToWriteableBitmap(image, reuse);
        _backdropPixels = BitmapBridge.CopyPixels(image, _backdropPixels, out _backdropWidth, out _backdropHeight, out _backdropStride);
        UpdateSource();
        ViewChanged?.Invoke(this, EventArgs.Empty);
    }

    internal void SetFull(NativeImage image)
    {
        if (!_hasImage)
        {
            return;
        }
        _fullBitmap = BitmapBridge.ToWriteableBitmap(image, null);
        UpdateSource();
    }

    public void ShowError(string title, string detail)
    {
        StopAnimation();
        _hasImage = false;
        _recycledPreview = _previewBitmap ?? _recycledPreview;
        _previewBitmap = null;
        _fullBitmap = null;
        PictureImage.Source = null;
        PictureCanvas.Visibility = Visibility.Collapsed;
        ErrorTitle.Text = title;
        ErrorDetail.Text = detail;
        ErrorPanel.Visibility = Visibility.Visible;
        ProtectedCursor = _arrowCursor;
        ViewChanged?.Invoke(this, EventArgs.Empty);
    }

    public void Clear()
    {
        StopAnimation();
        _hasImage = false;
        _previewBitmap = null;
        _fullBitmap = null;
        _recycledPreview = null;
        PictureImage.Source = null;
        ErrorPanel.Visibility = Visibility.Collapsed;
        ViewChanged?.Invoke(this, EventArgs.Empty);
    }

    // ------------------------------------------------------------------ commands

    public void FitToWindow(bool animate = true)
    {
        if (!_hasImage)
        {
            return;
        }
        NativeViewport target = _viewport;
        NativeMethods.ViewportFit(ref target);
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
        if (!_hasImage)
        {
            return;
        }
        NativeViewport target = _viewport;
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
        _targetScale = target.Scale;
        StartAnimation();
    }

    // ------------------------------------------------------------------ rendering

    private void ApplyView()
    {
        if (!_hasImage)
        {
            return;
        }
        double r = RasterScale;
        PictureTransform.ScaleX = _viewport.Scale / r;
        PictureTransform.ScaleY = _viewport.Scale / r;
        PictureTransform.TranslateX = _viewport.OffsetX / r;
        PictureTransform.TranslateY = _viewport.OffsetY / r;
        UpdateSource();
        ProtectedCursor = NativeMethods.ViewportCanPan(in _viewport) != 0 ? _handCursor : _arrowCursor;
        ViewChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>
    /// The screen-sized preview (high quality WIC down-scale) is used while it has
    /// enough resolution; the full-resolution bitmap only when zoomed in further.
    /// </summary>
    private void UpdateSource()
    {
        WriteableBitmap? choice = _previewBitmap;
        bool beyondPreview = _previewBitmap is not null && _viewport.Scale * _sourceWidth > _previewBitmap.PixelWidth * 1.01;
        if (_fullBitmap is not null && (_previewBitmap is null || beyondPreview))
        {
            choice = _fullBitmap;
        }
        if (!ReferenceEquals(PictureImage.Source, choice))
        {
            PictureImage.Source = choice;
        }
        if (beyondPreview && NeedsFullResolution && !_fullWantedRaised)
        {
            _fullWantedRaised = true;
            FullResolutionWanted?.Invoke(this, EventArgs.Empty);
        }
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
            return;
        }

        // Exponential approach in log space: wheel zoom speed feels uniform at any scale.
        double k = 1.0 - Math.Exp(-dt / ZoomTimeConstant);
        double next = Math.Exp(Math.Log(current) + (Math.Log(_targetScale) - Math.Log(current)) * k);
        if (Math.Abs(Math.Log(_targetScale / next)) < 0.003)
        {
            next = _targetScale;
            StopAnimation();
        }
        NativeMethods.ViewportZoomTo(ref _viewport, next, _zoomAnchor.X, _zoomAnchor.Y);
        ApplyView();
    }

    // ------------------------------------------------------------------ input

    private void OnHostSizeChanged(object sender, SizeChangedEventArgs e)
    {
        Host.Clip = new RectangleGeometry { Rect = new Rect(0, 0, e.NewSize.Width, e.NewSize.Height) };
        if (_transitionActive)
        {
            StopAnimation();
        }
        double r = RasterScale;
        NativeMethods.ViewportSetViewSize(ref _viewport, e.NewSize.Width * r, e.NewSize.Height * r);
        if (!_animating)
        {
            _targetScale = _viewport.Scale;
        }
        ApplyView();
    }

    private void OnXamlRootChanged(XamlRoot sender, XamlRootChangedEventArgs args)
    {
        // DPI change (window moved to another monitor): physical view size changes.
        double r = sender.RasterizationScale;
        NativeMethods.ViewportSetViewSize(ref _viewport, Host.ActualWidth * r, Host.ActualHeight * r);
        ApplyView();
    }

    private void OnPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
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
        double r = RasterScale;
        _transitionActive = false;
        _zoomAnchor = new Point(point.Position.X * r, point.Position.Y * r);
        double from = _animating ? _targetScale : _viewport.Scale;
        _targetScale = NativeMethods.ViewportWheelTarget(in _viewport, from, delta);
        StartAnimation();
        e.Handled = true;
    }

    private void OnPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        var point = e.GetCurrentPoint(Host);
        Focus(FocusState.Pointer);
        if (point.Properties.IsXButton1Pressed)
        {
            NavigateRequested?.Invoke(this, -1);
            e.Handled = true;
            return;
        }
        if (point.Properties.IsXButton2Pressed)
        {
            NavigateRequested?.Invoke(this, +1);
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
        if (!_panning)
        {
            return;
        }
        Point position = e.GetCurrentPoint(Host).Position;
        double r = RasterScale;
        NativeMethods.ViewportPan(ref _viewport, (position.X - _lastPanPoint.X) * r, (position.Y - _lastPanPoint.Y) * r);
        _lastPanPoint = position;
        ApplyView();
    }

    private void OnPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (_panning)
        {
            _panning = false;
            Host.ReleasePointerCapture(e.Pointer);
        }
    }

    private void OnPointerCaptureLost(object sender, PointerRoutedEventArgs e) => _panning = false;

    private void OnDoubleTapped(object sender, DoubleTappedRoutedEventArgs e)
    {
        if (!_hasImage)
        {
            return;
        }
        Point position = e.GetPosition(Host);
        double r = RasterScale;
        NativeViewport target = _viewport;
        NativeMethods.ViewportToggleFitActual(ref target, position.X * r, position.Y * r);
        BeginTransitionTo(target);
        e.Handled = true;
    }
}
