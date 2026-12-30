// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Windows.ApplicationModel.DataTransfer;
using Windows.Graphics.Imaging;
using Windows.Storage;
using Windows.Storage.Streams;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private bool _copyingImage;

    [DllImport("user32.dll")]
    private static extern uint GetClipboardSequenceNumber();

    private async Task CopyCurrentImageAsync(string path, int sequence, bool includeFile = true)
    {
        if (AnyDialogOpen || !IsShownFile(path, sequence)) return;
        if (_copyingImage)
        {
            ShowHint("正在复制图片，请稍候");
            return;
        }

        _copyingImage = true;
        try
        {
            // Capture the displayed sub-image now. Decode static images independently
            // of the current preview, zoom, window resolution or docked panels.
            uint clipboard = GetClipboardSequenceNumber();
            includeFile &= _book is null; // Never expose an extracted archive page.
            int face = _ddsIndex;
            bool linear = ImageIsAstronomical && _fitsLinear;
            if (Viewer.SourceWidth * (double)Viewer.SourceHeight > MaxCopyPixels)
            {
                if (includeFile) await CopyDisplayedFileAsync(path, sequence);
                else ShowHint("图片过大，请先缩小后再复制");
                return;
            }
            ShowHint("正在复制图片…");
            using var picture = CapturePicture(path);
            using var stream = await picture.EncodeAsync();
            StorageFile? original = null;
            if (includeFile && stream != null)
            {
                try { original = await StorageFile.GetFileFromPathAsync(path); }
                catch (Exception) { /* A shell-inaccessible path can still supply pixels. */ }
            }
            if (!IsShownFile(path, sequence) || face != _ddsIndex || linear != (ImageIsAstronomical && _fitsLinear)) return;
            // A newer copy operation in another application must win, even on file-only fallback.
            if (GetClipboardSequenceNumber() != clipboard)
            {
                ShowHint("剪贴板已更新，已取消本次复制");
                return;
            }
            if (stream is null)
            {
                if (includeFile) await CopyDisplayedFileAsync(path, sequence);
                else ShowHint("无法复制这张图片，请尝试另存为");
                return;
            }
            var package = new DataPackage();
            var reference = RandomAccessStreamReference.CreateFromStream(stream);
            package.SetBitmap(reference);
            package.SetData("PNG", stream.CloneStream());
            if (original != null)
            {
                package.RequestedOperation = DataPackageOperation.Copy;
                package.SetStorageItems([original], readOnly: true);
            }
            Clipboard.SetContent(package);
            Clipboard.Flush();
            ShowHint(original != null ? "已复制图片和原文件" : includeFile ? "已复制图片，无法附带原文件" : "已复制图片");
        }
        catch (Exception)
        {
            if (!_closing && sequence == _sequence) ShowHint("复制图片失败，请稍后重试");
        }
        finally { _copyingImage = false; }
    }

    // Bound working memory for the raw pixels, encoded image and system clipboard.
    private const ulong MaxCopyPixels = 128UL * 1024 * 1024;

    private PictureSource CapturePicture(string path) => new(path, CurrentTurns, ImageIsAstronomical && _fitsLinear,
        _animation is not null || _shownMultiSize || _ddsCurrent is not null,
        _animation is not null ? _animation.RenderFrame() : _shownMultiSize ? Viewer.RetainBaseImage() : _ddsCurrent?.Retain());

    // Freeze the selected frame, but defer full-resolution decoding until a client requests pixels.
    private sealed record PictureSource(string Path, int Turns, bool Linear, bool Selected, NativeImage? Snapshot) : IDisposable
    {
        public void Dispose() => Snapshot?.Dispose();

        public Task<InMemoryRandomAccessStream?> EncodeAsync() => Task.Run(async () =>
        {
            NativeImage? decoded = null;
            if (!Selected)
            {
                var flags = NativeDecodeFlags.NoHdrPromotion;
                if (Linear) flags |= NativeDecodeFlags.FitsLinear;
                NativeImage.Decode(Path, NativePixelFormat.Bgra8Premultiplied, 0, 0, null,
                                   out decoded, decodeFlags: flags);
            }
            using var owned = decoded;
            var source = Selected ? Snapshot : decoded;
            if (source is null || (ulong)source.Info.Width * source.Info.Height > MaxCopyPixels) return null;
            using var pixels = RotatedBitmap(source, Turns);
            return pixels is null ? null : await EncodeClipboardPngAsync(pixels);
        });
    }

    private static unsafe byte[] CopyRows(NativeImage pixels)
    {
        var info = pixels.Info;
        int stride = checked((int)info.Width * 4);
        var buffer = GC.AllocateUninitializedArray<byte>(checked(stride * (int)info.Height));
        byte* source = pixels.Pixels;
        if (source == null || info.Stride < stride) throw new InvalidDataException();
        for (int i = 0; i < info.Height; i++)
            new ReadOnlySpan<byte>(source + (long)i * info.Stride, stride).CopyTo(buffer.AsSpan(i * stride));
        GC.KeepAlive(pixels);
        return buffer;
    }

    private static async Task<InMemoryRandomAccessStream> EncodeClipboardPngAsync(NativeImage pixels)
    {
        var stream = new InMemoryRandomAccessStream();
        try
        {
            var encoder = await BitmapEncoder.CreateAsync(BitmapEncoder.PngEncoderId, stream);
            encoder.SetPixelData(BitmapPixelFormat.Bgra8, BitmapAlphaMode.Premultiplied,
                pixels.Info.Width, pixels.Info.Height, 96, 96, CopyRows(pixels));
            await encoder.FlushAsync();
            stream.Seek(0);
            return stream;
        }
        catch
        {
            stream.Dispose();
            throw;
        }
    }
}
