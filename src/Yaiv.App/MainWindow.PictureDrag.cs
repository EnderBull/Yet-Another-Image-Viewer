// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;
using Windows.ApplicationModel.DataTransfer;
using Windows.Foundation;
using Windows.Storage;
using Windows.Storage.Streams;
using Yaiv.App.Controls;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private sealed record PictureDrag(Pointer Pointer, Point Anchor, double Scale, int Sequence, int Mode, string Path);
    private PictureDrag? _pictureDrag;
    private PictureDrag? _outgoingPicture;

    private bool CanDragPicture => ClickAllowed && Viewer.Bindings.DragPictureOut && !Viewer.Pannable &&
        !Viewer.ShowingAstroGrid && !_playing && _turnAnimation == null && _frameDrag == null &&
        _shownSequence == _sequence && _shownIndex == _currentIndex;

    private void ArmPictureDrag(PointerRoutedEventArgs e, Point anchor)
    {
        if (!CanDragPicture || _currentPath is not { } path || _outgoingPicture != null ||
            !Viewer.PictureSurface.CapturePointer(e.Pointer)) return;
        _pictureDrag = new(e.Pointer, anchor, RootGrid.XamlRoot.RasterizationScale, _sequence, _displayMode, path);
    }

    private void OnPictureDragLost(object sender, PointerRoutedEventArgs e)
    {
        if (_holdPointer == e.Pointer.PointerId) CancelLiveHold();
        if (_pictureDrag?.Pointer.PointerId == e.Pointer.PointerId) _pictureDrag = null;
    }

    private void CancelPictureDrag()
    {
        if (_pictureDrag is not { } drag) return;
        CancelLiveHold();
        _pictureDrag = null;
        Viewer.PictureSurface.ReleasePointerCapture(drag.Pointer);
    }

    private bool ContinuePictureDrag(PointerRoutedEventArgs e)
    {
        if (_pictureDrag is not { } drag || drag.Pointer.PointerId != e.Pointer.PointerId) return false;
        var pt = e.GetCurrentPoint(Viewer.PictureSurface);
        if (!pt.Properties.IsLeftButtonPressed || !CanDragPicture || drag.Mode != _displayMode ||
            drag.Sequence != _sequence || drag.Path != _currentPath)
        {
            CancelPictureDrag();
            return false;
        }
        double dx = pt.Position.X - drag.Anchor.X, dy = pt.Position.Y - drag.Anchor.Y;
        if (_liveTrigger == LiveTrigger.Hold ? Math.Max(Math.Abs(dx), Math.Abs(dy)) < 12
            : !BeyondDrag(dx, dy, drag.Scale)) return true;
        if (_livePlaying || _liveProbe != null) StopLivePhotoPlayback();
        CancelPictureDrag();
        e.Handled = true;
        if (!BlockBookChanges() && IsShownFile(drag.Path, drag.Sequence)) _ = DragPictureAsync(drag, pt);
        return true;
    }

    private async Task DragPictureAsync(PictureDrag drag, PointerPoint point)
    {
        using var operation = TrackFileOperation();
        _outgoingPicture = drag;
        try
        {
            HideFilmstrip();
            await Viewer.PictureSurface.StartDragAsync(point);
        }
        catch (Exception ex) when (ex is ArgumentException or InvalidOperationException or
            System.Runtime.InteropServices.COMException)
        {
            if (!_closing) ShowHint("无法开始拖动，请重试");
        }
        finally
        {
            GalleryDragContext.End();
            _outgoingPicture = null;
        }
    }

    private void OnPictureDragStarting(UIElement sender, DragStartingEventArgs args)
    {
        if (_outgoingPicture is not { } drag || !CanDragPicture || drag.Mode != _displayMode ||
            drag.Sequence != _sequence || _displayedFile is not { } file || file.Path != drag.Path || _book != null)
        {
            args.Cancel = true;
            return;
        }
        try
        {
            // Never advertise Move, even to an Explorer window on the same drive.
            args.AllowedOperations = DataPackageOperation.Copy;
            var picture = Viewer.SourceWidth * (double)Viewer.SourceHeight <= MaxCopyPixels
                ? CapturePicture(file.Path) : null;
            var dispatcher = DispatcherQueue;
            SetPictureDragData(args.Data, file, picture, () => dispatcher.TryEnqueue(() =>
            {
                if (!_closing && drag.Sequence == _sequence) ShowHint("无法读取拖出的图片，请检查原文件或使用另存为");
            }));
            args.Data.SetData(GalleryDragContext.FormatId, "1");
            GalleryDragContext.Begin([[file.Path]], file.Matches);
        }
        catch (Exception)
        {
            args.Cancel = true;
            ShowHint("无法准备拖出的图片，请重试");
        }
    }

    private static void SetPictureDragData(DataPackage package, ViewedFile file, PictureSource? picture, Action failed)
    {
        package.RequestedOperation = DataPackageOperation.Copy;
        int reported = 0;
        void Provide(string format, Func<Task<object?>> load)
        {
            package.SetDataProvider(format, async request =>
            {
                var deferral = request.GetDeferral();
                try
                {
                    if (!file.Matches(file.Path)) throw new IOException();
                    var value = await load();
                    if (value == null || !file.Matches(file.Path)) throw new IOException();
                    request.SetData(value);
                }
                catch (Exception)
                {
                    if (Interlocked.Exchange(ref reported, 1) == 0) failed();
                }
                finally { deferral.Complete(); }
            });
        }

        // The receiving app chooses a format. Explorer gets a file, image consumers can
        // request the displayed orientation at full resolution. No clipboard or temp file.
        Provide(StandardDataFormats.StorageItems, async () =>
            new List<IStorageItem> { await StorageFile.GetFileFromPathAsync(file.Path) });
        if (picture == null) return;
        var png = new Lazy<Task<InMemoryRandomAccessStream?>>(picture.EncodeAsync);
        Provide(StandardDataFormats.Bitmap, async () =>
            await png.Value is { } stream ? RandomAccessStreamReference.CreateFromStream(stream) : null);
        Provide("PNG", async () => (await png.Value)?.CloneStream());
        package.Destroyed += (_, _) => picture.Dispose();
    }
}
