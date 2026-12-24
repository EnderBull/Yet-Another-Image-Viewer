// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.UI.Xaml.Printing;
using Windows.Foundation;
using Windows.Graphics.Printing;
using WinRT.Interop;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private PhotoPrintJob? _printJob;

    private async Task PrintCurrentAsync()
    {
        int sequence = _sequence;
        if (AnyDialogOpen || _currentPath is not { } path || !IsShownFile(path, sequence)) return;
        if (_printJob is not null)
        {
            ShowHint("请先完成当前打印任务");
            return;
        }

        _galleryDialogOpen = true;
        ReleaseHeldKey();
        HideFilmstrip();
        PhotoPrintJob? job = null;
        try
        {
            if (!PrintManager.IsSupported())
            {
                ShowHint("当前系统不支持打印");
                return;
            }

            // Freeze the chosen sub-image or animation frame. For static files, decode
            // independently of zoom, crops of the viewport and low-resolution previews.
            using NativeImage? snapshot = _animation is not null ? _animation.RenderFrame()
                : _shownMultiSize ? Viewer.RetainBaseImage() : _ddsCurrent?.Retain();
            bool useSnapshot = _animation is not null || _shownMultiSize || _ddsCurrent is not null;
            int face = _ddsIndex;
            var flags = NativeDecodeFlags.NoHdrPromotion;
            if (ImageIsAstronomical && _fitsLinear) flags |= NativeDecodeFlags.FitsLinear;
            int turns = CurrentTurns;
            using var pixels = await Task.Run(() =>
            {
                if (useSnapshot) return RotatedBitmap(snapshot, turns);
                NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, 6000, 6000, null,
                                   out var decoded, decodeFlags: flags);
                using (decoded) return RotatedBitmap(decoded, turns);
            });
            if (face != _ddsIndex || !IsShownFile(path, sequence)) return;
            if (pixels is null || pixels.Info.Width > 16384 || pixels.Info.Height > 16384 ||
                pixels.Info.PixelsSize > (256UL << 20) || BitmapBridge.ToWriteableBitmap(pixels, null) is not { } bitmap)
            {
                ShowHint("无法准备打印图像，请尝试另存为较小的图片");
                return;
            }

            var hwnd = WindowNative.GetWindowHandle(this);
            job = new PhotoPrintJob(this, hwnd, Path.GetFileName(path), bitmap);
            _printJob = job;
            if (!await PrintManagerInterop.ShowPrintUIForWindowAsync(hwnd)) job.Dispose();
        }
        catch (Exception)
        {
            job?.Dispose();
            ShowHint("无法打开打印，请检查 Windows 打印服务和可用打印机");
        }
        finally
        {
            _galleryDialogOpen = false;
        }
    }

    // PrintManager outlives the print dialog. Keep this document and its single
    // immutable image alive until Windows finishes or cancels that specific job.
    private sealed class PhotoPrintJob : IDisposable
    {
        private readonly MainWindow _owner;
        private readonly PrintManager _manager;
        private readonly PrintDocument _document = new();
        private readonly IPrintDocumentSource _source;
        private readonly string _title;
        private readonly Grid _page;
        private readonly Image _photo;
        private bool _disposed;

        internal PhotoPrintJob(MainWindow owner, nint hwnd, string title, WriteableBitmap bitmap)
        {
            _owner = owner;
            _title = title;
            _photo = new Image { Source = bitmap, Stretch = Stretch.Uniform };
            _page = new Grid { Background = new SolidColorBrush(Microsoft.UI.Colors.White) };
            _page.Children.Add(_photo);
            _manager = PrintManagerInterop.GetForWindow(hwnd);
            _source = _document.DocumentSource;
            _document.Paginate += Paginate;
            _document.GetPreviewPage += Preview;
            _document.AddPages += AddPages;
            _manager.PrintTaskRequested += Requested;
        }

        private void Requested(PrintManager sender, PrintTaskRequestedEventArgs args)
        {
            var task = args.Request.CreatePrintTask(_title, source => source.SetSource(_source));
            task.Completed += Completed;
        }

        private void Paginate(object sender, PaginateEventArgs args)
        {
            var description = args.PrintTaskOptions.GetPageDescription(0);
            var size = description.PageSize;
            var box = description.ImageableRect;
            if (box.Width <= 0 || box.Height <= 0) box = new Rect(0, 0, size.Width, size.Height);
            _page.Width = size.Width;
            _page.Height = size.Height;
            _photo.Margin = new Thickness(Math.Max(0, box.Left), Math.Max(0, box.Top),
                Math.Max(0, size.Width - box.Right), Math.Max(0, size.Height - box.Bottom));
            _page.Measure(size);
            _page.Arrange(new Rect(0, 0, size.Width, size.Height));
            _page.UpdateLayout();
            _document.SetPreviewPageCount(1, PreviewPageCountType.Final);
        }

        private void Preview(object sender, GetPreviewPageEventArgs args) =>
            _document.SetPreviewPage(args.PageNumber, _page);

        private void AddPages(object sender, AddPagesEventArgs args)
        {
            _document.AddPage(_page);
            _document.AddPagesComplete();
        }

        private void Completed(PrintTask sender, PrintTaskCompletedEventArgs args)
        {
            sender.Completed -= Completed;
            bool failed = args.Completion == PrintTaskCompletion.Failed;
            _owner.DispatcherQueue.TryEnqueue(() =>
            {
                if (_disposed) return;
                Dispose();
                if (failed && !_owner._closing) _owner.ShowHint("打印未完成，请检查打印机状态");
            });
        }

        public void Dispose()
        {
            if (_disposed) return;
            _disposed = true;
            _manager.PrintTaskRequested -= Requested;
            _document.Paginate -= Paginate;
            _document.GetPreviewPage -= Preview;
            _document.AddPages -= AddPages;
            _photo.Source = null;
            if (_owner._printJob == this) _owner._printJob = null;
        }
    }
}
