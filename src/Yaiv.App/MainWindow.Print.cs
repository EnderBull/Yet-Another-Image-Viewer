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
    private bool _printPreviewPending;

    private async Task PrintCurrentAsync()
    {
        int sequence = _sequence;
        if (AnyDialogOpen || _currentPath is not { } path || !IsShownFile(path, sequence)) return;
        if (_printPreviewPending || _printJob is not null)
        {
            ShowHint("请先完成当前打印任务");
            return;
        }

        _galleryDialogOpen = true;
        ReleaseHeldKey();
        HideFilmstrip();
        int face = _ddsIndex;
        WriteableBitmap bitmap;
        try
        {
            // Freeze the chosen sub-image or animation frame. For static files, decode
            // independently of zoom, crops of the viewport and low-resolution previews.
            using NativeImage? snapshot = _animation is not null ? _animation.RenderFrame()
                : _shownMultiSize ? Viewer.RetainBaseImage() : _ddsCurrent?.Retain();
            bool useSnapshot = _animation is not null || _shownMultiSize || _ddsCurrent is not null;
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
                pixels.Info.PixelsSize > (256UL << 20) || BitmapBridge.ToWriteableBitmap(pixels, null) is not { } prepared)
            {
                ShowHint("无法准备打印图像，请尝试另存为较小的图片");
                return;
            }
            bitmap = prepared;
        }
        catch (Exception)
        {
            ShowHint("无法准备打印图像，请检查图片是否可读");
            return;
        }
        finally
        {
            _galleryDialogOpen = false;
        }

        var hwnd = WindowNative.GetWindowHandle(this);
        string title = Path.GetFileName(path);
        _printPreviewPending = true;
        try
        {
            bool separateWindow = PrintPreviewHost.IsHighIntegrity();
            var preview = separateWindow
                ? PrintPreviewHost.ShowAsync(this, title, bitmap)
                : ShowWindowsPrintAsync(hwnd, title, bitmap, this);
            if (separateWindow && !preview.IsCompleted)
            {
                // The child owns a snapshot. A stalled driver must not lock the viewer
                // indefinitely. Only release our own modal state, never cancel or retry.
                _galleryDialogOpen = true;
                try
                {
                    WindowChrome.SetEnabled(hwnd, false);
                    await Task.WhenAny(preview, Task.Delay(TimeSpan.FromSeconds(30)));
                }
                finally
                {
                    _galleryDialogOpen = false;
                    WindowChrome.SetEnabled(hwnd, true);
                    if (preview.IsCompleted && !_closing) WindowChrome.BringToForeground(hwnd);
                }
            }
            var result = await preview;
            if (_closing || result == PrintResult.Finished) return;
            ShowHint(result == PrintResult.Unavailable
                ? "无法打开打印，请检查 Windows 打印服务和可用打印机"
                : "打印未完成，请检查打印机状态");
        }
        catch (Exception)
        {
            if (!_closing) ShowHint("打印未完成，请检查 Windows 打印服务和打印机状态");
        }
        finally
        {
            _printPreviewPending = false;
        }
    }

    // Same Windows PrintManager and single-page document in the viewer and print-only process.
    internal static async Task<PrintResult> ShowWindowsPrintAsync(nint hwnd, string title,
        WriteableBitmap bitmap, MainWindow? owner = null)
    {
        PhotoPrintJob? job = null;
        try
        {
            if (!PrintManager.IsSupported()) return PrintResult.Unavailable;
            job = new PhotoPrintJob(hwnd, title, bitmap);
            if (owner != null) owner._printJob = job;
            bool shown = await PrintManagerInterop.ShowPrintUIForWindowAsync(hwnd);
            if (shown || job.Completion.IsCompleted)
            {
                if (await job.Completion != PrintTaskCompletion.Failed) return PrintResult.Finished;
            }
        }
        catch (OperationCanceledException) { return PrintResult.Finished; }
        catch (Exception)
        {
            // The WinRT print service can also fail during activation.
        }
        finally
        {
            job?.Dispose();
            if (owner != null) owner._printJob = null;
        }
        return job?.SourceRequested == true ? PrintResult.Failed : PrintResult.Unavailable;
    }

    // PrintManager outlives the print dialog. Keep this document and its single
    // immutable image alive until Windows finishes or cancels that specific job.
    private sealed class PhotoPrintJob : IDisposable
    {
        private readonly TaskCompletionSource<PrintTaskCompletion> _completion =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        private volatile bool _sourceRequested;
        private int _request;
        internal Task<PrintTaskCompletion> Completion => _completion.Task;
        internal bool SourceRequested => _sourceRequested;
        private readonly PrintManager _manager;
        private readonly PrintDocument _document = new();
        private readonly IPrintDocumentSource _source;
        private readonly string _title;
        private readonly Grid _page;
        private readonly Image _photo;
        private bool _disposed;

        internal PhotoPrintJob(nint hwnd, string title, WriteableBitmap bitmap)
        {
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
            // Windows may replace a task while initializing a single dialog.
            int request = Interlocked.Increment(ref _request);
            var task = args.Request.CreatePrintTask(_title, source =>
            {
                _sourceRequested = true;
                source.SetSource(_source);
            });
            task.Completed += Completed;

            void Completed(PrintTask task, PrintTaskCompletedEventArgs result)
            {
                task.Completed -= Completed;
                if (request == Volatile.Read(ref _request))
                    _completion.TrySetResult(result.Completion);
            }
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

        public void Dispose()
        {
            if (_disposed) return;
            _disposed = true;
            _manager.PrintTaskRequested -= Requested;
            _document.Paginate -= Paginate;
            _document.GetPreviewPage -= Preview;
            _document.AddPages -= AddPages;
            _photo.Source = null;
            _completion.TrySetResult(PrintTaskCompletion.Canceled);
        }
    }
}
