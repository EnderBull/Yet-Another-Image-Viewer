// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Composition.SystemBackdrops;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.Graphics;
using Windows.System;
using WinRT.Interop;
using Yaiv.App.Interop;
using Yaiv.App.Settings;
using Microsoft.UI.Xaml.Controls;

namespace Yaiv.App.Controls;

internal sealed partial class SettingsWindow : Window, IDisposable
{
    private readonly Window _owner;
    private readonly nint _ownerHwnd;
    private readonly TaskCompletionSource<bool> _completion = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private bool _ownerDisabled;
    private bool _save;
    private bool _closed;

    private readonly PreferenceLibrary _library;
    private bool _asking, _discard;
    internal Func<bool>? HasChanges;
    internal Func<KeyRoutedEventArgs, bool>? HandleKey;
    internal XamlRoot DialogRoot => Root.XamlRoot;
    internal void SetNavigation(UIElement navigation, UIElement header)
    {
        Navigation.Content = navigation;
        PageHeader.Content = header;
    }
    internal Button ReviewButton => Review;

    public SettingsWindow(Window owner, ElementTheme theme, BitmapImage? icon, PreferenceLibrary library)
    {
        _library = library;
        InitializeComponent();
        _owner = owner;
        _ownerHwnd = WindowNative.GetWindowHandle(owner);
        Hwnd = WindowNative.GetWindowHandle(this);

        Root.RequestedTheme = theme;
        if (MicaController.IsSupported())
        {
            SystemBackdrop = new MicaBackdrop();
        }
        else
        {
            FallbackBackground.Visibility = Visibility.Visible;
        }

        ExtendsContentIntoTitleBar = true;
        SetTitleBar(TitleDragRegion);
        TitleIcon.Source = icon;
        string iconPath = Path.Combine(AppContext.BaseDirectory, "Assets", "app-icon.ico");
        if (File.Exists(iconPath))
        {
            AppWindow.SetIcon(iconPath);
        }
        if (AppWindow.Presenter is OverlappedPresenter presenter)
        {
            presenter.IsMinimizable = false;
            presenter.IsMaximizable = true;
            presenter.IsResizable = true;
        }
        AppWindow.TitleBar.PreferredHeightOption = TitleBarHeightOption.Standard;
        Root.ActualThemeChanged += (_, _) => ApplyFrameTheme();
        Root.Loaded += (_, _) =>
        {
            ApplyFrameTheme();
            CancelButton.Focus(FocusState.Programmatic);
        };
        Root.KeyDown += OnKeyDown;
        AppWindow.Closing += (sender, e) =>
        {
            if (!_save && !_discard && (_asking || HasChanges?.Invoke() == true))
            {
                e.Cancel = true;
                if (!_asking) DispatcherQueue.TryEnqueue(() => { if (!_asking) _ = AskCloseAsync(); });
                return;
            }
            RememberSize();
        };
        Closed += (_, _) =>
        {
            _closed = true;
            RestoreOwner();
            _completion.TrySetResult(_save);
        };
    }

    public nint Hwnd { get; }

    public async Task<bool> ShowModalAsync(UIElement content)
    {
        SettingsContent.Content = content;
        try
        {
            WindowChrome.SetOwner(Hwnd, _ownerHwnd);
            CenterOverOwner();
            // Leave an already disabled owner under the control of its existing modal window.
            _ownerDisabled = WindowChrome.IsWindowEnabled(_ownerHwnd);
            if (_ownerDisabled)
            {
                WindowChrome.SetEnabled(_ownerHwnd, false);
            }
            Activate();
            if (_library.LayoutNumber("max", 0, 0, 1) == 1 && AppWindow.Presenter is OverlappedPresenter p)
                p.Maximize();
            return await _completion.Task;
        }
        finally
        {
            RestoreOwner();
        }
    }

    public void Dispose()
    {
        if (!_closed)
        {
            Close();
        }
    }

    private void CenterOverOwner()
    {
        DisplayArea? display = DisplayArea.GetFromWindowId(_owner.AppWindow.Id, DisplayAreaFallback.Nearest);
        if (display is null)
        {
            return;
        }

        double scale = WindowChrome.DpiScale(_ownerHwnd);
        RectInt32 work = display.WorkArea;
        int width = Math.Min(work.Width, (int)Math.Round(_library.LayoutNumber("width", 1040, 640, 6000) * scale));
        int height = Math.Min(work.Height, (int)Math.Round(_library.LayoutNumber("height", 740, 460, 4000) * scale));
        if (AppWindow.Presenter is OverlappedPresenter presenter)
        {
            presenter.PreferredMinimumWidth = Math.Min(work.Width, (int)Math.Round(640 * scale));
            presenter.PreferredMinimumHeight = Math.Min(work.Height, (int)Math.Round(460 * scale));
        }
        PointInt32 ownerPosition = _owner.AppWindow.Position;
        SizeInt32 ownerSize = _owner.AppWindow.Size;
        int x = Math.Clamp(ownerPosition.X + (ownerSize.Width - width) / 2, work.X, work.X + work.Width - width);
        int y = Math.Clamp(ownerPosition.Y + (ownerSize.Height - height) / 2, work.Y, work.Y + work.Height - height);
        AppWindow.MoveAndResize(new RectInt32(x, y, width, height));
    }

    private void ApplyFrameTheme()
    {
        bool dark = Root.ActualTheme == ElementTheme.Dark;
        WindowChrome.SetImmersiveDarkMode(Hwnd, dark);
        WindowChrome.ApplyCaptionButtonColors(AppWindow.TitleBar, dark);
    }

    private void RestoreOwner()
    {
        if (!_ownerDisabled)
        {
            return;
        }
        _ownerDisabled = false;
        WindowChrome.SetEnabled(_ownerHwnd, true);
        WindowChrome.BringToForeground(_ownerHwnd);
    }

    private void OnKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (_asking || HandleKey?.Invoke(e) == true) return;
        if (e.Key == VirtualKey.Escape)
        {
            e.Handled = true;
            RequestClose();
        }
    }

    private void RememberSize()
    {
        bool maximized = AppWindow.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Maximized };
        _library.Layout["max"] = maximized ? 1 : 0;
        if (!maximized)
        {
            double scale = WindowChrome.DpiScale(Hwnd);
            _library.Layout["width"] = (int)Math.Round(AppWindow.Size.Width / scale);
            _library.Layout["height"] = (int)Math.Round(AppWindow.Size.Height / scale);
        }
        _library.SaveLayout();
    }

    private async Task AskCloseAsync()
    {
        _asking = true;
        try
        {
            var dialog = new ContentDialog { XamlRoot = Root.XamlRoot, RequestedTheme = Root.RequestedTheme,
                Title = "保存对设置的更改？", PrimaryButtonText = "保存", SecondaryButtonText = "放弃更改",
                CloseButtonText = "继续编辑", DefaultButton = ContentDialogButton.Primary };
            var choice = await dialog.ShowAsync();
            if (choice == ContentDialogResult.Primary) SaveAndClose();
            else if (choice == ContentDialogResult.Secondary) { _discard = true; RememberSize(); Close(); }
        }
        catch (System.Runtime.InteropServices.COMException) { }
        finally { _asking = false; }
    }

    private void RequestClose()
    {
        if (HasChanges?.Invoke() == true) _ = AskCloseAsync();
        else { RememberSize(); Close(); }
    }

    private void Save_Click(object sender, RoutedEventArgs e) => SaveAndClose();

    internal void SaveAndClose()
    {
        RememberSize();
        _save = true;
        Close();
    }

    private void Cancel_Click(object sender, RoutedEventArgs e) => CloseForInstallOrCancel();

    internal void CloseForInstallOrCancel()
    {
        _discard = true;
        RememberSize();
        Close();
    }
}
