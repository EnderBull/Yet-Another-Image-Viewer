// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Microsoft.UI.Xaml.Input;
using Windows.Foundation;
using Windows.System;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    [DllImport("user32.dll")]
    private static extern uint GetDoubleClickTime();
    [DllImport("user32.dll")]
    private static extern int GetSystemMetrics(int index);

    private sealed record PicturePress(uint Id, Point Anchor, long Time, int Sequence, int Mode, double Scale);
    private PicturePress? _picturePress, _firstClick;
    private Microsoft.UI.Dispatching.DispatcherQueueTimer? _clickTimer;

    private bool ClickAllowed => _viewerMode && !_editing && !_editorStarting && !_closing &&
        !AnyDialogOpen && !HasViewerPopup && Viewer.HasPresentedImage &&
        (Viewer.Bindings.Mouse[ViewerBindings.SingleClick] != ViewAction.None || Viewer.Bindings.DragPictureOut);

    private void StartPictureClick(object sender, PointerRoutedEventArgs e)
    {
        _picturePress = null;
        if (!ClickAllowed || e.Pointer.PointerDeviceType != Microsoft.UI.Input.PointerDeviceType.Mouse ||
            DownKey(VirtualKey.Menu)) return;
        var pt = e.GetCurrentPoint(Viewer);
        if (pt.Properties.PointerUpdateKind != Microsoft.UI.Input.PointerUpdateKind.LeftButtonPressed ||
            !Viewer.ContainsImagePoint(pt.Position)) return;
        var root = e.GetCurrentPoint(RootGrid).Position;
        if (_displayMode == 1 && (root.X < 6 || root.Y < 6 ||
            root.X >= RootGrid.ActualWidth - 6 || root.Y >= RootGrid.ActualHeight - 6)) return;
        if (Viewer.Bindings.DragPictureOut)
        {
            ArmPictureDrag(e, pt.Position);
            return;
        }
        if (Viewer.Bindings.HoldZoom)
        {
            CancelPictureClick();
            if (_turnAnimation == null && _frameDrag == null && Viewer.BeginHoldZoom(e, VisibleImageView()))
                e.Handled = true;
            return;
        }
        _picturePress = new(e.Pointer.PointerId, pt.Position, Environment.TickCount64,
            _sequence, _displayMode, RootGrid.XamlRoot.RasterizationScale);
    }

    internal static bool BeyondDrag(double dx, double dy, double scale) =>
        Math.Abs(dx * scale) >= Math.Max(1, GetSystemMetrics(68)) || // SM_CXDRAG
        Math.Abs(dy * scale) >= Math.Max(1, GetSystemMetrics(69));

    private void CheckPictureDrag(PointerRoutedEventArgs e)
    {
        if (_picturePress is not { } p || p.Id != e.Pointer.PointerId) return;
        var point = e.GetCurrentPoint(Viewer).Position;
        if (BeyondDrag(point.X - p.Anchor.X, point.Y - p.Anchor.Y, p.Scale))
            _picturePress = null;
    }

    private void CancelPictureClick()
    {
        CancelPictureDrag();
        _picturePress = _firstClick = null;
        _clickTimer?.Stop();
    }

    private void FinishPictureClick(PointerRoutedEventArgs e)
    {
        CheckPictureDrag(e);
        if (_picturePress is not { } p || p.Id != e.Pointer.PointerId) return;
        _picturePress = null;
        if (!ClickAllowed || p.Sequence != _sequence || p.Mode != _displayMode ||
            e.GetCurrentPoint(Viewer).Properties.PointerUpdateKind != Microsoft.UI.Input.PointerUpdateKind.LeftButtonReleased)
            return;
        var single = Viewer.Bindings.Mouse[ViewerBindings.SingleClick];
        var twice = Viewer.Bindings.Mouse[0];
        if (twice == ViewAction.None) { ApplyClick(p, single); return; }
        var first = _firstClick;
        CancelPictureClick();
        if (first != null && p.Sequence == first.Sequence && p.Mode == first.Mode &&
            p.Time - first.Time <= GetDoubleClickTime() &&
            Math.Abs(first.Anchor.X - p.Anchor.X) * p.Scale * 2 <= GetSystemMetrics(36) &&
            Math.Abs(first.Anchor.Y - p.Anchor.Y) * p.Scale * 2 <= GetSystemMetrics(37))
        {
            if (twice != single) ApplyClick(p, twice);
            return;
        }
        if (first != null && single != twice) ApplyClick(first, single);
        _firstClick = p;
        if (single == twice) ApplyClick(p, single);
        // A queued tick from an earlier gesture cannot act on a later photo.
        _clickTimer = CreateTimer(TimeSpan.FromMilliseconds(GetDoubleClickTime()), () =>
        {
            if (_firstClick != p) return;
            _firstClick = null;
            if (single != twice) ApplyClick(p, single);
        });
        _clickTimer.Start();
    }

    private void ApplyClick(PicturePress p, ViewAction action)
    {
        if (!ClickAllowed || _sequence != p.Sequence || _displayMode != p.Mode) return;
        if (action == ViewAction.ToggleZoom) Viewer.ToggleZoom(p.Anchor);
        else RunViewAction(action);
    }
}
