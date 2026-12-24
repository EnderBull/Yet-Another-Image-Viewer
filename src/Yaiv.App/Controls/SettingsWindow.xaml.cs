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

namespace Yaiv.App.Controls;

internal sealed partial class SettingsWindow : Window, IDisposable
{
    private readonly Window _owner;
    private readonly nint _ownerHwnd;
    private readonly TaskCompletionSource<bool> _completion = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private bool _ownerDisabled;
    private bool _save;
    private bool _closed;

    public SettingsWindow(Window owner, ElementTheme theme, BitmapImage? icon)
    {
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
            presenter.IsMaximizable = false;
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
        int width = Math.Min(work.Width, (int)Math.Round(740 * scale));
        int height = Math.Min(work.Height, (int)Math.Round(580 * scale));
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
        if (e.Key == VirtualKey.Escape)
        {
            e.Handled = true;
            Close();
        }
    }

    private void Save_Click(object sender, RoutedEventArgs e) => SaveAndClose();

    internal void SaveAndClose()
    {
        _save = true;
        Close();
    }

    private void Cancel_Click(object sender, RoutedEventArgs e) => Close();
}
