// SPDX-License-Identifier: GPL-3.0-or-later
using System.Numerics;
using Microsoft.UI;
using Microsoft.UI.Composition.SystemBackdrops;
using Microsoft.UI.Dispatching;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;
using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.ApplicationModel.DataTransfer;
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

namespace Yaiv.App;

/// <summary>
/// Phase 1 main window: Mica + merged title bar (file name only), empty-launch
/// welcome canvas with one magnetic "open" button, drag &amp; drop, command-line
/// open, natural-order arrow-key browsing and the auto-hiding bottom bar.
/// </summary>
public sealed partial class MainWindow : Window
{
    private const string AppName = "盯帧";
    private const double BarRevealDistance = 140;  // DIPs from the bottom edge
    private static readonly TimeSpan DwellDelay = TimeSpan.FromMilliseconds(180);
    private static readonly TimeSpan BarHideDelay = TimeSpan.FromMilliseconds(700);
    private static readonly TimeSpan HintDuration = TimeSpan.FromMilliseconds(1400);

    private readonly ImageLoader _loader;
    private readonly DispatcherQueueTimer _dwellTimer;
    private readonly DispatcherQueueTimer _barHideTimer;
    private readonly DispatcherQueueTimer _hintTimer;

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
    private bool _barVisible;
    private bool _pointerOverBar;

    public MainWindow(string? initialPath)
    {
        InitializeComponent();

        _loader = new ImageLoader(DispatcherQueue, OnPreviewFrame, OnFullFrame);
        _dwellTimer = CreateTimer(DwellDelay, OnDwellElapsed);
        _barHideTimer = CreateTimer(BarHideDelay, HideBar);
        _hintTimer = CreateTimer(HintDuration, () => HintToast.Opacity = 0);
        _ = new MagneticEffect(MagnetArea, OpenButton, OpenButtonContent);  // lives as long as its event subscriptions

        SetupWindowChrome();

        RootGrid.PreviewKeyDown += OnPreviewKeyDown;
        RootGrid.PreviewKeyUp += OnPreviewKeyUp;
        RootGrid.DragOver += OnDragOver;
        RootGrid.DragLeave += (_, _) => DropOverlay.Opacity = 0;
        RootGrid.Drop += OnDrop;

        ContentHost.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler(OnContentPointerMoved), handledEventsToo: true);
        ContentHost.PointerExited += (_, _) => ScheduleHideBar();
        BottomBar.PointerEntered += (_, _) => { _pointerOverBar = true; ShowBar(); };
        BottomBar.PointerExited += (_, _) => { _pointerOverBar = false; ScheduleHideBar(); };
        BottomBar.Translation = new Vector3(0, 8, 0);

        Viewer.ViewChanged += (_, _) => UpdateZoomText();
        Viewer.FullResolutionWanted += (_, _) => RequestFullIfNeeded();
        Viewer.NavigateRequested += (_, direction) => Navigate(direction < 0 ? NavCommand.Previous : NavCommand.Next, isRepeat: false);

        Closed += (_, _) =>
        {
            _dwellTimer.Stop();
            _barHideTimer.Stop();
            _hintTimer.Stop();
            _loader.Dispose();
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
        IndexText.Text = index >= 0 && count > 0 ? $"{index + 1} / {count}" : string.Empty;
    }

    private void UpdateZoomText()
    {
        ZoomText.Text = Viewer.HasImage ? $"{Math.Round(Viewer.ZoomScale * 100):0}%" : "—";
    }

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
            int index = list.CurrentIndex;
            if (isFile && index >= 0 && string.Equals(list.GetPath(index), _currentPath, StringComparison.OrdinalIgnoreCase))
            {
                _currentIndex = index;  // already decoding / shown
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
        WelcomePanel.Visibility = Visibility.Collapsed;
        WelcomeError.Visibility = Visibility.Collapsed;
        Viewer.Visibility = Visibility.Visible;
        BottomBar.Visibility = Visibility.Visible;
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

    /// <param name="isRepeat">Auto-repeat of a held key (no boundary hint).</param>
    /// <param name="fromHeldKey">Called from an arrow key that is still down: the full-resolution
    /// decode waits for key-up so it does not compete with continuous browsing.</param>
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
        RequestPreview(path, index);
    }

    private void RequestPreview(string path, int index)
    {
        _sequence++;
        _loader.CancelFull();
        (uint width, uint height) = PreviewBox();
        _loader.RequestPreview(_sequence, index, path, width, height);
        RestartDwellTimer();
    }

    /// <summary>Preview decode size = the canvas in physical pixels (window client area before first layout).</summary>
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
            if (frame.Sequence < _shownSequence)
            {
                return;  // an even newer frame is already on screen
            }
            _shownSequence = frame.Sequence;
            UpdateTitle(frame.Path);
            UpdateIndexText(frame.Index >= 0 ? frame.Index : _currentIndex);

            if (!frame.Succeeded)
            {
                Viewer.ShowError(DescribeStatus(frame.Status), frame.Path);
                UpdateZoomText();
                return;
            }
            NativeImageInfo info = frame.Image!.Info;
            Viewer.BeginImage(info.SourceWidth, info.SourceHeight);
            Viewer.SetPreview(frame.Image);
        }
    }

    private void OnFullFrame(DecodedFrame frame)
    {
        using (frame)
        {
            if (frame.Sequence != _sequence || frame.Sequence != _shownSequence || !frame.Succeeded)
            {
                return;
            }
            Viewer.SetFull(frame.Image!);
        }
    }

    private void RestartDwellTimer()
    {
        _dwellTimer.Stop();
        _dwellTimer.Start();
    }

    /// <summary>Two-stage display: after the user stops on an image, decode it at full resolution in the background.</summary>
    private void OnDwellElapsed()
    {
        if (_arrowHeld)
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
        if (_currentPath is null || _shownSequence != _sequence || _fullRequestedSequence == _sequence ||
            !Viewer.NeedsFullResolution)
        {
            return;
        }
        _fullRequestedSequence = _sequence;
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
        if (!_viewerMode)
        {
            return;
        }
        switch (e.Key)
        {
            case VirtualKey.Left:
            case VirtualKey.PageUp:
                Navigate(NavCommand.Previous, repeat, fromHeldKey: true);
                e.Handled = true;
                break;
            case VirtualKey.Right:
            case VirtualKey.PageDown:
                Navigate(NavCommand.Next, repeat, fromHeldKey: true);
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
        }
    }

    private void OnPreviewKeyUp(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key is VirtualKey.Left or VirtualKey.Right or VirtualKey.PageUp or VirtualKey.PageDown)
        {
            _arrowHeld = false;
            RestartDwellTimer();
        }
    }

    // ================================================================== bottom bar & hint

    private void OnContentPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (!_viewerMode)
        {
            return;
        }
        double y = e.GetCurrentPoint(ContentHost).Position.Y;
        if (y >= ContentHost.ActualHeight - BarRevealDistance)
        {
            ShowBar();
        }
        else if (!_pointerOverBar)
        {
            ScheduleHideBar();
        }
    }

    private void ShowBar()
    {
        _barHideTimer.Stop();
        if (_barVisible || !_viewerMode)
        {
            return;
        }
        _barVisible = true;
        BottomBar.IsHitTestVisible = true;
        BottomBar.Opacity = 1;
        BottomBar.Translation = Vector3.Zero;
    }

    private void ScheduleHideBar()
    {
        if (!_barVisible || _barHideTimer.IsRunning)
        {
            return;
        }
        _barHideTimer.Start();
    }

    private void HideBar()
    {
        if (_pointerOverBar || !_barVisible)
        {
            return;
        }
        _barVisible = false;
        BottomBar.IsHitTestVisible = false;
        BottomBar.Opacity = 0;
        BottomBar.Translation = new Vector3(0, 8, 0);
    }

    private void ShowHint(string text)
    {
        HintText.Text = text;
        HintToast.Opacity = 1;
        _hintTimer.Stop();
        _hintTimer.Start();
    }

    private void PrevButton_Click(object sender, RoutedEventArgs e) => Navigate(NavCommand.Previous, isRepeat: false);

    private void NextButton_Click(object sender, RoutedEventArgs e) => Navigate(NavCommand.Next, isRepeat: false);

    private void FitButton_Click(object sender, RoutedEventArgs e) => Viewer.FitToWindow();

    private void ActualSizeButton_Click(object sender, RoutedEventArgs e) => Viewer.ZoomToActualSize();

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
