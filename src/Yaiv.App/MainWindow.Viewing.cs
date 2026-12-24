// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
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
        if (Viewer.Turns != turns || _turnAnimation != null) LayoutTurn(turns, false);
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
        LayoutTurn(next, true, step);
        if (_displayMode == 1) FitBorderless();
    }

    private void SizeTurn()
    {
        double d = (Viewer.Turns & 1) == 0 ? 0 : (ContentHost.ActualWidth - ContentHost.ActualHeight) / 2;
        Viewer.Margin = new Thickness(d, -d, d, -d);
    }

    private void LayoutTurn(int turns, bool animate, int step = 0)
    {
        _turnAnimation?.Stop();
        _turnAnimation = null;
        Viewer.Turns = turns;
        SizeTurn();
        _angle.Angle = turns * 90;
        if (!animate) return;
        var a = new DoubleAnimation
        {
            From = (turns - step) * 90, To = turns * 90, Duration = TimeSpan.FromMilliseconds(200),
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut }, FillBehavior = FillBehavior.Stop
        };
        Storyboard.SetTarget(a, _angle);
        Storyboard.SetTargetProperty(a, "Angle");
        _turnAnimation = new Storyboard();
        _turnAnimation.Children.Add(a);
        _turnAnimation.Begin();
    }

    private void AddViewCommands(MenuFlyout menu)
    {
        void Add(string text, string key, Action action)
        {
            var item = new MenuFlyoutItem { Text = text, KeyboardAcceleratorTextOverride = key };
            item.Click += (_,_) => action();
            menu.Items.Add(item);
        }
        Add("适应宽度", "W", () => Viewer.FitWidth());
        Add(_displayMode == 2 ? "退出全屏" : "全屏", "F11", () => ToggleDisplay(2));
    }

    private bool HandleViewKey(VirtualKey key, bool repeat)
    {
        switch (key)
        {
            case VirtualKey.R: if (!repeat) Turn(DownKey(VirtualKey.Shift) ? -1 : 1); break;
            case VirtualKey.W: if (!repeat) Viewer.FitWidth(); break;
            case VirtualKey.F10: if (!repeat) ToggleDisplay(1); break;
            case VirtualKey.F11: if (!repeat) ToggleDisplay(2); break;
            case VirtualKey.Escape when _displayMode != 0: if (!repeat) SetDisplay(0); break;
            default: return false;
        }
        return true;
    }

    private void ExitViewing()
    {
        SetDisplay(0);
        ViewTools.Visibility = Visibility.Collapsed;
        LayoutTurn(0, false);
    }

    private void ToggleDisplay(int mode) => SetDisplay(_displayMode == mode ? 0 : mode);
    private void SetDisplay(int mode)
    {
        if (mode == _displayMode || mode is < 0 or > 2 || _closing) return;
        if (_displayMode != 0)
        {
            if (_displayMode == 1)
            {
                EndFrameDrag();
                WindowChrome.SetBorderless(WindowNative.GetWindowHandle(this), false);
            }
            if (_displayMode == 2) AppWindow.SetPresenter(AppWindowPresenterKind.Default);
            _displayMode = 0;
            if (AppWindow.Presenter is OverlappedPresenter old) old.SetBorderAndTitleBar(true, true);
            ExtendsContentIntoTitleBar = true;
            SetTitleBar(TitleDragArea);
            UpdateMinimumWindowSize();
            if (_normalBounds is { } rect) AppWindow.MoveAndResize(rect);
            if (_maximized && AppWindow.Presenter is OverlappedPresenter restored) restored.Maximize();
        }
        if (mode != 0 && AppWindow.Presenter is OverlappedPresenter presenter)
        {
            _maximized = presenter.State == OverlappedPresenterState.Maximized;
            if (_maximized) presenter.Restore();
            var pos = AppWindow.Position;
            _normalBounds = new RectInt32(pos.X, pos.Y, AppWindow.Size.Width, AppWindow.Size.Height);
            SetTitleBar(null);
            ExtendsContentIntoTitleBar = false;
            _displayMode = mode;
            if (mode == 2) AppWindow.SetPresenter(AppWindowPresenterKind.FullScreen);
            else
            {
                UpdateMinimumWindowSize();
                presenter.SetBorderAndTitleBar(false, false);
                WindowChrome.SetBorderless(WindowNative.GetWindowHandle(this), true);
                FitBorderless();
            }
        }
        FullscreenIcon.Glyph = _displayMode == 2 ? "\uE73F" : "\uE740";
        FullscreenLabel.Text = _displayMode == 2 ? "退出全屏" : "全屏";
        bool plain = _displayMode == 0;
        Grid.SetRow(AppTitleBar, plain ? 0 : 1);
        Grid.SetRow(StatusBar, plain ? 2 : 1);
        AppTitleBar.VerticalAlignment = VerticalAlignment.Top;
        StatusBar.VerticalAlignment = VerticalAlignment.Bottom;
        AppTitleBar.Background = plain ? _titleBackground : StatusBar.Background;
        AppTitleBar.Visibility = StatusBar.Visibility = plain ? Visibility.Visible : Visibility.Collapsed;
        Viewer.Focus(FocusState.Programmatic);
    }

    private void FitBorderless()
    {
        if (_normalBounds is not { } rect || Viewer.SourceHeight <= 0 || Viewer.SourceWidth <= 0) return;
        double ratio = Viewer.SourceWidth / Viewer.SourceHeight;
        if ((Viewer.Turns & 1) != 0) ratio = 1 / ratio;
        int w = (int)Math.Round(Math.Min(rect.Width, rect.Height * ratio));
        int h = (int)Math.Round(Math.Min(rect.Height, rect.Width / ratio));
        AppWindow.Resize(new SizeInt32(Math.Max(1,w), Math.Max(1,h)));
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
        if (_displayMode != 1 || AnyDialogOpen || _frameDrag != null ||
            e.Pointer.PointerDeviceType != PointerDeviceType.Mouse) return;
        var point = e.GetCurrentPoint(RootGrid);
        if (!point.Properties.IsLeftButtonPressed || !GetCursorPos(out var start)) return;
        var p = point.Position;
        int horizontal = p.X < 6 ? -1 : p.X >= RootGrid.ActualWidth - 6 ? 1 : 0;
        int vertical = p.Y < 6 ? -1 : p.Y >= RootGrid.ActualHeight - 6 ? 1 : 0;
        // Only the canvas can start a move. Edges are available over both bars.
        if (horizontal == 0 && vertical == 0 &&
            (!ReferenceEquals(sender, Viewer) || (Viewer.Pannable && !DownKey(VirtualKey.Menu)))) return;
        Viewer.ReleasePan();
        if (!RootGrid.CapturePointer(e.Pointer)) return;
        var pos = AppWindow.Position;
        var size = AppWindow.Size;
        _frameDrag = new(e.Pointer.PointerId, start, new RectInt32(pos.X, pos.Y, size.Width, size.Height),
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
            AppWindow.Move(new PointInt32(r.X + dx, r.Y + dy));
        else
        {
            int w = Math.Max(drag.Minimum.Width, r.Width + dx * drag.Horizontal);
            int h = Math.Max(drag.Minimum.Height, r.Height + dy * drag.Vertical);
            AppWindow.MoveAndResize(new RectInt32(drag.Horizontal < 0 ? r.X + r.Width - w : r.X,
                drag.Vertical < 0 ? r.Y + r.Height - h : r.Y, w, h));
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
        _titleBackground = AppTitleBar.Background;
        Viewer.RenderTransformOrigin = new Windows.Foundation.Point(.5,.5);
        Viewer.RenderTransform = _angle;
        ContentHost.SizeChanged += (_,_) => { if (!_editing && Viewer.Turns % 2 != 0) SizeTurn(); };
        RootGrid.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler((_,e) =>
        {
            if (_frameDrag != null) { ContinueFrameDrag(e); return; }
            if (_displayMode == 0 || AnyDialogOpen) return;
            double y = e.GetCurrentPoint(RootGrid).Position.Y;
            AppTitleBar.Visibility = y <= 36 ? Visibility.Visible : Visibility.Collapsed;
            StatusBar.Visibility = y >= RootGrid.ActualHeight - 43 ? Visibility.Visible : Visibility.Collapsed;
        }), true);
        Viewer.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(BeginFrameDrag), true);
        RootGrid.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler(BeginFrameDrag), true);
        RootGrid.AddHandler(UIElement.PointerReleasedEvent, new PointerEventHandler((_, e) =>
        {
            if (_frameDrag?.PointerId == e.Pointer.PointerId) EndFrameDrag();
        }), true);
        RootGrid.PointerCaptureLost += (_, e) =>
        {
            if (_frameDrag?.PointerId == e.Pointer.PointerId) _frameDrag = null;
        };
    }
}
