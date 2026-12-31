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

    private uint? _holdPointer;
    private bool _holdDue;
    private Microsoft.UI.Dispatching.DispatcherQueueTimer? _liveHoldTimer;
    private bool LiveHoldEnabled => AppConfig.Browse.LiveHold && !Viewer.Bindings.HoldZoom &&
        (_liveSource != null || _liveProbe != null);

    private void ArmLiveHold(PointerRoutedEventArgs e)
    {
        if (_holdPointer != null) CancelLiveHold();
        if (!LiveHoldEnabled || Viewer.Pannable || Viewer.ShowingAstroGrid || _playing) return;
        _holdPointer = e.Pointer.PointerId;
        Microsoft.UI.Dispatching.DispatcherQueueTimer? timer = null;
        timer = CreateTimer(TimeSpan.FromMilliseconds(300), () =>
        {
            if (_liveHoldTimer == timer) BeginLiveHold();
        });
        _liveHoldTimer = timer;
        timer.Start();
    }

    private void BeginLiveHold()
    {
        if (_holdPointer == null || !LiveHoldEnabled || !CanPreviewLive) return;
        _holdDue = true;
        if (_liveSource == null) return;
        _picturePress = _firstClick = null;
        _clickTimer?.Stop();
        if (_livePlaying && _liveTrigger == LiveTrigger.Automatic && !Viewer.LivePaused)
        {
            _liveTrigger = LiveTrigger.Hold;
            Viewer.HoldLiveEnd = true;
            _liveMuted = AppConfig.Browse.LivePhotoMuted;
            Viewer.SetLiveMuted(_liveMuted);
            UpdateImageTools();
        }
        else StartLiveEffect(LiveTrigger.Hold);
    }

    private void CancelLiveHold()
    {
        _liveHoldTimer?.Stop();
        _liveHoldTimer = null;
        _holdPointer = null;
        _holdDue = false;
        if (_liveTrigger == LiveTrigger.Hold) StopLivePhotoPlayback();
    }

    private bool PictureInputAllowed => _viewerMode && !_editing && !_editorStarting && !_closing &&
        !AnyDialogOpen && !HasViewerPopup && Viewer.HasPresentedImage && !Viewer.HoldingZoom;

    private bool ClickAllowed => PictureInputAllowed &&
        (Viewer.Bindings.Mouse[ViewerBindings.SingleClick] != ViewAction.None || Viewer.Bindings.DragPictureOut || LiveHoldEnabled);

    private void StartPictureClick(object sender, PointerRoutedEventArgs e)
    {
        if (!PictureInputAllowed || e.Pointer.PointerDeviceType != Microsoft.UI.Input.PointerDeviceType.Mouse ||
            DownKey(VirtualKey.Menu)) return;
        var pt = e.GetCurrentPoint(Viewer);
        bool middle = pt.Properties.PointerUpdateKind == Microsoft.UI.Input.PointerUpdateKind.MiddleButtonPressed;
        if (middle)
        {
            if (!Viewer.Bindings.MiddleHoldZoom || pt.Properties.IsLeftButtonPressed) return;
        }
        else if (!ClickAllowed || pt.Properties.PointerUpdateKind != Microsoft.UI.Input.PointerUpdateKind.LeftButtonPressed) return;
        _picturePress = null;
        if (!Viewer.ContainsImagePoint(pt.Position)) return;
        var root = e.GetCurrentPoint(RootGrid).Position;
        if (_displayMode == 1 && (root.X < 6 || root.Y < 6 ||
            root.X >= RootGrid.ActualWidth - 6 || root.Y >= RootGrid.ActualHeight - 6)) return;
        if (!middle) ArmLiveHold(e);
        if (!middle && Viewer.Bindings.DragPictureOut)
        {
            ArmPictureDrag(e, pt.Position);
            if (_pictureDrag == null) CancelLiveHold();
            return;
        }
        if (middle || Viewer.Bindings.HoldZoom)
        {
            CancelPictureClick();
            if (_turnAnimation == null && _frameDrag == null && Viewer.BeginHoldZoom(e, VisibleImageView()))
                e.Handled = true;
            return;
        }
        if (_holdPointer != null && _displayMode != 1 && !Viewer.PictureSurface.CapturePointer(e.Pointer))
            CancelLiveHold();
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
        {
            _picturePress = null;
            CancelLiveHold();
        }
    }

    private void CancelPictureClick()
    {
        CancelLiveHold();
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
        // The viewer handles native double taps when no single-click action is bound.
        if (single == ViewAction.None) return;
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
