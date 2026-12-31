// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Input;
using Microsoft.UI.Xaml.Input;
using Windows.Foundation;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

public sealed partial class ImageViewer
{
    private Pointer? _holdPointer;
    private bool _middleHold;
    private NativeViewport _beforeHold;
    private NativeViewport _holdArea;
    private Point _holdPoint;
    private InputCursor? _transparentCursor;
    internal bool HoldingZoom => _holdPointer is not null;
    internal event Action? HoldZoomChanged;

    // Scoped to the viewer, without changing the display counter for the input queue.
    private InputCursor HoldCursor => !Bindings.HideCursorOnHold ? _arrowCursor :
        _transparentCursor ??= InputDesktopResourceCursor.CreateFromModule(
            Path.Combine(AppContext.BaseDirectory, "Yaiv.Native.dll"), 101);

    internal bool BeginHoldZoom(PointerRoutedEventArgs e, NativeViewport visible)
    {
        // A scrollable page keeps its grab-and-pan gesture, including fit-width comics.
        if (!HasPresentedImage || _astroGrid || _panning || Pannable || HoldingZoom ||
            (Bindings.HoldZoomFactor == 0 && _viewport.Scale >= 1)) return false;
        var point = e.GetCurrentPoint(Host).Position;
        // WinUI can keep the cursor present at capture until the next mouse move.
        ProtectedCursor = HoldCursor;
        if (!Host.CapturePointer(e.Pointer))
        {
            ProtectedCursor = _arrowCursor;
            return false;
        }
        StopAnimation();
        _middleHold = e.GetCurrentPoint(Host).Properties.PointerUpdateKind == PointerUpdateKind.MiddleButtonPressed;
        _holdPointer = e.Pointer;
        _beforeHold = _viewport;
        _holdArea = visible;
        HoldZoomChanged?.Invoke();
        FollowHoldZoom(point);
        return true;
    }

    private void FollowHoldZoom(Point point)
    {
        _holdPoint = point;
        _lastCanvasPointer = point;
        // Always anchor against the unmagnified image. Incremental pan would move
        // the paper instead of the field of view and accumulate error at the edges.
        double r = RasterScale;
        double left = (_beforeHold.ViewWidth - _holdArea.ViewWidth) / 2;
        double top = (_beforeHold.ViewHeight - _holdArea.ViewHeight) / 2;
        _viewport = _holdArea.MagnifiedAt(Bindings.HoldZoomFactor, point.X * r - left, point.Y * r - top);
        _viewport.ViewWidth = _beforeHold.ViewWidth;
        _viewport.ViewHeight = _beforeHold.ViewHeight;
        _viewport.OffsetX += left;
        _viewport.OffsetY += top;
        _targetScale = _viewport.Scale;
        ApplyView(remember: false);
    }

    internal void EndHoldZoom(bool release = true)
    {
        if (_holdPointer is not { } pointer) return;
        _holdPointer = null;
        _viewport = _beforeHold;
        _targetScale = _viewport.Scale;
        if (release) Host.ReleasePointerCapture(pointer);
        ApplyView(remember: false);
        HoldZoomChanged?.Invoke();
    }
}
