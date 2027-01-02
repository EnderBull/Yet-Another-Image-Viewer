// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Dispatching;
using Yaiv.App.Interop;

namespace Yaiv.App.Imaging;

/// <summary>Result of one decode, delivered on the UI thread. The receiver owns it and must dispose it.</summary>
internal sealed class DecodedFrame : IDisposable
{
    public required int Sequence { get; init; }
    public required int Index { get; init; }
    public required string Path { get; init; }
    public required bool IsFullRequest { get; init; }
    public int Status { get; init; }
    public NativeImage? Image { get; init; }

    public bool Succeeded => Status == NativeStatus.Ok && Image is not null;

    /// <summary>True if the frame was produced at a reduced size (preview / texture cap).</summary>
    public bool IsDownscaled => Image is not null && (Image.Info.Flags & NativeImageFlags.Downscaled) != 0;

    public void Dispose() => Image?.Dispose();
}

/// <summary>
/// Two-lane decode scheduler that keeps the UI thread free:
/// <list type="bullet">
/// <item>Preview lane — "latest request wins": one worker decodes a screen-sized
/// frame for the most recently requested image. While the user holds an arrow key
/// intermediate requests are skipped instead of queued, and at most one finished
/// frame waits for the UI (older undelivered frames are dropped), so memory stays
/// bounded and playback never lags behind the key.</item>
/// <item>Full lane — full-resolution decode after the user dwells on an image or
/// zooms past the preview resolution. Cancellable; any navigation cancels it.</item>
/// </list>
/// Since Phase 2 this loader only serves the very first frame of a file opened
/// before its folder is indexed; everything else goes through the native
/// prefetch cache (<see cref="NativeFrameCache"/>).
/// </summary>
internal sealed class ImageLoader : IDisposable
{
    /// <summary>Largest bitmap edge handed to XAML (GPU texture limit safety).</summary>
    public const uint MaxTextureEdge = 16384;

    private readonly DispatcherQueue _dispatcher;
    private readonly Action<DecodedFrame> _onPreview;
    private readonly Action<DecodedFrame> _onFull;
    private readonly object _gate = new();

    private PreviewJob? _pendingPreview;
    private DecodeCancellation? _dngPreview;
    private bool _previewWorkerRunning;
    private DecodedFrame? _readyPreview;
    private bool _previewDeliveryQueued;
    private DecodeCancellation? _fullCancellation;
    private bool _disposed;

    private sealed record PreviewJob(int Sequence, int Index, string Path, uint MaxWidth, uint MaxHeight);

    public ImageLoader(DispatcherQueue dispatcher, Action<DecodedFrame> onPreview, Action<DecodedFrame> onFull)
    {
        _dispatcher = dispatcher;
        _onPreview = onPreview;
        _onFull = onFull;
    }

    public void RequestPreview(int sequence, int index, string path, uint maxWidth, uint maxHeight)
    {
        lock (_gate)
        {
            if (_disposed)
            {
                return;
            }
            _dngPreview?.Cancel();
            _pendingPreview = new PreviewJob(sequence, index, path,
                Math.Clamp(maxWidth, 1u, MaxTextureEdge), Math.Clamp(maxHeight, 1u, MaxTextureEdge));
            if (!_previewWorkerRunning)
            {
                _previewWorkerRunning = true;
                ThreadPool.UnsafeQueueUserWorkItem(static self => self.PreviewLoop(), this, preferLocal: false);
            }
        }
    }

    public void RequestFull(int sequence, int index, string path)
    {
        var cancellation = new DecodeCancellation();
        lock (_gate)
        {
            if (_disposed)
            {
                cancellation.Dispose();
                return;
            }
            _fullCancellation?.Cancel();
            _fullCancellation = cancellation;
        }

        ThreadPool.UnsafeQueueUserWorkItem(_ =>
        {
            DecodedFrame frame = DecodeSafe(sequence, index, path, MaxTextureEdge, MaxTextureEdge, cancellation, isFull: true);
            bool cancelled = cancellation.IsCancelled || frame.Status == NativeStatus.Cancelled;
            lock (_gate)
            {
                if (ReferenceEquals(_fullCancellation, cancellation))
                {
                    _fullCancellation = null;
                }
                cancelled |= _disposed;
            }
            cancellation.Dispose();  // the native call has returned: safe to free the flag

            if (cancelled || !_dispatcher.TryEnqueue(() => _onFull(frame)))
            {
                frame.Dispose();
            }
        }, null);
    }

    public bool FullPending
    {
        get { lock (_gate) return _fullCancellation != null; }
    }

    public void CancelFull()
    {
        lock (_gate)
        {
            _fullCancellation?.Cancel();
            _fullCancellation = null;
        }
    }

    // Once the indexed cache takes over, even a first-frame sensor decode
    // must yield to navigation. The worker still owns the native flag.
    public void CancelDngPreview()
    {
        lock (_gate)
        {
            _dngPreview?.Cancel();
            if (_pendingPreview?.Path.EndsWith(".dng", StringComparison.OrdinalIgnoreCase) == true)
                _pendingPreview = null;
        }
    }

    public void Dispose()
    {
        lock (_gate)
        {
            if (_disposed)
            {
                return;
            }
            _disposed = true;
            _dngPreview?.Cancel();
            _pendingPreview = null;
            _fullCancellation?.Cancel();
            _fullCancellation = null;
            _readyPreview?.Dispose();
            _readyPreview = null;
        }
    }

    private void PreviewLoop()
    {
        while (true)
        {
            PreviewJob job;
            DecodeCancellation? cancellation = null;
            lock (_gate)
            {
                if (_disposed || _pendingPreview is null)
                {
                    _previewWorkerRunning = false;
                    return;
                }
                job = _pendingPreview;
                _pendingPreview = null;
                if (job.Path.EndsWith(".dng", StringComparison.OrdinalIgnoreCase))
                    _dngPreview = cancellation = new DecodeCancellation();
            }

            DecodedFrame frame = DecodeSafe(job.Sequence, job.Index, job.Path, job.MaxWidth, job.MaxHeight, cancellation, isFull: false);

            lock (_gate)
            {
                if (cancellation != null)
                {
                    _dngPreview = null;
                    bool cancelled = cancellation.IsCancelled;
                    cancellation.Dispose();
                    if (cancelled)
                    {
                        frame.Dispose();
                        continue;
                    }
                }
                if (_disposed)
                {
                    frame.Dispose();
                    _previewWorkerRunning = false;
                    return;
                }
                _readyPreview?.Dispose();  // UI has not picked the older one up yet: newer wins
                _readyPreview = frame;
                if (!_previewDeliveryQueued)
                {
                    _previewDeliveryQueued = _dispatcher.TryEnqueue(DeliverPreview);
                }
            }
        }
    }

    private void DeliverPreview()
    {
        DecodedFrame? frame;
        lock (_gate)
        {
            frame = _readyPreview;
            _readyPreview = null;
            _previewDeliveryQueued = false;
        }
        if (frame is not null)
        {
            _onPreview(frame);
        }
    }

    private static DecodedFrame DecodeSafe(int sequence, int index, string path, uint maxWidth, uint maxHeight,
                                           DecodeCancellation? cancellation, bool isFull)
    {
        int status;
        NativeImage? image = null;
        try
        {
            if (!ArchiveBook.Ready(path)) throw new IOException();
            // Preview lane: fast tier (RAW embedded JPEG); full lane: best quality.
            status = NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, maxWidth, maxHeight, cancellation,
                                        out image, preferEmbeddedPreview: !isFull, decodeFlags: NativeDecodeFlags.CameraRendition);
        }
        catch (DllNotFoundException)
        {
            status = NativeLibraryMissingStatus;
        }
        catch (EntryPointNotFoundException)
        {
            status = NativeLibraryMissingStatus;
        }
        catch (Exception)
        {
            status = NativeStatus.Failed;
        }
        return new DecodedFrame
        {
            Sequence = sequence,
            Index = index,
            Path = path,
            IsFullRequest = isFull,
            Status = status,
            Image = image,
        };
    }

    /// <summary>Pseudo status used when Yaiv.Native.dll cannot be loaded.</summary>
    public const int NativeLibraryMissingStatus = -1;
}
