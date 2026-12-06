// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Globalization;
using Microsoft.UI;
using Microsoft.UI.Composition.SystemBackdrops;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.ApplicationModel.DataTransfer;
using Windows.Foundation;
using Windows.Graphics;
using Windows.Storage;
using Windows.Storage.Pickers;
using Windows.System;
using Windows.UI;
using Windows.UI.Core;
using WinRT.Interop;
using Yaiv.App.Controls;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;
using Yaiv.App.Settings;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;

namespace Yaiv.App;

/// <summary>
/// Main window: Mica + merged title bar (file name only), empty-launch welcome
/// canvas with zero-blur spring magnetic open button, Win11 Photos-style fixed
/// slim bottom status/zoom bar, and four frosted floating buttons with continuous
/// proximity opacity + spring magnetic hover (Phase 1.5).
/// Phase 2: navigation is served by the native multi-threaded prefetch cache;
/// holding an arrow key enters burst read-ahead and a ~30 fps frame stepper shows
/// every frame in order (it waits for the next frame instead of skipping ahead).
/// Phase 3A: Direct3D 11 FP16 HDR canvas (in <see cref="ImageViewer"/>) and
/// conditional status-bar micro controls: animation playback (Space, ',' / '.'),
/// multi-size ICO picker, HDR / SDR comparison and the transparency background.
/// </summary>
public sealed partial class MainWindow : Window
{
    private const string AppName = "盯帧";
    private const double MinSliderScale = 0.10;   // 10%
    private const double MaxSliderScale = 8.00;   // 800%
    private static readonly TimeSpan DwellDelay = TimeSpan.FromMilliseconds(150);
    private static readonly TimeSpan HintDuration = TimeSpan.FromMilliseconds(1400);

    /// <summary>A pressed arrow key still down after this long counts as "held" (playback).</summary>
    private static readonly TimeSpan HoldDelay = TimeSpan.FromMilliseconds(220);

    /// <summary>Target playback cadence while an arrow key is held (time-lapse feel).</summary>
    private const double PlaybackFps = 30.0;

    private static readonly long PlaybackStepTicks = (long)(Stopwatch.Frequency / PlaybackFps);

    /// <summary>Vsync jitter tolerance so 60 Hz displays step on every second frame.</summary>
    private static readonly long PlaybackStepSlackTicks = Stopwatch.Frequency / 500;

    private const VirtualKey CommaKey = (VirtualKey)188;  // VK_OEM_COMMA
    private const VirtualKey PeriodKey = (VirtualKey)190; // VK_OEM_PERIOD

    private readonly ImageLoader _loader;
    private readonly DispatcherQueueTimer _dwellTimer;
    private readonly DispatcherQueueTimer _hintTimer;
    private readonly DispatcherQueueTimer _holdTimer;
    private readonly MagneticEffect _openButtonMagnet;
    private readonly Stopwatch _clock = Stopwatch.StartNew();

    // Phase 2 prefetch cache + frame stepper state (UI thread only).
    private AppSettings? _appSettings;
    private NativeFrameCache? _cache;
    private bool _pumpHooked;
    private int _awaitIndex = -1;          // preview waiting to be presented (single-step navigation)
    private int _awaitFullIndex = -1;      // full-resolution frame waiting to be presented
    private int _awaitFullSequence = -1;
    private int _shownIndex = -1;          // list index of the frame currently on screen
    private bool _playing;
    private int _playDirection;
    private long _lastStepTicks;
    private bool _boundaryHintShown;
    private VirtualKey _heldKey = VirtualKey.None;
    private int _heldDirection;
    private bool _settingsOpen;
    private bool _rawFallbackHintShown;

    // Phase 3A: animation, ICO sizes, SVG re-rasterisation (UI thread only).
    private NativeAnimation? _animation;
    private DecodeCancellation? _animationCancel;
    private bool _animationHooked;
    private long _animationLastTicks;
    private IReadOnlyList<NativeSubImage> _icoSizes = Array.Empty<NativeSubImage>();
    private int _vectorRequestId;
    private bool _viewerSettingsApplied;
    // Phase 3B: FITS stretch mode for this session (false = Auto-STF, decision Q9 default).
    private bool _fitsLinear;
    private bool _imageIsFits;
    private int _fitsRenditionSequence = -1;   // sequence whose pixels came from ApplyFitsRendition
    private DecodeCancellation? _fitsCancel;

    private NativeImageList? _list;
    private bool _nativeVerified;
    private int _openGeneration;
    private int _sequence;                 // bumped for every image request
    private int _shownSequence = -1;       // sequence of the frame currently on screen
    private int _fullRequestedSequence = -1;
    private int _currentIndex = -1;
    private string? _currentPath;
    private bool _arrowHeld;
    private bool _viewerMode;
    private bool _updatingZoomSlider;

    public MainWindow(string? initialPath)
    {
        InitializeComponent();

        _loader = new ImageLoader(DispatcherQueue, OnPreviewFrame, OnFullFrame);
        _dwellTimer = CreateTimer(DwellDelay, OnDwellElapsed);
        _hintTimer = CreateTimer(HintDuration, () => HintToast.Opacity = 0);
        _holdTimer = CreateTimer(HoldDelay, OnHoldElapsed);
        _openButtonMagnet = new MagneticEffect(MagnetArea, OpenButton);

        SetupWindowChrome();

        RootGrid.PreviewKeyDown += OnPreviewKeyDown;
        RootGrid.PreviewKeyUp += OnPreviewKeyUp;
        RootGrid.DragOver += OnDragOver;
        RootGrid.DragLeave += (_, _) => DropOverlay.Opacity = 0;
        RootGrid.Drop += OnDrop;

        ContentHost.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler(OnContentPointerMoved), handledEventsToo: true);
        ContentHost.PointerExited += OnContentPointerExited;

        Viewer.ViewChanged += (_, _) => SyncZoomControls();
        Viewer.FullResolutionWanted += (_, _) => RequestFullIfNeeded();
        Viewer.NavigateRequested += (_, direction) => Navigate(direction < 0 ? NavCommand.Previous : NavCommand.Next, isRepeat: false);
        Viewer.SizeChanged += (_, _) =>
        {
            UpdateCacheViewport();
            SyncFrostedCircles(renderImmediately: false);
        };
        Viewer.WindowHandle = WindowNative.GetWindowHandle(this);
        Viewer.DisplayChanged += (_, _) => UpdateImageTools();
        Viewer.VectorRasterWanted += OnVectorRasterWanted;
        Viewer.RendererStateChanged += (_, _) => UpdateFloatingBackdropMode();
        StatusBar.SizeChanged += (_, _) => UpdateStatusBarLayout();

        TreeGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        InfoGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        PrevGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        NextGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        AppWindow.Changed += (_, args) =>
        {
            if (args.DidPositionChange)
            {
                Viewer.RefreshDisplay();  // dragged to another monitor: HDR state / SDR white may differ
            }
        };

        Activated += (_, args) =>
        {
            if (args.WindowActivationState == WindowActivationState.Deactivated)
            {
                ReleaseHeldKey();  // a key-up may never arrive while another window has focus
            }
        };

        Closed += (_, _) =>
        {
            ReleaseHeldKey();
            UnhookPump();
            StopAnimationPlayback();
            _dwellTimer.Stop();
            _hintTimer.Stop();
            _holdTimer.Stop();
            _openButtonMagnet.Dispose();
            _loader.Dispose();
            _cache?.Dispose();  // joins the native workers and returns every cached frame to the OS
            _cache = null;
            _list?.Dispose();
            _list = null;
        };

        if (!string.IsNullOrWhiteSpace(initialPath))
        {
            OpenPath(initialPath);
        }
    }

    // ================================================================== chrome

    private void SetupWindowChrome()
    {
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(AppTitleBar);
        AppWindow.Title = AppName;

        AppWindowTitleBar titleBar = AppWindow.TitleBar;
        titleBar.PreferredHeightOption = TitleBarHeightOption.Standard;
        titleBar.ButtonBackgroundColor = Colors.Transparent;
        titleBar.ButtonInactiveBackgroundColor = Colors.Transparent;

        if (!MicaController.IsSupported() &&
            Application.Current.Resources.TryGetValue("SolidBackgroundFillColorBaseBrush", out object? fallback) &&
            fallback is Brush brush)
        {
            RootGrid.Background = brush;
        }

        RootGrid.ActualThemeChanged += (_, _) => UpdateCaptionButtonColors();
        RootGrid.Loaded += (_, _) =>
        {
            UpdateCaptionButtonColors();
            UpdateTitleBarInsets();
        };
        AppTitleBar.SizeChanged += (_, _) => UpdateTitleBarInsets();

        // Open at ~72 % x 78 % of the work area, centred.
        DisplayArea? area = DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Primary);
        if (area is not null)
        {
            RectInt32 work = area.WorkArea;
            int width = (int)(work.Width * 0.72);
            int height = (int)(work.Height * 0.78);
            AppWindow.MoveAndResize(new RectInt32(work.X + (work.Width - width) / 2, work.Y + (work.Height - height) / 2, width, height));
        }
    }

    private void UpdateCaptionButtonColors()
    {
        bool dark = RootGrid.ActualTheme == ElementTheme.Dark;
        AppWindowTitleBar titleBar = AppWindow.TitleBar;
        Color foreground = dark ? Colors.White : Colors.Black;
        titleBar.ButtonForegroundColor = foreground;
        titleBar.ButtonHoverForegroundColor = foreground;
        titleBar.ButtonPressedForegroundColor = foreground;
        titleBar.ButtonInactiveForegroundColor = dark ? Color.FromArgb(0x80, 0xFF, 0xFF, 0xFF) : Color.FromArgb(0x80, 0, 0, 0);
        titleBar.ButtonHoverBackgroundColor = dark ? Color.FromArgb(0x18, 0xFF, 0xFF, 0xFF) : Color.FromArgb(0x12, 0, 0, 0);
        titleBar.ButtonPressedBackgroundColor = dark ? Color.FromArgb(0x10, 0xFF, 0xFF, 0xFF) : Color.FromArgb(0x0C, 0, 0, 0);
    }

    private void UpdateTitleBarInsets()
    {
        double scale = RootGrid.XamlRoot?.RasterizationScale ?? 1.0;
        if (scale <= 0)
        {
            scale = 1.0;
        }
        AppWindowTitleBar titleBar = AppWindow.TitleBar;
        AppTitleBar.Padding = new Thickness(titleBar.LeftInset / scale, 0, titleBar.RightInset / scale, 0);
    }

    private void UpdateTitle(string? path)
    {
        if (string.IsNullOrEmpty(path))
        {
            TitleText.Text = AppName;
            AppWindow.Title = AppName;
            return;
        }
        string name = Path.GetFileName(path);
        TitleText.Text = name;
        AppWindow.Title = $"{name} - {AppName}";
    }

    private void UpdateIndexText(int index)
    {
        int count = _list?.Count ?? 0;
        IndexText.Text = index >= 0 && count > 0 ? $"{index + 1} / {count}" : "1 / 1";
    }

    private void UpdateStatusBarMetadata(string path, NativeImage? image, bool readColorProfile = true)
    {
        if (image is not null)
        {
            NativeImageInfo info = image.Info;
            string fmt = FormatDisplayLabel(image.FormatName, path);
            FormatText.Text = image.IsHdr ? fmt + " · HDR" : fmt;
            ResolutionText.Text = $"{info.SourceWidth} × {info.SourceHeight}";
        }
        else
        {
            FormatText.Text = Path.GetExtension(path).TrimStart('.').ToUpperInvariant();
            ResolutionText.Text = "—";
        }

        try
        {
            long bytes = new FileInfo(path).Length;
            FileSizeText.Text = FormatFileSize(bytes);
        }
        catch
        {
            FileSizeText.Text = "—";
        }

        if (readColorProfile)
        {
            RefreshColorProfile(path);
        }
        UpdateStatusBarLayout();
    }

    /// <summary>Reads the embedded ICC profile name in the background (skipped per frame during playback).</summary>
    private void RefreshColorProfile(string path)
    {
        int seq = _shownSequence;
        ColorProfileText.Text = "…";
        _ = Task.Run(() => ColorProfileReader.ReadProfileName(path)).ContinueWith(t =>
        {
            string profile = t.IsCompletedSuccessfully ? t.Result : "sRGB";
            DispatcherQueue.TryEnqueue(() =>
            {
                if (_shownSequence == seq)
                {
                    ColorProfileText.Text = profile;
                }
            });
        });
    }

    private static string FormatDisplayLabel(string nativeFormat, string path)
    {
        if (!string.IsNullOrWhiteSpace(nativeFormat))
        {
            return nativeFormat.ToUpperInvariant() switch
            {
                "JPEG" => "JPG",
                var other => other,
            };
        }
        string ext = Path.GetExtension(path).TrimStart('.').ToUpperInvariant();
        return string.IsNullOrEmpty(ext) ? "IMG" : ext;
    }

    private static string FormatFileSize(long bytes)
    {
        if (bytes < 1024)
        {
            return $"{bytes} B";
        }
        double kb = bytes / 1024.0;
        if (kb < 1024.0)
        {
            return string.Create(CultureInfo.InvariantCulture, $"{kb:F1} KB");
        }
        double mb = kb / 1024.0;
        if (mb < 1024.0)
        {
            return string.Create(CultureInfo.InvariantCulture, $"{mb:F1} MB");
        }
        return string.Create(CultureInfo.InvariantCulture, $"{mb / 1024.0:F2} GB");
    }

    // ================================================================== zoom bar sync

    private void SyncZoomControls()
    {
        if (!Viewer.HasImage)
        {
            ZoomText.Text = "—";
            return;
        }
        double scale = Viewer.ZoomScale;
        ZoomText.Text = $"{Math.Round(scale * 100):0}%";

        _updatingZoomSlider = true;
        ZoomSlider.Value = ScaleToSlider(scale);
        _updatingZoomSlider = false;
    }

    private static double ScaleToSlider(double scale)
    {
        double clamped = Math.Clamp(scale, MinSliderScale, MaxSliderScale);
        double t = Math.Log(clamped / MinSliderScale) / Math.Log(MaxSliderScale / MinSliderScale);
        return Math.Clamp(t * 100.0, 0.0, 100.0);
    }

    private static double SliderToScale(double sliderValue)
    {
        double t = Math.Clamp(sliderValue / 100.0, 0.0, 1.0);
        return MinSliderScale * Math.Pow(MaxSliderScale / MinSliderScale, t);
    }

    private void ZoomSlider_ValueChanged(object sender, RangeBaseValueChangedEventArgs e)
    {
        if (_updatingZoomSlider || !Viewer.HasImage)
        {
            return;
        }
        Viewer.ZoomToScale(SliderToScale(e.NewValue), animate: false);
    }

    private void ZoomInButton_Click(object sender, RoutedEventArgs e)
    {
        if (!Viewer.HasImage)
        {
            return;
        }
        double next = Math.Min(Viewer.ZoomScale * 1.25, MaxSliderScale);
        Viewer.ZoomToScale(next, animate: true);
    }

    private void ZoomOutButton_Click(object sender, RoutedEventArgs e)
    {
        if (!Viewer.HasImage)
        {
            return;
        }
        double next = Math.Max(Viewer.ZoomScale / 1.25, MinSliderScale);
        Viewer.ZoomToScale(next, animate: true);
    }

    private void FitButton_Click(object sender, RoutedEventArgs e) => Viewer.FitToWindow(animate: true);

    private void ActualSizeButton_Click(object sender, RoutedEventArgs e) => Viewer.ZoomToActualSize(animate: true);

    // ================================================================== open

    private async void OpenPath(string rawPath)
    {
        string path;
        try
        {
            path = Path.GetFullPath(rawPath.Trim().Trim('"'));
        }
        catch (Exception)
        {
            ShowOpenError($"路径无效：{rawPath}");
            return;
        }

        int generation = ++_openGeneration;
        bool isFile = File.Exists(path);
        if (!isFile && !Directory.Exists(path))
        {
            ShowOpenError($"找不到：{path}");
            return;
        }

        try
        {
            if (!VerifyNative())
            {
                return;
            }

            // New target: stop playback and give the old folder's frames back to the OS now.
            ReleaseHeldKey();
            StopAnimationPlayback();
            _awaitIndex = -1;
            _awaitFullIndex = -1;
            _cache?.Clear();

            if (isFile)
            {
                if (NativeMethods.IsSupportedPath(path) == 0)
                {
                    ShowOpenError($"暂不支持此格式：{Path.GetFileName(path)}");
                    return;
                }
                // Show the requested image right away; the folder is indexed in parallel.
                EnterViewerMode();
                _list?.Dispose();
                _list = null;
                _currentIndex = -1;
                _shownIndex = -1;
                _currentPath = path;
                RequestPreview(path, -1);
            }

            var list = new NativeImageList();
            int status = await Task.Run(() => list.Open(path));
            if (generation != _openGeneration)
            {
                list.Dispose();  // a newer open superseded this one
                return;
            }
            if (status != NativeStatus.Ok)
            {
                list.Dispose();
                if (!isFile)
                {
                    ShowOpenError($"{DescribeStatus(status)}：{path}");
                }
                return;  // a single file stays displayed even if its folder cannot be listed
            }

            _list?.Dispose();
            _list = list;
            EnsureCache()?.SetList(list);  // prefetching around the selected image starts now
            int index = list.CurrentIndex;
            if (isFile && index >= 0 && string.Equals(list.GetPath(index), _currentPath, StringComparison.OrdinalIgnoreCase))
            {
                _currentIndex = index;  // already decoding / shown by the first-paint loader
                _shownIndex = index;
                UpdateIndexText(index);
            }
            else if (index >= 0)
            {
                EnterViewerMode();
                ShowIndex(index);
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
        {
            ShowOpenError("无法加载 Yaiv.Native.dll，请先运行 scripts\\build-windows.ps1 编译原生模块。");
        }
    }

    private bool VerifyNative()
    {
        if (_nativeVerified)
        {
            return true;
        }
        uint abi = NativeMethods.AbiVersion();
        if (abi != NativeMethods.ExpectedAbiVersion)
        {
            ShowOpenError($"Yaiv.Native.dll 版本不匹配（ABI {abi}，需要 {NativeMethods.ExpectedAbiVersion}）。");
            return false;
        }
        _nativeVerified = true;
        return true;
    }

    private void ShowOpenError(string message)
    {
        if (_viewerMode)
        {
            ShowHint(message);
            return;
        }
        WelcomeError.Text = message;
        WelcomeError.Visibility = Visibility.Visible;
    }

    private void EnterViewerMode()
    {
        if (_viewerMode)
        {
            return;
        }
        _viewerMode = true;
        ApplyViewerSettings();
        WelcomePanel.Visibility = Visibility.Collapsed;
        WelcomeError.Visibility = Visibility.Collapsed;
        Viewer.Visibility = Visibility.Visible;
        StatusBar.Visibility = Visibility.Visible;
        PrevGlassButton.Visibility = Visibility.Visible;
        NextGlassButton.Visibility = Visibility.Visible;
        InfoGlassButton.Visibility = Visibility.Visible;
        UpdateFloatingBackdropMode();
        DispatcherQueue.TryEnqueue(() => Viewer.Focus(FocusState.Programmatic));
    }

    private static string DescribeStatus(int status) => status switch
    {
        NativeStatus.NotFound => "文件或文件夹不存在",
        NativeStatus.Unsupported => "不支持的图片格式",
        NativeStatus.Corrupt => "图片已损坏或不完整",
        NativeStatus.OutOfMemory => "内存不足",
        NativeStatus.Empty => "该文件夹中没有可显示的图片",
        NativeStatus.IoError => "无法读取该文件夹",
        ImageLoader.NativeLibraryMissingStatus => "无法加载 Yaiv.Native.dll",
        _ => "无法打开此图片",
    };

    // ================================================================== navigation & decode

    private void Navigate(NavCommand command, bool isRepeat, bool fromHeldKey = false)
    {
        if (_list is null || !_viewerMode)
        {
            return;
        }
        _arrowHeld = fromHeldKey;
        NavResult result = _list.Navigate(command, out int index);
        if (result == NavResult.Moved)
        {
            ShowIndex(index);
        }
        else if (!isRepeat && result == NavResult.AtEnd)
        {
            ShowHint("已经是最后一张");
        }
        else if (!isRepeat && result == NavResult.AtStart)
        {
            ShowHint("已经是第一张");
        }
    }

    private void ShowIndex(int index)
    {
        string? path = _list?.GetPath(index);
        if (path is null)
        {
            return;
        }
        _currentIndex = index;
        _currentPath = path;
        StopAnimationPlayback();  // the old animation must not draw over the next picture
        if (_cache is null)
        {
            RequestPreview(path, index);
            return;
        }

        _sequence++;
        _loader.CancelFull();
        _awaitFullIndex = -1;
        _cache.SetCurrent(index);
        if (TryPresentFromCache(index, path, playback: false))
        {
            _awaitIndex = -1;  // prefetched: on screen with zero wait
        }
        else
        {
            _awaitIndex = index;
            _cache.Request(index, QualityTier.Preview);
            HookPump();
        }
        RestartDwellTimer();
    }

    // ================================================================== prefetch cache (Phase 2)

    private AppSettings AppConfig => _appSettings ??= AppSettings.Load();

    private NativeFrameCache? EnsureCache()
    {
        if (_cache is not null)
        {
            return _cache;
        }
        try
        {
            _cache = new NativeFrameCache(AppConfig.Cache.ToSnapshot());
            UpdateCacheViewport();
        }
        catch (Exception ex) when (ex is OutOfMemoryException or DllNotFoundException or EntryPointNotFoundException)
        {
            _cache = null;  // fall back to the single-image loader
        }
        return _cache;
    }

    private void UpdateCacheViewport()
    {
        if (_cache is null)
        {
            return;
        }
        (uint width, uint height) = PreviewBox();
        _cache.SetViewport(width, height);
    }

    /// <summary>
    /// Presents the cached preview of <paramref name="index"/> if it is decoded.
    /// Returns false while it is still pending. Decode errors are shown in place.
    /// </summary>
    private bool TryPresentFromCache(int index, string path, bool playback)
    {
        if (_cache is null)
        {
            return false;
        }
        int status = _cache.TryGet(index, QualityTier.Preview, out NativeImage? image);
        if (status == NativeStatus.Pending)
        {
            return false;
        }
        PresentCachedFrame(index, path, status, image, playback);
        return true;
    }

    /// <summary>Shows a cache lookup result (takes ownership of <paramref name="image"/>).</summary>
    private void PresentCachedFrame(int index, string path, int status, NativeImage? image, bool playback)
    {
        using (image)
        {
            _shownSequence = _sequence;
            _shownIndex = index;
            UpdateTitle(path);
            UpdateIndexText(index);
            if (status != NativeStatus.Ok || image is null)
            {
                Viewer.ShowError(DescribeStatus(status), path);
                UpdateStatusBarMetadata(path, null, readColorProfile: false);
                OnImageShown(path, null, playback);
                SyncZoomControls();
                return;
            }
            NativeImageInfo info = image.Info;
            Viewer.BeginImage(info.SourceWidth, info.SourceHeight);
            Viewer.SetPreview(image);  // uploaded to the GPU (shared pixels, no UI-thread bitmap copy)
            UpdateStatusBarMetadata(path, image, readColorProfile: !playback);
            OnImageShown(path, image, playback);
        }
    }

    private void HookPump()
    {
        if (!_pumpHooked)
        {
            _pumpHooked = true;
            CompositionTarget.Rendering += OnPumpRendering;
        }
    }

    private void UnhookPump()
    {
        if (_pumpHooked)
        {
            _pumpHooked = false;
            CompositionTarget.Rendering -= OnPumpRendering;
        }
    }

    /// <summary>Per-vsync poll of the cache while something is pending or playing; unhooks itself when idle.</summary>
    private void OnPumpRendering(object? sender, object e)
    {
        if (_cache is null || _list is null)
        {
            _playing = false;
            _awaitIndex = -1;
            _awaitFullIndex = -1;
        }
        else
        {
            if (_playing)
            {
                StepPlayback();
            }
            else if (_awaitIndex >= 0)
            {
                if (_awaitIndex != _currentIndex || _currentPath is null)
                {
                    _awaitIndex = -1;
                }
                else if (TryPresentFromCache(_awaitIndex, _currentPath, playback: false))
                {
                    _awaitIndex = -1;
                }
            }
            if (_awaitFullIndex >= 0)
            {
                PollFullFrame();
            }
        }
        if (!_playing && _awaitIndex < 0 && _awaitFullIndex < 0)
        {
            UnhookPump();
        }
    }

    private void PollFullFrame()
    {
        if (_cache is null || _playing || _awaitFullIndex != _currentIndex || _awaitFullSequence != _sequence)
        {
            _awaitFullIndex = -1;
            return;
        }
        int status = _cache.TryGet(_awaitFullIndex, QualityTier.Full, out NativeImage? image);
        if (status == NativeStatus.Pending)
        {
            return;
        }
        _awaitFullIndex = -1;
        using (image)
        {
            if (status != NativeStatus.Ok || image is null || _shownSequence != _sequence || _animation is not null ||
                _fitsRenditionSequence == _sequence)
            {
                return;  // (FITS: an Auto-STF cache frame must not replace the chosen rendition)
            }
            Viewer.SetFull(image);
            if (image.IsEmbeddedPreview && !_rawFallbackHintShown)
            {
                _rawFallbackHintShown = true;
                ShowHint("未检测到系统 RAW 解码扩展，当前显示内嵌最大预览图");
            }
        }
    }

    // ================================================================== held-key playback (frame stepper)

    private void OnArrowKeyDown(VirtualKey key, int direction, bool repeat)
    {
        if (!repeat)
        {
            // Fresh press: exactly one image, immediately (a tap never plays).
            if (_playing)
            {
                StopPlayback();
            }
            _heldKey = key;
            _heldDirection = direction;
            _boundaryHintShown = false;
            Navigate(direction < 0 ? NavCommand.Previous : NavCommand.Next, isRepeat: false, fromHeldKey: true);
            _holdTimer.Stop();
            _holdTimer.Start();
            return;
        }
        if (_cache is null || _list is null)
        {
            // No prefetch cache (should not happen): Phase 1 behaviour.
            Navigate(direction < 0 ? NavCommand.Previous : NavCommand.Next, isRepeat: true, fromHeldKey: true);
            return;
        }
        if (!_playing && key == _heldKey)
        {
            StartPlayback(direction);  // auto-repeat arrived before the hold timer
        }
        // While playing, auto-repeat events are ignored: the frame stepper drives the pace.
    }

    private void OnArrowKeyUp(VirtualKey key)
    {
        if (key == _heldKey)
        {
            ReleaseHeldKey();
        }
        _arrowHeld = false;
        RestartDwellTimer();
    }

    private void OnHoldElapsed()
    {
        if (_heldKey != VirtualKey.None && !_playing && IsKeyDown(_heldKey))
        {
            StartPlayback(_heldDirection);
        }
    }

    private void ReleaseHeldKey()
    {
        _heldKey = VirtualKey.None;
        _arrowHeld = false;
        _holdTimer.Stop();
        StopPlayback();
    }

    private static bool IsKeyDown(VirtualKey key) =>
        InputKeyboardSource.GetKeyStateForCurrentThread(key).HasFlag(CoreVirtualKeyStates.Down);

    private void StartPlayback(int direction)
    {
        if (_playing || _cache is null || _list is null || !_viewerMode)
        {
            return;
        }
        _playing = true;
        _arrowHeld = true;
        _playDirection = direction < 0 ? -1 : 1;
        _awaitIndex = -1;
        _awaitFullIndex = -1;
        _dwellTimer.Stop();
        _loader.CancelFull();
        // Burst: every native worker now decodes ahead in the travel direction.
        _cache.SetBurst(true, _playDirection);
        _lastStepTicks = _clock.ElapsedTicks;  // the press already showed one frame
        HookPump();
    }

    private void StopPlayback()
    {
        if (!_playing)
        {
            return;
        }
        _playing = false;
        _arrowHeld = false;
        // The native cache keeps the burst frames for ~500 ms (a quick re-press
        // continues seamlessly), then trims to the normal budget and returns the
        // pages to the OS.
        _cache?.SetBurst(false, 0);
        if (_currentPath is not null && _shownIndex == _currentIndex)
        {
            RefreshColorProfile(_currentPath);
        }
        else if (_currentIndex >= 0 && _currentPath is not null)
        {
            _awaitIndex = _currentIndex;
            HookPump();
        }
        RestartDwellTimer();  // dwell ~180 ms -> full resolution on demand
    }

    /// <summary>
    /// One vsync tick of playback. Advances by exactly one image per ~33 ms, and only
    /// when that image is decoded: 1 -> 2 -> 3 -> 4, never jumping over frames.
    /// </summary>
    private void StepPlayback()
    {
        if (_cache is null || _list is null || _heldKey == VirtualKey.None || !IsKeyDown(_heldKey))
        {
            ReleaseHeldKey();
            return;
        }
        long now = _clock.ElapsedTicks;
        if (now - _lastStepTicks < PlaybackStepTicks - PlaybackStepSlackTicks)
        {
            return;
        }
        int next = _currentIndex + _playDirection;
        if (next < 0 || next >= _list.Count)
        {
            if (!_boundaryHintShown)
            {
                _boundaryHintShown = true;
                ShowHint(_playDirection > 0 ? "已经是最后一张" : "已经是第一张");
            }
            return;
        }
        string? path = _list.GetPath(next);
        if (path is null)
        {
            return;
        }
        int status = _cache.TryGet(next, QualityTier.Preview, out NativeImage? frame);
        if (status == NativeStatus.Pending)
        {
            _cache.Request(next, QualityTier.Preview);  // not decoded yet: wait, do not skip ahead
            return;
        }

        _list.Select(next);
        _currentIndex = next;
        _currentPath = path;
        _sequence++;
        _cache.SetCurrent(next);
        PresentCachedFrame(next, path, status, frame, playback: true);

        // Steady cadence without catch-up bursts after a wait.
        _lastStepTicks = now - _lastStepTicks > 2 * PlaybackStepTicks ? now : _lastStepTicks + PlaybackStepTicks;
    }

    private void RequestPreview(string path, int index)
    {
        _sequence++;
        _loader.CancelFull();
        (uint width, uint height) = PreviewBox();
        _loader.RequestPreview(_sequence, index, path, width, height);
        RestartDwellTimer();
    }

    private (uint Width, uint Height) PreviewBox()
    {
        (uint width, uint height) = Viewer.PhysicalViewSize;
        if (width < 16 || height < 16)
        {
            SizeInt32 client = AppWindow.ClientSize;
            width = (uint)Math.Max(client.Width, 640);
            height = (uint)Math.Max(client.Height, 480);
        }
        return (width, height);
    }

    private void OnPreviewFrame(DecodedFrame frame)
    {
        using (frame)
        {
            if (frame.Sequence < _shownSequence || (_cache is not null && frame.Sequence != _sequence))
            {
                return;  // a newer frame is already on screen / requested
            }
            _shownSequence = frame.Sequence;
            _shownIndex = frame.Index >= 0 ? frame.Index : _currentIndex;
            UpdateTitle(frame.Path);
            UpdateIndexText(frame.Index >= 0 ? frame.Index : _currentIndex);

            if (!frame.Succeeded)
            {
                Viewer.ShowError(DescribeStatus(frame.Status), frame.Path);
                UpdateStatusBarMetadata(frame.Path, null);
                OnImageShown(frame.Path, null, playback: false);
                SyncZoomControls();
                return;
            }
            NativeImageInfo info = frame.Image!.Info;
            Viewer.BeginImage(info.SourceWidth, info.SourceHeight);
            Viewer.SetPreview(frame.Image);
            UpdateStatusBarMetadata(frame.Path, frame.Image);
            OnImageShown(frame.Path, frame.Image, playback: false);
        }
    }

    private void OnFullFrame(DecodedFrame frame)
    {
        using (frame)
        {
            if (frame.Sequence != _sequence || frame.Sequence != _shownSequence || !frame.Succeeded ||
                _fitsRenditionSequence == frame.Sequence)
            {
                return;  // (FITS: the stretch toggle supplies its own full-resolution rendition)
            }
            Viewer.SetFull(frame.Image!);
        }
    }

    private void RestartDwellTimer()
    {
        _dwellTimer.Stop();
        _dwellTimer.Start();
    }

    private void OnDwellElapsed()
    {
        if (_arrowHeld || _playing)
        {
            return;  // key-up restarts the timer
        }
        if (_shownSequence != _sequence)
        {
            RestartDwellTimer();  // the preview of the current image is not on screen yet
            return;
        }
        RequestFullIfNeeded();
    }

    private void RequestFullIfNeeded()
    {
        if (_imageIsFits && _currentPath is not null && _shownSequence == _sequence)
        {
            if (_fitsRenditionSequence == _sequence)
            {
                return;  // the FITS rendition already carries its full-resolution layer
            }
            if (_fitsLinear && !_arrowHeld && !_playing)
            {
                // Linear mode: the prefetch cache holds Auto-STF frames, decode both tiers here.
                _fullRequestedSequence = _sequence;
                ApplyFitsRendition(_currentPath);
                return;
            }
        }
        if (_currentPath is null || _shownSequence != _sequence || _fullRequestedSequence == _sequence ||
            !Viewer.NeedsFullResolution || _animation is not null)
        {
            return;  // animations already show full-resolution canvas frames
        }
        _fullRequestedSequence = _sequence;
        if (_cache is not null && _currentIndex >= 0 && _shownIndex == _currentIndex)
        {
            // Stage two through the cache: RAW -> system codec / largest embedded preview.
            _cache.Request(_currentIndex, QualityTier.Full);
            _awaitFullIndex = _currentIndex;
            _awaitFullSequence = _sequence;
            HookPump();
            return;
        }
        _loader.RequestFull(_sequence, _currentIndex, _currentPath);
    }

    // ================================================================== keyboard

    private void OnPreviewKeyDown(object sender, KeyRoutedEventArgs e)
    {
        bool repeat = e.KeyStatus.WasKeyDown;
        bool ctrl = InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Control).HasFlag(CoreVirtualKeyStates.Down);

        if (ctrl && e.Key == VirtualKey.O)
        {
            if (!repeat)
            {
                _ = PickFileAsync();
            }
            e.Handled = true;
            return;
        }
        if (ctrl && e.Key == CommaKey)
        {
            if (!repeat)
            {
                _ = ShowCacheSettingsAsync();
            }
            e.Handled = true;
            return;
        }
        if (!_viewerMode)
        {
            return;
        }
        switch (e.Key)
        {
            case VirtualKey.Left:
            case VirtualKey.PageUp:
                OnArrowKeyDown(e.Key, -1, repeat);
                e.Handled = true;
                break;
            case VirtualKey.Right:
            case VirtualKey.PageDown:
                OnArrowKeyDown(e.Key, +1, repeat);
                e.Handled = true;
                break;
            case VirtualKey.Home:
                if (!repeat)
                {
                    Navigate(NavCommand.First, false);
                }
                e.Handled = true;
                break;
            case VirtualKey.End:
                if (!repeat)
                {
                    Navigate(NavCommand.Last, false);
                }
                e.Handled = true;
                break;
            case VirtualKey.I:
                if (!repeat)
                {
                    InfoGlassButton_Click(this, EventArgs.Empty);
                }
                e.Handled = true;
                break;
            case VirtualKey.Space:
                if (_animation is not null)
                {
                    if (!repeat)
                    {
                        ToggleAnimationPlayback();
                    }
                    e.Handled = true;
                }
                break;
            case CommaKey:  // Ctrl+, was handled above
                if (_animation is not null)
                {
                    StepAnimation(-1);
                    e.Handled = true;
                }
                break;
            case PeriodKey:
                if (_animation is not null)
                {
                    StepAnimation(+1);
                    e.Handled = true;
                }
                break;
        }
    }

    private void OnPreviewKeyUp(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key is VirtualKey.Left or VirtualKey.Right or VirtualKey.PageUp or VirtualKey.PageDown)
        {
            OnArrowKeyUp(e.Key);
        }
    }

    // ================================================================== Phase 3A: conditional image tools

    private void ApplyViewerSettings()
    {
        if (_viewerSettingsApplied)
        {
            return;
        }
        _viewerSettingsApplied = true;
        Viewer.CanvasBackground = AppConfig.Viewer.TransparencyBackground;
        Viewer.HdrOutputEnabled = AppConfig.Viewer.HdrOutput;
    }

    /// <summary>
    /// A new picture is on screen: stop the previous animation and, outside held-key
    /// playback, start the extras it needs (animation frames, ICO size list).
    /// </summary>
    private void OnImageShown(string path, NativeImage? image, bool playback)
    {
        StopAnimationPlayback();
        _icoSizes = Array.Empty<NativeSubImage>();
        _imageIsFits = image?.IsFits ?? false;
        if (_fitsRenditionSequence != _shownSequence)
        {
            _fitsRenditionSequence = -1;
            _fitsCancel?.Cancel();
        }
        if (_imageIsFits && _fitsLinear && !playback && _fitsRenditionSequence != _shownSequence)
        {
            ApplyFitsRendition(path);  // session is in linear mode: replace the Auto-STF cache frame
        }
        if (image is not null && !playback)
        {
            if (image.IsAnimated)
            {
                StartAnimationLoad(path);
            }
            if (image.IsMultiSize)
            {
                LoadIcoSizes(path, image.Info.SourceWidth, image.Info.SourceHeight);
            }
        }
        UpdateImageTools();
    }

    private void UpdateImageTools()
    {
        bool animation = _animation is not null;
        bool ico = _icoSizes.Count > 1;
        bool hdr = Viewer.ImageIsHdr;
        bool alpha = Viewer.ImageHasAlpha;
        bool fits = _imageIsFits && Viewer.HasImage;
        AnimationControls.Visibility = animation ? Visibility.Visible : Visibility.Collapsed;
        IcoSizeButton.Visibility = ico ? Visibility.Visible : Visibility.Collapsed;
        HdrButton.Visibility = hdr ? Visibility.Visible : Visibility.Collapsed;
        FitsButton.Visibility = fits ? Visibility.Visible : Visibility.Collapsed;
        BackgroundButton.Visibility = alpha ? Visibility.Visible : Visibility.Collapsed;
        ImageToolsPanel.Visibility = animation || ico || hdr || alpha || fits ? Visibility.Visible : Visibility.Collapsed;

        if (fits)
        {
            FitsButtonText.Text = _fitsLinear ? "原亮度" : "自动拉伸";
            Microsoft.UI.Xaml.Controls.ToolTipService.SetToolTip(FitsButton, _fitsLinear
                ? "FITS：原始线性亮度，点击恢复自动拉伸（Auto-STF）"
                : "FITS：自动拉伸（Auto-STF），点击切换原始线性亮度");
        }

        if (hdr)
        {
            bool hdrOut = Viewer.HdrOutputEnabled;
            HdrButtonText.Text = hdrOut ? "HDR" : "SDR";
            string key = hdrOut && Viewer.DisplayIsHdr ? "AccentTextFillColorPrimaryBrush" : "TextFillColorPrimaryBrush";
            if (Application.Current.Resources.TryGetValue(key, out object? brush) && brush is Brush b)
            {
                HdrButtonText.Foreground = b;
            }
            Microsoft.UI.Xaml.Controls.ToolTipService.SetToolTip(HdrButton, Viewer.DisplayIsHdr
                ? (hdrOut ? "HDR 输出中，点击切换 SDR 对比" : "SDR 对比中（色调映射），点击恢复 HDR")
                : "当前显示器未开启 HDR：以 SDR 色调映射显示");
        }
        if (alpha)
        {
            Microsoft.UI.Xaml.Controls.ToolTipService.SetToolTip(BackgroundButton, $"透明底色：{BackgroundName(Viewer.CanvasBackground)}（点击切换）");
        }
        if (animation)
        {
            UpdateAnimationStatus();
        }
        UpdateStatusBarLayout();
    }

    /// <summary>
    /// Allocates status-bar columns by real required width and progressively collapses
    /// lower-priority items as the window narrows so HDR / tool buttons and the index
    /// label can never clip or overlap at any width.
    /// </summary>
    private void UpdateStatusBarLayout()
    {
        double w = StatusBar.ActualWidth;
        if (w <= 0)
        {
            return;
        }
        double avail = Math.Max(0, w - 30.0); // StatusBar padding (14 + 12) + safety

        bool anim = _animation is not null;
        bool ico = _icoSizes.Count > 1;
        bool hdr = Viewer.ImageIsHdr;
        bool alpha = Viewer.ImageHasAlpha;
        bool fits = _imageIsFits && Viewer.HasImage;
        bool hasTools = anim || ico || hdr || alpha || fits;

        double formatW = Math.Max(34.0, (FormatText.Text?.Length ?? 3) * 7.2 + 6.0);
        const double resW = 108.0;
        const double sizeW = 80.0;
        const double profileW = 108.0;
        double indexW = Math.Max(46.0, (IndexText.Text?.Length ?? 3) * 7.5 + 18.0) + 16.0; // + ColumnSpacing*2

        bool showProfile = true;
        bool showSize = true;
        bool showRes = true;
        bool showAnimCounter = anim;
        bool showSlider = true;
        bool showStepZoom = true;
        bool showFormat = true;
        bool showFitActual = true;

        double CalcLeftWidth()
        {
            double total = 0;
            int count = 0;
            void Add(double itemW)
            {
                if (count > 0) total += 14.0;
                total += itemW;
                count++;
            }
            if (showFormat) Add(formatW);
            if (showRes) Add(resW);
            if (showSize) Add(sizeW);
            if (showProfile) Add(profileW);
            return total;
        }

        double CalcRightWidth()
        {
            double toolsW = 0;
            if (hasTools)
            {
                if (anim) toolsW += showAnimCounter ? 186.0 : 108.0;
                if (ico) toolsW += 98.0;
                if (hdr) toolsW += 50.0;
                if (fits) toolsW += _fitsLinear ? 58.0 : 70.0; // "原亮度" / "自动拉伸" + padding
                if (alpha) toolsW += 38.0;
                toolsW += 16.0; // divider + spacing
            }
            double total = toolsW;
            if (showFitActual) total += 98.0; // Fit + 1:1 + divider
            total += 48.0;                    // ZoomText
            if (showStepZoom) total += 74.0;  // ZoomOut + ZoomIn
            if (showSlider) total += 130.0;   // ZoomSlider
            total += 52.0;                    // divider + CacheSettingsButton
            return total;
        }

        // Collapse lowest-priority items one at a time until left + index + right fits cleanly.
        if (CalcLeftWidth() + indexW + CalcRightWidth() > avail) showProfile = false;
        if (CalcLeftWidth() + indexW + CalcRightWidth() > avail) showSize = false;
        if (CalcLeftWidth() + indexW + CalcRightWidth() > avail) showRes = false;
        if (anim && CalcLeftWidth() + indexW + CalcRightWidth() > avail) showAnimCounter = false;
        if (CalcLeftWidth() + indexW + CalcRightWidth() > avail) showSlider = false;
        if (CalcLeftWidth() + indexW + CalcRightWidth() > avail) showStepZoom = false;
        if (CalcLeftWidth() + indexW + CalcRightWidth() > avail) showFormat = false;
        if (CalcLeftWidth() + indexW + CalcRightWidth() > avail) showFitActual = false;

        AnimFrameText.Visibility = showAnimCounter ? Visibility.Visible : Visibility.Collapsed;
        ColorProfilePanel.Visibility = showProfile ? Visibility.Visible : Visibility.Collapsed;
        FileSizePanel.Visibility = showSize ? Visibility.Visible : Visibility.Collapsed;
        ResolutionPanel.Visibility = showRes ? Visibility.Visible : Visibility.Collapsed;
        ZoomSlider.Visibility = showSlider ? Visibility.Visible : Visibility.Collapsed;
        ZoomOutButton.Visibility = showStepZoom ? Visibility.Visible : Visibility.Collapsed;
        ZoomInButton.Visibility = showStepZoom ? Visibility.Visible : Visibility.Collapsed;
        FormatText.Visibility = showFormat ? Visibility.Visible : Visibility.Collapsed;
        FitButton.Visibility = showFitActual ? Visibility.Visible : Visibility.Collapsed;
        ActualSizeButton.Visibility = showFitActual ? Visibility.Visible : Visibility.Collapsed;
        ZoomDivider.Visibility = showFitActual ? Visibility.Visible : Visibility.Collapsed;

        bool hasLeftMeta = showFormat || showRes || showSize || showProfile;
        LeftMetaPanel.Visibility = hasLeftMeta ? Visibility.Visible : Visibility.Collapsed;

        double leftW = CalcLeftWidth();
        double rightW = CalcRightWidth();
        double halfAvail = (avail - indexW) * 0.5;

        // When both sides fit inside their halves, keep IndexText strictly centred in the window;
        // otherwise give left/right their exact Auto widths and centre IndexText in the gap between them.
        if (leftW <= halfAvail && rightW <= halfAvail)
        {
            StatusLeftCol.Width = new GridLength(1, GridUnitType.Star);
            StatusCenterCol.Width = GridLength.Auto;
            StatusRightCol.Width = new GridLength(1, GridUnitType.Star);
        }
        else
        {
            StatusLeftCol.Width = GridLength.Auto;
            StatusCenterCol.Width = new GridLength(1, GridUnitType.Star);
            StatusRightCol.Width = GridLength.Auto;
        }
    }

    private static string BackgroundName(BackgroundMode mode) => mode switch
    {
        BackgroundMode.Black => "纯黑",
        BackgroundMode.White => "纯白",
        BackgroundMode.DarkGray => "深灰",
        _ => "棋盘格",
    };

    private void BackgroundButton_Click(object sender, RoutedEventArgs e)
    {
        BackgroundMode next = (BackgroundMode)(((int)Viewer.CanvasBackground + 1) % 4);
        Viewer.CanvasBackground = next;
        AppConfig.Viewer.TransparencyBackground = next;
        AppConfig.TrySave(out _);
        ShowHint($"透明底色：{BackgroundName(next)}");
        UpdateImageTools();
    }

    private void HdrButton_Click(object sender, RoutedEventArgs e)
    {
        bool hdrOut = !Viewer.HdrOutputEnabled;
        Viewer.HdrOutputEnabled = hdrOut;
        AppConfig.Viewer.HdrOutput = hdrOut;
        AppConfig.TrySave(out _);
        ShowHint(!Viewer.DisplayIsHdr
            ? "当前显示器未开启 HDR，始终以 SDR 色调映射显示"
            : (hdrOut ? "HDR 输出" : "SDR 预览（色调映射对比）"));
        UpdateImageTools();
    }

    // ---- Phase 3B: FITS Auto-STF / linear toggle -------------------------------------

    private void FitsButton_Click(object sender, RoutedEventArgs e)
    {
        if (_currentPath is null || !_imageIsFits || _shownSequence != _sequence)
        {
            return;
        }
        _fitsLinear = !_fitsLinear;
        ShowHint(_fitsLinear ? "FITS：原始线性亮度" : "FITS：自动拉伸（Auto-STF）");
        UpdateImageTools();
        ApplyFitsRendition(_currentPath);
    }

    /// <summary>
    /// Re-decodes the FITS on screen with the session stretch mode — screen-sized preview first,
    /// then full resolution — and swaps the pixels in place, so zoom and pan are kept.
    /// </summary>
    private async void ApplyFitsRendition(string path)
    {
        int sequence = _shownSequence;
        bool linear = _fitsLinear;
        _fitsRenditionSequence = sequence;
        _fitsCancel?.Cancel();
        var cancellation = new DecodeCancellation();
        _fitsCancel = cancellation;
        NativeDecodeFlags flags = linear ? NativeDecodeFlags.FitsLinear : NativeDecodeFlags.None;
        (uint viewW, uint viewH) = Viewer.PhysicalViewSize;
        uint boxW = Math.Clamp(viewW, 1u, ImageLoader.MaxTextureEdge);
        uint boxH = Math.Clamp(viewH, 1u, ImageLoader.MaxTextureEdge);
        bool Stale() => sequence != _shownSequence || linear != _fitsLinear || cancellation.IsCancelled;
        try
        {
            (int status, NativeImage? preview) = await Task.Run(() =>
            {
                int s = NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, boxW, boxH, cancellation,
                                           out NativeImage? i, preferEmbeddedPreview: true, decodeFlags: flags);
                return (s, i);
            });
            using (preview)
            {
                if (Stale() || status != NativeStatus.Ok || preview is null)
                {
                    return;
                }
                Viewer.ReplaceRendition(preview);
                UpdateImageTools();
            }
            (status, NativeImage? full) = await Task.Run(() =>
            {
                int s = NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, ImageLoader.MaxTextureEdge,
                                           ImageLoader.MaxTextureEdge, cancellation, out NativeImage? i,
                                           preferEmbeddedPreview: false, decodeFlags: flags);
                return (s, i);
            });
            using (full)
            {
                if (!Stale() && status == NativeStatus.Ok && full is not null)
                {
                    Viewer.SetFull(full);
                }
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            // Native library missing: nothing to re-decode.
        }
        finally
        {
            if (ReferenceEquals(_fitsCancel, cancellation))
            {
                _fitsCancel = null;
            }
            cancellation.Dispose();  // both native calls have returned
        }
    }

    // ---- animation (GIF / animated WebP) -------------------------------------

    private async void StartAnimationLoad(string path)
    {
        int sequence = _shownSequence;
        var cancellation = new DecodeCancellation();
        _animationCancel?.Cancel();
        _animationCancel = cancellation;
        int status;
        NativeAnimation? animation;
        try
        {
            // Decodes every frame once (bounded by NativeAnimation.MaxRawBytes) off the UI thread.
            (status, animation) = await Task.Run(() =>
            {
                int s = NativeAnimation.Open(path, cancellation, out NativeAnimation? a);
                return (s, a);
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            status = NativeStatus.Failed;
            animation = null;
        }
        bool stale = cancellation.IsCancelled || sequence != _shownSequence || _playing || !ReferenceEquals(_animationCancel, cancellation);
        if (ReferenceEquals(_animationCancel, cancellation))
        {
            _animationCancel = null;
        }
        cancellation.Dispose();  // the native call has returned
        if (stale || status != NativeStatus.Ok || animation is null)
        {
            animation?.Dispose();
            return;  // keeps showing the still first frame (e.g. larger than 1 GiB of frames)
        }

        _animation = animation;
        NativeAnimInfo info = animation.Info;
        if (Math.Abs(info.CanvasWidth - Viewer.SourceWidth) > 0.5 || Math.Abs(info.CanvasHeight - Viewer.SourceHeight) > 0.5)
        {
            // First frame smaller than the logical screen: re-fit to the canvas.
            Viewer.BeginImage(info.CanvasWidth, info.CanvasHeight);
        }
        PresentAnimationFrame();
        _animationLastTicks = _clock.ElapsedTicks;
        HookAnimation();
        UpdateImageTools();
    }

    private void PresentAnimationFrame()
    {
        if (_animation is null)
        {
            return;
        }
        using NativeImage? frame = _animation.RenderFrame();
        if (frame is not null)
        {
            Viewer.SetAnimationFrame(frame);
        }
        UpdateAnimationStatus();
    }

    private void UpdateAnimationStatus()
    {
        if (_animation is null)
        {
            return;
        }
        NativeAnimState state = _animation.State;
        AnimFrameText.Text = $"帧 {state.FrameIndex + 1} / {_animation.Info.FrameCount}";
        AnimPlayIcon.Glyph = state.Playing != 0 ? "" : "";  // Pause : Play
    }

    private void HookAnimation()
    {
        if (!_animationHooked)
        {
            _animationHooked = true;
            CompositionTarget.Rendering += OnAnimationRendering;
        }
    }

    private void UnhookAnimation()
    {
        if (_animationHooked)
        {
            _animationHooked = false;
            CompositionTarget.Rendering -= OnAnimationRendering;
        }
    }

    /// <summary>Per-vsync clock of the native player; draws only when the frame changes.</summary>
    private void OnAnimationRendering(object? sender, object e)
    {
        if (_animation is null)
        {
            UnhookAnimation();
            return;
        }
        long now = _clock.ElapsedTicks;
        double elapsedMs = (now - _animationLastTicks) * 1000.0 / Stopwatch.Frequency;
        _animationLastTicks = now;
        if (_animation.Tick(elapsedMs))
        {
            PresentAnimationFrame();
        }
        if (_animation.State.Playing == 0)
        {
            UnhookAnimation();  // paused / finished: no per-frame work
            UpdateAnimationStatus();
        }
    }

    private void ToggleAnimationPlayback()
    {
        if (_animation is null)
        {
            return;
        }
        _animation.TogglePlaying();
        if (_animation.State.Playing != 0)
        {
            _animationLastTicks = _clock.ElapsedTicks;
            HookAnimation();
            PresentAnimationFrame();  // a finished animation restarts at frame 1
        }
        UpdateAnimationStatus();
    }

    private void StepAnimation(int delta)
    {
        if (_animation is null)
        {
            return;
        }
        _animation.Step(delta);
        UnhookAnimation();
        PresentAnimationFrame();
    }

    private void StopAnimationPlayback()
    {
        UnhookAnimation();
        _animationCancel?.Cancel();
        _animationCancel = null;
        if (_animation is not null)
        {
            _animation.Dispose();
            _animation = null;
            AnimationControls.Visibility = Visibility.Collapsed;
        }
    }

    private void AnimPlayButton_Click(object sender, RoutedEventArgs e) => ToggleAnimationPlayback();

    private void AnimPrevButton_Click(object sender, RoutedEventArgs e) => StepAnimation(-1);

    private void AnimNextButton_Click(object sender, RoutedEventArgs e) => StepAnimation(+1);

    // ---- multi-size ICO -------------------------------------------------------------

    private async void LoadIcoSizes(string path, uint shownWidth, uint shownHeight)
    {
        int sequence = _shownSequence;
        IReadOnlyList<NativeSubImage> sizes;
        try
        {
            sizes = await Task.Run(() => NativeImage.ProbeSubImages(path, out _));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return;
        }
        if (sequence != _shownSequence || sizes.Count < 2)
        {
            return;
        }
        _icoSizes = sizes;
        IcoSizeFlyout.Items.Clear();
        foreach (NativeSubImage item in sizes.OrderByDescending(s => (long)s.Width * s.Height).ThenByDescending(s => s.BitsPerPixel))
        {
            string label = item.BitsPerPixel > 0
                ? $"{item.Width} × {item.Height}  ·  {item.BitsPerPixel} 位"
                : $"{item.Width} × {item.Height}";
            var menuItem = new Microsoft.UI.Xaml.Controls.MenuFlyoutItem { Text = label };
            NativeSubImage captured = item;
            menuItem.Click += (_, _) => SelectIcoSize(captured);
            IcoSizeFlyout.Items.Add(menuItem);
        }
        IcoSizeText.Text = $"{shownWidth} × {shownHeight}";
        UpdateImageTools();
    }

    private async void SelectIcoSize(NativeSubImage item)
    {
        string? path = _currentPath;
        int sequence = _shownSequence;
        if (path is null)
        {
            return;
        }
        int status;
        NativeImage? image;
        try
        {
            (status, image) = await Task.Run(() =>
            {
                int s = NativeImage.DecodeEx(path, 0, 0, (int)item.Index, 0f, null, null, out NativeImage? i);
                return (s, i);
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return;
        }
        using (image)
        {
            if (sequence != _shownSequence || status != NativeStatus.Ok || image is null)
            {
                return;
            }
            NativeImageInfo info = image.Info;
            Viewer.BeginImage(info.SourceWidth, info.SourceHeight);
            Viewer.SetPreview(image);
            ResolutionText.Text = $"{info.SourceWidth} × {info.SourceHeight}";
            IcoSizeText.Text = $"{item.Width} × {item.Height}";
            UpdateImageTools();
        }
    }

    // ---- SVG re-rasterisation ---------------------------------------------------------

    private async void OnVectorRasterWanted(object? sender, VectorRasterRequest request)
    {
        string? path = _currentPath;
        int sequence = _shownSequence;
        int id = ++_vectorRequestId;
        if (path is null || _playing)
        {
            return;
        }
        int status;
        NativeImage? image;
        try
        {
            (status, image) = await Task.Run(() =>
            {
                int s = NativeImage.DecodeEx(path, 0, 0, -1, (float)request.Scale, request.Region, null, out NativeImage? i);
                return (s, i);
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return;
        }
        using (image)
        {
            if (id != _vectorRequestId || sequence != _shownSequence || status != NativeStatus.Ok || image is null)
            {
                return;  // superseded by a newer zoom / picture
            }
            Viewer.SetVectorDetail(image, request.Region, request.Scale, request.Generation);
        }
    }

    // ================================================================== floating liquid glass proximity

    private void OnContentPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        Point p = e.GetCurrentPoint(ContentHost).Position;
        TreeGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true);
        if (_viewerMode)
        {
            PrevGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true);
            NextGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true);
            InfoGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true);
        }
    }

    private void OnContentPointerExited(object sender, PointerRoutedEventArgs e)
    {
        Point zero = new(0, 0);
        TreeGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
        if (_viewerMode)
        {
            PrevGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
            NextGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
            InfoGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
        }
    }

    private void UpdateFloatingBackdropMode()
    {
        bool useGpu = _viewerMode && Viewer.IsGpuRendering;
        TreeGlassButton.UseGpuBackdrop = useGpu;
        InfoGlassButton.UseGpuBackdrop = useGpu;
        PrevGlassButton.UseGpuBackdrop = useGpu;
        NextGlassButton.UseGpuBackdrop = useGpu;
        if (useGpu)
        {
            SyncFrostedCircles(renderImmediately: false);
        }
    }

    private void SyncFrostedCircles(bool renderImmediately)
    {
        if (!_viewerMode || !Viewer.IsGpuRendering)
        {
            return;
        }
        (float sx, float sy) = Viewer.CompositionScale;
        UIElement target = Viewer.SwapChainPanelElement;
        Span<NativeFrostedCircle> circles = stackalloc NativeFrostedCircle[4];
        int count = 0;
        if (TreeGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c0)) circles[count++] = c0;
        if (InfoGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c1)) circles[count++] = c1;
        if (PrevGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c2)) circles[count++] = c2;
        if (NextGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c3)) circles[count++] = c3;
        Viewer.SetFrostedCircles(circles[..count], renderImmediately);
    }

    private void PrevButton_Click(object? sender, EventArgs e) => Navigate(NavCommand.Previous, isRepeat: false);

    private void NextButton_Click(object? sender, EventArgs e) => Navigate(NavCommand.Next, isRepeat: false);

    private void TreeGlassButton_Click(object? sender, EventArgs e) => ShowHint("左侧目录树面板将于 Phase 4 接入");

    private void InfoGlassButton_Click(object? sender, EventArgs e) => ShowHint("右侧详细信息与直方图抽屉将于 Phase 4 接入");

    // ================================================================== cache settings (Phase 2)

    private void CacheSettingsButton_Click(object sender, RoutedEventArgs e) => _ = ShowCacheSettingsAsync();

    private async Task ShowCacheSettingsAsync()
    {
        XamlRoot? root = RootGrid.XamlRoot;
        if (_settingsOpen || root is null)
        {
            return;
        }
        _settingsOpen = true;
        try
        {
            ReleaseHeldKey();
            CacheSettings? updated = await CacheSettingsDialog.ShowAsync(root, AppConfig.Cache, _cache, DispatcherQueue);
            if (updated is null)
            {
                return;
            }
            AppConfig.Cache = updated;
            if (!AppConfig.TrySave(out string? error))
            {
                ShowHint($"设置保存失败：{error}");
            }
            _cache?.Configure(updated.ToSnapshot());
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            ShowHint("无法加载 Yaiv.Native.dll");
        }
        finally
        {
            _settingsOpen = false;
            if (_viewerMode)
            {
                Viewer.Focus(FocusState.Programmatic);
            }
        }
    }

    private void ShowHint(string text)
    {
        HintText.Text = text;
        HintToast.Opacity = 1;
        _hintTimer.Stop();
        _hintTimer.Start();
    }

    // ================================================================== pickers & drag/drop

    private async void OpenFile_Click(object sender, RoutedEventArgs e) => await PickFileAsync();

    private async void OpenFolder_Click(object sender, RoutedEventArgs e) => await PickFolderAsync();

    private async Task PickFileAsync()
    {
        IReadOnlyList<string> extensions;
        try
        {
            extensions = NativeMethods.SupportedExtensions();
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
        {
            ShowOpenError("无法加载 Yaiv.Native.dll，请先运行 scripts\\build-windows.ps1 编译原生模块。");
            return;
        }

        var picker = new FileOpenPicker
        {
            ViewMode = PickerViewMode.Thumbnail,
            SuggestedStartLocation = PickerLocationId.PicturesLibrary,
        };
        InitializeWithWindow.Initialize(picker, WindowNative.GetWindowHandle(this));
        foreach (string extension in extensions)
        {
            picker.FileTypeFilter.Add("." + extension);
        }
        StorageFile? file = await picker.PickSingleFileAsync();
        if (file is not null && !string.IsNullOrEmpty(file.Path))
        {
            OpenPath(file.Path);
        }
    }

    private async Task PickFolderAsync()
    {
        var picker = new FolderPicker
        {
            ViewMode = PickerViewMode.Thumbnail,
            SuggestedStartLocation = PickerLocationId.PicturesLibrary,
        };
        picker.FileTypeFilter.Add("*");
        InitializeWithWindow.Initialize(picker, WindowNative.GetWindowHandle(this));
        StorageFolder? folder = await picker.PickSingleFolderAsync();
        if (folder is not null && !string.IsNullOrEmpty(folder.Path))
        {
            OpenPath(folder.Path);
        }
    }

    private void OnDragOver(object sender, DragEventArgs e)
    {
        if (!e.DataView.Contains(StandardDataFormats.StorageItems))
        {
            e.AcceptedOperation = DataPackageOperation.None;
            return;
        }
        e.AcceptedOperation = DataPackageOperation.Copy;
        e.DragUIOverride.Caption = "打开";
        e.DragUIOverride.IsCaptionVisible = true;
        DropOverlay.Opacity = 1;
    }

    private async void OnDrop(object sender, DragEventArgs e)
    {
        DropOverlay.Opacity = 0;
        if (!e.DataView.Contains(StandardDataFormats.StorageItems))
        {
            return;
        }
        var deferral = e.GetDeferral();
        try
        {
            IReadOnlyList<IStorageItem> items = await e.DataView.GetStorageItemsAsync();
            IStorageItem? first = items.FirstOrDefault(i => !string.IsNullOrEmpty(i.Path));
            if (first is not null)
            {
                OpenPath(first.Path);
            }
        }
        catch (Exception)
        {
            ShowOpenError("无法读取拖入的项目");
        }
        finally
        {
            deferral.Complete();
        }
    }

    // ================================================================== helpers

    private DispatcherQueueTimer CreateTimer(TimeSpan interval, Action tick)
    {
        DispatcherQueueTimer timer = DispatcherQueue.CreateTimer();
        timer.Interval = interval;
        timer.IsRepeating = false;
        timer.Tick += (_, _) => tick();
        return timer;
    }
}
