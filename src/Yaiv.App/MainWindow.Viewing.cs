// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Animation;
using Windows.Graphics;
using Windows.System;
using Windows.UI.Core;
using WinRT.Interop;
using Yaiv.App.Editing;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private readonly Dictionary<string,int> _turns = new(StringComparer.OrdinalIgnoreCase);
    private int CurrentTurns => _currentPath is string p ? _turns.GetValueOrDefault(p) : 0;
    private int _displayMode;
    private RectInt32? _normalBounds;
    private bool _maximized;
    private OverlappedPresenter? _priorPresenter;
    private WindowChrome.Placement? _beforeMaximized;
    private readonly RotateTransform _angle = new();
    private Storyboard? _turnAnimation;
    private Brush? _titleBackground;
    private static bool DownKey(VirtualKey key) =>
        InputKeyboardSource.GetKeyStateForCurrentThread(key).HasFlag(CoreVirtualKeyStates.Down);

    private void ApplyWheel()
    {
        Viewer.WheelNavigates = AppConfig.Browse.Wheel == WheelAction.Navigate;
        Viewer.WheelScroll = AppConfig.Browse.Wheel == WheelAction.Scroll;
        Viewer.AutoWidth = AppConfig.Browse.AutoWidth;
        Viewer.Bindings = AppConfig.Browse.Bindings;
        Viewer.EnlargeSmall = AppConfig.Browse.EnlargeSmall;
        if (_viewerMode) UpdateViewTips();
    }

    private void SetViewTip(DependencyObject target, string text, ViewAction action) =>
        ToolTipService.SetToolTip(target, ViewTip(text, action));

    private string ViewTip(string text, ViewAction action)
    {
        string keys = Viewer.Bindings.Label(action);
        if (action == ViewAction.Gallery && Viewer.Bindings.Escape == EscapeAction.Back)
            keys = keys.Length == 0 ? "Esc" : keys + " / Esc";
        return keys.Length == 0 ? text : $"{text} ({keys})";
    }

    private void UpdateViewTips()
    {
        SetViewTip(BackButton, "返回缩略图", ViewAction.Gallery);
        SetViewTip(CompactBack, "返回缩略图", ViewAction.Gallery);
        SetViewTip(CompactTurn, "顺时针旋转", ViewAction.RotateRight);
        SetViewTip(CompactFull, "切换全屏", ViewAction.FullScreen);
        SetViewTip(EditButton, "编辑", ViewAction.Edit);
        SetViewTip(TurnButton, "顺时针旋转", ViewAction.RotateRight);
        SetViewTip(FullButton, "切换全屏", ViewAction.FullScreen);
        SetViewTip(CacheSettingsButton, "设置", ViewAction.Settings);
        SetViewTip(AnimPrevButton, "上一帧", ViewAction.PreviousFrame);
        SetViewTip(AnimPlayButton, "播放 / 暂停", ViewAction.PlayPause);
        SetViewTip(AnimNextButton, "下一帧", ViewAction.NextFrame);
        SetViewTip(FitButton, "适应窗口", ViewAction.Fit);
        SetViewTip(FitWidthButton, "适应宽度", ViewAction.Width);
        SetViewTip(ActualSizeButton, "100% 原大", ViewAction.Actual);
        UpdateViewLockButton();
        if (_tree != null) _tree.SetCloseTip(ViewTip("关闭目录", ViewAction.Tree));
        if (_info != null) _info.SetCloseTip(ViewTip("关闭", ViewAction.Info));
    }

    private static NativeImage? RotatedBitmap(NativeImage? source, int turns)
    {
        if (source == null || turns == 0) return source?.ConvertToBgra8();
        NativeEdit.RenderPreview(source, EditState.Identity with { RotateQuarter = turns },
            Math.Max(source.Info.Width, source.Info.Height), true, null, out var result);
        using (result) return result?.ConvertToBgra8();
    }

    private void PrepareTurns(string path)
    {
        int turns = _turns.GetValueOrDefault(path);
        if (Viewer.Turns == turns && _turnAnimation == null) return;
        LayoutTurn(turns, false);
        if (_pendingGalleryDisplay != 0) RootGrid.UpdateLayout();
    }

    private void TurnRight(object sender, RoutedEventArgs e) => Turn(1);
    private void FitWidthClick(object sender, RoutedEventArgs e) => Viewer.FitWidth();
    private void FullClick(object sender, RoutedEventArgs e) => ToggleDisplay(2);
    private void Turn(int step)
    {
        if (!_viewerMode || _editing || _editorStarting || _currentPath is not string path ||
            !Viewer.HasPresentedImage || _shownSequence != _sequence || AnyDialogOpen) return;
        if (_astroGridEnabled && ImageIsAstronomical) { ShowHint("请先退出九宫格"); return; }
        ReleaseHeldKey();
        int next = (CurrentTurns + step + 4) % 4;
        if (next == 0) _turns.Remove(path); else _turns[path] = next;
        Viewer.RotateLockedRegion(step);
        LayoutTurn(next, true, step);
        if (_displayMode == 1) FitBorderless();
    }

    private void SizeTurn()
    {
        if (_pendingGalleryDisplay != 0)
        {
            SizePreparedViewer();
            return;
        }
        // The astronomy grid lays out nine cells against its own viewport.
        // It must use the visible frame, not the backing surface.
        if (_frameRegion != null && Viewer.ShowingAstroGrid)
        {
            Viewer.Margin = new Thickness(0);
            return;
        }
        var inset = RootGrid.Margin;
        if (_displayMode == 2 && RootGrid.XamlRoot is { } root)
        {
            // WinUI may reserve the top system border inside a fullscreen
            // client. Keep the image plane aligned to the physical monitor.
            double top = AppWindow.Size.Height / root.RasterizationScale - RootGrid.ActualHeight;
            if (top > 0 && top <= 4) inset.Top = top;
        }
        double d = (Viewer.Turns & 1) == 0 ? 0 : _frameRegion is { } region
            ? (region.Plane.Width - region.Plane.Height) / (2 * region.Dpi)
            : (ContentHost.ActualWidth - ContentHost.ActualHeight - inset.Top) / 2;
        Viewer.Margin = new Thickness(d - inset.Left, -d - inset.Top, d - inset.Right, -d - inset.Bottom);
    }

    private void LayoutTurn(int turns, bool animate, int step = 0)
    {
        var previous = _turnAnimation;
        _turnAnimation = null;
        previous?.Stop();
        Viewer.Turns = turns;
        QueuePhotoInfo();
        SizeTurn();
        _angle.Angle = turns * 90;
        if (!animate)
        {
            // Navigation may interrupt a turn or restore a half turn without resizing.
            UpdateFloatingBackdropMode();
            return;
        }
        var a = new DoubleAnimation
        {
            From = (turns - step) * 90, To = turns * 90, Duration = TimeSpan.FromMilliseconds(200),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }, FillBehavior = FillBehavior.Stop
        };
        Storyboard.SetTarget(a, _angle);
        Storyboard.SetTargetProperty(a, "Angle");
        var animation = new Storyboard();
        animation.Children.Add(a);
        animation.Completed += (_, _) =>
        {
            if (_turnAnimation != animation) return;
            _turnAnimation = null;
            if (!_closing) UpdateFloatingBackdropMode();
        };
        _turnAnimation = animation;
        if (previous == null) UpdateFloatingBackdropMode();
        animation.Begin();
    }

    private bool _menuOpen, _barPressed;

    private void TrackViewerMenu(MenuFlyout menu)
    {
        menu.Opened += (_, _) => { _menuOpen = true; _edgeTimer?.Stop(); };
        menu.Closed += (_, _) => _menuOpen = false;
    }

    private void AddViewCommands(MenuFlyout menu, bool compact = false)
    {
        TrackViewerMenu(menu);
        void Add(string text, ViewAction action)
        {
            var item = new MenuFlyoutItem { Text = text, KeyboardAcceleratorTextOverride = Viewer.Bindings.Label(action) };
            item.Click += (_,_) => RunViewAction(action);
            menu.Items.Add(item);
        }
        Add("返回缩略图", ViewAction.Gallery);
        if (!_personalGallery)
        {
            var personal = new MenuFlyoutItem { Text = "我的画廊", Icon = new FontIcon { Glyph = "\uE91B" } };
            personal.Click += PersonalGalleryButton_Click;
            menu.Items.Add(personal);
        }
        if (compact)
        {
            Add("编辑", ViewAction.Edit);
            Add("顺时针旋转", ViewAction.RotateRight);
            Add("适应窗口", ViewAction.Fit);
            Add("原大 1:1", ViewAction.Actual);
            Add("锁定缩放和位置", ViewAction.LockView);
        }
        Add("适应宽度", ViewAction.Width);
        AddRegionLockCommand(menu);
        Add(_displayMode == 2 ? "退出全屏" : "全屏", ViewAction.FullScreen);
        Add(_displayMode == 1 ? "退出无边框" : "无边框", ViewAction.Borderless);
        Add(_treeOpen ? "关闭目录" : "显示目录", ViewAction.Tree);
        Add(_infoOpen ? "关闭详细信息" : "显示详细信息", ViewAction.Info);
        if (compact)
        {
            Add("设置", ViewAction.Settings);
            if (ReleaseLink.Visibility == Visibility.Visible)
            {
                var update = new MenuFlyoutItem { Text = "查看更新" };
                update.Click += ReleaseClick;
                menu.Items.Add(update);
            }
            if (FrameMinimize.Visibility == Visibility.Collapsed)
            {
                var minimize = new MenuFlyoutItem { Text = "最小化" };
                minimize.Click += FrameMinimizeClick;
                menu.Items.Add(minimize);
            }
            if (_displayMode == 1 && FrameMaximize.Visibility == Visibility.Collapsed)
            {
                var maximize = new MenuFlyoutItem { Text = _frameRestore == null ? "最大化" : "还原" };
                maximize.Click += FrameMaximizeClick;
                menu.Items.Add(maximize);
            }
        }
    }

    private void AddRegionLockCommand(MenuFlyout menu)
    {
        var item = new ToggleMenuFlyoutItem
        {
            Text = "锁定翻图区域",
            IsChecked = Viewer.RegionLocked,
            IsEnabled = Viewer.HasImage && !AstroGridActive,
            KeyboardAcceleratorTextOverride = Viewer.Bindings.Label(ViewAction.LockRegion)
        };
        item.Click += (_, _) => RunViewAction(ViewAction.LockRegion);
        menu.Items.Add(item);
    }

    private void ShowCompactMenu(object sender, RoutedEventArgs e)
    {
        var menu = new MenuFlyout();
        AddViewCommands(menu, compact: true);
        menu.ShowAt(CompactMore);
    }

    private bool HandleViewKey(VirtualKey key, bool repeat)
    {
        if (DownKey(VirtualKey.Menu) || DownKey(VirtualKey.LeftWindows) || DownKey(VirtualKey.RightWindows)) return false;
        if (key == VirtualKey.Escape)
        {
            if (repeat) return true;
            if (RootGrid.XamlRoot is { } root && Microsoft.UI.Xaml.Media.VisualTreeHelper
                .GetOpenPopupsForXamlRoot(root).Any(p => p.IsLightDismissEnabled)) return false;
            switch (Viewer.Bindings.Escape)
            {
                case EscapeAction.Close: RunViewAction(ViewAction.Close); break;
                case EscapeAction.None: break;
                default:
                    if (_displayMode is 1 or 2) RequestGalleryBack();
                    else if (_tree?.IsAutoScrollLatched == true) _tree.StopAutoScroll();
                    else if (_infoOpen) SetInfoOpen(false);
                    else if (_treeOpen) SetTreeOpen(false);
                    else RequestGalleryBack();
                    break;
            }
            return true;
        }
        var action = Viewer.Bindings.Lookup(ViewerBindings.Chord(key, DownKey(VirtualKey.Control), DownKey(VirtualKey.Shift)));
        if (action == ViewAction.None) return false;
        if (action is ViewAction.Previous or ViewAction.Next)
            OnArrowKeyDown(key, action == ViewAction.Previous ? -1 : 1, repeat);
        else if (!repeat || action is ViewAction.PreviousFrame or ViewAction.NextFrame) RunViewAction(action);
        return true;
    }

    private void RunViewAction(ViewAction action)
    {
        if (!_viewerMode || AnyDialogOpen || _editing || _editorStarting || _closing) return;
        switch (action)
        {
            case ViewAction.Previous: Navigate(NavCommand.Previous, false); break;
            case ViewAction.Next: Navigate(NavCommand.Next, false); break;
            case ViewAction.Info: SetInfoOpen(!_infoOpen); break;
            case ViewAction.ToggleZoom: Viewer.ToggleZoom(); break;
            case ViewAction.Fit when !Viewer.ShowingAstroGrid: Viewer.FitToWindow(); break;
            case ViewAction.Actual when !Viewer.ShowingAstroGrid: Viewer.ZoomToActualSize(); break;
            case ViewAction.Width: Viewer.FitWidth(); break;
            case ViewAction.RotateRight: Turn(1); break;
            case ViewAction.RotateLeft: Turn(-1); break;
            case ViewAction.Borderless: ToggleDisplay(1); break;
            case ViewAction.FullScreen: ToggleDisplay(2); break;
            case ViewAction.FullScreenInfo:
                AppConfig.Browse.FullScreenInfo = !AppConfig.Browse.FullScreenInfo;
                RefreshPhotoInfo();
                if (!AppConfig.TrySave(out var error)) ShowHint($"设置保存失败：{error}");
                else if (_displayMode != 2)
                    ShowHint(AppConfig.Browse.FullScreenInfo ? "已开启全屏图片信息" : "已关闭全屏图片信息");
                break;
            case ViewAction.Edit: _ = EnterEditorAsync(); break;
            case ViewAction.Gallery: RequestGalleryBack(); break;
            case ViewAction.First: Navigate(NavCommand.First, false); break;
            case ViewAction.Last: Navigate(NavCommand.Last, false); break;
            case ViewAction.Tree: ToggleTree(); break;
            case ViewAction.LockView: ToggleViewLock(); break;
            case ViewAction.LockRegion: ToggleRegionLock(); break;
            case ViewAction.AstroGrid: ToggleAstroGrid(); break;
            case ViewAction.Open: _ = PickFileAsync(); break;
            case ViewAction.SaveAs: _ = SaveCurrentAsAsync(); break;
            case ViewAction.Print: _ = PrintCurrentAsync(); break;
            case ViewAction.CopyImage when _currentPath is { } path: _ = CopyCurrentImageAsync(path, _sequence); break;
            case ViewAction.CopyPath: CopyCurrentPathToClipboard(); break;
            case ViewAction.PlayPause when _animation != null: ToggleAnimationPlayback(); break;
            case ViewAction.PlayPause: ToggleLivePhotoPlayback(); break;
            case ViewAction.LiveStop: StopLivePhotoPlayback(); break;
            case ViewAction.LiveMute: ToggleLivePhotoMuted(); break;
            case ViewAction.LiveCycle:
                SelectLiveMode(_manualMode switch
                {
                    LivePhotoMode.Live => LivePhotoMode.Loop,
                    LivePhotoMode.Loop => LivePhotoMode.Bounce,
                    _ => LivePhotoMode.Live
                });
                break;
            case ViewAction.PreviousFrame when _animation != null: StepAnimation(-1); break;
            case ViewAction.NextFrame when _animation != null: StepAnimation(1); break;
            case ViewAction.Settings: _ = ShowSettingsAsync(); break;
            case ViewAction.Close: PostWindowMessage(WindowNative.GetWindowHandle(this), 0x0010, 0, 0); break;
        }
    }

    private void ExitViewing()
    {
        SetDisplay(0);
        ViewTools.Visibility = Visibility.Collapsed;
        LayoutTurn(0, false);
    }

    // F11 is a temporary excursion from a borderless picture. Explicit mode
    // changes, a gallery return and editor entry end that round trip.
    private sealed record BorderlessReturn(FrameRestore Frame, FrameRestore? Maximized,
        string? Path, int Turns, bool FitWidth);
    private BorderlessReturn? _beforeFullscreen;

    private void ToggleDisplay(int mode)
    {
        if (mode == 2 && _displayMode == 1)
        {
            var saved = new BorderlessReturn(new(VisibleFrame(), Viewer.ZoomScale,
                Viewer.Mode == Interop.ZoomMode.Fit), _frameRestore, _currentPath, Viewer.Turns, Viewer.FittingWidth);
            SetDisplay(2);
            _beforeFullscreen = saved;
            return;
        }
        if (_displayMode == 2 && _beforeFullscreen is { } prior && mode is 1 or 2)
        {
            SetDisplay(1);
            if (!Viewer.HasImage || GetWindowWorkArea() is not { } work) return;
            SetMaximizedFrame(prior.Maximized);
            if (prior.Maximized != null) FitBorderless();
            else
            {
                if (prior.Path == _currentPath && prior.Turns == Viewer.Turns)
                {
                    if (prior.FitWidth) Viewer.FitWidth(false);
                    else Viewer.SetFrameScale(prior.Frame.Scale, prior.Frame.Fit);
                }
                SizeFrame(work, prior.Frame.Bounds);
            }
            return;
        }
        SetDisplay(_displayMode == mode ? 0 : mode);
    }

    private void SetDisplay(int mode, bool fromGallery = false)
    {
        CancelPictureDrag();
        Viewer.EndHoldZoom();
        ResetGalleryDisplay();
        if (mode == _displayMode || mode is < 0 or > 2 || _closing) return;
        if (!fromGallery && Viewer.Visibility == Visibility.Visible) HoldPicture();
        var hwnd = WindowNative.GetWindowHandle(this);
        bool protect = (mode != 0 && _displayMode == 0 &&
            AppWindow.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Maximized })
            || (mode == 0 && _displayMode != 0 && _maximized);
        var area = DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest);
        if (area != null) WindowChrome.GuardSize(hwnd, area.OuterBounds.Width, area.WorkArea.Height, protect);
        try { ChangeDisplay(mode); }
        finally
        {
            if (area != null) WindowChrome.EndGuard(hwnd);
            AwaitPictureLayout();
        }
    }

    private void ChangeDisplay(int mode)
    {
        _beforeFullscreen = null;
        _barHideTimer?.Stop();
        _barPressed = false;
        _pointerInFilmstripZone = false;
        HideFilmstrip();
        var hwnd = WindowNative.GetWindowHandle(this);
        bool leavingFull = _displayMode == 2;
        WindowChrome.SuppressTransitions(hwnd, true);
        if (_displayMode != 0)
        {
            if (_displayMode == 1)
            {
                EndFrameDrag();
                UnclipZoom();
                Viewer.FrameReference = null;
                SetMaximizedFrame(null);
                // Restore the custom title area before re-enabling the frame.
                ExtendsContentIntoTitleBar = true;
                if (AppWindow.Presenter is OverlappedPresenter old) old.SetBorderAndTitleBar(true, true);
                WindowChrome.SetBorderless(hwnd, false);
            }
            if (leavingFull)
            {
                UpdateFullscreenLayer(false);
                if (_priorPresenter is { } saved) AppWindow.SetPresenter(saved);
                else AppWindow.SetPresenter(AppWindowPresenterKind.Default);
                _priorPresenter = null;
            }
            _displayMode = 0;
            if (_captionPending)
                AttachDeferredCaption();
            else
            {
                if (leavingFull) ExtendsContentIntoTitleBar = true;
                SetTitleBar(TitleDragArea);
            }
            UpdateMinimumWindowSize();
            if (!_maximized && _normalBounds is { } rect &&
                (AppWindow.Position.X != rect.X || AppWindow.Position.Y != rect.Y ||
                 AppWindow.Size.Width != rect.Width || AppWindow.Size.Height != rect.Height))
                AppWindow.MoveAndResize(rect);
            if (_maximized && AppWindow.Presenter is OverlappedPresenter restored &&
                restored.State != OverlappedPresenterState.Maximized) restored.Maximize();
            if (_beforeMaximized is { } placement)
                WindowChrome.RestoreMaximizedPlacement(hwnd, placement);
            _beforeMaximized = null;
        }
        if (mode != 0 && AppWindow.Presenter is OverlappedPresenter presenter)
        {
            _maximized = presenter.State == OverlappedPresenterState.Maximized;
            if (_maximized) _beforeMaximized = WindowChrome.ReadPlacement(hwnd);
            // Restore() raises Changed synchronously. Keep this internal resize out of
            // the persisted placement when the user closes the alternate view directly.
            var prior = _lastWindow;
            var pos = AppWindow.Position;
            _normalBounds = new RectInt32(pos.X, pos.Y, AppWindow.Size.Width, AppWindow.Size.Height);
            if (mode == 2) _priorPresenter = presenter;
            if (_maximized && DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest) is { } display)
                WindowChrome.AlignMaximizedClient(hwnd, mode == 2 ? display.OuterBounds : display.WorkArea);
            if (mode == 1 && _maximized) presenter.Restore();
            if (!_captionPending) SetTitleBar(null);
            _displayMode = mode;
            if (prior != null) _lastWindow = prior with { Maximized = _maximized };
            if (mode == 2)
            {
                // Release the custom title area while the overlapped presenter
                // still owns it, before WinUI positions its fullscreen content.
                if (!_captionPending) ExtendsContentIntoTitleBar = false;
                AppWindow.SetPresenter(AppWindowPresenterKind.FullScreen);
                if (!_frameCloaked) UpdateFullscreenLayer(true);
            }
            else
            {
                UpdateMinimumWindowSize();
                // Remove the native caption before releasing the XAML title
                // area, otherwise the client briefly drops by a caption height.
                presenter.SetBorderAndTitleBar(false, false);
                WindowChrome.SetBorderless(hwnd, true);
                ExtendsContentIntoTitleBar = false;
                Viewer.FrameReference = new SizeInt32(_normalBounds.Value.Width, _normalBounds.Value.Height);
                FitBorderless();
            }
        }
        CompactFullIcon.Glyph = FullscreenIcon.Glyph = _displayMode == 2 ? "\uE73F" : "\uE740";
        SetViewTip(BackButton, "返回缩略图", ViewAction.Gallery);
        FullscreenLabel.Text = _displayMode == 2 ? "退出全屏" : "全屏";
        bool plain = _displayMode == 0;
        FrameButtons.Visibility = plain ? Visibility.Collapsed : Visibility.Visible;
        FrameMaximize.Visibility = _displayMode == 1 ? Visibility.Visible : Visibility.Collapsed;
        Grid.SetRow(AppTitleBar, plain ? 0 : 1);
        Grid.SetRow(StatusBar, plain ? 2 : 1);
        AppTitleBar.VerticalAlignment = VerticalAlignment.Top;
        StatusBar.VerticalAlignment = VerticalAlignment.Bottom;
        AppTitleBar.Background = plain ? _titleBackground : StatusBar.Background;
        AppTitleBar.Visibility = StatusBar.Visibility = plain ? Visibility.Visible : Visibility.Collapsed;
        SizeTurn();
        _edgeTimer?.Stop();
        UpdateFilmstripMargins();
        UpdateToastOffsets();
        RefreshTreePictures();
        UpdateOverlayBounds();
        UpdateTitleBarInsets();
        Viewer.Focus(FocusState.Programmatic);
        if (mode == 0)
            DispatcherQueue.TryEnqueue(() =>
            {
                if (!_closing && _displayMode == 0) WindowChrome.SuppressTransitions(hwnd, false);
            });
    }

    private sealed record FrameRestore(RectInt32 Bounds, double Scale, bool Fit);
    private FrameRestore? _frameRestore;
    private double _lastFrameScale;
    private bool _sizingFrame;

    private void UpdateFrameTitle()
    {
        if (_editing || _closing) return;
        double width = BarWidth;
        bool compact = _displayMode != 0 && width < (ReleaseLink.Visibility == Visibility.Visible ? 660 : 490);
        TitleLeftButtons.Visibility = compact ? Visibility.Collapsed : Visibility.Visible;
        CompactTools.Visibility = compact ? Visibility.Visible : Visibility.Collapsed;
        FrameMinimize.Visibility = !compact || width >= 174 ? Visibility.Visible : Visibility.Collapsed;
        FrameMaximize.Visibility = _displayMode == 1 && width >= 300 ? Visibility.Visible : Visibility.Collapsed;
        CompactTurn.Visibility = CompactFull.Visibility = width >= 240 ? Visibility.Visible : Visibility.Collapsed;
        TitleText.Visibility = compact ? Visibility.Collapsed : Visibility.Visible;
    }

    private void FrameMinimizeClick(object sender, RoutedEventArgs e)
    {
        if (AppWindow.Presenter is OverlappedPresenter presenter) presenter.Minimize();
        else if (_displayMode == 2)
            PostWindowMessage(WindowNative.GetWindowHandle(this), 0x0112, 0xF020, 0); // SC_MINIMIZE
    }

    [DllImport("user32.dll", EntryPoint = "PostMessageW")]
    private static extern int PostWindowMessage(nint hwnd, uint message, nint wParam, nint lParam);

    // WM_CLOSE follows the normal AppWindow.Closing path, including file transfer guards.
    private void FrameCloseClick(object sender, RoutedEventArgs e) =>
        PostWindowMessage(WindowNative.GetWindowHandle(this), 0x0010, 0, 0);

    private void SetMaximizedFrame(FrameRestore? restore)
    {
        if (_frameRestore == restore) return;
        _frameRestore = restore;
        string label = restore == null ? "最大化" : "还原";
        FrameMaximizeGlyph.Glyph = restore == null ? "\uE922" : "\uE923";
        ToolTipService.SetToolTip(FrameMaximize, label);
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(FrameMaximize, label);
    }

    private (double Width, double Height) FrameSource => (Viewer.Turns & 1) == 0
        ? (Viewer.DisplayWidth, Viewer.DisplayHeight) : (Viewer.DisplayHeight, Viewer.DisplayWidth);

    private void FrameMaximizeClick(object sender, RoutedEventArgs e)
    {
        if (_displayMode != 1 || GetWindowWorkArea() is not { } work) return;
        if (_frameRestore is { } restore)
        {
            SetMaximizedFrame(null);
            Viewer.SetFrameScale(restore.Scale, restore.Fit);
            SizeFrame(work, restore.Bounds);
        }
        else
        {
            SetMaximizedFrame(new(VisibleFrame(),
                Viewer.ZoomScale, Viewer.Mode == Interop.ZoomMode.Fit));
            FitBorderless();
        }
        Viewer.Focus(FocusState.Programmatic);
    }

    private void FitBorderless()
    {
        if (_normalBounds is not { } rect || !Viewer.HasImage || GetWindowWorkArea() is not { } work) return;
        var (width, height) = FrameSource;
        if (width <= 0 || height <= 0) return;
        if (_frameRestore != null)
        {
            Viewer.SetFrameScale(Math.Min(work.Width / width, work.Height / height));
            SizeFrame(work, work);
            return;
        }
        FitFrameScale(new(rect.Width, rect.Height), work.Width, work.Height);
        SizeFrame(work);
    }

    private void FitFrameScale(SizeInt32 box, double availableWidth, double availableHeight)
    {
        if (Viewer.FittingWidth || Viewer.ViewLocked || Viewer.RegionLocked || Viewer.Mode != Interop.ZoomMode.Fit) return;
        var (width, height) = FrameSource;
        if (width <= 0 || height <= 0) return;
        double fit = Math.Min(Math.Min(box.Width, availableWidth) / width,
            Math.Min(box.Height, availableHeight) / height);
        Viewer.SetFrameScale(Viewer.EnlargeSmall ? fit : Math.Min(1, fit), fit: true);
    }

    private void FollowFrameZoom()
    {
        if (_displayMode != 1 || _sizingFrame || _frameDrag != null || _lastFrameScale == Viewer.ZoomScale ||
            GetWindowWorkArea() is not { } work) return;
        SetMaximizedFrame(null);
        SizeFrame(work);
    }

    // Keep a single physical render surface for the whole borderless session.
    // Moving the HWND edges independently of a swap chain present can expose
    // the desktop or black pixels for one refresh, even after DwmFlush.
    private sealed record FrameRegion(SizeInt32 Plane, RectInt32 Visible, double Dpi);
    private FrameRegion? _frameRegion;

    private RectInt32 VisibleFrame()
    {
        var pos = AppWindow.Position;
        if (_frameRegion is { Visible: var v })
            return new(pos.X + v.X, pos.Y + v.Y, v.Width, v.Height);
        var size = AppWindow.Size;
        return new(pos.X, pos.Y, size.Width, size.Height);
    }

    private void UnclipZoom()
    {
        if (_frameRegion == null) return;
        _frameRegion = null;
        WindowChrome.UnclipFrame(WindowNative.GetWindowHandle(this));
        RootGrid.Margin = new Thickness(0);
        SizeTurn();
    }

    private RectInt32 FrameBounds(RectInt32 work, RectInt32 box)
    {
        var (width, height) = FrameSource;
        int w = (int)Math.Clamp(Math.Round(width * Viewer.ZoomScale), 1, work.Width);
        int h = (int)Math.Clamp(Math.Round(height * Viewer.ZoomScale), 1, work.Height);
        int x = Math.Clamp(box.X + box.Width / 2 - w / 2, work.X, work.X + work.Width - w);
        int y = Math.Clamp(box.Y + box.Height / 2 - h / 2, work.Y, work.Y + work.Height - h);
        return new(x, y, w, h);
    }

    private void SizeFrame(RectInt32 work, RectInt32? anchor = null)
    {
        if (_sizingFrame || !Viewer.HasImage || AppWindow.Presenter is not OverlappedPresenter presenter ||
            presenter.State == OverlappedPresenterState.Minimized) return;
        var (width, height) = FrameSource;
        if (width <= 0 || height <= 0) return;
        _lastFrameScale = Viewer.ZoomScale;
        var frame = FrameBounds(work, anchor ?? VisibleFrame());
        int x = frame.X, y = frame.Y, w = frame.Width, h = frame.Height;
        int left = work.Width / 2 - w / 2;
        int top = work.Height / 2 - h / 2;
        _sizingFrame = true;
        try
        {
            var hwnd = WindowNative.GetWindowHandle(this);
            double dpi = WindowChrome.DpiScale(hwnd);
            var region = new FrameRegion(new(work.Width, work.Height), new(left, top, w, h), dpi);
            if (_frameRegion != region)
            {
                if (!WindowChrome.ClipFrame(hwnd, left, top, w, h))
                {
                    UnclipZoom();
                    AppWindow.MoveAndResize(new RectInt32(x, y, w, h));
                    return;
                }
                _frameRegion = region;
                // Keep overlays and their hit targets on the visible edges.
                // SizeTurn cancels the insets only for the full-size renderer.
                RootGrid.Margin = new Thickness(left / dpi, top / dpi,
                    (work.Width - left - w) / dpi, (work.Height - top - h) / dpi);
                SizeTurn();
            }
            var pos = AppWindow.Position;
            var size = AppWindow.Size;
            if (size.Width != work.Width || size.Height != work.Height)
                AppWindow.MoveAndResize(new RectInt32(x - left, y - top, work.Width, work.Height));
            else if (pos.X != x - left || pos.Y != y - top)
                AppWindow.Move(new PointInt32(x - left, y - top));
        }
        finally { _sizingFrame = false; }
    }

    // Capture on the root so a drag can cross the floating toolbars. The
    // pointer is measured in screen pixels, independent of changes to the
    // client origin as the window moves or the top/left edge is resized.
    private sealed record FrameDrag(uint PointerId, PointInt32 Start, RectInt32 Bounds,
        int Horizontal, int Vertical, SizeInt32 Minimum);
    private FrameDrag? _frameDrag;

    [DllImport("user32.dll")]
    private static extern bool GetCursorPos(out PointInt32 point);

    private void BeginFrameDrag(object sender, PointerRoutedEventArgs e)
    {
        if (_displayMode != 1 || AnyDialogOpen || _frameDrag != null || Viewer.HoldingZoom || _pictureDrag != null ||
            e.Pointer.PointerDeviceType != PointerDeviceType.Mouse) return;
        if (e.OriginalSource is DependencyObject origin)
        {
            for (DependencyObject? node = origin; node != null; node = VisualTreeHelper.GetParent(node))
            {
                if (node is ButtonBase or Slider or DropDownButton || ReferenceEquals(node, FilmstripHost) ||
                    ReferenceEquals(node, FrameButtons) || ReferenceEquals(node, TreeHost) ||
                    ReferenceEquals(node, InfoHost)) return;
                if (ReferenceEquals(node, RootGrid)) break;
            }
        }
        var point = e.GetCurrentPoint(RootGrid);
        if (!point.Properties.IsLeftButtonPressed || !GetCursorPos(out var start)) return;
        var p = point.Position;
        int horizontal = p.X < 6 ? -1 : p.X >= RootGrid.ActualWidth - 6 ? 1 : 0;
        int vertical = p.Y < 6 ? -1 : p.Y >= RootGrid.ActualHeight - 6 ? 1 : 0;
        // Only the canvas can start a move. Bare toolbar edges can resize.
        if (horizontal == 0 && vertical == 0 &&
            (!ReferenceEquals(sender, Viewer) || (Viewer.Pannable && !DownKey(VirtualKey.Menu)))) return;
        Viewer.ReleasePan();
        if (!RootGrid.CapturePointer(e.Pointer)) return;
        _frameDrag = new(e.Pointer.PointerId, start, VisibleFrame(),
            horizontal, vertical, UpdateMinimumWindowSize());
        e.Handled = true;
    }

    private void ContinueFrameDrag(PointerRoutedEventArgs e)
    {
        if (_frameDrag is not { } drag || drag.PointerId != e.Pointer.PointerId) return;
        if (!e.GetCurrentPoint(RootGrid).Properties.IsLeftButtonPressed || !GetCursorPos(out var point))
        {
            EndFrameDrag();
            return;
        }
        int dx = point.X - drag.Start.X, dy = point.Y - drag.Start.Y;
        var r = drag.Bounds;
        if (drag.Horizontal == 0 && drag.Vertical == 0)
        {
            if (_picturePress != null || _holdPointer != null) return;
            AppWindow.Move(new PointInt32(r.X + dx - (_frameRegion?.Visible.X ?? 0),
                r.Y + dy - (_frameRegion?.Visible.Y ?? 0)));
        }
        else
        {
            int w = Math.Max(drag.Minimum.Width, r.Width + dx * drag.Horizontal);
            int h = Math.Max(drag.Minimum.Height, r.Height + dy * drag.Vertical);
            var (width, height) = FrameSource;
            if (width <= 0 || height <= 0 || GetWindowWorkArea() is not { } work) return;
            double scale = drag.Vertical == 0 ? w / width : drag.Horizontal == 0 ? h / height :
                Math.Abs(dx) >= Math.Abs(dy) ? w / width : h / height;
            SetMaximizedFrame(null);
            Viewer.SetFrameScale(Math.Min(scale, Math.Min(work.Width / width, work.Height / height)));
            w = (int)Math.Round(width * Viewer.ZoomScale);
            h = (int)Math.Round(height * Viewer.ZoomScale);
            int x = drag.Horizontal < 0 ? r.X + r.Width - w : drag.Horizontal > 0 ? r.X : r.X + r.Width / 2 - w / 2;
            int y = drag.Vertical < 0 ? r.Y + r.Height - h : drag.Vertical > 0 ? r.Y : r.Y + r.Height / 2 - h / 2;
            SizeFrame(work, new RectInt32(x, y, w, h));
        }
        e.Handled = true;
    }

    private void EndFrameDrag()
    {
        if (_frameDrag == null) return;
        _frameDrag = null;
        RootGrid.ReleasePointerCaptures();
    }

    private void SetupViewing()
    {
        Viewer.HoldZoomChanged += () =>
        {
            if (Viewer.HoldingZoom)
            {
                CancelLiveAuto();
                if (_displayMode == 0) HideFilmstrip();
                else HideFloatingBars();
            }
            UpdateGlassSuppression();
        };
        Viewer.FrameZoomChanged += FollowFrameZoom;
        Viewer.FrameLayoutChanged += () => { if (_displayMode == 1) SizeTurn(); };
        RootGrid.SizeChanged += (_, _) => { if (_displayMode != 0) UpdateOverlayBounds(); };
        foreach (var text in new[] { TitleText, IndexText, ResolutionText, ZoomText, FileSizeText })
            text.RegisterPropertyChangedCallback(TextBlock.TextProperty, (_, _) => QueuePhotoInfo());
        RootGrid.PointerExited += (_, e) =>
        {
            var p = e.GetCurrentPoint(RootGrid).Position;
            if (p.X >= 0 && p.Y >= 0 && p.X < RootGrid.ActualWidth && p.Y < RootGrid.ActualHeight) return;
            _edgeTimer?.Stop();
            if (!_barPressed && !_menuOpen && _frameDrag == null && !HasViewerPopup) HideFloatingBars();
            if (_treeOpen) _tree?.PointerLeftPanel();
        };
        RootGrid.AddHandler(UIElement.PointerPressedEvent,
            new PointerEventHandler((_, _) => { _edgeTimer?.Stop(); _barHideTimer?.Stop(); }), true);
        foreach (FrameworkElement bar in new FrameworkElement[] { AppTitleBar, StatusBar, FilmstripHost })
            bar.AddHandler(UIElement.PointerPressedEvent,
                new PointerEventHandler((_, e) => _barPressed = e.GetCurrentPoint(bar).Properties.IsLeftButtonPressed), true);
        RootGrid.AddHandler(UIElement.PointerCaptureLostEvent, new PointerEventHandler((_, _) => _barPressed = false), true);
        RootGrid.AddHandler(UIElement.PointerCanceledEvent, new PointerEventHandler((_, _) => _barPressed = false), true);
        ReleaseLink.RegisterPropertyChangedCallback(UIElement.VisibilityProperty, (_, _) => UpdateFrameTitle());
        _titleBackground = AppTitleBar.Background;
        bool treeButtonVisible = false;
        TreeGlassButton.VisualChanged += (_, _) =>
        {
            if (treeButtonVisible == TreeGlassButton.IsRevealed) return;
            treeButtonVisible = TreeGlassButton.IsRevealed;
            QueuePhotoInfo();
        };
        Viewer.RenderTransformOrigin = new Windows.Foundation.Point(.5,.5);
        Viewer.RenderTransform = _angle;
        ContentHost.SizeChanged += (_,_) =>
        {
            if (!_editing && (_displayMode == 2 || Viewer.Turns % 2 != 0)) SizeTurn();
            UpdateZoomMap();
        };
        Viewer.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(StartPictureClick), true);
        Viewer.PictureSurface.DragStarting += OnPictureDragStarting;
        Viewer.PictureSurface.PointerCaptureLost += OnPictureDragLost;
        Viewer.PictureSurface.PointerCanceled += OnPictureDragLost;
        RootGrid.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler((_,e) =>
        {
            if (ContinuePictureDrag(e)) return;
            CheckPictureDrag(e);
            if (_frameDrag != null) { ContinueFrameDrag(e); return; }
            if (_displayMode != 0) UpdateOverlayPointer(e);
        }), true);
        Viewer.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(BeginFrameDrag), true);
        RootGrid.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(BeginFrameDrag), true);
        RootGrid.AddHandler(UIElement.PointerReleasedEvent, new PointerEventHandler((_, e) =>
        {
            _barPressed = false;
            if (_pictureDrag?.Pointer.PointerId == e.Pointer.PointerId) CancelPictureDrag();
            if (_holdPointer == e.Pointer.PointerId) CancelLiveHold();
            FinishPictureClick(e);
            if (_frameDrag?.PointerId == e.Pointer.PointerId) EndFrameDrag();
            if (_displayMode != 0 && !AnyDialogOpen && !HasViewerPopup)
            {
                if (ZoomSlider.FocusState == FocusState.Pointer) Viewer.Focus(FocusState.Programmatic);
                var point = e.GetCurrentPoint(RootGrid).Position;
                if (point.X < 0 || point.X >= RootGrid.ActualWidth || point.Y < 0 || point.Y >= RootGrid.ActualHeight)
                    HideFloatingBars();
                else UpdateOverlayPointer(e);
            }
        }), true);
        RootGrid.PointerCaptureLost += (_, e) =>
        {
            if (_frameDrag?.PointerId == e.Pointer.PointerId)
            {
                _frameDrag = null;
                if (_holdPointer == e.Pointer.PointerId) CancelLiveHold();
            }
        };
    }
}
