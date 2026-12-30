// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Globalization;
using Microsoft.UI;
using Microsoft.UI.Composition.SystemBackdrops;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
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
using SortKey = Yaiv.App.Interop.SortKey;

namespace Yaiv.App;

/// <summary>
/// One quick-start pill on the welcome page: a short, friendly folder name on the pill, the full
/// path only in its tooltip.
/// </summary>
internal sealed record WelcomeFolderShortcut(string FullPath, bool IsPinned, string DisplayName)
{
    public Visibility FolderIconVisibility => IsPinned ? Visibility.Collapsed : Visibility.Visible;
    public Visibility PinnedIconVisibility => IsPinned ? Visibility.Visible : Visibility.Collapsed;
}

/// <summary>
/// Main window: Mica + merged title bar (file name only), a welcome workbench, Win11 Photos-style fixed
/// slim bottom status/zoom bar, and four frosted floating buttons with continuous
/// proximity opacity + spring magnetic hover (Phase 1.5).
/// Phase 2: navigation is served by the native multi-threaded prefetch cache;
/// holding an arrow key enters burst read-ahead and a ~30 fps frame stepper shows
/// every frame in order (it waits for the next frame instead of skipping ahead).
/// Phase 3A: Direct3D 11 FP16 HDR canvas (in <see cref="ImageViewer"/>) and
/// conditional status-bar micro controls: animation playback (Space, ',' / '.'),
/// multi-size ICO picker, HDR / SDR comparison and the transparency background.
/// Phase 4: on-demand left folder tree (Ctrl+B) with sort orders, bottom floating
/// virtualised filmstrip with macOS Dock magnification, right info drawer (I) with
/// histogram / EXIF / FITS / HDR facts, unified settings dialog (Ctrl+,), theme, wheel mode,
/// and Delete to the Recycle Bin with one-click / Ctrl+Z undo. Floating glass buttons that a
/// panel covers fade out together with their GPU frosted circles.
/// Phase 6: folders open in the thumbnail grid (MainWindow.Gallery.cs) with a docked folder tree,
/// card-copy transfers, batch rename and the grid ↔ viewer flying-photo transition.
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

    private readonly ImageLoader _loader;
    private readonly DispatcherQueueTimer _dwellTimer;
    private readonly DispatcherQueueTimer _hintTimer;
    private readonly DispatcherQueueTimer _holdTimer;
    private readonly Stopwatch _clock = Stopwatch.StartNew();
    private int _welcomeShortcutsGeneration;
    private WelcomeView? _welcome;

    // Phase 2 prefetch cache + frame stepper state (UI thread only).
    private AppSettings AppConfig { get; }
    private SingleInstanceHost? _singleInstanceHost;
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
    private bool _updateAfterSettings;
    internal void QueueUpdateAfterSettings() => _updateAfterSettings = true;
    private bool _rawFallbackHintShown;

    // Phase 3A: animation, ICO sizes, SVG re-rasterisation (UI thread only).
    private NativeAnimation? _animation;
    private DecodeCancellation? _animationCancel;
    private bool _animationHooked;
    private bool _waitingForFirstFrame;
    private long _animationLastTicks;
    // Live Photo (still + paired QuickTime movie): UI thread only.
    private string? _liveMoviePath;
    private bool _livePlaying;
    private bool _liveMuted;
    private int _liveProbeGeneration;
    private LivePhotoMode _liveMode = LivePhotoMode.Live;
    private bool _liveForcesSdr;
    private bool _hdrBeforeLive = true;
    private int _liveExposureGeneration;
    private string? _liveExposurePath;
    private byte[]? _liveExposurePixels;
    private int _liveExposureWidth;
    private int _liveExposureHeight;
    private IReadOnlyList<NativeSubImage> _icoSizes = Array.Empty<NativeSubImage>();
    private DecodeCancellation? _vectorRequest;
    private bool _viewerSettingsApplied;
    // Phase 3B: FITS stretch mode for this session (false = Auto-STF, decision Q9 default).
    private bool _fitsLinear;
    private string? _astroImageFormat;
    private bool ImageIsAstronomical => _astroImageFormat is not null;
    private int _fitsRenditionSequence = -1;   // sequence whose pixels came from ApplyFitsRendition
    private DecodeCancellation? _fitsCancel;

    // Phase 4: tree / drawer / filmstrip / delete (UI thread only).
    private const double FilmstripSenseHeight = 120.0;
    private static readonly TimeSpan FilmstripHideDelay = TimeSpan.FromMilliseconds(350);
    private static readonly TimeSpan UndoToastDuration = TimeSpan.FromSeconds(5);
    private static readonly TimeSpan DeleteDoubleTapWindow = TimeSpan.FromMilliseconds(220);
    private readonly DispatcherQueueTimer _filmstripHideTimer;
    private readonly DispatcherQueueTimer _undoTimer;
    private readonly DispatcherQueueTimer _deleteDoubleTapTimer;
    private string? _pendingDeletePath;
    private int _pendingDeleteIndex = -1;
    private FilmstripBar? _filmstrip;
    private ThumbnailCache? _thumbnails;
    private FolderTreePanel? _tree;
    private InfoDrawer? _info;
    private bool _treeOpen;
    private bool _infoOpen;
    private bool _pointerInFilmstripZone;
    private bool _deleteDialogOpen;
    private bool _restoreInProgress;
    private ImageMetadataInfo _shownMetadata = ImageMetadataInfo.Empty;
    private string? _shownMetadataPath;
    private NativeImage? _infoImage;          // retained picture for the histogram (drawer open only)
    private int _infoImageSequence = -1;
    private int _infoRenderedSequence = -1;
    private int _infoRequest;
    private bool _shownIsEmbeddedPreview;
    private bool _shownIsDocumentPreview;
    private bool _shownAnimated;
    private bool _shownMultiSize;

    private sealed record DeletedRecord(string Path, DateTime DeletedUtc, string Directory,
        Transfers.FileTransferManager.SourceVersion Version);

    // Phase 5: secondary editor (created on first use)
    private EditorOverlay? _editor;
    private bool _editing;
    private bool _editorStarting;

    private NativeImageList? _list;
    private bool _nativeVerified;
    private int _openGeneration;
    private TaskCompletionSource<NativeImage?>? _openingPreview;
    private int _sequence;                 // bumped for every image request
    private int _shownSequence = -1;       // sequence of the frame currently on screen
    private int _fullRequestedSequence = -1;
    private int _currentIndex = -1;
    private string? _currentPath;
    private bool _arrowHeld;
    private bool _viewerMode;
    private bool _updatingZoomSlider;
    private double _chromeRasterizationScale;

    internal MainWindow(string? initialPath, Func<(AppSettings, SingleInstanceHost?)> resolveLaunch)
    {
        using var startup = new ImageViewer.StartupDevice(initialPath);
        InitializeComponent();
        (AppConfig, _singleInstanceHost) = resolveLaunch();
        _liveMuted = AppConfig.Browse.LivePhotoMuted;

        _loader = new ImageLoader(DispatcherQueue, OnPreviewFrame, OnFullFrame);
        _dwellTimer = CreateTimer(DwellDelay, OnDwellElapsed);
        _hintTimer = CreateTimer(HintDuration, () => HintToast.Opacity = 0);
        _holdTimer = CreateTimer(HoldDelay, OnHoldElapsed);
        _filmstripHideTimer = CreateTimer(FilmstripHideDelay, OnFilmstripHideElapsed);
        _undoTimer = CreateTimer(UndoToastDuration, HideUndoToast);
        _deleteDoubleTapTimer = CreateTimer(DeleteDoubleTapWindow, OnDeleteDoubleTapExpired);

        _captionPending = CanStartFullscreen(initialPath);
        SetupWindowChrome();
        SetupViewing();
        ApplyZoomMapStyle(AppConfig.Browse.ShowZoomMap, AppConfig.Browse.ZoomMapOpacity);
        AppWindow.Closing += OnAppWindowClosing;
        ApplyAppearance();
        InitializeDockedTreeLayout();
        if (string.IsNullOrWhiteSpace(initialPath))
        {
            EnsureWelcomePanel();
            RefreshWelcomeShortcuts();
        }
        RootGrid.Loaded += (_, _) =>
        {
            // Start the slow-file fallback when the window can actually draw.
            // Startup and presenter setup can take longer than the grace period.
            _initialReveal?.Start();
            if (_initialReveal != null && _viewerMode && _displayMode == 2)
                Viewer.Focus(FocusState.Programmatic);
            ScheduleUpdateCheck();
            if (IsWelcomeMode)
            {
                EnsureWelcomePanel().FocusOpenImage();
            }
        };

        RootGrid.PreviewKeyDown += OnPreviewKeyDown;
        RootGrid.PreviewKeyUp += OnPreviewKeyUp;
        RootGrid.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(OnRootPointerPressed), handledEventsToo: true);
        RootGrid.AddHandler(UIElement.PointerWheelChangedEvent, new PointerEventHandler(OnRootPointerWheelChanged), handledEventsToo: true);
        RootGrid.DragOver += OnDragOver;
        RootGrid.DragLeave += (_, _) => SetDropFeedback(false);
        RootGrid.Drop += OnDrop;

        ContentHost.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler(OnContentPointerMoved), handledEventsToo: true);
        ContentHost.PointerExited += OnContentPointerExited;

        Viewer.ViewChanged += (_, _) =>
        {
            SyncZoomControls();
            UpdateZoomMap();
        };
        Viewer.OverviewSourceChanged += UpdateZoomMap;
        Viewer.FullResolutionWanted += (_, _) =>
        {
            if (_editing)
            {
                _editor?.OnFullResolutionWanted();  // Phase 5: the editor renders its own detail layer
                return;
            }
            // Locked navigation can need full resolution on every single preview.
            // During a burst let key-up and the existing dwell timer request it once.
            if (!Viewer.ViewLocked || (!_playing && !_arrowHeld && _heldKey == VirtualKey.None))
                RequestFullIfNeeded();
        };
        Viewer.AstroGridDetailReady += (_, _) => UpdateAstroGridButton(ImageIsAstronomical);
        Viewer.MouseAction = RunViewAction;
        Viewer.NavigateRequested += (_, direction) => Navigate(direction < 0 ? NavCommand.Previous : NavCommand.Next, isRepeat: false);
        Viewer.RightTapped += (_, e) =>
        {
            if (_viewerMode && !_editing)
            {
                ShowViewerContextMenu(e.GetPosition(Viewer));
                e.Handled = true;
            }
        };
        Viewer.SizeChanged += (_, _) =>
        {
            UpdateCacheViewport();
            SyncFrostedCircles(renderImmediately: false);
            SyncFrostedPanels(renderImmediately: false);
        };
        ContentHost.SizeChanged += (_, _) => UpdateGlassSuppression();
        Viewer.WindowHandle = WindowNative.GetWindowHandle(this);
        Viewer.DisplayChanged += (_, _) => UpdateImageTools();
        Viewer.VectorRasterWanted += OnVectorRasterWanted;
        Viewer.FirstFramePresented += CompleteGalleryHandoff;
        Viewer.RendererStateChanged += (_, _) =>
        {
            UpdateFloatingBackdropMode();
            if (Viewer.HasPresentedImage) CompleteGalleryHandoff();
        };
        Viewer.DisplayIssue += (_, message) => ShowHint(message);
        Viewer.LivePlaybackEnded += OnLivePlaybackEnded;
        Viewer.LivePlaybackFailed += OnLivePlaybackFailed;
        StatusBar.SizeChanged += (_, _) => UpdateStatusBarLayout();

        TreeGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        InfoGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        PrevGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        NextGlassButton.VisualChanged += (_, _) => SyncFrostedCircles(renderImmediately: true);
        TrackWindow();
        AppWindow.Changed += (_, args) =>
        {
            if (args.DidPositionChange || args.DidSizeChange || args.DidPresenterChange) TrackWindow();
            if (args.DidPositionChange || args.DidPresenterChange)
            {
                UpdateMinimumWindowSize();
            }
            if (args.DidPositionChange || args.DidSizeChange)
            {
                Viewer.RefreshDisplay();  // moving or resizing can change the dominant monitor
            }
        };

        Activated += (_, args) =>
        {
            if (args.WindowActivationState == WindowActivationState.Deactivated)
            {
                ReleasePicture();
                UpdateFullscreenLayer(false);
                Viewer.EndHoldZoom();
                CancelPictureClick();
                _barPressed = false;
                HideFloatingBars();
                ReleaseHeldKey();  // a key-up may never arrive while another window has focus
                _tree?.StopAutoScroll();
            }
            else
            {
                UpdateFullscreenLayer(true);
                ForgetExpiredCut(refresh: true);
            }
        };

        Closed += (_, _) =>
        {
            _closing = true;
            ReleasePicture();
            _galleryIdle?.Stop();
            ResetGalleryDisplay();
            RevealInitialWindow();
            _edgeTimer?.Stop();
            _vectorRequest?.Cancel();
            if (AppConfig.Browse.RememberWindow && _lastWindow is { } last)
            {
                AppConfig.SavePlacement(last);
            }
            _download?.Cancel();
            CancelFolderStep(resetStart: true);
            _openingBook?.Cancel();
            ++_openGeneration;
            _openingPreview?.TrySetResult(null);
            ResetDds(null);
            _updateLifetime?.Cancel();
            _printJob?.Dispose();
            StopSingleInstanceHost();
            ReleaseHeldKey();
            CancelLuminance();
            UnhookPump();
            StopAnimationPlayback();
            StopLivePhotoPlayback();
            _dwellTimer.Stop();
            _hintTimer.Stop();
            _holdTimer.Stop();
            _welcomeShortcutsGeneration++;
            DropGlow.Stop();
            StopDockedTreeAnimation();
            _filmstripHideTimer.Stop();
            _undoTimer.Stop();
            _infoImage?.Dispose();
            _infoImage = null;
            _thumbnails?.Dispose();
            _galleryThumbs?.Dispose();
            _transfers?.Dispose();  // cancels running copies (their partial files are removed)
            _loader.Dispose();
            _book?.Dispose();
            _cache?.Dispose();  // joins the native workers and returns every cached frame to the OS
            _cache = null;
            _list?.Dispose();
            _list = null;
        };

        SyncSingleInstanceHost();
        if (!string.IsNullOrWhiteSpace(initialPath))
        {
            _ = OpenPathAsync(initialPath, fromTree: false, startup);
        }
        // A missing or unsupported file, a dotted folder name, or a failed
        // cloak must still have the ordinary draggable title before activation.
        if (_captionPending && _displayMode == 0) AttachDeferredCaption();
    }

    // Activate normally so WinUI can lay out and attach the swap chain. Keep
    // only the initial fullscreen surface off the desktop until it has content.
    private DispatcherQueueTimer? _initialReveal;
    private void HoldInitialWindow()
    {
        var hwnd = WindowNative.GetWindowHandle(this);
        if (!WindowChrome.Cloak(hwnd, true)) return;
        _initialReveal = CreateTimer(TimeSpan.FromMilliseconds(450), RevealInitialWindow);
    }

    private void OnFirstComposition(object? sender, object args)
    {
        WindowChrome.DwmFlush();
        RevealInitialWindow();
    }

    private void RevealInitialWindow()
    {
        if (_initialReveal == null) return;
        CompositionTarget.Rendered -= OnFirstComposition;
        _initialReveal.Stop();
        _initialReveal = null;
        if (!_closing)
        {
            UpdateFullscreenLayer(true);
            WindowChrome.Cloak(WindowNative.GetWindowHandle(this), false);
        }
    }

    private void SyncSingleInstanceHost()
    {
        if (AppConfig.Browse.SingleInstance)
        {
            _singleInstanceHost ??= SingleInstanceHost.TryStart(path => DispatcherQueue.TryEnqueue(() => OpenForwardedPath(path)));
        }
        else
        {
            StopSingleInstanceHost();
        }
    }

    private void StopSingleInstanceHost()
    {
        _singleInstanceHost?.Dispose();
        _singleInstanceHost = null;
    }

    internal void OpenForwardedPath(string path)
    {
        if (_singleInstanceHost is null || _confirmingClose || _closing)
        {
            return;
        }

        WindowChrome.BringToForeground(WindowNative.GetWindowHandle(this));
        AppWindow.MoveInZOrderAtTop();
        if (!string.IsNullOrWhiteSpace(path))
        {
            if (_editing || _editorStarting)
            {
                ShowHint("请先保存或退出当前编辑后再打开新图片");
                return;
            }
            OpenPath(path);
        }
    }

    // ================================================================== chrome

    private bool _captionPending;

    private bool CanStartFullscreen(string? path)
    {
        if (AppConfig.Browse.WindowDisplay != 2 || string.IsNullOrWhiteSpace(path) ||
            !Path.HasExtension(path) || ArchiveBook.Accepts(path)) return false;

        // Maximize can show the window immediately. A pending move to another
        // display can also restore the overlapped frame during activation,
        // overriding a fullscreen presenter selected before Activate().
        if (!AppConfig.Browse.RememberWindow || AppConfig.LastWindow is not { } saved) return true;
        return !saved.Maximized && DisplayArea.GetFromWindowId(AppWindow.Id,
            DisplayAreaFallback.Primary)?.DisplayId.Value == saved.Screen;
    }

    private void AttachDeferredCaption()
    {
        _captionPending = false;
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(TitleDragArea);
        AppWindow.TitleBar.PreferredHeightOption = TitleBarHeightOption.Standard;
        AppTitleBar.Visibility = Visibility.Visible;
        ApplyFrameTheme();
    }

    private void SetupWindowChrome()
    {
        if (_captionPending)
        {
            AppTitleBar.Visibility = Visibility.Collapsed;
        }
        else
        {
            ExtendsContentIntoTitleBar = true;
            SetTitleBar(TitleDragArea);
            AppWindow.TitleBar.PreferredHeightOption = TitleBarHeightOption.Standard;
        }
        AppWindow.Title = AppName;

        string iconPath = Path.Combine(AppContext.BaseDirectory, "Assets", "app-icon.ico");
        if (File.Exists(iconPath))
        {
            AppWindow.SetIcon(iconPath);
        }

        if (!MicaController.IsSupported() &&
            Application.Current.Resources.TryGetValue("SolidBackgroundFillColorBaseBrush", out object? fallback) &&
            fallback is Brush brush)
        {
            RootGrid.Background = brush;
        }

        RootGrid.ActualThemeChanged += (_, _) => ApplyFrameTheme();
        RootGrid.Loaded += (_, _) =>
        {
            if (RootGrid.XamlRoot is { } root)
            {
                _chromeRasterizationScale = root.RasterizationScale;
                root.Changed -= OnChromeXamlRootChanged;
                root.Changed += OnChromeXamlRootChanged;
            }
            UpdateMinimumWindowSize();
            ApplyFrameTheme();
            UpdateTitleBarInsets();
        };
        AppTitleBar.SizeChanged += (_, _) => UpdateTitleBarInsets();
        TitleLeftButtons.SizeChanged += (_, _) => UpdateTitleBarInsets();
        AppTitleBar.AddHandler(UIElement.PointerEnteredEvent, new PointerEventHandler(OnTitleBarPointerActivity), handledEventsToo: true);
        AppTitleBar.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler(OnTitleBarPointerActivity), handledEventsToo: true);

        if (RestoreWindow()) return;
        // Open at ~72 % x 78 % of the work area, centred.
        RectInt32? workArea = GetWindowWorkArea();
        SizeInt32 minimum = UpdateMinimumWindowSize(workArea);
        if (workArea is { } work)
        {
            int width = Math.Max(minimum.Width, (int)(work.Width * 0.72));
            int height = Math.Max(minimum.Height, (int)(work.Height * 0.78));
            var centered = new RectInt32(work.X + (work.Width - width) / 2, work.Y + (work.Height - height) / 2, width, height);
            AppWindow.MoveAndResize(AppConfig.Browse.RememberWindow ? Stagger(centered, work) : centered);
        }
    }

    private RectInt32? GetWindowWorkArea() =>
        DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Primary)?.WorkArea;

    private SizeInt32 UpdateMinimumWindowSize(RectInt32? workArea = null)
    {
        int minimumWidthDip = _displayMode == 1 ? 138 : 920;
        int minimumHeightDip = _displayMode == 1 ? 40 : 600;
        double scale = WindowChrome.DpiScale(WindowNative.GetWindowHandle(this));
        int width = (int)Math.Ceiling(minimumWidthDip * scale);
        int height = (int)Math.Ceiling(minimumHeightDip * scale);
        if ((workArea ?? GetWindowWorkArea()) is { } work)
        {
            width = Math.Min(width, work.Width);
            height = Math.Min(height, work.Height);
        }
        if (AppWindow.Presenter is OverlappedPresenter presenter)
        {
            if (presenter.PreferredMinimumWidth != width)
            {
                presenter.PreferredMinimumWidth = width;
            }
            if (presenter.PreferredMinimumHeight != height)
            {
                presenter.PreferredMinimumHeight = height;
            }
        }
        return new SizeInt32(width, height);
    }

    private void OnChromeXamlRootChanged(XamlRoot root, XamlRootChangedEventArgs args)
    {
        if (_chromeRasterizationScale != root.RasterizationScale)
        {
            _chromeRasterizationScale = root.RasterizationScale;
            if (_displayMode == 1 && !_closing && _frameDrag == null && GetWindowWorkArea() is { } work)
                SizeFrame(work);
            UpdateMinimumWindowSize();
            UpdateTitleBarInsets();
        }
    }

    /// <summary>Phase 4 (decision Q15): theme from settings (system / dark / light).</summary>
    private void ApplyAppearance()
    {
        RootGrid.RequestedTheme = AppConfig.Browse.Theme switch
        {
            AppTheme.Dark => ElementTheme.Dark,
            AppTheme.Light => ElementTheme.Light,
            _ => ElementTheme.Default,
        };
        ApplyFrameTheme();
        ApplyFrostedStyle(renderImmediately: false);
    }

    /// <summary>Caption buttons + Win32 immersive dark frame follow the actual theme; the
    /// D3D11 canvas re-renders its background via ImageViewer.ActualThemeChanged.</summary>
    private void ApplyFrameTheme()
    {
        if (_captionPending) return;
        bool dark = RootGrid.ActualTheme == ElementTheme.Dark;
        WindowChrome.ApplyCaptionButtonColors(AppWindow.TitleBar, dark);
        WindowChrome.SetImmersiveDarkMode(WindowNative.GetWindowHandle(this), dark);
    }

    private void UpdateTitleBarInsets()
    {
        double scale = RootGrid.XamlRoot?.RasterizationScale ?? 1.0;
        if (scale <= 0)
        {
            scale = 1.0;
        }
        AppWindowTitleBar titleBar = AppWindow.TitleBar;
        double leftInset = titleBar.LeftInset / scale;
        double rightInset = _displayMode switch { 1 => 138, 2 => 92, _ => titleBar.RightInset / scale };
        TitleLeftButtons.Margin = new Thickness(leftInset + 6.0, 0, 0, 0);
        TitleDragArea.Margin = new Thickness(0, 0, rightInset, 0);
        double leftOccupied = TitleLeftButtons.Visibility == Visibility.Visible
            ? leftInset + 6.0 + TitleLeftButtons.ActualWidth + 12.0
            : leftInset + 12.0;
        double sideSafe = Math.Max(leftOccupied, rightInset + 12.0);
        TitleText.Margin = new Thickness(sideSafe, 0, sideSafe, 0);
    }

    private void UpdateTitle(string? path)
    {
        if (string.IsNullOrEmpty(path))
        {
            TitleText.Text = AppName;
            AppWindow.Title = AppName;
            return;
        }
        string name = _book?.Label(path) ?? Path.GetFileName(path);
        TitleText.Text = name;
        AppWindow.Title = $"{name} - {AppName}";
    }

    private void UpdateIndexText(int index)
    {
        int count = _list?.Count ?? 0;
        IndexText.Text = index >= 0 && count > 0 ? $"{index + 1} / {count}" : "1 / 1";
        if (index >= 0)
        {
            _filmstrip?.SetCurrent(index, animate: true);
            _tree?.SelectPicture(index);
        }
    }

    private void UpdateStatusBarMetadata(string path, NativeImage? image, bool readColorProfile = true)
    {
        if (image is not null)
        {
            NativeImageInfo info = image.Info;
            string fmt = FormatDisplayLabel(image.FormatName, path);
            FormatText.Text = image.IsDocumentPreview ? fmt + (image.FormatName == "AI" ? " · 低分辨率预览" : " · 预览图") : image.IsHdr ? fmt + " · HDR" : fmt;
            ResolutionText.Text = $"{info.SourceWidth} × {info.SourceHeight}";
        }
        else
        {
            FormatText.Text = Path.GetExtension(path).TrimStart('.').ToUpperInvariant();
            ResolutionText.Text = "—";
        }

        // The version travels with the decoded pixels. Never bind a cached
        // preview to a newer file, or open a file on the UI thread for size.
        if (image is not null && NativeMethods.ImageGetSourceVersion(image, out var version) != 0)
        {
            _displayedFile = new ViewedFile(path, version);
            FileSizeText.Text = FormatFileSize(version.Length);
        }
        else
        {
            _displayedFile = null;
            FileSizeText.Text = "—";
        }

        if (readColorProfile)
        {
            RefreshColorProfile(path);
        }
        UpdateStatusBarLayout();
    }

    /// <summary>Reads the embedded ICC profile name in the background (skipped per frame during playback).</summary>
    /// <remarks>
    /// Phase 4: the native metadata reader (few small reads) names PSD / PSB / HEIC / AVIF /
    /// JXL / TIFF / WebP / JPEG profiles and FITS linear data; PNG iCCP (deflated) and anything
    /// unnamed fall back to the managed reader. The parsed metadata is kept for the info drawer.
    /// </remarks>
    private void RefreshColorProfile(string path)
    {
        int seq = _shownSequence;
        ColorProfileText.Text = "…";
        _ = Task.Run(() =>
        {
            ImageMetadataInfo metadata = ImageMetadataInfo.Read(path);
            string profile = metadata.ProfileLabel ??
                             (metadata.IsFits ? "线性 (FITS)" : ColorProfileReader.ReadProfileName(path));
            return (metadata, profile);
        }).ContinueWith(t =>
        {
            (ImageMetadataInfo metadata, string profile) = t.IsCompletedSuccessfully ? t.Result : (ImageMetadataInfo.Empty, "sRGB");
            DispatcherQueue.TryEnqueue(() =>
            {
                if (_shownSequence == seq)
                {
                    ColorProfileText.Text = profile;
                    _shownMetadata = metadata;
                    _shownMetadataPath = path;
                    if (_infoOpen)
                    {
                        RefreshInfoDrawer();
                    }
                }
            });
        }, TaskScheduler.Default);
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

    private void ViewLockButton_Click(object sender, RoutedEventArgs e) => ToggleViewLock();

    private void ToggleViewLock()
    {
        if (!Viewer.HasImage || AstroGridActive || _editing) return;
        Viewer.LockView(!Viewer.ViewLocked);
        UpdateViewLockButton();
        Viewer.Focus(FocusState.Programmatic);
    }

    private void UpdateViewLockButton()
    {
        bool locked = Viewer.ViewLocked;
        ViewLockIcon.Glyph = locked ? "\uE72E" : "\uE785";
        if (locked && Application.Current.Resources.TryGetValue("AccentTextFillColorPrimaryBrush", out var accent))
            ViewLockIcon.Foreground = (Brush)accent;
        else
            ViewLockIcon.ClearValue(FontIcon.ForegroundProperty);
        string text = locked ? "解除缩放和位置锁定" : "锁定切图时的缩放和位置";
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(ViewLockButton, text);
        SetViewTip(ViewLockButton, text, ViewAction.LockView);
    }

    private void SyncZoomControls()
    {
        if (!Viewer.HasImage)
        {
            UpdateViewLockButton();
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

    private WelcomeView EnsureWelcomePanel()
    {
        if (_welcome is not null) return _welcome;
        var view = new WelcomeView();
        view.OpenImage += OpenFile_Click;
        view.OpenFolder += OpenFolder_Click;
        view.OpenShortcut += OpenPath;
        GalleryCanvas.Children.Insert(0, view);
        return _welcome = view;
    }

    private void HideWelcomePanel()
    {
        if (_welcome is null) return;
        _welcome.Visibility = Visibility.Collapsed;
        _welcome.ClearError();
    }

    private async void RefreshWelcomeShortcuts()
    {
        int generation = ++_welcomeShortcutsGeneration;
        string[] recent = AppConfig.Gallery.RecentBrowseFolders.ToArray();
        var pinned = AppConfig.Gallery.PinnedFolders
            .Select(Path.TrimEndingDirectorySeparator)
            .ToHashSet(StringComparer.OrdinalIgnoreCase);
        // Keep the configured pin order, even where a pin is also in the recent list.
        string[] candidates = recent.Concat(AppConfig.Gallery.PinnedFolders).ToArray();
        List<WelcomeFolderShortcut> shortcuts = await Task.Run(() =>
        {
            const int limit = 4;
            string desktop = Path.TrimEndingDirectorySeparator(Environment.GetFolderPath(
                Environment.SpecialFolder.DesktopDirectory, Environment.SpecialFolderOption.DoNotVerify));
            string pictures = Path.TrimEndingDirectorySeparator(Environment.GetFolderPath(
                Environment.SpecialFolder.MyPictures, Environment.SpecialFolderOption.DoNotVerify));
            var result = new List<WelcomeFolderShortcut>(limit);
            var checkedPaths = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (string candidate in candidates)
            {
                AddIfAvailable(candidate);
                if (checkedPaths.Count == limit)
                {
                    break;
                }
            }
            if (result.Count < 2 && checkedPaths.Count < limit)
            {
                AddIfAvailable(pictures);
            }
            if (result.Count < 2 && checkedPaths.Count < limit)
            {
                AddIfAvailable(desktop);
            }
            return result;

            void AddIfAvailable(string candidate)
            {
                string path = Path.TrimEndingDirectorySeparator(candidate);
                if (path.Length > 0 && checkedPaths.Add(path) && Directory.Exists(path))
                {
                    result.Add(new WelcomeFolderShortcut(path, pinned.Contains(path), DisplayNameOf(path)));
                }
            }

            string DisplayNameOf(string path)
            {
                // Friendly names for the two system folders (their folder names are often English).
                if (desktop.Length > 0 && string.Equals(path, desktop, StringComparison.OrdinalIgnoreCase))
                {
                    return "桌面";
                }
                if (pictures.Length > 0 && string.Equals(path, pictures, StringComparison.OrdinalIgnoreCase))
                {
                    return "图片";
                }
                return Path.GetFileName(path) is { Length: > 0 } name ? name : path;  // a drive root keeps its full path
            }
        });
        if (IsWelcomeMode && generation == _welcomeShortcutsGeneration)
        {
            EnsureWelcomePanel().SetShortcuts(shortcuts);
        }
    }

    private void RememberBrowseFolder(string? folder)
    {
        if (_book != null) folder = Path.GetDirectoryName(_book.Original);
        if (!string.IsNullOrEmpty(folder))
        {
            AppConfig.Gallery.RememberBrowseFolder(folder);
            AppConfig.TrySave(out _);
        }
    }

    private async void OpenPath(string rawPath) => await OpenPathAsync(rawPath, fromTree: false);

    /// <param name="fromTree">
    /// A folder clicked in the tree. In the viewer, a folder without pictures shows a hint and
    /// keeps the current picture.
    /// </param>
    private async Task OpenPathAsync(string rawPath, bool fromTree, ImageViewer.StartupDevice? startup = null)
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

        CancelFolderStep(resetStart: true);
        _openingBook?.Cancel();
        _backWhenIndexed = null;
        int generation = ++_openGeneration;
        _openingPreview?.TrySetResult(null);
        bool isFile = File.Exists(path);
        if (!isFile && !Directory.Exists(path))
        {
            if (fromTree)
            {
                ShowHint($"找不到：{path}");
                return;
            }
            ShowOpenError($"找不到：{path}");
            return;
        }

        TaskCompletionSource<NativeImage?>? openingPreview = null;
        (uint Width, uint Height) openingBox = default;
        try
        {
            if (!VerifyNative())
            {
                return;
            }

            if (isFile && ArchiveBook.Accepts(path))
            {
                var book = await OpenBookAsync(path, generation);
                if (book == null) return;
                ReleaseHeldKey();
                StopAnimationPlayback();
                StopLivePhotoPlayback();
                SetBook(book);
                path = book.First;
            }
            else if (isFile && NativeMethods.IsSupportedPath(path) != 0)
                SetBook(ArchiveBook.For(path));
            if (isFile)
            {
                // New target: stop playback and give the old folder's frames back to the OS now.
                ReleaseHeldKey();
                StopAnimationPlayback();
                StopLivePhotoPlayback();
                _awaitIndex = -1;
                _awaitFullIndex = -1;
                _cache?.Clear();

                if (NativeMethods.IsSupportedPath(path) == 0)
                {
                    ShowOpenError($"暂不支持此格式：{Path.GetFileName(path)}");
                    return;
                }
                // Show the requested image right away; the folder is indexed in parallel.
                HideGalleryVisuals();
                // Direct launches can select the presenter while the window
                // is still hidden. Leave gallery transitions and already
                // activated windows on their usual handoff paths.
                bool startFull = !RootGrid.IsLoaded && AppConfig.Browse.WindowDisplay == 2;
                if (startFull) HoldInitialWindow();
                bool prepareFull = startFull && _captionPending && _initialReveal != null && !AppWindow.IsVisible;
                if (!RootGrid.IsLoaded) Viewer.EnsureRenderer(startup);
                EnterViewerMode(prepareFull: prepareFull);
                _list?.Dispose();
                _list = null;
                RefreshFilmstripSource();
                _emptyGalleryDirectory = null;
                _currentIndex = -1;
                _shownIndex = -1;
                _currentPath = path;
                openingBox = PreviewBox();
                // Until the normal caption is extended the client is shorter
                // by its height. Never request a smaller preview as a result.
                if (prepareFull)
                    openingBox.Height = Math.Max(openingBox.Height, (uint)Math.Max(0, AppWindow.Size.Height));
                openingPreview = new(TaskCreationOptions.RunContinuationsAsynchronously);
                _openingPreview = openingPreview;
                RequestPreview(path, -1, openingBox);
                // Decoding and display detection overlap the presenter switch.
                if (prepareFull) SetDisplay(2);
            }

            var list = new NativeImageList();
            if (isFile && _book != null) list.SetSort(Interop.SortKey.NaturalName, false);
            else list.SetSort(AppConfig.Browse.SortKey, AppConfig.Browse.SortDescending);
            bool fullFolder = !isFile && fromTree && _viewerMode && _displayMode == 2;
            int selection = _currentIndex;
            GalleryBuildOptions? galleryOptions = isFile || fullFolder ? null : GalleryBuildOptions.Capture(AppConfig.Gallery);
            var openingBook = _book;
            var (status, galleryModel) = await Task.Run(() =>
                openingBook != null && isFile && !openingBook.CompleteIndex()
                    ? (NativeStatus.IoError, null)
                    : OpenGalleryModel(list, path, galleryOptions));
            if (generation != _openGeneration || (fullFolder &&
                (!_viewerMode || _displayMode != 2 || _editing || selection != _currentIndex)))
            {
                list.Dispose();  // a newer open superseded this one
                return;
            }
            // An empty folder is also a valid paste destination in the gallery.
            bool openEmptyGallery = !isFile && status == NativeStatus.Empty && (IsWelcomeMode || _galleryMode);
            if (status != NativeStatus.Ok && !openEmptyGallery)
            {
                list.Dispose();
                if (!isFile && fromTree)
                {
                    ShowHint(status == NativeStatus.Empty ? "该文件夹下没有支持的图片" : $"{DescribeStatus(status)}：{path}");
                }
                else if (!isFile)
                {
                    ShowOpenError($"{DescribeStatus(status)}：{path}");
                }
                return;  // a single file stays displayed even if its folder cannot be listed
            }

            // Index in parallel with the first decode, then start neighbour work
            // using those same pixels. No second worker decodes the first photo.
            NativeImage? preview = openingPreview is null ? null : await openingPreview.Task;
            if (generation != _openGeneration)
            {
                list.Dispose();
                return;
            }
            if (!isFile)
            {
                if (_book?.Folder != path) SetBook(null);
                // The folder has pictures: only now leave the current one.
                ReleaseHeldKey();
                StopAnimationPlayback();
                _awaitIndex = -1;
                _awaitFullIndex = -1;
                _cache?.Clear();
            }
            _list?.Dispose();
            _list = list;
            InvalidateRescannedThumbnails();
            _emptyGalleryDirectory = openEmptyGallery ? path : null;
            if (fullFolder)
            {
                list.Select(0);
                EnsureCache()?.SetList(list);
                _cacheListBound = true;
                _currentIndex = 0;
                RefreshFilmstripSource();
                RememberBrowseFolder(path);
                UpdateBackButton();
                ShowIndex(0);
                if (_treeOpen) _ = _tree!.RevealAsync(path);
                return;
            }
            if (!isFile)
            {
                // Phase 6 (decision Q17): a folder opens in the thumbnail grid. The prefetch
                // cache gets the list only when a picture is opened from the grid.
                _cacheListBound = false;
                RefreshFilmstripSource();
                ReleaseGalleryImages();
                EnterGalleryForList(focusPath: null, galleryOptions, galleryModel);
                RememberBrowseFolder(path);
                return;
            }
            bool selectedOpeningFile = string.Equals(list.CurrentPath, path, StringComparison.OrdinalIgnoreCase);
            EnsureCache()?.SetList(list, selectedOpeningFile ? preview : null, openingBox.Width, openingBox.Height);
            _cacheListBound = true;
            RefreshFilmstripSource();
            UpdateBackButton();
            int index = list.CurrentIndex;
            if (isFile && index >= 0 && string.Equals(list.GetPath(index), _currentPath, StringComparison.OrdinalIgnoreCase))
            {
                _currentIndex = index;  // already decoding / shown by the first-paint loader
                _shownIndex = index;
                _book?.Prefetch(list, index);
                UpdateIndexText(index);
                WarmFolder(1);
            }
            else if (index >= 0)
            {
                EnterViewerMode();
                ShowIndex(index);
            }
            if (_backWhenIndexed == generation)
            {
                _backWhenIndexed = null;
                if (CanReturnToGallery && !AnyDialogOpen) BackToGallery();
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
        {
            ShowOpenError("无法加载 Yaiv.Native.dll，请先运行 scripts\\build-windows.ps1 编译原生模块。");
        }
        finally
        {
            if (openingPreview is not null)
            {
                if (ReferenceEquals(_openingPreview, openingPreview))
                {
                    _openingPreview = null;
                }
                openingPreview.TrySetResult(null);
                openingPreview.Task.Result?.Dispose();
            }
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
        if (!IsWelcomeMode)
        {
            ShowHint(message);
            return;
        }
        EnsureWelcomePanel().ShowError(message);
        if (_welcomeShortcutsGeneration == 0)
        {
            RefreshWelcomeShortcuts();
        }
    }

    private void EnterViewerMode(int? requestedDisplay = null, bool prepareFull = false)
    {
        _galleryIdle?.Stop();
        if (_trimmedPreviews)
        {
            _cache?.Configure(AppConfig.Cache.ToSnapshot());
            _trimmedPreviews = false;
        }
        if (_viewerMode)
        {
            return;
        }
        _viewerMode = true;
        ViewTools.Visibility = Visibility.Visible;
        int display = requestedDisplay ?? AppConfig.Browse.WindowDisplay;
        SetDropFeedback(false);
        ApplyViewerSettings();
        ApplyWheel();
        HideWelcomePanel();
        DockedTreeToggleButton.Visibility = Visibility.Collapsed;
        TreeGlassButton.Visibility = Visibility.Visible;
        Viewer.Visibility = Visibility.Visible;
        Viewer.WarmUpRenderer();
        StatusBar.Visibility = prepareFull || requestedDisplay is 1 or 2 ? Visibility.Collapsed : Visibility.Visible;
        EditButton.Visibility = _editing ? Visibility.Collapsed : Visibility.Visible;
        PrevGlassButton.Visibility = Visibility.Visible;
        NextGlassButton.Visibility = Visibility.Visible;
        InfoGlassButton.Visibility = Visibility.Visible;
        UpdateBackButton();
        UpdateFloatingBackdropMode();
        if (prepareFull) return;
        // Prepare the target canvas without resizing the gallery first.
        if (requestedDisplay is 1 or 2)
        {
            PrepareGalleryDisplay(display);
            if (_pendingGalleryDisplay == 0) SetDisplay(display);
            return;
        }
        DispatcherQueue.TryEnqueue(() =>
        {
            if (!_viewerMode || _editing || _closing) return;
            SetDisplay(display);
            Viewer.Focus(FocusState.Programmatic);
        });
    }

    private static string DescribeStatus(int status) => status switch
    {
        NativeStatus.NotFound => "文件或文件夹不存在",
        NativeStatus.Unsupported => "不支持的图片格式",
        NativeStatus.Corrupt => "图片已损坏或不完整",
        NativeStatus.ProtectedSource => "目标文件受保护，请另存为新文件以保留原始数据",
        NativeStatus.OutOfMemory => "内存不足",
        NativeStatus.NoComposite => "找不到可显示的合成图或预览图。请在 Photoshop 中启用「最大兼容性」后另存，或导出为 TIFF。",
        NativeStatus.Empty => "该文件夹中没有可显示的图片",
        NativeStatus.IoError => "无法读取该文件夹",
        ImageLoader.NativeLibraryMissingStatus => "无法加载 Yaiv.Native.dll",
        _ => "无法打开此图片",
    };

    // ================================================================== navigation & decode

    private void Navigate(NavCommand command, bool isRepeat, bool fromHeldKey = false)
    {
        if (_list is null || !_viewerMode || _editing)
        {
            return;
        }
        if (command is NavCommand.First or NavCommand.Last) CancelFolderStep();
        _arrowHeld = fromHeldKey;
        NavResult result = _list.Navigate(command, out int index);
        if (result == NavResult.Moved)
        {
            ShowIndex(index);
        }
        else if (!isRepeat && CanCrossFolder &&
                 (command == NavCommand.Next && result == NavResult.AtEnd ||
                  command == NavCommand.Previous && result == NavResult.AtStart))
        {
            int direction = command == NavCommand.Next ? 1 : -1;
            if (fromHeldKey)
            {
                // Only a boundary press needs disambiguation. Repeats and
                // playback never request a new folder, including on release.
                WarmFolder(direction);
                _folderTapStart = _clock.Elapsed;
            }
            else PlanFolderStep(direction, request: true);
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
        int direction = index < _currentIndex ? -1 : 1;
        _currentIndex = index;
        _currentPath = path;
        WarmFolder(direction);
        _ddsPending?.Cancel();
        StopAnimationPlayback();  // the old animation must not draw over the next picture
        StopLivePhotoPlayback();  // the old Live Photo movie must not play over the next picture
        if (_cache is null)
        {
            RequestPreview(path, index);
            return;
        }

        AdvanceViewSequence();
        CancelLuminance(clear: true);
        _loader.CancelFull();
        _loader.CancelDngPreview();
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

    private NativeFrameCache? EnsureCache()
    {
        if (_book != null) return null;
        if (_cache is not null)
        {
            return _cache;
        }
        try
        {
            _cache = new NativeFrameCache(AppConfig.Cache.ToSnapshot());
            SyncAstroGridPrefetch();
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
            Viewer.SetAstroGrid(_astroGridEnabled && image.IsAstronomical && Viewer.SupportsAstroGrid,
                newImage: _replaceAstroRenditionSequence != _sequence);
            if (_replaceAstroRenditionSequence == _sequence)
            {
                _replaceAstroRenditionSequence = -1;
                Viewer.ReplaceRendition(image);
            }
            else
            {
                PrepareTurns(path);
                Viewer.BeginImage(info.SourceWidth, info.SourceHeight, restoreLock: true);
                Viewer.SetPreview(image);
            }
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
            ShowFullFrame(image);
        }
    }

    // ================================================================== held-key playback (frame stepper)

    private void OnArrowKeyDown(VirtualKey key, int direction, bool repeat)
    {
        if (!repeat)
        {
            _folderTapStart = null;
            // Within a folder the first press still advances immediately.
            _heldKey = key;
            CancelLuminance();
            if (_playing)
            {
                StopPlayback();
            }
            _heldDirection = direction;
            _boundaryHintShown = false;
            Navigate(direction < 0 ? NavCommand.Previous : NavCommand.Next, isRepeat: false, fromHeldKey: true);
            _holdTimer.Stop();
            _holdTimer.Start();
            return;
        }
        _folderTapStart = null;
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
            bool cross = !_playing && _folderTapStart is { } start && _clock.Elapsed - start < HoldDelay;
            ReleaseHeldKey();
            if (cross) PlanFolderStep(_heldDirection, request: true);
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
        _folderTapStart = null;
        bool resumeStatistics = _heldKey != VirtualKey.None || _playing;
        _heldKey = VirtualKey.None;
        _arrowHeld = false;
        _holdTimer.Stop();
        StopPlayback();
        if (resumeStatistics)
        {
            ResumeLuminance();
        }
    }

    private static bool IsKeyDown(VirtualKey key) =>
        InputKeyboardSource.GetKeyStateForCurrentThread(key).HasFlag(CoreVirtualKeyStates.Down);

    private void StartPlayback(int direction)
    {
        if (_playing || _cache is null || _list is null || !_viewerMode)
        {
            return;
        }
        CancelFolderStep();
        _playing = true;
        CancelLuminance(clear: true);
        _arrowHeld = true;
        _playDirection = direction < 0 ? -1 : 1;
        _awaitIndex = -1;
        _awaitFullIndex = -1;
        _fullRequestedSequence = -1;
        _dwellTimer.Stop();
        _loader.CancelFull();
        // The cache adapts its read-ahead to the ready frames in this direction.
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
        if (_currentPath is not null && _shownIndex == _currentIndex && _shownSequence == _sequence)
        {
            RefreshColorProfile(_currentPath);  // also refreshes an open info drawer
            StartShownImageTools(_currentPath);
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
        AdvanceViewSequence();
        _cache.SetCurrent(next);
        PresentCachedFrame(next, path, status, frame, playback: true);

        // Steady cadence without catch-up bursts after a wait.
        _lastStepTicks = now - _lastStepTicks > 2 * PlaybackStepTicks ? now : _lastStepTicks + PlaybackStepTicks;
    }

    private void RequestPreview(string path, int index, (uint Width, uint Height)? box = null)
    {
        AdvanceViewSequence();
        CancelLuminance(clear: true);
        _loader.CancelFull();
        (uint width, uint height) = box ?? PreviewBox();
        _book?.Focus(path);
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
            if (frame.Index == -1 && frame.Sequence == _sequence &&
                _openingPreview is { Task.IsCompleted: false } opening)
            {
                opening.TrySetResult(frame.Image?.Retain());
            }
            if (_editing)
            {
                return;  // Phase 5: the editor owns the viewer
            }
            if (frame.Sequence != _sequence)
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
            Viewer.SetAstroGrid(_astroGridEnabled && frame.Image.IsAstronomical && Viewer.SupportsAstroGrid, newImage: true);
            PrepareTurns(frame.Path);
            Viewer.BeginImage(info.SourceWidth, info.SourceHeight, restoreLock: true);
            Viewer.SetPreview(frame.Image);
            if (frame.Index == -1 && frame.Sequence == _sequence && _viewerMode)
            {
                RememberBrowseFolder(Path.GetDirectoryName(frame.Path));
            }
            UpdateStatusBarMetadata(frame.Path, frame.Image);
            OnImageShown(frame.Path, frame.Image, playback: false);
            if (_list != null && frame.Index >= 0) _book?.Prefetch(_list, frame.Index);
        }
    }

    private void OnFullFrame(DecodedFrame frame)
    {
        using (frame)
        {
            if (_editing)
            {
                return;
            }
            if (frame.Sequence != _sequence || frame.Sequence != _shownSequence || !frame.Succeeded ||
                _fitsRenditionSequence == frame.Sequence)
            {
                return;  // (FITS: the stretch toggle supplies its own full-resolution rendition)
            }
            ShowFullFrame(frame.Image!);
        }
    }

    private void ShowFullFrame(NativeImage image)
    {
        if (_ddsCurrent is not null) return;
        if (_shownIsEmbeddedPreview)
        {
            _shownIsEmbeddedPreview = image.IsEmbeddedPreview;
            ResolutionText.Text = $"{image.Info.SourceWidth} × {image.Info.SourceHeight}";
            UpdateStatusBarLayout();
            if (image.IsEmbeddedPreview && !_rawFallbackHintShown)
            {
                _rawFallbackHintShown = true;
                ShowHint("未能解码 RAW 原图，当前显示最大内嵌预览图");
            }
        }
        Viewer.SetFull(image);
        RefreshFullInfo(image);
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
        if (_editing)
        {
            return;
        }
        if (ImageIsAstronomical && !AstroGridUsesCache && _currentPath is not null && _shownSequence == _sequence)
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
        if (_shownIsDocumentPreview || (_shownIsEmbeddedPreview &&
            (!AppConfig.Browse.RawAutoRefine || _playing || _heldKey != VirtualKey.None)))
        {
            return;  // Phase 4 setting: keep the fast embedded RAW preview (no LibRaw stage two)
        }
        _fullRequestedSequence = _sequence;
        if (_cache is not null && _currentIndex >= 0 && _shownIndex == _currentIndex)
        {
            // Stage two uses LibRaw first, then falls back to a system codec or embedded preview.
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
        if (_pictureDrag != null && e.Key == VirtualKey.Escape)
        {
            CancelPictureDrag();
            e.Handled = true;
            return;
        }
        if (Viewer.HoldingZoom)
        {
            Viewer.EndHoldZoom();
            if (e.Key == VirtualKey.Escape) { e.Handled = true; return; }
        }
        if (_confirmingClose || _closing)
        {
            return;
        }
        bool repeat = e.KeyStatus.WasKeyDown;
        bool ctrl = InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Control).HasFlag(CoreVirtualKeyStates.Down);

        // Phase 5: while editing, every key belongs to the editor (unhandled keys such as the
        // arrows reach the focused slider / text box, never the image navigation).
        if (_editing || _editorStarting)
        {
            bool shift = InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Shift).HasFlag(CoreVirtualKeyStates.Down);
            if (_editor is not null && _editing && _editor.HandleKeyDown(e.Key, ctrl, shift, repeat))
            {
                e.Handled = true;
            }
            return;
        }

        // Some mouse drivers send VK_BROWSER_BACK/FORWARD in place of X buttons.
        if (!repeat && !ctrl && (int)e.Key is 0xA6 or 0xA7 && !IsTextInputFocused() &&
            NavigateSideButton((int)e.Key == 0xA7))
        {
            e.Handled = true;
            return;
        }

        // Leave navigation, Escape and text editing to the active dialog/control.
        if (_viewerMode && (AnyDialogOpen || _menuOpen)) return;
        if (_viewerMode && IsTextInputFocused())
        {
            if (ZoomSlider.FocusState == FocusState.Unfocused) return;
            // Let the slider keep its editing keys, but not the window shortcuts.
            if (e.Key is VirtualKey.Left or VirtualKey.Right or VirtualKey.Up or VirtualKey.Down or
                VirtualKey.Home or VirtualKey.End or VirtualKey.PageUp or VirtualKey.PageDown) return;
            if (e.Key != VirtualKey.Escape && Viewer.Bindings.Lookup(ViewerBindings.Chord(e.Key, ctrl,
                DownKey(VirtualKey.Shift))) is not (ViewAction.Gallery or ViewAction.FullScreen or
                ViewAction.Borderless or ViewAction.Close)) return;
        }
        if (_viewerMode && HandleViewKey(e.Key, repeat))
        {
            e.Handled = true;
            return;
        }
        if (!_viewerMode && ctrl && e.Key == VirtualKey.O)
        {
            if (!repeat)
            {
                _ = PickFileAsync();
            }
            e.Handled = true;
            return;
        }
        if (!_viewerMode && ctrl && e.Key == CommaKey)
        {
            if (!repeat)
            {
                _ = ShowSettingsAsync();
            }
            e.Handled = true;
            return;
        }
        if (!_viewerMode && ctrl && e.Key == VirtualKey.B)
        {
            if (!repeat) ToggleDockedTree();
            e.Handled = true;
            return;
        }
        if (ctrl && e.Key == VirtualKey.Z)
        {
            if (!repeat && !AnyDialogOpen && !IsTextInputFocused() &&
                !InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Shift).HasFlag(CoreVirtualKeyStates.Down))
            {
                _ = UndoFilesAsync();
                e.Handled = true;
            }
            return;
        }
        if (_tree?.IsAutoScrollLatched == true)
        {
            _tree.StopAutoScroll();
            e.Handled = true;
            return;
        }
        if (_galleryMode)
        {
            // Phase 6: the grid owns the keys (unless a text box / combo box / slider has focus).
            if (AnyDialogOpen || IsTextInputFocused())
            {
                return;
            }
            bool shiftDown = InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Shift).HasFlag(CoreVirtualKeyStates.Down);
            if (ctrl && !shiftDown && e.Key is VirtualKey.C or VirtualKey.X or VirtualKey.V)
            {
                if (!repeat)
                {
                    if (e.Key == VirtualKey.V) _ = PasteFilesAsync();
                    else _ = PublishFilesAsync(e.Key == VirtualKey.X);
                }
                e.Handled = true;
                return;
            }
            if (e.Key == VirtualKey.Escape && CancelCut())
            {
                e.Handled = true;
                return;
            }
            if (_gallery?.HandleKeyDown(e.Key, ctrl, shiftDown) == true)
            {
                e.Handled = true;
            }
            return;
        }
        if (!_viewerMode)
        {
            return;
        }
        if (e.Key == VirtualKey.Delete)
        {
            if (!repeat && !ctrl && !DownKey(VirtualKey.Shift) && !DownKey(VirtualKey.Menu) && !IsTextInputFocused())
            {
                RequestDelete(fromKey: true);
            }
            e.Handled = true;
        }
    }

    private bool IsTextInputFocused()
    {
        XamlRoot? root = RootGrid.XamlRoot;
        object? focused = root is null ? null : FocusManager.GetFocusedElement(root);
        return focused is Microsoft.UI.Xaml.Controls.TextBox or Microsoft.UI.Xaml.Controls.ComboBox or
            Microsoft.UI.Xaml.Controls.Slider or Microsoft.UI.Xaml.Controls.NumberBox or
            Microsoft.UI.Xaml.Controls.ComboBoxItem;
    }

    private void OnPreviewKeyUp(object sender, KeyRoutedEventArgs e)
    {
        if (_editing)
        {
            if (_editor?.HandleKeyUp(e.Key) == true)
            {
                e.Handled = true;
            }
            return;
        }
        if (e.Key == _heldKey)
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
        ApplyWheel();
    }

    /// <summary>
    /// A new picture is on screen: stop the previous animation and, outside held-key
    /// playback, start the extras it needs (animation frames, ICO size list).
    /// </summary>
    private void OnImageShown(string path, NativeImage? image, bool playback)
    {
        // Fit before the first Present, while the gallery is still covering
        // the viewer. Fitting in FirstFramePresented shows the wrong scale once.
        if (_pendingGalleryDisplay == 1 && image != null && Viewer.FrameReference is { } box)
        {
            FitFrameScale(box, _preparedPlane.Width, _preparedPlane.Height);
        }
        if (_displayMode == 1 && image != null) FitBorderless();
        QueuePhotoInfo();
        if (!Viewer.HasImage || Viewer.HasPresentedImage) CompleteGalleryHandoff();
        StopAnimationPlayback();
        ResetLivePhoto();
        ResetDds(image);
        _icoSizes = Array.Empty<NativeSubImage>();
        _astroImageFormat = image is { IsAstronomical: true } ? image.FormatName : null;
        _shownIsEmbeddedPreview = image?.IsEmbeddedPreview ?? false;
        _shownIsDocumentPreview = image?.IsDocumentPreview ?? false;
        _shownAnimated = image?.IsAnimated == true;
        _shownMultiSize = image?.IsMultiSize == true;
        _infoRenderedSequence = -1;
        if (!playback)
        {
            KeepInfoImage(image);
            if (_infoOpen)
            {
                RefreshInfoDrawer();
            }
        }
        if (_fitsRenditionSequence != _shownSequence)
        {
            _fitsRenditionSequence = -1;
            _fitsCancel?.Cancel();
        }
        if (ImageIsAstronomical && _fitsLinear && !AstroGridUsesCache && !playback && _fitsRenditionSequence != _shownSequence)
        {
            ApplyFitsRendition(path);  // session is in linear mode: replace the Auto-STF cache frame
        }
        if (!playback)
        {
            StartShownImageTools(path);
            if (image is not null && !_shownAnimated)
            {
                StartLivePhotoProbe(path);
            }
        }
        UpdateImageTools();
        WatchAstroGridDetail(playback);
    }

    private void StartShownImageTools(string path)
    {
        if (_shownAnimated && _animation is null && _animationCancel is null)
        {
            StartAnimationLoad(path);
        }
        if (_shownMultiSize && _icoSizes.Count == 0)
        {
            LoadIcoSizes(path, (uint)Viewer.SourceWidth, (uint)Viewer.SourceHeight);
        }
    }

    private void UpdateImageTools()
    {
        SyncLiveSdrOverride();
        bool animation = _animation is not null;
        bool ico = _icoSizes.Count > 1;
        bool hdr = Viewer.ImageIsHdr;
        bool alpha = Viewer.ImageHasAlpha;
        bool fits = ImageIsAstronomical && Viewer.HasImage;
        bool live = _liveMoviePath is not null;
        ViewLockButton.IsEnabled = Viewer.HasImage && !AstroGridActive;
        AnimationControls.Visibility = animation ? Visibility.Visible : Visibility.Collapsed;
        DdsViewButton.Visibility = _ddsCount > 1 ? Visibility.Visible : Visibility.Collapsed;
        IcoSizeButton.Visibility = ico ? Visibility.Visible : Visibility.Collapsed;
        HdrButton.Visibility = hdr ? Visibility.Visible : Visibility.Collapsed;
        LiveButton.Visibility = live ? Visibility.Visible : Visibility.Collapsed;
        LiveMuteButton.Visibility = live ? Visibility.Visible : Visibility.Collapsed;
        FitsButton.Visibility = fits ? Visibility.Visible : Visibility.Collapsed;
        UpdateAstroGridButton(fits);
        BackgroundButton.Visibility = alpha ? Visibility.Visible : Visibility.Collapsed;
        ImageToolsPanel.Visibility = animation || ico || hdr || alpha || fits || live || _ddsCount > 1 ? Visibility.Visible : Visibility.Collapsed;

        if (fits)
        {
            FitsButtonText.Text = _fitsLinear ? "原亮度" : "自动拉伸";
            Microsoft.UI.Xaml.Controls.ToolTipService.SetToolTip(FitsButton, _fitsLinear
                ? $"{_astroImageFormat}：原始线性亮度，点击恢复自动拉伸（Auto-STF）"
                : $"{_astroImageFormat}：自动拉伸（Auto-STF），点击切换原始线性亮度");
        }

        HdrButton.IsEnabled = !_liveForcesSdr;
        if (hdr)
        {
            bool hdrOut = Viewer.DisplayIsHdr && Viewer.HdrOutputEnabled && !_liveForcesSdr;
            HdrButtonText.Text = hdrOut ? "HDR" : "SDR";
            string key = hdrOut ? "AccentTextFillColorPrimaryBrush" : "TextFillColorPrimaryBrush";
            if (Application.Current.Resources.TryGetValue(key, out object? brush) && brush is Brush b)
            {
                HdrButtonText.Foreground = b;
            }
            Microsoft.UI.Xaml.Controls.ToolTipService.SetToolTip(HdrButton, _liveForcesSdr
                ? "Live 持续播放模式仅显示 SDR"
                : Viewer.DisplayIsHdr
                    ? (hdrOut ? "HDR 输出中，点击切换 SDR 对比" : "SDR 对比中（色调映射），点击恢复 HDR")
                    : "当前显示器未开启 HDR：以 SDR 色调映射显示");
        }
        if (alpha)
        {
            Microsoft.UI.Xaml.Controls.ToolTipService.SetToolTip(BackgroundButton, $"透明底色：{BackgroundName(Viewer.CanvasBackground)}（点击切换）");
        }
        if (live)
        {
            string modeLabel = LiveModeLabel(_liveMode);
            LiveButtonText.Text = modeLabel;
            LiveButtonIcon.Glyph = _livePlaying ? "\ue71a" : "\ue768";  // Stop : Play
            string liveTip = _livePlaying ? $"停止 {modeLabel}"
                : _liveMode == LivePhotoMode.Off ? "Live 关闭（右键选择模式）"
                : $"播放 {modeLabel}";
            SetViewTip(LiveButton, liveTip, ViewAction.PlayPause);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(LiveButton, liveTip);
            bool liveHasSound = _liveMode == LivePhotoMode.Live;
            LiveMuteIcon.Glyph = (_liveMuted || !liveHasSound) ? "\ue74f" : "\ue767";  // Mute : Volume
            LiveMuteButton.IsEnabled = liveHasSound;
            Microsoft.UI.Xaml.Controls.ToolTipService.SetToolTip(LiveMuteButton,
                !liveHasSound ? "仅 Live 模式有声音（Loop / Bounce / Long Exposure 静音）"
                : _liveMuted ? "Live 声音：已静音（点击开启声音）" : "Live 声音：开（点击静音）");
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(LiveMuteButton, "切换 Live 声音");
        }
        if (animation)
        {
            UpdateAnimationStatus();
        }
        UpdateLiveModeChecks();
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
        bool fits = ImageIsAstronomical && Viewer.HasImage;
        bool live = _liveMoviePath is not null;
        bool hasTools = anim || ico || hdr || alpha || fits || live || _ddsCount > 1;
        string liveLabel = LiveModeLabel(_liveMode);
        double liveW = live ? 24.0 + Math.Max(4, liveLabel.Length) * 7.2 : 0.0;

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
                if (_ddsCount > 1) toolsW += 132.0;
                if (ico) toolsW += 98.0;
                if (hdr) toolsW += 50.0;
                if (live) toolsW += liveW + 34.0;
                if (fits) toolsW += (_fitsLinear ? 58.0 : 70.0) + (AstroGridActive ? 105.0 : 58.0);
                if (alpha) toolsW += 38.0;
                toolsW += 16.0; // divider + spacing
            }
            double total = toolsW + 38.0; // ViewLockButton
            if (showFitActual) total += 136.0; // Fit + width + 1:1 + divider
            total += 48.0;                    // ZoomText
            if (showStepZoom) total += 74.0;  // ZoomOut + ZoomIn
            if (showSlider) total += 130.0;   // ZoomSlider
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

        // Keep the original tools and their flyouts live, even in a very narrow window.
        bool overflow = hasTools && CalcLeftWidth() + indexW + CalcRightWidth() > avail;
        bool showLock = !overflow && avail >= 146;
        bool showZoom = avail >= (overflow ? 146 : 100);
        ViewLockButton.Visibility = showLock ? Visibility.Visible : Visibility.Collapsed;
        ZoomText.Visibility = showZoom ? Visibility.Visible : Visibility.Collapsed;
        MoreImageTools.Visibility = overflow ? Visibility.Visible : Visibility.Collapsed;
        if (overflow && RightControlsPanel.Children.Contains(ImageToolsPanel))
        {
            RightControlsPanel.Children.Remove(ImageToolsPanel);
            OverflowImageTools.Children.Add(ImageToolsPanel);
        }
        else if (!overflow && OverflowImageTools.Children.Count > 0)
        {
            MoreImageTools.Flyout.Hide();
            OverflowImageTools.Children.Remove(ImageToolsPanel);
            RightControlsPanel.Children.Insert(1, ImageToolsPanel);
        }
        AnimFrameText.Visibility = showAnimCounter ? Visibility.Visible : Visibility.Collapsed;
        ColorProfilePanel.Visibility = showProfile ? Visibility.Visible : Visibility.Collapsed;
        FileSizePanel.Visibility = showSize ? Visibility.Visible : Visibility.Collapsed;
        ResolutionPanel.Visibility = showRes ? Visibility.Visible : Visibility.Collapsed;
        ZoomSlider.Visibility = showSlider ? Visibility.Visible : Visibility.Collapsed;
        ZoomOutButton.Visibility = showStepZoom ? Visibility.Visible : Visibility.Collapsed;
        ZoomInButton.Visibility = showStepZoom ? Visibility.Visible : Visibility.Collapsed;
        FormatText.Visibility = showFormat ? Visibility.Visible : Visibility.Collapsed;
        FitWidthButton.IsEnabled = !AstroGridActive;
        FitWidthButton.Visibility = showFitActual ? Visibility.Visible : Visibility.Collapsed;
        FitButton.Visibility = showFitActual ? Visibility.Visible : Visibility.Collapsed;
        ActualSizeButton.Visibility = showFitActual ? Visibility.Visible : Visibility.Collapsed;
        ZoomDivider.Visibility = showFitActual ? Visibility.Visible : Visibility.Collapsed;

        bool hasLeftMeta = showFormat || showRes || showSize || showProfile;
        LeftMetaPanel.Visibility = hasLeftMeta ? Visibility.Visible : Visibility.Collapsed;

        double leftW = CalcLeftWidth();
        double rightW = overflow ? 34 + (showZoom ? 48 : 0) : CalcRightWidth();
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
        if (_liveForcesSdr)
        {
            ShowHint("Live 持续播放模式仅显示 SDR");
            return;
        }
        bool hdrOut = !Viewer.HdrOutputEnabled;
        Viewer.HdrOutputEnabled = hdrOut;
        AppConfig.Viewer.HdrOutput = hdrOut;
        AppConfig.TrySave(out _);
        ShowHint(!Viewer.DisplayIsHdr
            ? "当前显示器未开启 HDR，始终以 SDR 色调映射显示"
            : (hdrOut ? "HDR 输出" : "SDR 预览（色调映射对比）"));
        UpdateImageTools();
    }

    // ---- FITS / XISF Auto-STF and linear toggle --------------------------------------

    private void FitsButton_Click(object sender, RoutedEventArgs e)
    {
        if (_currentPath is null || !ImageIsAstronomical || _shownSequence != _sequence)
        {
            return;
        }
        _fitsLinear = !_fitsLinear;
        SyncAstroGridPrefetch();
        ShowHint(_fitsLinear ? $"{_astroImageFormat}：原始线性亮度" : $"{_astroImageFormat}：自动拉伸（Auto-STF）");
        UpdateImageTools();
        if (AstroGridUsesCache)
        {
            RefreshAstroGridRendition();
        }
        else
        {
            ApplyFitsRendition(_currentPath);
        }
    }

    /// <summary>
    /// Re-decodes the astronomical image using the session stretch mode — screen-sized preview first,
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
                RefreshFullInfo(preview);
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
                    RefreshFullInfo(full);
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
            // Opens the decoder and prepares the first playback frame off the UI thread.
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
        bool stale = cancellation.IsCancelled || sequence != _shownSequence || sequence != _sequence ||
            _playing || !ReferenceEquals(_animationCancel, cancellation);
        if (ReferenceEquals(_animationCancel, cancellation))
        {
            _animationCancel = null;
        }
        cancellation.Dispose();  // the native call has returned
        if (stale || status != NativeStatus.Ok || animation is null)
        {
            animation?.Dispose();
            if (!stale && status != NativeStatus.Cancelled)
            {
                ShowHint(status switch
                {
                    NativeStatus.AnimationTooLarge => "动图超过播放内存上限，仅显示首帧",
                    NativeStatus.Corrupt => "动图帧数据不完整或损坏，仅显示首帧",
                    NativeStatus.OutOfMemory => "内存不足，暂时只显示首帧",
                    _ => "无法播放这张动图，仅显示首帧",
                });
            }
            return;
        }

        _animation = animation;
        NativeAnimInfo info = animation.Info;
        if (Math.Abs(info.CanvasWidth - Viewer.SourceWidth) > 0.5 || Math.Abs(info.CanvasHeight - Viewer.SourceHeight) > 0.5)
        {
            // First frame smaller than the logical screen: re-fit to the canvas.
            Viewer.BeginImage(info.CanvasWidth, info.CanvasHeight, restoreLock: true);
        }
        PresentAnimationFrame();
        _waitingForFirstFrame = !Viewer.HasPresentedImage;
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
            Viewer.SetAnimationFrame(frame, _animation);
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
        if (_waitingForFirstFrame)
        {
            // A pending base image can wait for the swap chain at startup.
            // Give frame zero its own full delay once it is actually visible.
            _waitingForFirstFrame = !Viewer.HasPresentedImage;
            _animationLastTicks = now;
            return;
        }
        double elapsedMs = (now - _animationLastTicks) * 1000.0 / Stopwatch.Frequency;
        _animationLastTicks = now;
        int status = _animation.Tick(elapsedMs, out int changed);
        if (status != NativeStatus.Ok)
        {
            StopAnimationPlayback();
            ShowHint(status switch
            {
                NativeStatus.Corrupt => "后续动图帧不完整或损坏，已停止播放",
                NativeStatus.OutOfMemory => "内存不足，已停止播放动图",
                _ => "无法继续播放这张动图",
            });
            return;
        }
        if (changed != 0)
        {
            PresentAnimationFrame();
        }
        if (_animation.State.Playing == 0 && !_animation.HasPendingFrame)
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
        if (_animation.HasPendingFrame)
        {
            _animationLastTicks = _clock.ElapsedTicks;
            HookAnimation();
        }
        else
        {
            UnhookAnimation();
            PresentAnimationFrame();
        }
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

    // ---- Live Photo (still + paired QuickTime movie) ---------------------------------

    private static string LiveModeLabel(LivePhotoMode mode) => mode switch
    {
        LivePhotoMode.Loop => "Loop",
        LivePhotoMode.Bounce => "Bounce",
        LivePhotoMode.LongExposure => "Long Exposure",
        LivePhotoMode.Off => "Live Off",
        _ => "Live",
    };

    private void ResetLivePhoto()
    {
        _liveProbeGeneration++;
        StopLivePhotoPlayback(refresh: false);
        _liveMoviePath = null;
    }

    private async void StartLivePhotoProbe(string path)
    {
        int generation = ++_liveProbeGeneration;
        int sequence = _shownSequence;
        string? movie = null;
        try
        {
            movie = await Task.Run(() => LivePhoto.FindPairedMovie(path));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            movie = null;
        }
        if (generation != _liveProbeGeneration || sequence != _shownSequence || sequence != _sequence || _playing)
        {
            return;
        }
        _liveMoviePath = movie;
        UpdateImageTools();
    }

    /// <summary>
    /// Left click / Space: toggles playback of the selected effect. The button label keeps
    /// showing the selected mode; only its leading icon indicates playing / stopped.
    /// Live Off does nothing: Space / the button never start playback in that mode.
    /// </summary>
    private void ToggleLivePhotoPlayback()
    {
        if (_liveMoviePath is null || _editing || _editorStarting || _liveMode == LivePhotoMode.Off)
        {
            return;
        }
        if (_livePlaying)
        {
            StopLivePhotoPlayback();
        }
        else
        {
            StartLiveEffect();
        }
    }

    private void LiveButton_Click(object sender, RoutedEventArgs e) => ToggleLivePhotoPlayback();

    /// <summary>Right-click menu: switches the effect (or Live Off) for the current Live Photo.</summary>
    private void LiveModeItem_Click(object sender, RoutedEventArgs e)
    {
        if (ReferenceEquals(sender, LiveModeOffItem))
        {
            _liveMode = LivePhotoMode.Off;
            StopLivePhotoPlayback(refresh: false);
            UpdateImageTools();
            return;
        }
        _liveMode = ReferenceEquals(sender, LiveModeLoopItem) ? LivePhotoMode.Loop
            : ReferenceEquals(sender, LiveModeBounceItem) ? LivePhotoMode.Bounce
            : ReferenceEquals(sender, LiveModeLongItem) ? LivePhotoMode.LongExposure
            : LivePhotoMode.Live;
        if (_liveMoviePath is null)
        {
            UpdateImageTools();
            return;
        }
        StopLivePhotoPlayback(refresh: false);
        StartLiveEffect();
    }

    private void StartLiveEffect()
    {
        if (_liveMoviePath is not { } movie || _editing || _editorStarting)
        {
            return;
        }
        if (_liveMode == LivePhotoMode.Off || !Viewer.HasPresentedImage || _animation != null)
        {
            return;
        }
        if (_liveMode == LivePhotoMode.LongExposure)
        {
            StartLongExposure(movie);
            return;
        }
        if (_liveMode == LivePhotoMode.Bounce)
        {
            StartBounce(movie);
            return;
        }
        Viewer.StopLivePhoto();
        _liveExposureGeneration++;
        LivePhotoPlayMode playMode = _liveMode switch
        {
            LivePhotoMode.Loop => LivePhotoPlayMode.Loop,
            LivePhotoMode.Bounce => LivePhotoPlayMode.Bounce,
            _ => LivePhotoPlayMode.Once,
        };
        if (Viewer.PlayLivePhoto(movie, _liveMuted, playMode))
        {
            _livePlaying = true;
            UpdateImageTools();
        }
        else
        {
            _livePlaying = false;
            UpdateImageTools();
            ShowHint("无法播放 Live 视频");
        }
    }

    private async void StartLongExposure(string movie)
    {
        int generation = ++_liveExposureGeneration;
        _livePlaying = true;
        Viewer.StopLivePhoto();
        if (_liveExposurePixels is null || !string.Equals(_liveExposurePath, movie, StringComparison.OrdinalIgnoreCase))
        {
            UpdateImageTools();
            ShowHint("正在生成 Long Exposure…");
            LivePhoto.LongExposureResult? result = null;
            try
            {
                result = await Task.Run(() => LivePhoto.RenderLongExposureAsync(movie));
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                result = null;
            }
            if (generation != _liveExposureGeneration || _liveMoviePath is null ||
                !string.Equals(_liveMoviePath, movie, StringComparison.OrdinalIgnoreCase) ||
                !_livePlaying || _liveMode != LivePhotoMode.LongExposure)
            {
                return;
            }
            if (result is not { } rendered)
            {
                _livePlaying = false;
                UpdateImageTools();
                ShowHint("无法生成 Long Exposure 效果");
                return;
            }
            _liveExposurePath = movie;
            _liveExposurePixels = rendered.Pixels;
            _liveExposureWidth = rendered.Width;
            _liveExposureHeight = rendered.Height;
        }
        if (!Viewer.ShowLiveStill(_liveExposurePixels, _liveExposureWidth, _liveExposureHeight))
        {
            _livePlaying = false;
            UpdateImageTools();
            ShowHint("无法显示 Long Exposure 效果");
            return;
        }
        UpdateImageTools();
    }

    /// <summary>
    /// Bounce: plays a forward + reverse MP4 rendered from the paired movie as ordinary
    /// native-rate playback (smooth, no seek stepping); renders it on first use and falls
    /// back to the viewer's seek-during-reverse bounce when rendering is not possible.
    /// </summary>
    private async void StartBounce(string movie)
    {
        int generation = ++_liveExposureGeneration;
        _livePlaying = true;
        Viewer.StopLivePhoto();
        string bouncePath = string.Empty;
        bool cached = false;
        try
        {
            var info = new FileInfo(movie);
            if (info.Exists)
            {
                string folder = Path.Combine(AppSettings.DataDirectory, "LiveBounce");
                string name = Path.GetFileNameWithoutExtension(movie) + "-" +
                    info.Length.ToString("x") + "-" + info.LastWriteTimeUtc.Ticks.ToString("x") + ".bounce.mp4";
                bouncePath = Path.Combine(folder, name);
                cached = File.Exists(bouncePath) && new FileInfo(bouncePath).Length > 0;
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
        {
            cached = false;
        }
        if (!cached)
        {
            UpdateImageTools();
            ShowHint("正在生成 Bounce…");
            bool ok = false;
            try
            {
                ok = await Task.Run(() => LivePhoto.RenderBounceAsync(movie, bouncePath));
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                ok = false;
            }
            if (generation != _liveExposureGeneration || _liveMoviePath is null ||
                !string.Equals(_liveMoviePath, movie, StringComparison.OrdinalIgnoreCase) ||
                !_livePlaying || _liveMode != LivePhotoMode.Bounce)
            {
                return;
            }
            if (!ok)
            {
                // Rendering failed: fall back to pause + frame-by-frame reverse stepping.
                if (Viewer.PlayLivePhoto(movie, true, LivePhotoPlayMode.Bounce))
                {
                    _livePlaying = true;
                    UpdateImageTools();
                }
                else
                {
                    _livePlaying = false;
                    UpdateImageTools();
                    ShowHint("无法播放 Live 视频");
                }
                return;
            }
        }
        if (generation != _liveExposureGeneration || _liveMoviePath is null ||
            !string.Equals(_liveMoviePath, movie, StringComparison.OrdinalIgnoreCase) ||
            !_livePlaying || _liveMode != LivePhotoMode.Bounce)
        {
            return;
        }
        if (Viewer.PlayLivePhoto(bouncePath, true, LivePhotoPlayMode.BounceLoop))
        {
            _livePlaying = true;
            UpdateImageTools();
        }
        else
        {
            _livePlaying = false;
            UpdateImageTools();
            ShowHint("无法播放 Live 视频");
        }
    }

    private void StopLivePhotoPlayback(bool refresh = true)
    {
        _liveExposureGeneration++;
        bool wasPlaying = _livePlaying;
        _livePlaying = false;
        Viewer.StopLivePhoto();
        if (wasPlaying && refresh)
        {
            UpdateImageTools();
        }
    }

    private void ToggleLivePhotoMuted()
    {
        _liveMuted = !_liveMuted;
        Viewer.SetLiveMuted(_liveMuted);
        AppConfig.Browse.LivePhotoMuted = _liveMuted;
        if (!AppConfig.TrySave(out string? error))
        {
            ShowHint($"设置保存失败：{error}");
        }
        UpdateImageTools();
    }

    private void OnLivePlaybackEnded()
    {
        if (!_livePlaying)
        {
            return;
        }
        _livePlaying = false;
        UpdateImageTools();
    }

    private void OnLivePlaybackFailed(string message)
    {
        Debug.WriteLine($"[LivePhoto] playback failed: {message}");
        _liveExposureGeneration++;
        bool wasPlaying = _livePlaying;
        _livePlaying = false;
        if (wasPlaying)
        {
            UpdateImageTools();
        }
        ShowHint("无法播放 Live 视频（可能需要安装 HEVC 视频扩展）");
    }

    private void UpdateLiveModeChecks()
    {
        LiveModeLiveItem.IsChecked = _liveMode == LivePhotoMode.Live;
        LiveModeLoopItem.IsChecked = _liveMode == LivePhotoMode.Loop;
        LiveModeBounceItem.IsChecked = _liveMode == LivePhotoMode.Bounce;
        LiveModeLongItem.IsChecked = _liveMode == LivePhotoMode.LongExposure;
        LiveModeOffItem.IsChecked = _liveMode == LivePhotoMode.Off;
    }

    /// <summary>Loop / Bounce / Long Exposure show SDR only; restores the user's HDR setting afterwards.</summary>
    private void SyncLiveSdrOverride()
    {
        bool force = _livePlaying &&
            _liveMode is LivePhotoMode.Loop or LivePhotoMode.Bounce or LivePhotoMode.LongExposure;
        if (force == _liveForcesSdr)
        {
            return;
        }
        _liveForcesSdr = force;
        if (force)
        {
            _hdrBeforeLive = Viewer.HdrOutputEnabled;
            Viewer.HdrOutputEnabled = false;
        }
        else
        {
            Viewer.HdrOutputEnabled = _hdrBeforeLive;
        }
    }

    private void LiveMuteButton_Click(object sender, RoutedEventArgs e) => ToggleLivePhotoMuted();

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
        if (sequence != _shownSequence || sequence != _sequence || _playing || sizes.Count < 2)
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
            if (sequence != _shownSequence || sequence != _sequence || status != NativeStatus.Ok || image is null)
            {
                return;
            }
            NativeImageInfo info = image.Info;
            Viewer.BeginImage(info.SourceWidth, info.SourceHeight, restoreLock: true);
            Viewer.SetPreview(image);
            ResolutionText.Text = $"{info.SourceWidth} × {info.SourceHeight}";
            IcoSizeText.Text = $"{item.Width} × {item.Height}";
            UpdateImageTools();
        }
    }

    // ---- SVG re-rasterisation ---------------------------------------------------------

    private void AdvanceViewSequence()
    {
        CancelPictureDrag();
        Viewer.EndHoldZoom();
        _vectorRequest?.Cancel();
        _sequence++;
    }

    private async void OnVectorRasterWanted(object? sender, VectorRasterRequest request)
    {
        if (_editing)
        {
            return;
        }
        string? path = _currentPath;
        int sequence = _shownSequence;
        _vectorRequest?.Cancel();
        if (path is null || _playing || _closing || sequence != _sequence)
        {
            return;
        }
        using var cancel = new DecodeCancellation();
        _vectorRequest = cancel;
        int page = _pageLabel is null ? -1 : _ddsIndex;
        int status;
        NativeImage? image;
        try
        {
            (status, image) = await Task.Run(() =>
            {
                int s = NativeImage.DecodeEx(path, 0, 0, page, (float)request.Scale, request.Region, cancel, out NativeImage? i);
                return (s, i);
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return;
        }
        finally
        {
            if (ReferenceEquals(_vectorRequest, cancel)) _vectorRequest = null;
        }
        using (image)
        {
            if (cancel.IsCancelled || _closing || sequence != _shownSequence || status != NativeStatus.Ok || image is null)
            {
                return;  // superseded by a newer zoom / picture
            }
            Viewer.SetVectorDetail(image, request.Region, request.Scale, request.Generation);
        }
    }

    private void OnRootPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        var kind = e.GetCurrentPoint(RootGrid).Properties.PointerUpdateKind;
        if (kind is PointerUpdateKind.XButton1Pressed or PointerUpdateKind.XButton2Pressed)
        {
            bool forward = kind == PointerUpdateKind.XButton2Pressed;
            if (NavigateSideButton(forward)) e.Handled = true;
            else if (!e.Handled && _viewerMode && !_menuOpen)
            {
                // The canvas handles its own bindings (including zoom at the pointer).
                var action = Viewer.Bindings.Mouse[forward ? 3 : 2];
                if (action != ViewAction.None)
                {
                    RunViewAction(action);
                    e.Handled = true;
                }
            }
            return;
        }
        if (_tree?.IsAutoScrollLatched == true)
        {
            _tree.StopAutoScroll();
            e.Handled = true;
        }
    }

    private void OnRootPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        if (_tree?.IsAutoScrollLatched == true)
        {
            _tree.StopAutoScroll();
            e.Handled = true;
        }
    }

    // ================================================================== floating liquid glass proximity

    private void OnTitleBarPointerActivity(object sender, PointerRoutedEventArgs e)
    {
        if (_viewerMode)
        {
            Point zero = new(0, 0);
            TreeGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
            InfoGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
        }
    }

    private void OnContentPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (_editing || Viewer.HoldingZoom)
        {
            return;  // Phase 5: no floating controls / filmstrip while editing
        }
        Point p = e.GetCurrentPoint(ContentHost).Position;
        // RootGrid covers both the picture and the floating bars in alternate modes.
        if (_displayMode == 0) UpdateFilmstripProximity(p);
        // Cancel top-corner magnetic capture near the title bar boundary so heading up to
        // click "返回" / "编辑" / "设置" never pulls the floating tree button under the cursor.
        bool allowTopMagnet = p.Y >= 12.0;
        if (_viewerMode)
        {
            TreeGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true, allowMagnet: allowTopMagnet);
            PrevGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true);
            NextGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true);
            InfoGlassButton.UpdateProximity(p, ContentHost, pointerInsideHost: true, allowMagnet: allowTopMagnet);
        }
    }

    private void OnContentPointerExited(object sender, PointerRoutedEventArgs e)
    {
        Point zero = new(0, 0);
        if (_displayMode == 0) LeaveFilmstripZone();
        if (_viewerMode)
        {
            TreeGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
            PrevGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
            NextGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
            InfoGlassButton.UpdateProximity(zero, ContentHost, pointerInsideHost: false);
        }
    }

    private bool UseFloatingGpuBackdrop => _viewerMode && Viewer.IsGpuRendering && _turnAnimation == null;

    private void UpdateFloatingBackdropMode()
    {
        UpdateZoomMap();
        // The compositor rotates the entire swap chain, including any baked-in glass.
        // Use the stationary XAML backdrops until the surface reaches its final angle.
        bool useGpu = UseFloatingGpuBackdrop;
        if (_turnAnimation != null && _viewerMode && Viewer.IsGpuRendering)
        {
            Viewer.SetFrostedCircles([], renderImmediately: false);
            Viewer.SetFrostedPanels([], renderImmediately: true);
        }
        TreeGlassButton.UseGpuBackdrop = useGpu;
        InfoGlassButton.UseGpuBackdrop = useGpu;
        PrevGlassButton.UseGpuBackdrop = useGpu;
        NextGlassButton.UseGpuBackdrop = useGpu;
        if (_tree is not null)
        {
            _tree.UseGpuBackdrop = useGpu;
        }
        if (_info is not null)
        {
            _info.UseGpuBackdrop = useGpu;
        }
        if (_filmstrip is not null)
        {
            _filmstrip.UseGpuBackdrop = useGpu;
        }
        ApplyFrostedStyle(renderImmediately: false);
        if (useGpu)
        {
            SyncFrostedCircles(renderImmediately: false);
            SyncFrostedPanels(renderImmediately: false);
        }
    }

    private void ApplyFrostedStyle(bool renderImmediately)
    {
        double btnOp = AppConfig.Browse.ButtonGlassOpacity;
        double btnBr = AppConfig.Browse.ButtonGlassBrightness;
        double panelOp = AppConfig.Browse.PanelGlassOpacity;
        double panelBr = AppConfig.Browse.PanelGlassBrightness;
        TreeGlassButton.FallbackOpacity = btnOp;
        TreeGlassButton.FallbackBrightness = btnBr;
        InfoGlassButton.FallbackOpacity = btnOp;
        InfoGlassButton.FallbackBrightness = btnBr;
        PrevGlassButton.FallbackOpacity = btnOp;
        PrevGlassButton.FallbackBrightness = btnBr;
        NextGlassButton.FallbackOpacity = btnOp;
        NextGlassButton.FallbackBrightness = btnBr;
        if (_tree is not null)
        {
            _tree.FallbackOpacity = panelOp;
            _tree.FallbackBrightness = panelBr;
        }
        if (_info is not null)
        {
            _info.FallbackOpacity = panelOp;
            _info.FallbackBrightness = panelBr;
        }
        if (_filmstrip is not null)
        {
            _filmstrip.FallbackOpacity = panelOp;
            _filmstrip.FallbackBrightness = panelBr;
        }
        if (_viewerMode && Viewer.IsGpuRendering)
        {
            Viewer.SetFrostedStyle(AppConfig.Browse.ToFrostedStyle(), renderImmediately);
        }
    }

    private void SyncFrostedCircles(bool renderImmediately)
    {
        if (!UseFloatingGpuBackdrop)
        {
            return;
        }
        (float sx, float sy) = Viewer.CompositionScale;
        UIElement target = Viewer.SwapChainPanelElement;
        // Phase 4: one fixed slot per button; a hidden / suppressed / faded-out button sends
        // radius 0 and opacity 0, so no frosted disc can linger behind a drawer or the filmstrip.
        Span<NativeFrostedCircle> circles = stackalloc NativeFrostedCircle[4];
        circles[0] = TreeGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c0) ? c0 : default;
        circles[1] = InfoGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c1) ? c1 : default;
        circles[2] = PrevGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c2) ? c2 : default;
        circles[3] = NextGlassButton.TryGetCircleIn(target, sx, sy, out NativeFrostedCircle c3) ? c3 : default;
        Viewer.SetFrostedCircles(circles, renderImmediately);
    }

    private void SyncFrostedPanels(bool renderImmediately)
    {
        if (!UseFloatingGpuBackdrop)
        {
            return;
        }
        (float sx, float sy) = Viewer.CompositionScale;
        UIElement target = Viewer.SwapChainPanelElement;
        Span<NativeFrostedPanel> panels = stackalloc NativeFrostedPanel[3];
        panels[0] = _tree is not null && _tree.TryGetFrostedPanelIn(target, sx, sy, out NativeFrostedPanel p0) ? p0 : default;
        panels[1] = _info is not null && _info.TryGetFrostedPanelIn(target, sx, sy, out NativeFrostedPanel p1) ? p1 : default;
        panels[2] = _filmstrip is not null && _filmstrip.TryGetFrostedPanelIn(target, sx, sy, out NativeFrostedPanel p2) ? p2 : default;
        Viewer.SetFrostedPanels(panels, renderImmediately);
    }

    private void PrevButton_Click(object? sender, EventArgs e) => Navigate(NavCommand.Previous, isRepeat: false);

    private void NextButton_Click(object? sender, EventArgs e) => Navigate(NavCommand.Next, isRepeat: false);

    private void TreeGlassButton_Click(object? sender, EventArgs e) => ToggleTree();

    private void InfoGlassButton_Click(object? sender, EventArgs e) => SetInfoOpen(!_infoOpen);

    // ================================================================== settings (Phase 2 cache, Phase 4 unified)

    private CancellationTokenSource? _updateLifetime;

    private async void ScheduleUpdateCheck()
    {
        _updateLifetime?.Cancel();
        if (_pendingInstaller != null) return;
        ReleaseLink.Visibility = Visibility.Collapsed;
        if (!AppConfig.Browse.CheckForUpdates || _closing) return;
        using var lifetime = new CancellationTokenSource();
        _updateLifetime = lifetime;
        try
        {
            // Delay networking until after first paint and initial prefetch.
            await Task.Delay(TimeSpan.FromSeconds(15), lifetime.Token);
            while (!lifetime.IsCancellationRequested)
            {
                TimeSpan delay = ReleaseUpdates.RetryDelay;
                try
                {
                    var result = await Task.Run(() => ReleaseUpdates.AutomaticAsync(lifetime.Token), lifetime.Token);
                    if (lifetime.IsCancellationRequested || _closing) return;
                    delay = result.Delay;
                    if (result.Notification is { } latest)
                    {
                        ReleaseLink.Content = $"新版 {latest.Version}";
                        ReleaseLink.NavigateUri = null;
                        ReleaseLink.Visibility = Visibility.Visible;
                    }
                    else ReleaseLink.Visibility = Visibility.Collapsed;
                }
                catch (Exception) when (!lifetime.IsCancellationRequested)
                {
                    // A network failure or another instance holding the gate must not stop future checks.
                }
                await Task.Delay(delay, lifetime.Token);
            }
        }
        catch (Exception)
        {
            // No startup dialog for offline sessions, cancellation or another window checking.
        }
        finally
        {
            if (_updateLifetime == lifetime) _updateLifetime = null;
        }
    }

    private void CacheSettingsButton_Click(object sender, RoutedEventArgs e) => _ = ShowSettingsAsync();

    private async Task ShowSettingsAsync()
    {
        if (AnyDialogOpen || _editing || RootGrid.XamlRoot is null)
        {
            return;
        }
        CancelFolderStep();
        _settingsOpen = true;
        HideFilmstrip();
        UpdateGlassSuppression();
        try
        {
            ReleaseHeldKey();
            bool windowMode = AppConfig.RefreshWindowMode();
            SettingsResult? updated = await SettingsDialog.ShowAsync(this, RootGrid.RequestedTheme, AppConfig,
                _cache, DispatcherQueue, ApplyZoomMapStyle);
            if (updated is null)
            {
                return;
            }
            if (updated.Browse.AllowSmbDelete && (!AppConfig.Browse.AllowSmbDelete ||
                updated.Browse.QuickSmbDelete && !AppConfig.Browse.QuickSmbDelete) &&
                !await ConfirmSmbAsync("允许直接删除网络文件？",
                    updated.Browse.QuickSmbDelete ? "单图按一次 Delete 即删除，不再确认。此设置适用于所有 SMB 共享。" :
                    "此设置适用于所有 SMB 共享，每次删除前都会确认。", "确认开启"))
            {
                updated.Browse.AllowSmbDelete = AppConfig.Browse.AllowSmbDelete;
                updated.Browse.QuickSmbDelete = AppConfig.Browse.QuickSmbDelete;
            }
            bool displayChanged = AppConfig.Browse.WindowDisplay != updated.Browse.WindowDisplay;
            bool scrollChanged = AppConfig.Browse.Wheel != updated.Browse.Wheel || AppConfig.Browse.AutoWidth != updated.Browse.AutoWidth;
            if (AppConfig.Browse.FolderBrowse != updated.Browse.FolderBrowse) CancelFolderStep(resetStart: true);
            AppConfig.Cache = updated.Cache;
            AppConfig.Browse = updated.Browse;
            if (displayChanged && _galleryReturn != null)
                _galleryReturn = _galleryReturn with { Display = 0 };
            AppConfig.Viewer.TransparencyBackground = updated.TransparencyBackground;
            AppConfig.ThumbnailCache = updated.ThumbnailCache;  // Phase 6 (decision Q23)
            if (!AppConfig.TrySave(out string? error))
            {
                AppConfig.Browse.SingleInstance = windowMode;
                AppConfig.Browse.AllowSmbDelete = AppConfig.Browse.QuickSmbDelete = false;
                ShowHint($"设置保存失败：{error}");
            }
            ScheduleUpdateCheck();
            // Everything applies at once, no restart.
            SyncSingleInstanceHost();
            _cache?.Configure(updated.Cache.ToSnapshot());
            ApplyAppearance();
            ApplyFrostedStyle(renderImmediately: true);
            Viewer.CanvasBackground = updated.TransparencyBackground;
            ApplyWheel();
            if (_viewerMode && !_editing)
            {
                if (displayChanged) SetDisplay(updated.Browse.WindowDisplay);
                if (scrollChanged && Viewer.WheelScroll && Viewer.AutoWidth && Viewer.SourceHeight > Viewer.SourceWidth * 1.55)
                    Viewer.FitWidth();
            }
            ApplyFilmstripSettings();
            UpdateZoomMap();
            UpdateImageTools();
            ConfigureThumbnailCache();
            if (_viewerMode && _shownIsEmbeddedPreview && AppConfig.Browse.RawAutoRefine)
            {
                RestartDwellTimer();
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            ShowHint("无法加载 Yaiv.Native.dll");
        }
        finally
        {
            _settingsOpen = false;
            ApplyZoomMapStyle(AppConfig.Browse.ShowZoomMap, AppConfig.Browse.ZoomMapOpacity);
            WarmFolder(1);
            if (_updateAfterSettings)
            {
                _updateAfterSettings = false;
                DispatcherQueue.TryEnqueue(RequestUpdate);
            }
            UpdateGlassSuppression();
            if (_viewerMode)
            {
                Viewer.Focus(FocusState.Programmatic);
            }
            else if (_galleryMode)
            {
                _gallery?.Focus(FocusState.Programmatic);
            }
        }
    }

    private void ShowHint(string text)
    {
        UpdateToastOffsets();  // stacks above the undo toast / filmstrip card when they are up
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
            if (!extension.Contains('.')) picker.FileTypeFilter.Add("." + extension);
        }
        // The picker filters on the last suffix. The decoder still checks the full name.
        if (extensions.Contains("fits.gz")) picker.FileTypeFilter.Add(".gz");
        foreach (var ext in ArchiveBook.Extensions) if (ext != ".tar.gz") picker.FileTypeFilter.Add(ext);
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
        // Only files / folders from outside the app light the glow. The gallery's own photo drags
        // (to the docked folder tree) and drags while editing (the drop is ignored) are refused.
        if (_editing || _editorStarting || _outgoingPicture != null || GalleryDragContext.Matches(e.DataView) ||
            !e.DataView.Contains(StandardDataFormats.StorageItems))
        {
            SetDropFeedback(false);
            e.AcceptedOperation = DataPackageOperation.None;  // Phase 6: our own drag (only the tree accepts it)
            return;
        }
        e.AcceptedOperation = DataPackageOperation.Copy;
        e.DragUIOverride.Caption = "打开";
        e.DragUIOverride.IsCaptionVisible = true;
        SetDropFeedback(true);
    }

    /// <summary>
    /// Phase 7C: one window-wide drop hint for every page (welcome, gallery, viewer) — the organic
    /// blue-violet inner glow of <see cref="DropGlowOverlay"/> fades in on DragOver and out on
    /// DragLeave / Drop; while idle it is collapsed with no per-frame work.
    /// </summary>
    private void SetDropFeedback(bool active)
    {
        if (active)
        {
            DropGlow.Show();
        }
        else
        {
            DropGlow.Hide();
        }
    }

    private async void OnDrop(object sender, DragEventArgs e)
    {
        SetDropFeedback(false);
        if (_editing || _editorStarting || _outgoingPicture != null || GalleryDragContext.Matches(e.DataView) ||
            !e.DataView.Contains(StandardDataFormats.StorageItems))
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

    // ================================================================== Phase 4: glass avoidance

    /// <summary>
    /// Floating buttons covered by the folder tree (left), the info drawer (right), the
    /// filmstrip (small windows) or a modal dialog fade out; their frosted circles go with them.
    /// </summary>
    private void UpdateGlassSuppression()
    {
        UpdateOverlayBounds();
        bool modal = _settingsOpen || _deleteDialogOpen || _editing || Viewer.HoldingZoom;
        double height = ContentHost.ActualHeight;
        double stripTop = _filmstrip?.IsShown == true
            ? height - FilmstripHost.Margin.Bottom - FilmstripBar.TotalHeight
            : double.PositiveInfinity;
        const double TopButtonsBottom = 12.0 + 42.0 + 8.0;
        double middleButtonsBottom = height * 0.5 + 24.0 + 10.0;
        bool floating = _displayMode != 0;
        bool title = floating && AppTitleBar.Visibility == Visibility.Visible;
        bool bottom = floating && StatusBar.Visibility == Visibility.Visible;
        bool shortPicture = floating && height < 200;
        bool hideTop = title || (shortPicture && bottom);
        bool hideMiddle = shortPicture || (floating && CanvasWidth < 210);
        TreeGlassButton.Suppressed = hideTop || modal || _treeOpen || (_tree?.IsVisuallyActive == true) || TopButtonsBottom > stripTop;
        InfoGlassButton.Suppressed = hideTop || modal || _infoOpen || (_info?.IsVisuallyActive == true) || TopButtonsBottom > stripTop;
        PrevGlassButton.Suppressed = hideMiddle || modal || _treeOpen || _tree?.IsVisuallyActive == true || middleButtonsBottom > stripTop;
        NextGlassButton.Suppressed = hideMiddle || modal || _infoOpen || _info?.IsVisuallyActive == true || middleButtonsBottom > stripTop;
        SyncFrostedCircles(renderImmediately: false);
        SyncFrostedPanels(renderImmediately: false);
    }


    // ================================================================== Phase 5: secondary editor

    private void EditButton_Click(object sender, RoutedEventArgs e) => _ = EnterEditorAsync();

    private EditorOverlay EnsureEditor()
    {
        if (_editor is not null)
        {
            return _editor;
        }
        _editor = new EditorOverlay
        {
            HintRequested = ShowHint,
            DimChanged = active => ModalScrim.Opacity = active ? 1.0 : 0.0,
            WindowHandleProvider = () => WindowNative.GetWindowHandle(this),
        };
        _editor.Exited += OnEditorExited;
        EditorHost.Children.Add(_editor);
        return _editor;
    }

    /// <summary>
    /// "E" / the status bar pencil: decodes the current picture at full resolution (HDR kept as
    /// RGBA16F; an animation contributes its current frame) and opens the editor over the viewer.
    /// </summary>
    private async Task EnterEditorAsync()
    {
        if (_editing || _editorStarting || !_viewerMode || AnyDialogOpen || _restoreInProgress)
        {
            return;
        }
        string? path = _currentPath;
        if (path is null || !Viewer.HasPresentedImage)
        {
            ShowHint("当前没有可编辑的图片");
            return;
        }
        if (!IsShownFile(path, _sequence))
        {
            return; // Keep the more specific file-change warning.
        }
        if (_shownIsDocumentPreview)
        {
            ShowHint(string.Equals(Path.GetExtension(_currentPath), ".ai", StringComparison.OrdinalIgnoreCase)
                ? "当前仅有低分辨率内嵌预览，无法编辑。" : "当前显示的是内嵌预览图。请在 Photoshop 中启用「最大兼容性」后另存再编辑。");
            return;
        }
        bool animated = _shownAnimated;
        int sequence = _sequence;
        NativeImage? source = _animation?.RenderFrame();
        if (_animation is not null && source is null)
        {
            ShowHint("暂时无法读取动图当前帧，请重试");
            return;
        }
        CancelFolderStep();
        _editorStarting = true;
        ReleaseHeldKey();
        CancelPendingDeleteDoubleTap();
        HideFilmstrip();
        StopLivePhotoPlayback();
        SetInfoOpen(false);
        SetTreeOpen(false);
        int status = NativeStatus.Failed;
        try
        {
            if (animated)
            {
                StopAnimationPlayback();
                ShowHint("动图将以当前帧进入编辑");
            }
            else
            {
                ShowHint("正在准备编辑…");
            }
            if (_ddsCurrent is not null)
            {
                source = await GetDdsSourceAsync(path);
                status = source is null ? NativeStatus.Failed : NativeStatus.Ok;
            }
            else if (source is not null)
            {
                status = NativeStatus.Ok;
            }
            else
            {
                NativeDecodeFlags flags = ImageIsAstronomical && _fitsLinear ? NativeDecodeFlags.FitsLinear : NativeDecodeFlags.None;
                (status, source) = await Task.Run(() =>
                {
                    int st = NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, 0, 0, null, out NativeImage? img,
                                                preferEmbeddedPreview: false, decodeFlags: flags);
                    return (st, img);
                });
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
        {
            status = ImageLoader.NativeLibraryMissingStatus;
        }
        finally
        {
            _editorStarting = false;
        }
        if (status != NativeStatus.Ok || source is null || !IsShownFile(path, sequence))
        {
            source?.Dispose();
            if (status != NativeStatus.Ok)
            {
                ShowHint($"无法进入编辑：{DescribeStatus(status)}");
            }
            return;
        }
        try
        {
            BeginEditing(path, source, animated);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            source.Dispose();
            ShowHint("当前 Yaiv.Native.dll 不支持编辑，请重新编译原生模块");
        }
    }

    private void BeginEditing(string path, NativeImage source, bool animated)
    {
        SetDisplay(0);
        LayoutTurn(0, false);
        _editing = true;
        Viewer.LockView(false);
        UpdateViewLockButton();
        CancelLuminance();
        Viewer.SetAstroGrid(false);
        SyncAstroGridPrefetch();
        // Nothing from the browsing pipeline may draw into the viewer while editing.
        AdvanceViewSequence();
        _awaitIndex = -1;
        _awaitFullIndex = -1;
        UnhookPump();
        _loader.CancelFull();
        _dwellTimer.Stop();
        _fitsCancel?.Cancel();
        Viewer.WheelNavigates = Viewer.WheelScroll = false;
        Viewer.EnlargeSmall = false;
        Viewer.Bindings = new ViewerBindings();
        StatusBar.Visibility = Visibility.Collapsed;
        TitleLeftButtons.Visibility = Visibility.Collapsed;
        UpdateTitleBarInsets();
        TreeGlassButton.Visibility = Visibility.Collapsed;
        InfoGlassButton.Visibility = Visibility.Collapsed;
        PrevGlassButton.Visibility = Visibility.Collapsed;
        NextGlassButton.Visibility = Visibility.Collapsed;
        UpdateGlassSuppression();
        EditorOverlay editor = EnsureEditor();
        EditorHost.Visibility = Visibility.Visible;
        editor.Begin(Viewer, source, path, animated, CurrentTurns);
        UpdateTitle(path);
    }

    private async void OnEditorExited(object? sender, EditorExit exit)
    {
        _editing = false;
        SyncAstroGridPrefetch();
        EditorHost.Visibility = Visibility.Collapsed;
        Viewer.Margin = new Thickness(0);
        ApplyWheel();
        StatusBar.Visibility = _viewerMode ? Visibility.Visible : Visibility.Collapsed;
        TitleLeftButtons.Visibility = Visibility.Visible;
        EditButton.Visibility = _viewerMode ? Visibility.Visible : Visibility.Collapsed;
        UpdateBackButton();
        UpdateTitleBarInsets();
        if (_viewerMode)
        {
            TreeGlassButton.Visibility = Visibility.Visible;
            InfoGlassButton.Visibility = Visibility.Visible;
            PrevGlassButton.Visibility = Visibility.Visible;
            NextGlassButton.Visibility = Visibility.Visible;
        }
        UpdateGlassSuppression();
        string? exported = exit.Path;
        if (exported is not null)
        {
            _galleryThumbs?.Remove(exported);
            _thumbnails?.Remove(exported);
        }
        switch (exit.Kind)
        {
            case EditorExitKind.Overwritten:
                if (_currentPath is not null) _turns.Remove(_currentPath);
                // The file changed on disk: forget every cached rendition of it.
                _cache?.Clear();
                ReloadCurrentAfterEdit();
                ShowHint("已保存");
                break;
            case EditorExitKind.Exported when exported is not null:
                if (IsInCurrentFolder(exported))
                {
                    await RefreshListAfterExportAsync();
                    ReloadCurrentAfterEdit();
                    ShowHint($"已导出至 {Path.GetFileName(exported)}");
                }
                else
                {
                    ReloadCurrentAfterEdit();
                    ShowHint($"已导出至 {exported}");
                }
                break;
            default:
                ReloadCurrentAfterEdit();
                break;
        }
        if (_viewerMode)
        {
            Viewer.Focus(FocusState.Programmatic);
        }
    }

    private bool IsInCurrentFolder(string path)
    {
        string? folder = _list?.Directory ?? (_currentPath is null ? null : Path.GetDirectoryName(_currentPath));
        string? target = Path.GetDirectoryName(path);
        return folder is not null && target is not null &&
               string.Equals(Path.GetFullPath(folder).TrimEnd('\\', '/'), Path.GetFullPath(target).TrimEnd('\\', '/'),
                             StringComparison.OrdinalIgnoreCase);
    }

    /// <summary>Shows the current picture again (from the cache when it still has it).</summary>
    private void ReloadCurrentAfterEdit()
    {
        if (!_viewerMode)
        {
            return;
        }
        AdvanceViewSequence();
        _shownSequence = -1;
        _shownIndex = -1;
        _fullRequestedSequence = -1;
        if (_list is not null && _currentIndex >= 0)
        {
            ShowIndex(_currentIndex);
        }
        else if (_currentPath is not null)
        {
            RequestPreview(_currentPath, _currentIndex);
        }
    }

    /// <summary>An export landed next to the picture: rescan the folder, keep the selection.</summary>
    private async Task RefreshListAfterExportAsync()
    {
        string? current = _currentPath;
        if (current is null || _list is null)
        {
            return;
        }
        var list = new NativeImageList();
        int status;
        try
        {
            list.SetSort(AppConfig.Browse.SortKey, AppConfig.Browse.SortDescending);
            status = await Task.Run(() => list.Open(current));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            list.Dispose();
            return;
        }
        if (status != NativeStatus.Ok || _editing || !string.Equals(current, _currentPath, StringComparison.Ordinal))
        {
            list.Dispose();
            return;
        }
        _list?.Dispose();
        _list = list;
        InvalidateRescannedThumbnails();
        _cache?.SyncList(list);
        _currentIndex = list.CurrentIndex;
        UpdateIndexText(_currentIndex);
        RefreshFilmstripSource();
    }

    // ================================================================== Phase 4: folder tree

    private void ToggleTree() => SetTreeOpen(!_treeOpen);

    private void SetTreeOpen(bool open, bool fromEdge = false)
    {
        if (open == _treeOpen)
        {
            return;
        }
        if (open) PrepareDrawer(right: false);
        if (open && _tree is null)
        {
            _tree = new FolderTreePanel
            {
                UseGpuBackdrop = UseFloatingGpuBackdrop,
                FallbackOpacity = AppConfig.Browse.PanelGlassOpacity,
                FallbackBrightness = AppConfig.Browse.PanelGlassBrightness,
            };
            _tree.SetSortState(AppConfig.Browse.SortKey, AppConfig.Browse.SortDescending);
            _tree.FolderInvoked += (_, folder) => _ = OpenPathAsync(folder, fromTree: true);
            _tree.PictureInvoked += OnFilmstripItemInvoked;
            _tree.SetCloseTip(ViewTip("关闭目录", ViewAction.Tree));
            _tree.CloseRequested += (_, _) => SetTreeOpen(false);
            HookTreeCommon(_tree);  // Phase 6: pinned folders + drop target
            _tree.SortChanged += (_, order) => ApplySortOrder(order.Key, order.Descending);
            _tree.VisualChanged += (_, _) =>
            {
                SyncFrostedPanels(renderImmediately: true);
                if (!_treeOpen && !_tree.IsVisuallyActive)
                {
                    UpdateGlassSuppression();
                }
            };
            TreeHost.Children.Add(_tree);
        }
        _treeOpen = open;
        _edgeTimer?.Stop();
        _tree?.SetOpen(open, fromEdge);
        RefreshTreePictures();
        if (open)
        {
            string? directory = _list?.Directory ??
                                (_currentPath is not null ? Path.GetDirectoryName(_currentPath) : null);
            _ = _tree!.RevealAsync(_book == null ? directory : Path.GetDirectoryName(_book.Original));
        }
        else if (_viewerMode)
        {
            Viewer.Focus(FocusState.Programmatic);
        }
        UpdateGlassSuppression();
    }

    /// <summary>Re-sorts the open folder in place: same picture on screen, cached frames kept.</summary>
    private void ApplySortOrder(SortKey key, bool descending)
    {
        CancelFolderStep();
        AppConfig.Browse.SortKey = key;
        AppConfig.Browse.SortDescending = descending;
        AppConfig.TrySave(out _);
        _tree?.SetSortState(key, descending);
        _dockedTree?.SetSortState(key, descending);
        GallerySettings gallerySettings = AppConfig.Gallery;
        _gallery?.SetToolbarState(key, descending, gallerySettings.GroupByFormat, gallerySettings.CombineRawJpg,
                                  gallerySettings.GalleryTileSize);
        string keyName = key switch
        {
            SortKey.ModifiedTime => "修改时间",
            SortKey.FileSize => "文件大小",
            SortKey.Format => "文件格式",
            _ => "名称",
        };
        ShowHint($"排序：{keyName}（{(descending ? "降序" : "升序")}）");
        if (_list is null)
        {
            return;
        }
        ReleaseHeldKey();
        if (_galleryMode || !_cacheListBound)
        {
            // Phase 6: the grid re-sorts its cards; the prefetch cache follows only when bound.
            try
            {
                _list.SetSort(key, descending);
                if (_cacheListBound)
                {
                    _cache?.SyncList(_list);
                }
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
            {
                ShowHint("当前 Yaiv.Native.dll 不支持排序，请重新编译原生模块");
                return;
            }
            RebuildGallery(focusPath: null, resetScroll: false);
            if (!_viewerMode)
            {
                return;
            }
        }
        try
        {
            _list.SetSort(key, descending);
            _cache?.SyncList(_list);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            ShowHint("当前 Yaiv.Native.dll 不支持排序，请重新编译原生模块");
            return;
        }
        int index = _list.CurrentIndex;
        bool wasShown = _shownIndex == _currentIndex;
        _currentIndex = index;
        _shownIndex = wasShown ? index : -1;
        if (_awaitIndex >= 0)
        {
            _awaitIndex = index;
        }
        _awaitFullIndex = -1;
        _fullRequestedSequence = -1;
        _cache?.SetCurrent(index);
        UpdateIndexText(index);
        RefreshFilmstripSource();
        WarmFolder(1);
        RestartDwellTimer();
    }

    // ================================================================== Phase 4: info drawer

    private void SetInfoOpen(bool open)
    {
        if (open == _infoOpen)
        {
            return;
        }
        if (open) PrepareDrawer(right: true);
        if (open && _info is null)
        {
            _info = new InfoDrawer
            {
                UseGpuBackdrop = UseFloatingGpuBackdrop,
                FallbackOpacity = AppConfig.Browse.PanelGlassOpacity,
                FallbackBrightness = AppConfig.Browse.PanelGlassBrightness,
            };
            _info.SetCloseTip(ViewTip("关闭", ViewAction.Info));
            _info.CloseRequested += (_, _) => SetInfoOpen(false);
            _info.VisualChanged += (_, _) =>
            {
                SyncFrostedPanels(renderImmediately: true);
                if (!_infoOpen && !_info.IsVisuallyActive)
                {
                    UpdateGlassSuppression();
                }
            };
            InfoHost.Children.Add(_info);
        }
        _infoOpen = open;
        _info?.SetOpen(open);
        if (open)
        {
            if (!_viewerMode || _currentPath is null || _infoRenderedSequence != _shownSequence ||
                _luminanceResult is null || _luminanceSequence != _shownSequence)
            {
                RefreshInfoDrawer();
            }
        }
        else
        {
            // Zero cost while closed: no retained picture, no histogram work.
            CancelLuminance();
            _infoRequest++;
            _infoImage?.Dispose();
            _infoImage = null;
            _infoImageSequence = -1;
            if (_viewerMode)
            {
                Viewer.Focus(FocusState.Programmatic);
            }
        }
        UpdateGlassSuppression();
    }

    /// <summary>Keeps a shared reference to the picture on screen while the drawer is open (histogram source).</summary>
    private void KeepInfoImage(NativeImage? image)
    {
        _infoImage?.Dispose();
        _infoImage = null;
        _infoImageSequence = -1;
        if (_infoOpen && image is not null)
        {
            _infoImage = image.Retain();
            _infoImageSequence = _shownSequence;
        }
    }

    private NativeImage? RetainInfoFrame()
    {
        if (_ddsCurrent is not null) return _ddsCurrent.Retain();
        NativeImage? image = _infoImageSequence == _shownSequence ? _infoImage?.Retain() : null;
        if (image is null && _cache is not null && _currentIndex >= 0 && _shownIndex == _currentIndex)
        {
            if (!ImageIsAstronomical && Viewer.HasFullResolution &&
                _cache.TryGet(_currentIndex, QualityTier.Full, out NativeImage? full) == NativeStatus.Ok)
            {
                image = full;
            }
            else if (_cache.TryGet(_currentIndex, QualityTier.Preview, out NativeImage? cached) == NativeStatus.Ok)
            {
                image = cached;
            }
        }
        return image ?? Viewer.RetainBaseImage();
    }

    private async void RefreshInfoDrawer()
    {
        if (_info is null || !_infoOpen)
        {
            return;
        }
        int request = ++_infoRequest;
        int targetSequence = _shownSequence;
        string? path = _currentPath;
        if (!_viewerMode || path is null || !Viewer.HasImage)
        {
            CancelLuminance(clear: true);
            _infoRenderedSequence = -1;
            _info.ShowEmpty("尚未打开图片");
            return;
        }
        if (_playing || targetSequence != _sequence)
        {
            return;  // wait for playback to stop or for the requested frame to arrive
        }

        NativeImage? image = RetainInfoFrame();
        NativeImageInfo info = image?.Info ?? default;
        string format = FormatText.Text ?? string.Empty;
        ImageMetadataInfo? known = string.Equals(_shownMetadataPath, path, StringComparison.OrdinalIgnoreCase) ? _shownMetadata : null;
        uint width = image is not null ? info.SourceWidth : (uint)Viewer.SourceWidth;
        uint height = image is not null ? info.SourceHeight : (uint)Viewer.SourceHeight;
        NativeImageFlags flags = info.Flags | (_astroImageFormat == "FITS" ? NativeImageFlags.Fits : 0) |
                                 (Viewer.ImageIsHdr ? NativeImageFlags.Hdr : 0);
        float peak = info.ContentPeakNits;
        RefreshLuminance(path, image, ImageIsAstronomical, targetSequence);
        _info.SetHistogram(null);

        InfoDrawerModel model;
        HistogramData? histogram;
        try
        {
            (model, histogram) = await Task.Run(() =>
            {
                ImageMetadataInfo metadata = known ?? ImageMetadataInfo.Read(path);
                long bytes = -1;
                DateTime? modified = null;
                try
                {
                    var fi = new FileInfo(path);
                    bytes = fi.Length;
                    modified = fi.LastWriteTime;
                }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                {
                    // deleted / locked meanwhile
                }
                HistogramData? h = null;
                try
                {
                    h = image?.ComputeHistogram();
                }
                catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
                {
                    h = null;  // stale Yaiv.Native.dll
                }
                return (new InfoDrawerModel(path, format, width, height, flags, peak, bytes, modified, metadata), h);
            });
        }
        finally
        {
            image?.Dispose();
        }
        if (request != _infoRequest || _info is null || !_infoOpen || _playing ||
            targetSequence != _shownSequence || !string.Equals(path, _currentPath, StringComparison.Ordinal))
        {
            return;
        }
        _info.ShowModel(model);
        _info.SetHistogram(histogram, histogram is null ? "无法计算直方图" : null);
        if (targetSequence == _shownSequence)
        {
            _infoRenderedSequence = targetSequence;
        }
    }

    // ================================================================== Phase 4: filmstrip

    private FilmstripBar EnsureFilmstrip()
    {
        if (_filmstrip is not null)
        {
            return _filmstrip;
        }
        _thumbnails ??= new ThumbnailCache(DispatcherQueue);
        _filmstrip = new FilmstripBar
        {
            UseGpuBackdrop = UseFloatingGpuBackdrop,
            FallbackOpacity = AppConfig.Browse.PanelGlassOpacity,
            FallbackBrightness = AppConfig.Browse.PanelGlassBrightness,
        };
        _filmstrip.Attach(_thumbnails);
        _filmstrip.ItemInvoked += (_, index) => OnFilmstripItemInvoked(index);
        _filmstrip.UserActivity += (_, _) => _filmstripHideTimer.Stop();
        _filmstrip.FrameApplied += (_, _) => SyncFrostedPanels(renderImmediately: true);
        FilmstripHost.Children.Add(_filmstrip);
        ApplyFilmstripSettings();
        UpdateFilmstripMargins();
        RefreshFilmstripSource();
        return _filmstrip;
    }

    private void ApplyFilmstripSettings()
    {
        if (_filmstrip is null)
        {
            return;
        }
        _filmstrip.MagnifyEnabled = AppConfig.Browse.DockMagnify;
        _filmstrip.MaxScale = AppConfig.Browse.DockScale;
    }

    private void RefreshFilmstripSource()
    {
        RefreshTreePictures();
        if (_filmstrip is null)
        {
            return;
        }
        NativeImageList? list = _list;
        if (list is null)
        {
            _filmstrip.SetSource(0, _ => null, -1);
            return;
        }
        _filmstrip.SetSource(list.Count, i => ReferenceEquals(list, _list) ? list.GetPath(i) : null, _currentIndex);
    }

    private void UpdateFilmstripMargins()
    {
        bool floating = _displayMode != 0;
        double left = floating ? StatusBar.Margin.Left : (_treeOpen ? TreeWidth : 0);
        double right = floating ? StatusBar.Margin.Right : (_infoOpen ? InfoWidth : 0);
        var margin = new Thickness(left + 12, 0, right + 12, 10 + (floating ? StatusBar.Height : 0));
        if (!FilmstripHost.Margin.Equals(margin)) FilmstripHost.Margin = margin;
        if (_filmstrip != null) _filmstrip.RevealDistance = floating ? 6 : 18;
        if (!CanShowDock && _filmstrip?.IsShown == true) HideFilmstrip();
    }

    private bool FilmstripAllowed => _viewerMode && _list is not null && _list.Count >= 1 && !_settingsOpen &&
                                     !_deleteDialogOpen && !_playing && !_editing;

    private void UpdateFilmstripProximity(Point p)
    {
        double height = ContentHost.ActualHeight;
        _pointerInFilmstripZone = CanShowDock && height > 0 && p.Y >= height - DockZone &&
                                  (_displayMode == 0 || !OverDrawer(p.X));
        if (_pointerInFilmstripZone && FilmstripAllowed)
        {
            _filmstripHideTimer.Stop();
            ShowFilmstrip();
        }
        else if (_filmstrip?.IsShown == true && !_filmstrip.IsPointerInside)
        {
            RestartFilmstripHideTimer();
        }
        else if (_filmstrip?.IsShown == true)
        {
            _filmstripHideTimer.Stop();
        }
    }

    private void LeaveFilmstripZone()
    {
        _pointerInFilmstripZone = false;
        if (_filmstrip?.IsShown == true && !_filmstrip.IsPointerInside) RestartFilmstripHideTimer();
    }

    private void RestartFilmstripHideTimer()
    {
        if (!_filmstripHideTimer.IsRunning)
        {
            _filmstripHideTimer.Start();
        }
    }

    private void OnFilmstripHideElapsed()
    {
        if (_filmstrip is null || !_filmstrip.IsShown)
        {
            return;
        }
        if ((_barPressed || _menuOpen || HasViewerPopup) && FilmstripAllowed)
        {
            RestartFilmstripHideTimer();
            return;
        }
        if ((_filmstrip.IsPointerInside || _pointerInFilmstripZone) && FilmstripAllowed)
        {
            return;  // hovering a magnified thumbnail or scrolling the strip keeps it up
        }
        HideFilmstrip();
    }

    private void ShowFilmstrip()
    {
        FilmstripBar strip = EnsureFilmstrip();
        if (strip.IsShown)
        {
            return;
        }
        strip.SetCurrent(_currentIndex, animate: false);
        strip.Show();
        UpdateToastOffsets();
        UpdateGlassSuppression();
    }

    private void HideFilmstrip()
    {
        _filmstripHideTimer.Stop();
        if (_filmstrip is null || !_filmstrip.IsShown)
        {
            return;
        }
        _filmstrip.Hide();
        UpdateToastOffsets();
        UpdateGlassSuppression();
    }

    /// <summary>Toasts sit above the filmstrip card while it is up (they are drawn on top of it anyway).</summary>
    private void UpdateToastOffsets()
    {
        var browse = AppConfig.Browse;
        double extra = browse.DockMagnify ? FilmstripBar.ItemSize * (browse.DockScale - 1) + FilmstripBar.LiftPx : 0;
        double bottom = _filmstrip?.IsShown == true
            ? FilmstripHost.Margin.Bottom + FilmstripBar.CardHeight + extra + 12
            : _displayMode != 0 && CanShowStatus ? StatusBar.Height + 10 : 20;
        UndoToast.Margin = new Thickness(0, 0, 0, bottom);
        bool undoVisible = UndoToast.IsHitTestVisible;
        HintToast.Margin = new Thickness(0, 0, 0, undoVisible ? bottom + 52.0 : bottom);
    }

    private void OnFilmstripItemInvoked(int index)
    {
        if (_list is null || !_viewerMode || index < 0 || index >= _list.Count)
        {
            return;
        }
        ReleaseHeldKey();
        if (_list.Select(index))
        {
            ShowIndex(index);
        }
    }

    // ================================================================== Phase 4: delete / undo (decision Q16)

    /// <summary>
    /// Delete: confirmation dialog (Enter = confirm, Esc = cancel). Pressing Delete again while
    /// it is open confirms at once, so a quick double press works like "delete directly" while a
    /// single press can never delete by accident.
    /// </summary>
    private void CancelPendingDeleteDoubleTap()
    {
        _deleteDoubleTapTimer.Stop();
        _pendingDeletePath = null;
        _pendingDeleteIndex = -1;
    }

    /// <summary>
    /// Decision Q16 two-mode Delete:
    /// - Rapid double-tap Delete (within 220 ms): skips the confirmation dialog completely and
    ///   moves straight to the Recycle Bin + advances + shows the Undo toast;
    /// - Single Delete: opens the lightweight confirm dialog after 220 ms; pressing Delete (via
    ///   KeyboardAccelerator + handledEventsToo) or Enter inside the dialog also confirms at once.
    /// </summary>
    private void RequestDelete(bool fromKey = false)
    {
        if (BlockBookChanges()) return;
        if (_list is null || _currentPath is null || _currentIndex < 0 || AnyDialogOpen ||
            _restoreInProgress || _deleteInProgress || RootGrid.XamlRoot is null || !IsShownFile(_currentPath, _sequence))
        {
            return;
        }
        if (AppConfig.Browse.AllowSmbDelete && Transfers.FileTransferManager.NetworkCandidate(_currentPath))
        {
            CancelPendingDeleteDoubleTap();
            ReleaseHeldKey();
            _ = DeleteNetworkAsync([_currentPath], fromKey, _currentIndex, _sequence);
            return;
        }
        if (fromKey && AppConfig.Browse.QuickRecycle)
        {
            CancelPendingDeleteDoubleTap();
            ReleaseHeldKey();
            _ = DeleteCurrentAsync(_currentPath, _currentIndex, _sequence, strict: true);
            return;
        }
        if (_deleteDoubleTapTimer.IsRunning &&
            _pendingDeletePath is string fastPath &&
            string.Equals(fastPath, _currentPath, StringComparison.Ordinal) &&
            _pendingDeleteIndex == _currentIndex && _pendingDeleteSequence == _sequence)
        {
            int fastIndex = _pendingDeleteIndex;
            CancelPendingDeleteDoubleTap();
            ReleaseHeldKey();
            _ = DeleteCurrentAsync(fastPath, fastIndex, _sequence);
            return;
        }
        _pendingDeletePath = _currentPath;
        _pendingDeleteIndex = _currentIndex;
        _pendingDeleteSequence = _sequence;
        _deleteDoubleTapTimer.Stop();
        _deleteDoubleTapTimer.Start();
    }

    private void OnDeleteDoubleTapExpired()
    {
        string? path = _pendingDeletePath;
        int index = _pendingDeleteIndex;
        CancelPendingDeleteDoubleTap();
        if (path is null || index < 0 || index != _currentIndex || AnyDialogOpen ||
            !IsShownFile(path, _pendingDeleteSequence))
        {
            return;
        }
        _ = ShowDeleteConfirmDialogAsync(path, index, _pendingDeleteSequence);
    }

    private async Task ShowDeleteConfirmDialogAsync(string path, int index, int sequence)
    {
        if (_list is null || _deleteDialogOpen || _settingsOpen || _restoreInProgress || RootGrid.XamlRoot is null)
        {
            return;
        }
        ReleaseHeldKey();
        _deleteDialogOpen = true;
        HideFilmstrip();
        UpdateGlassSuppression();
        bool confirmed = false;
        try
        {
            var dialog = new Microsoft.UI.Xaml.Controls.ContentDialog
            {
                XamlRoot = RootGrid.XamlRoot,
                RequestedTheme = RootGrid.ActualTheme,
                Title = "删除图片",
                Content = $"将“{Path.GetFileName(path)}”移至回收站？\n（再按一次 Delete 或回车立即确认，可随时撤回）",
                PrimaryButtonText = "移至回收站",
                CloseButtonText = "取消",
                DefaultButton = Microsoft.UI.Xaml.Controls.ContentDialogButton.Primary,
            };
            SettingsDialog.AttachSmoothDim(dialog, active => ModalScrim.Opacity = active ? 1.0 : 0.0);
            bool deleteKey = false;
            void ConfirmViaDelete()
            {
                if (!deleteKey)
                {
                    deleteKey = true;
                    dialog.Hide();
                }
            }
            // KeyboardAccelerator works reliably inside WinUI 3 ContentDialog popups even when
            // internal buttons own focus; KeyDown(handledEventsToo) acts as a second safety net.
            var delAccel = new KeyboardAccelerator { Key = VirtualKey.Delete };
            delAccel.Invoked += (_, args) =>
            {
                args.Handled = true;
                ConfirmViaDelete();
            };
            dialog.KeyboardAccelerators.Add(delAccel);
            dialog.AddHandler(UIElement.KeyDownEvent, new KeyEventHandler((_, args) =>
            {
                if (args.Key == VirtualKey.Delete && !args.KeyStatus.WasKeyDown)
                {
                    args.Handled = true;
                    ConfirmViaDelete();
                }
            }), handledEventsToo: true);
            Microsoft.UI.Xaml.Controls.ContentDialogResult result = await dialog.ShowAsync();
            confirmed = deleteKey || result == Microsoft.UI.Xaml.Controls.ContentDialogResult.Primary;
        }
        finally
        {
            _deleteDialogOpen = false;
            ModalScrim.Opacity = 0.0;
            UpdateGlassSuppression();
        }
        if (confirmed)
        {
            await DeleteCurrentAsync(path, index, sequence);
        }
        if (_viewerMode)
        {
            Viewer.Focus(FocusState.Programmatic);
        }
    }

    private async Task DeleteCurrentAsync(string path, int index, int sequence, bool strict = false)
    {
        if (_deleteInProgress || _list is null || index != _currentIndex || !IsShownFile(path, sequence))
        {
            return;
        }
        CancelFolderStep();
        _deleteInProgress = true;
        try
        {
            await RecycleShownFileAsync(path, index, sequence, strict);
        }
        finally
        {
            _deleteInProgress = false;
        }
    }

    private async Task RecycleShownFileAsync(string path, int index, int sequence, bool strict)
    {
        // Let go of everything that may still read the file (animation player, FITS
        // rendition, full-resolution decode) before handing it to the shell.
        StopAnimationPlayback();
        _fitsCancel?.Cancel();
        _loader.CancelFull();
        _thumbnails?.Remove(path);

        nint hwnd = WindowNative.GetWindowHandle(this);
        Transfers.FileTransferManager.SourceVersion original;
        try { original = Transfers.FileTransferManager.ReadSource(path); }
        catch (Exception) { ShowHint("无法核对原文件，已取消删除"); return; }
        var deleted = new DeletedRecord(path, DateTime.UtcNow, Path.GetDirectoryName(path) ?? string.Empty, original);
        RecycleResult result = RecycleBin.MoveToRecycleBin(path, hwnd, strict);
        if (result.Outcome == RecycleOutcome.Failed)
        {
            await Task.Delay(150);  // a decoder thread may have had the file open for a moment
            if (index != _currentIndex || !IsShownFile(path, sequence))
            {
                return;
            }
            result = RecycleBin.MoveToRecycleBin(path, hwnd, strict);
        }
        switch (result.Outcome)
        {
            case RecycleOutcome.Ok:
                break;
            case RecycleOutcome.Unsupported:
                ShowHint("该位置不支持回收站，已取消删除（为安全不会永久删除）");
                return;
            case RecycleOutcome.Cancelled:
                ShowHint("已取消删除");
                return;
            case RecycleOutcome.NotFound:
                ShowHint("文件已不存在");
                break;  // still drop it from the list below
            default:
                ShowHint($"无法移至回收站：{result.Message ?? "文件可能正被占用"}");
                return;
        }

        if (result.Succeeded)
        {
            RememberFiles(new("删除", [deleted], [], FromViewer: true));
            ShowUndoToast(Path.GetFileName(path));
        }
        await RemoveShownEntryAsync(path, index, sequence);
    }

    private async Task RemoveShownEntryAsync(string path, int index, int sequence)
    {
        if (_list is null)
        {
            return;
        }
        if (_sequence != sequence || index != _currentIndex || !string.Equals(path, _list.GetPath(index), StringComparison.OrdinalIgnoreCase))
        {
            await ReloadFolderAsync(_currentPath);
            return;
        }
        int next = _list.Remove(index);
        if (next < 0)
        {
            ReturnToWelcome();
            return;
        }
        _cache?.SyncList(_list);
        RefreshFilmstripSource();
        _shownIndex = -1;
        ShowIndex(next);
    }

    /// <summary>The folder became empty: back to the welcome canvas (no disk scan).</summary>
    private void ReturnToWelcome()
    {
        CancelFolderStep(resetStart: true);
        ++_openGeneration;
        _openingPreview?.TrySetResult(null);
        ReleaseHeldKey();
        CancelPendingDeleteDoubleTap();
        StopAnimationPlayback();
        HideFilmstrip();
        SetInfoOpen(false);
        _loader.CancelFull();
        _dwellTimer.Stop();
        _awaitIndex = -1;
        _awaitFullIndex = -1;
        _cache?.Clear();
        _cacheListBound = false;
        HideGalleryVisuals();
        _gallery?.Clear();
        _list?.Dispose();
        _list = null;
        _emptyGalleryDirectory = null;
        RefreshFilmstripSource();
        _currentIndex = -1;
        _shownIndex = -1;
        _currentPath = null;
        BackButton.Visibility = Visibility.Collapsed;
        _infoRenderedSequence = -1;
        AdvanceViewSequence();
        ExitViewing();
        _viewerMode = false;
        ToolTipService.SetToolTip(CacheSettingsButton, "设置 (Ctrl+,)");
        ResetDds(null);
        Viewer.Clear();
        Viewer.Visibility = Visibility.Collapsed;
        StatusBar.Visibility = Visibility.Collapsed;
        EditButton.Visibility = Visibility.Collapsed;
        PrevGlassButton.Visibility = Visibility.Collapsed;
        NextGlassButton.Visibility = Visibility.Collapsed;
        InfoGlassButton.Visibility = Visibility.Collapsed;
        TreeGlassButton.Visibility = Visibility.Collapsed;
        DockedTreeToggleButton.Visibility = Visibility.Visible;
        if (_gallery is not null)
        {
            _gallery.Visibility = Visibility.Collapsed;
        }
        SetTreeOpen(false);
        _welcomeTreeCollapsed = null;
        ApplyDockedTreeLayout();
        SetDropFeedback(false);
        GalleryHost.Visibility = Visibility.Visible;
        var welcome = EnsureWelcomePanel();
        welcome.Visibility = Visibility.Visible;
        welcome.ClearError();
        welcome.PrepareArtwork();
        RefreshWelcomeShortcuts();
        welcome.FocusOpenImage();
        UpdateTitle(null);
        UpdateFloatingBackdropMode();
        UpdateGlassSuppression();
    }

    private void ShowUndoToast(string fileName)
    {
        HintToast.Opacity = 0;
        UndoText.Text = $"已移至回收站：{fileName}";
        UndoToast.Opacity = 1;
        UndoToast.IsHitTestVisible = true;
        UpdateToastOffsets();
        _undoTimer.Stop();
        _undoTimer.Start();
    }

    private void HideUndoToast()
    {
        _undoTimer.Stop();
        UndoToast.Opacity = 0;
        UndoToast.IsHitTestVisible = false;
    }

    private async Task ReopenAfterRestoreAsync(DeletedRecord record)
    {
        string? currentDirectory = _list?.Directory;
        bool sameFolder = _viewerMode && _list is not null && currentDirectory is not null &&
                          string.Equals(Path.TrimEndingDirectorySeparator(currentDirectory),
                                        Path.TrimEndingDirectorySeparator(record.Directory),
                                        StringComparison.OrdinalIgnoreCase);
        if (!sameFolder)
        {
            await OpenPathAsync(record.Path, fromTree: false);
            return;
        }
        var list = new NativeImageList();
        list.SetSort(AppConfig.Browse.SortKey, AppConfig.Browse.SortDescending);
        int status = await Task.Run(() => list.Open(record.Path));
        if (status != NativeStatus.Ok || !_viewerMode)
        {
            list.Dispose();
            await OpenPathAsync(record.Path, fromTree: false);
            return;
        }
        ReleaseHeldKey();
        _list?.Dispose();
        _list = list;
        InvalidateRescannedThumbnails();
        _cache?.SyncList(list);
        RefreshFilmstripSource();
        int index = list.CurrentIndex;
        if (index >= 0)
        {
            _shownIndex = -1;
            ShowIndex(index);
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
