// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml.Media.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App.Imaging;

/// <summary>
/// Phase 4 (decision Q11): on-demand filmstrip thumbnails.
/// <list type="bullet">
/// <item>Only what the filmstrip asks for (its visible window ± a buffer) is decoded; the
/// wanted set is replaced on every scroll, and queued / running jobs that dropped out are
/// cancelled through the native cancellation flag.</item>
/// <item>Decodes reuse the native fast preview tier: <c>prefer_embedded_preview</c>, a 200 px
/// box and <c>YAIV_DECODE_NO_HDR_PROMOTION</c> (light BGRA8), so RAW / big JPEG / multi-GB PSB /
/// FITS all come back in milliseconds and stay sharp at 2.4x magnification.</item>
/// <item>Workers are a few below-normal priority threads, so the main picture and the
/// prefetch cache keep priority.</item>
/// <item>Bitmaps live in a bounded LRU (128 MB / 600 entries) on the UI thread.</item>
/// </list>
/// </summary>
internal sealed class ThumbnailCache : IDisposable
{
    public const uint DecodeEdge = 200;
    private const long MaxBytes = 128L * 1024 * 1024;
    private const int MaxEntries = 600;
    private const int MaxFailures = 4096;
    private const int WorkerCount = 3;

    private readonly DispatcherQueue _dispatcher;
    private readonly object _gate = new();
    // Keep the slot through UI delivery so removal also invalidates queued results.
    private readonly Dictionary<string, Job> _jobs = new(StringComparer.Ordinal);
    private readonly List<Thread> _workers = new();
    private bool _disposed;

    // UI thread only.
    private readonly Dictionary<string, LinkedListNode<Entry>> _entries = new(StringComparer.Ordinal);
    private readonly LinkedList<Entry> _lru = new();
    private readonly HashSet<string> _failed = new(StringComparer.Ordinal);
    private long _bytes;

    private sealed class Job
    {
        public required string Path { get; init; }
        public int Priority { get; set; }
        public bool Running { get; set; }
        public DecodeCancellation Cancellation { get; } = new();
    }

    private sealed record Entry(string Path, WriteableBitmap Bitmap, long Bytes);

    public ThumbnailCache(DispatcherQueue dispatcher)
    {
        _dispatcher = dispatcher;
    }

    /// <summary>Raised on the UI thread when the thumbnail of a path is ready (or failed: <see cref="HasFailed"/>).</summary>
    public event Action<string>? ThumbnailReady;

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

    public bool HasFailed(string path) => _failed.Contains(path);

    // Both views share the same LRU and worker limit. One view going away
    // must not cancel a still visible thumbnail in the other.
    private (string Path, int Priority)[] _strip = [];
    private (string Path, int Priority)[] _sidebar = [];

    public void SetWanted(IReadOnlyList<(string Path, int Priority)> wanted)
    {
        _strip = wanted.ToArray();
        UpdateJobs();
    }

    internal void SetSidebar((string Path, int Priority)[] wanted)
    {
        _sidebar = wanted;
        UpdateJobs();
    }

    private void UpdateJobs()
    {
        var keep = new Dictionary<string, int>(_strip.Length + _sidebar.Length, StringComparer.Ordinal);
        foreach ((string path, int priority) in _sidebar.Concat(_strip))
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
                if (keep.Remove(path, out int priority))
                {
                    job.Priority = priority;
                }
                else
                {
                    (drop ??= new List<string>()).Add(path);
                }
            }
            if (drop is not null)
            {
                foreach (string path in drop)
                {
                    CancelLocked(path);
                }
            }
            foreach ((string path, int priority) in keep)
            {
                _jobs[path] = new Job { Path = path, Priority = priority };
            }
            EnsureWorkersLocked();
            Monitor.PulseAll(_gate);
        }
    }

    /// <summary>UI thread: forgets a path (file deleted / changed).</summary>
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
            CancelLocked(path);
        }
    }

    private void CancelLocked(string path)
    {
        if (_jobs.Remove(path, out Job? job))
        {
            job.Cancellation.Cancel();
            if (!job.Running)
            {
                job.Cancellation.Dispose();  // running jobs release their own flag
            }
        }
    }

    /// <summary>UI thread: cancels every pending decode (e.g. the filmstrip was hidden for good / new folder).</summary>
    public void CancelAll()
    {
        _sidebar = _strip = [];
        UpdateJobs();
    }

    /// <summary>UI thread: a new folder scan may contain replacements under old names.</summary>
    public void ClearMemory()
    {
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
            foreach (string path in _jobs.Keys.ToArray())
            {
                CancelLocked(path);
            }
            Monitor.PulseAll(_gate);
        }
        _entries.Clear();
        _lru.Clear();
        _bytes = 0;
    }

    private void EnsureWorkersLocked()
    {
        while (_workers.Count < WorkerCount && _workers.Count < _jobs.Count)
        {
            var thread = new Thread(WorkerLoop)
            {
                IsBackground = true,
                Priority = ThreadPriority.BelowNormal,
                Name = $"Yaiv thumbnail {_workers.Count + 1}",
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
                if (!ArchiveBook.Ready(job.Path)) { status = NativeStatus.Failed; }
                else status = NativeImage.Decode(job.Path, NativePixelFormat.Bgra8Premultiplied, DecodeEdge, DecodeEdge,
                                            job.Cancellation, out image, preferEmbeddedPreview: true,
                                            decodeFlags: NativeDecodeFlags.NoHdrPromotion);
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
            {
                status = NativeStatus.Failed;
            }

            bool cancelled = job.Cancellation.IsCancelled || status == NativeStatus.Cancelled;
            job.Cancellation.Dispose();  // the native call has returned
            NativeImage? delivered = image;
            if (cancelled || !_dispatcher.TryEnqueue(DispatcherQueuePriority.Low, () => Deliver(job, delivered)))
            {
                Retire(job);
                delivered?.Dispose();
            }
        }
    }

    private bool Retire(Job job)
    {
        lock (_gate)
        {
            return _jobs.TryGetValue(job.Path, out Job? current) && ReferenceEquals(current, job)
                && _jobs.Remove(job.Path);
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
    private void Deliver(Job job, NativeImage? image)
    {
        string path = job.Path;
        using (image)
        {
            if (!Retire(job))
            {
                return;
            }
            WriteableBitmap? bitmap = image is not null ? BitmapBridge.ToWriteableBitmap(image, null) : null;
            if (bitmap is null)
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
                _entries[path] = _lru.AddFirst(new Entry(path, bitmap, bytes));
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
