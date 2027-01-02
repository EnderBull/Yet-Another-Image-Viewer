// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Diagnostics;
using Windows.Graphics.Imaging;
using Windows.Storage.Streams;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private readonly SemaphoreSlim _copyWorker = new(1);
    private DecodeCancellation? _pendingCopy;
    private bool _copyingImage => _pendingCopy != null;
    private bool _closeAfterCopy;
    private CopyFrameSignal? _copyFrameSignal;

    // Large SetClipboardData transfers can briefly stall window messaging
    // even on a worker. Start the handoff just after a display update. Never
    // wait for a paused player or hold the rendering thread on the worker.
    private sealed class CopyFrameSignal
    {
        private long _lastFrame;
        private TaskCompletionSource? _waiting;

        public void Presented()
        {
            Volatile.Write(ref _lastFrame, Stopwatch.GetTimestamp());
            Interlocked.Exchange(ref _waiting, null)?.TrySetResult();
        }

        public async Task WaitAsync()
        {
            var ready = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
            Volatile.Write(ref _waiting, ready);
            double elapsed = Stopwatch.GetElapsedTime(Volatile.Read(ref _lastFrame)).TotalMilliseconds;
            if (elapsed is > 4 and < 40)
                await Task.WhenAny(ready.Task, Task.Delay(33)).ConfigureAwait(false);
        }
    }

    [DllImport("user32.dll")]
    private static extern uint GetClipboardSequenceNumber();

    private enum CopyResult { NoPixels, Superseded, Image, Gif }

    private async Task CopyCurrentImageAsync(string path, int sequence, bool includeFile = true)
    {
        if (AnyDialogOpen || !IsShownFile(path, sequence) || _displayedFile is not { } file) return;
        ++_publishGeneration;
        _publishingFiles = false;
        _pendingCopy?.Cancel();
        using var cancel = new DecodeCancellation();
        _pendingCopy = cancel;
        uint expected = GetClipboardSequenceNumber();
        includeFile &= _book is null; // Never expose an extracted archive page.
        bool animated = _shownAnimated || _animation != null;
        try
        {
            if (Viewer.SourceWidth * (double)Viewer.SourceHeight > MaxCopyPixels)
            {
                if (includeFile) await CopyDisplayedFileAsync(path, sequence);
                else ShowHint("图片过大，请先缩小后再复制");
                return;
            }

            using var captured = CapturePicture(path, file);
            var window = WinRT.Interop.WindowNative.GetWindowHandle(this);
            if (animated) ShowHint("正在准备 GIF…");
            // Snapshot before yielding. A later navigation must not change the frame.
            await _copyWorker.WaitAsync();
            CopyResult result;
            try
            {
                if (cancel.IsCancelled) return;
                var signal = _copyFrameSignal = animated && Viewer.SourceWidth * (double)Viewer.SourceHeight >= 4_000_000
                    ? new CopyFrameSignal() : null;
                // If the requested full frame is already decoding, share that
                // job instead of launching another multi-second RAW decode.
                // Freeze the original turns and file, even across navigation.
                using var pending = !animated && !captured.Selected && captured.Snapshot == null
                    ? await PendingCopyPixelsAsync(file, sequence, cancel, expected) : null;
                if (cancel.IsCancelled) return;
                var picture = pending == null ? captured : captured with { Snapshot = pending };
                var task = Task.Run(() => picture.PublishAsync(file, includeFile, animated, cancel, window, expected, signal));
                if (!animated && !task.IsCompleted && await Task.WhenAny(task, Task.Delay(160)) != task &&
                    !cancel.IsCancelled && !_closing) ShowHint("正在复制图片…");
                result = await task;
            }
            finally
            {
                _copyFrameSignal = null;
                _copyWorker.Release();
            }
            if (_closing || cancel.IsCancelled) return;
            if (result == CopyResult.Superseded)
            {
                ShowHint("剪贴板已更新，已取消本次复制");
                return;
            }
            if (result == CopyResult.NoPixels)
            {
                if (includeFile && IsShownFile(path, sequence)) await CopyDisplayedFileAsync(path, sequence);
                else ShowHint("无法复制这张图片，请尝试另存为");
                return;
            }
            ShowHint(result == CopyResult.Gif ? includeFile ? "已复制 GIF 和原文件" : "已复制 GIF"
                : includeFile ? "已复制图片和原文件" : "已复制图片");
        }
        catch (Exception)
        {
            if (!_closing && !cancel.IsCancelled) ShowHint(animated
                ? "GIF 复制失败，请尝试复制原文件" : "复制图片失败，请稍后重试");
        }
        finally
        {
            if (_pendingCopy == cancel)
            {
                _pendingCopy = null;
                if (_closeAfterCopy && !_closing)
                {
                    _closeAfterCopy = false;
                    Close();
                }
            }
        }
    }

    // Bound working memory for the raw pixels, encoded image and system clipboard.
    private const ulong MaxCopyPixels = 128UL * 1024 * 1024;

    private PictureSource CapturePicture(string path, ViewedFile? file = null)
    {
        bool selected = _animation is not null || _shownMultiSize || _ddsCurrent is not null;
        NativeImage? snapshot = _animation is not null ? _animation.RenderFrame(forCopy: file != null)
            : _shownMultiSize ? Viewer.RetainBaseImage() : _ddsCurrent?.Retain();
        if (!selected && file is { } current && !_shownAnimated)
            snapshot = RetainCopyPixels(current);
        return new(path, CurrentTurns, ImageIsAstronomical && _fitsLinear, selected, snapshot);
    }

    private async Task<NativeImage?> PendingCopyPixelsAsync(ViewedFile file, int sequence,
        DecodeCancellation cancel, uint expected)
    {
        if (_cache is not { } cache || !_cacheListBound || _currentIndex < 0 || ImageIsAstronomical) return null;
        // Display-only X3F pixels cannot seed a RAW copy. Decode once on the copy worker.
        if (file.Path.EndsWith(".x3f", StringComparison.OrdinalIgnoreCase)) return null;
        bool raw;
        using (var preview = Viewer.RetainBaseImage())
        {
            raw = preview is { IsEmbeddedPreview: true, IsDocumentPreview: false };
            if (raw && Math.Max(preview!.Info.SourceWidth, preview.Info.SourceHeight) > Imaging.ImageLoader.MaxTextureEdge)
                return null;
        }
        if (!raw && (_awaitFullIndex != _currentIndex || _awaitFullSequence != sequence)) return null;
        long start = Stopwatch.GetTimestamp();
        bool hinted = false, requested = false;
        int limit = raw ? 20000 : 1500;
        while (!cancel.IsCancelled && _sequence == sequence && _cache == cache && !_closing)
        {
            if (expected != GetClipboardSequenceNumber()) return null;
            int status = cache.TryGet(_currentIndex, QualityTier.Full, out var ready);
            ready?.Dispose();
            if (status != NativeStatus.Pending) break;
            if (!raw && _awaitFullIndex != _currentIndex) break;
            // An explicit RAW copy needs full pixels even when automatic
            // refinement is disabled. Let a standalone decode seed the slot
            // first. Request() joins any in-flight cache job for this frame.
            if (raw && !requested && !_loader.FullPending)
            {
                cache.Request(_currentIndex, QualityTier.Full);
                requested = true;
            }
            double elapsed = Stopwatch.GetElapsedTime(start).TotalMilliseconds;
            if (elapsed >= limit) break;
            if (!hinted && elapsed >= 160) { ShowHint("正在复制图片…"); hinted = true; }
            await Task.Delay(24);
        }
        return !cancel.IsCancelled && !_closing && IsShownFile(file.Path, sequence)
            ? RetainCopyPixels(file) : null;
    }

    private NativeImage? RetainCopyPixels(ViewedFile file)
    {
        // Even a full-sized JPEG preview may use fast IDCT. Only the full
        // tier is guaranteed equivalent to the independent decoder for JPEG.
        NativeImage? image = null;
        // Outside grid mode the astronomical cache contains Auto-STF only.
        // Never reuse a previous stretch while the linear version is loading.
        if (ImageIsAstronomical && _fitsLinear && !AstroGridUsesCache) return null;
        if (_shownIndex == _currentIndex) _cache?.TryGet(_currentIndex, QualityTier.Full, out image);
        bool fullTier = image != null;
        if (!fullTier && ImageIsAstronomical)
        {
            if (_shownIndex == _currentIndex) _cache?.TryGet(_currentIndex, QualityTier.Preview, out image);
        }
        else image ??= Viewer.RetainBaseImage();
        if (image == null) return null;
        var info = image.Info;
        const NativeImageFlags allowed = NativeImageFlags.HasAlpha | NativeImageFlags.HighBitDepth |
            NativeImageFlags.Vector | NativeImageFlags.Fits | NativeImageFlags.Xisf | NativeImageFlags.Hdr;
        bool scene = image.FormatName is "OpenEXR" or "Radiance HDR";
        if ((fullTier || scene || image.IsVector || image.IsAstronomical || image.FormatName is "PNG" or "BMP") &&
            image.IsAstronomical == ImageIsAstronomical &&
            (info.PixelFormat == NativePixelFormat.Bgra8Premultiplied || fullTier || scene) &&
            info.Width == info.SourceWidth && info.Height == info.SourceHeight &&
            (info.Flags & ~allowed) == 0 &&
            NativeMethods.ImageGetSourceVersion(image, out var version) != 0 && version == file.Version)
            return image;
        image.Dispose();
        return null;
    }

    private sealed record PictureSource(string Path, int Turns, bool Linear, bool Selected, NativeImage? Snapshot) : IDisposable
    {
        public void Dispose() => Snapshot?.Dispose();

        private NativeImage? Pixels(DecodeCancellation? cancel)
        {
            NativeImage? decoded = null;
            var source = Snapshot;
            if (!Selected && source?.Info.PixelFormat == NativePixelFormat.Rgba16FloatPremultiplied)
            {
                var exact = NativeMethods.ClipboardPixels(source);
                if (exact != 0) NativeImage.Adopt(exact, out decoded);
                source = decoded;
            }
            if (!Selected && source == null && cancel?.IsCancelled != true)
            {
                var flags = NativeDecodeFlags.NoHdrPromotion;
                if (Linear) flags |= NativeDecodeFlags.FitsLinear;
                NativeImage.Decode(Path, NativePixelFormat.Bgra8Premultiplied, 0, 0, cancel,
                                   out decoded, decodeFlags: flags);
                source = decoded;
            }
            using var owned = decoded;
            if (source is null || (ulong)source.Info.Width * source.Info.Height > MaxCopyPixels ||
                cancel?.IsCancelled == true) return null;
            if (cancel == null || Turns == 0) return RotatedBitmap(source, Turns);
            // Quarter turns only reorder pixels. No editor, interpolation or color roundtrip.
            var raw = NativeMethods.ClipboardRotate(source, Turns);
            if (raw == 0 || NativeImage.Adopt(raw, out var rotated) != NativeStatus.Ok) return null;
            using (rotated) return rotated?.ConvertToBgra8();
        }

        // Drag/drop remains lazy, with its existing PNG contract.
        public Task<InMemoryRandomAccessStream?> EncodeAsync() => Task.Run(async () =>
        {
            using var pixels = Pixels(null);
            return pixels is null ? null : await EncodeClipboardPngAsync(pixels);
        });

        // Releasing a large frame snapshot and replacing the previous Windows
        // clipboard can each take an entire display interval. Keep both off the
        // render thread. The caller also disposes the safe handle if cancelled
        // while queued, before this worker is started.
        public async Task<CopyResult> PublishAsync(ViewedFile file, bool includeFile, bool animated,
            DecodeCancellation cancel, nint window, uint expected, CopyFrameSignal? signal)
        {
            using var snapshot = Snapshot;
            if (cancel.IsCancelled || expected != GetClipboardSequenceNumber()) return CopyResult.Superseded;
            using var data = await PrepareAsync(file, includeFile, animated, cancel).ConfigureAwait(false);
            if (data != null && signal != null && !cancel.IsCancelled) await signal.WaitAsync().ConfigureAwait(false);
            long start = Stopwatch.GetTimestamp();
            for (int attempt = 0; ; ++attempt)
            {
                if (cancel.IsCancelled || expected != GetClipboardSequenceNumber()) return CopyResult.Superseded;
                if (data == null) return CopyResult.NoPixels;
                if (data.TryPublish(window, expected, cancel)) return data.IsGif ? CopyResult.Gif : CopyResult.Image;
                // Clipboard listeners may still be reading the previous large
                // bitmap. Retry only the handoff, never hold the clipboard open.
                if (Stopwatch.GetElapsedTime(start).TotalMilliseconds >= 1200) throw new IOException();
                await Task.Delay(Math.Min(40, 8 + attempt * 4)).ConfigureAwait(false);
                if (!file.Matches(Path)) throw new IOException();
            }
        }

        private async Task<FileClipboard.Picture?> PrepareAsync(ViewedFile file, bool includeFile,
            bool animated, DecodeCancellation cancel)
        {
            var data = new FileClipboard.Picture();
            try
            {
                string? original = includeFile ? Path : null;
                if (!animated && !Selected && Turns == 0 && !cancel.IsCancelled &&
                    Snapshot is { } source && source.Info.PixelFormat == NativePixelFormat.Rgba16FloatPremultiplied &&
                    (ulong)source.Info.Width * source.Info.Height <= MaxCopyPixels &&
                    data.TryPrepareRaw(source, original))
                {
                    if (cancel.IsCancelled || !file.Matches(Path)) throw new IOException();
                    return data;
                }
                using var pixels = Pixels(cancel);
                if (pixels is null || cancel.IsCancelled) { data.Dispose(); return null; }
                data.PrepareBitmap(pixels, original, out bool opaque);
                if (cancel.IsCancelled) throw new OperationCanceledException();
                if (animated)
                {
                    if (Turns != 0 || !data.TryUseSource(file.Path, file.Version.Length, "GIF", includeFile))
                        data.EncodeGif(Path, Turns, cancel, Snapshot);
                }
                else
                {
                    bool reused = Turns == 0 && !Selected && pixels.Info.ExifOrientation <= 1 &&
                        data.TryUseSource(file.Path, file.Version.Length, opaque ? "JFIF" : "PNG", includeFile);
                    if (!reused && (!opaque || !data.EncodeJpeg(pixels)) && !data.EncodePng(pixels))
                    {
                        using var stream = await EncodeClipboardPngAsync(pixels);
                        data.SetPng(stream.AsStreamForRead());
                    }
                }
                if (cancel.IsCancelled || !file.Matches(Path)) throw new IOException();
                return data;
            }
            catch
            {
                data.Dispose();
                throw;
            }
        }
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
