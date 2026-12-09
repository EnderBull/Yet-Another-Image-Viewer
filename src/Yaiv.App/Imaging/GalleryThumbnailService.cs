// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml.Media.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App.Imaging;

/// <summary>
/// Phase 6 (decision Q23): low-priority thumbnail loader of the gallery grid.
/// <list type="bullet">
/// <item>At most <c>clamp(cores / 3, 2, 6)</c> worker threads at <see cref="ThreadPriority.BelowNormal"/>:
/// the UI thread, scrolling and clicks always win; the CPU is never saturated.</item>
/// <item>The grid hands over its wanted set (visible cards first, then one screen of buffer)
/// on every scroll; jobs that dropped out are cancelled through the native cancellation flag.</item>
/// <item>Decodes go through <c>yaiv_decode_thumbnail</c> with a box sized for the displayed card. Fixed local disks hit the
/// on-disk cache, SD cards / USB / network drives are memory-only (<see cref="UseDiskCache"/>).</item>
/// <item>Bitmaps live in a bounded LRU on the UI thread (256 MB / 1500 entries).</item>
/// </list>
/// Windows-only UI: statically written, verified on Windows.
/// </summary>
internal sealed class GalleryThumbnailService : IDisposable
{
    private const long MaxBytes = 256L * 1024 * 1024;
    private const int MaxEntries = 1500;
    private const int MaxFailures = 8192;

    private readonly DispatcherQueue _dispatcher;
    private readonly object _gate = new();
    private readonly Dictionary<string, Job> _jobs = new(StringComparer.OrdinalIgnoreCase);
    private readonly List<Thread> _workers = new();
    private readonly int _workerLimit = Math.Clamp(Environment.ProcessorCount / 3, 2, 6);
    private bool _disposed;
    private volatile bool _useDiskCache;

    // UI thread only.
    private readonly Dictionary<string, LinkedListNode<Entry>> _entries = new(StringComparer.OrdinalIgnoreCase);
    private readonly LinkedList<Entry> _lru = new();
    private readonly HashSet<string> _failed = new(StringComparer.OrdinalIgnoreCase);
    private long _bytes;
    private int _memoryGeneration;
    private uint _decodeEdge = 360;

    private sealed class Job
    {
        public required string Path { get; init; }
        public required int MemoryGeneration { get; init; }
        public required uint DecodeEdge { get; init; }
        public int Priority { get; set; }
        public bool Running { get; set; }
        public DecodeCancellation Cancellation { get; } = new();
    }

    private sealed record Entry(string Path, WriteableBitmap Bitmap, long Bytes, uint SourceWidth, uint SourceHeight);

    public GalleryThumbnailService(DispatcherQueue dispatcher)
    {
        _dispatcher = dispatcher;
    }

    /// <summary>Raised on the UI thread when a thumbnail is ready (or failed: <see cref="HasFailed"/>).</summary>
    public event Action<string>? ThumbnailReady;

    /// <summary>Worker count actually used (diagnostics / tests).</summary>
    public int WorkerLimit => _workerLimit;

    /// <summary>
    /// Persistent disk cache for the current folder. Set false for removable / network drives
    /// (decision Q23: SD cards stay untouched and never fill the disk cache).
    /// </summary>
    public bool UseDiskCache
    {
        get => _useDiskCache;
        set => _useDiskCache = value;
    }

    /// <summary>UI thread: cached thumbnail (marks it most recently used), null when not decoded yet.</summary>
    public WriteableBitmap? TryGet(string path)
    {
        if (!_entries.TryGetValue(path, out LinkedListNode<Entry>? node))
        {
            return null;
        }
        _lru.Remove(node);
        _lru.AddFirst(node);
        return node.Value.Bitmap;
    }

    /// <summary>UI thread: full picture size (display orientation) learnt from the thumbnail decode.</summary>
    public bool TryGetSourceSize(string path, out uint width, out uint height)
    {
        if (_entries.TryGetValue(path, out LinkedListNode<Entry>? node) && node.Value.SourceWidth > 0)
        {
            width = node.Value.SourceWidth;
            height = node.Value.SourceHeight;
            return true;
        }
        width = height = 0;
        return false;
    }

    public bool HasFailed(string path) => _failed.Contains(path);

    /// <summary>UI thread. Quantize to a few sizes so nearby tile sizes share thumbnails.</summary>
    public void UpdateCardSize(double displayedPixels)
    {
        uint edge = displayedPixels switch
        {
            <= 160 => 160,
            <= 240 => 240,
            <= 360 => 360,
            <= 480 => 480,
            <= 720 => 720,
            _ => (uint)Math.Min(Math.Ceiling(displayedPixels), 1280),
        };
        if (edge != _decodeEdge)
        {
            _decodeEdge = edge;
            ClearMemory();
        }
    }

    /// <summary>
    /// UI thread: the paths the grid wants now, lowest priority value first (visible cards
    /// before the buffer). Jobs not in the list are cancelled; cached / failed paths are skipped.
    /// </summary>
    public void SetWanted(IReadOnlyList<(string Path, int Priority)> wanted)
    {
        var keep = new Dictionary<string, int>(wanted.Count, StringComparer.OrdinalIgnoreCase);
        foreach ((string path, int priority) in wanted)
        {
            if (!_entries.ContainsKey(path) && !_failed.Contains(path))
            {
                keep[path] = keep.TryGetValue(path, out int p) ? Math.Min(p, priority) : priority;
            }
        }
        lock (_gate)
        {
            if (_disposed)
            {
                return;
            }
            List<string>? drop = null;
            foreach ((string path, Job job) in _jobs)
            {
                if (keep.TryGetValue(path, out int priority) && !job.Cancellation.IsCancelled)
                {
                    job.Priority = priority;
                    keep.Remove(path);
                }
                else if (keep.ContainsKey(path))
                {
                    if (!job.Running)
                    {
                        (drop ??= new List<string>()).Add(path);
                    }
                }
                else
                {
                    job.Cancellation.Cancel();  // scrolled out of view: stop the native decode
                    if (!job.Running)
                    {
                        (drop ??= new List<string>()).Add(path);
                    }
                }
            }
            if (drop is not null)
            {
                foreach (string path in drop)
                {
                    _jobs.Remove(path, out Job? job);
                    job?.Cancellation.Dispose();
                }
            }
            foreach ((string path, int priority) in keep)
            {
                _jobs[path] = new Job
                {
                    Path = path, Priority = priority, MemoryGeneration = _memoryGeneration, DecodeEdge = _decodeEdge,
                };
            }
            EnsureWorkersLocked();
            Monitor.PulseAll(_gate);
        }
    }

    /// <summary>UI thread: forgets a path (file renamed / moved / deleted / changed).</summary>
    public void Remove(string path)
    {
        _failed.Remove(path);
        if (_entries.Remove(path, out LinkedListNode<Entry>? node))
        {
            _lru.Remove(node);
            _bytes -= node.Value.Bytes;
        }
        lock (_gate)
        {
            if (_jobs.TryGetValue(path, out Job? job))
            {
                job.Cancellation.Cancel();
            }
        }
    }

    /// <summary>UI thread: cancels every pending decode (new folder / gallery hidden).</summary>
    public void CancelAll() => SetWanted(Array.Empty<(string, int)>());

    /// <summary>UI thread: drops the memory cache (e.g. the disk cache was cleared in the settings).</summary>
    public void ClearMemory()
    {
        _memoryGeneration++;
        CancelAll();
        _entries.Clear();
        _lru.Clear();
        _failed.Clear();
        _bytes = 0;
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
            foreach (Job job in _jobs.Values)
            {
                job.Cancellation.Cancel();
            }
            Monitor.PulseAll(_gate);
        }
        _entries.Clear();
        _lru.Clear();
        _bytes = 0;
    }

    private void EnsureWorkersLocked()
    {
        while (_workers.Count < _workerLimit && _workers.Count < _jobs.Count)
        {
            var thread = new Thread(WorkerLoop)
            {
                IsBackground = true,
                Priority = ThreadPriority.BelowNormal,
                Name = $"Yaiv gallery thumbnail {_workers.Count + 1}",
            };
            _workers.Add(thread);
            thread.Start();
        }
    }

    private void WorkerLoop()
    {
        while (true)
        {
            Job job;
            lock (_gate)
            {
                Job? picked = null;
                while (!_disposed && (picked = PickLocked()) is null)
                {
                    Monitor.Wait(_gate);
                }
                if (_disposed || picked is null)
                {
                    return;
                }
                job = picked;
                job.Running = true;
            }

            int status;
            NativeImage? image = null;
            try
            {
                status = NativeGallery.DecodeThumbnail(job.Path, job.DecodeEdge, _useDiskCache, job.Cancellation, out image);
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
            {
                status = NativeStatus.Failed;
            }

            bool cancelled;
            lock (_gate)
            {
                cancelled = _disposed || job.Cancellation.IsCancelled || status == NativeStatus.Cancelled;
                if (_jobs.TryGetValue(job.Path, out Job? current) && ReferenceEquals(current, job))
                {
                    _jobs.Remove(job.Path);
                }
            }
            job.Cancellation.Dispose();  // the native call has returned
            if (cancelled)
            {
                image?.Dispose();
                continue;
            }
            NativeImage? delivered = image;
            string path = job.Path;
            if (!_dispatcher.TryEnqueue(DispatcherQueuePriority.Low, () => Deliver(path, delivered, job.MemoryGeneration)))
            {
                delivered?.Dispose();
            }
        }
    }

    private Job? PickLocked()
    {
        Job? best = null;
        foreach (Job job in _jobs.Values)
        {
            if (!job.Running && !job.Cancellation.IsCancelled && (best is null || job.Priority < best.Priority))
            {
                best = job;
            }
        }
        return best;
    }

    /// <summary>UI thread: native frame -> WriteableBitmap, LRU insert / evict, notify.</summary>
    private void Deliver(string path, NativeImage? image, int memoryGeneration)
    {
        using (image)
        {
            if (_disposed || memoryGeneration != _memoryGeneration)
            {
                return;
            }
            WriteableBitmap? bitmap = image is not null ? BitmapBridge.ToWriteableBitmap(image, null) : null;
            if (bitmap is null || image is null)
            {
                if (_failed.Count >= MaxFailures)
                {
                    _failed.Clear();
                }
                _failed.Add(path);
            }
            else
            {
                if (_entries.Remove(path, out LinkedListNode<Entry>? old))
                {
                    _lru.Remove(old);
                    _bytes -= old.Value.Bytes;
                }
                long bytes = (long)bitmap.PixelWidth * bitmap.PixelHeight * 4;
                _entries[path] = _lru.AddFirst(new Entry(path, bitmap, bytes, image.Info.SourceWidth, image.Info.SourceHeight));
                _bytes += bytes;
                while ((_bytes > MaxBytes || _entries.Count > MaxEntries) && _lru.Last is { } last)
                {
                    _lru.RemoveLast();
                    _entries.Remove(last.Value.Path);
                    _bytes -= last.Value.Bytes;
                }
            }
        }
        ThumbnailReady?.Invoke(path);
    }
}
