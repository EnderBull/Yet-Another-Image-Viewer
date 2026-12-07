// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.CompilerServices;
using Microsoft.UI.Dispatching;

namespace Yaiv.App.Transfers;

internal enum TransferKind
{
    Copy,
    Move,
}

internal enum TransferState
{
    Running,
    Completed,
    Cancelled,
    Failed,
}

/// <summary>Answer of the "same name exists" dialog (decision Q20).</summary>
internal enum ConflictChoice
{
    AutoRename,  // name_1.ext, name_2.ext, ... (both files of a RAW+JPG pair get the same suffix)
    Skip,
    Overwrite,
}

internal sealed record ConflictRequest(TransferKind Kind, string SourcePath, string TargetPath, int RemainingGroups);

internal sealed record ConflictAnswer(ConflictChoice Choice, bool ApplyToAll);

/// <summary>One copy / move job; properties change on the UI thread only.</summary>
internal sealed class TransferTask : INotifyPropertyChanged
{
    private TransferState _state = TransferState.Running;
    private int _doneFiles;
    private int _skippedFiles;
    private int _failedFiles;
    private long _doneBytes;
    private double _bytesPerSecond;
    private string? _error;
    private string _currentName = string.Empty;

    internal TransferTask(int id, TransferKind kind, string destination, int totalFiles, IReadOnlyCollection<string> sourceFolders)
    {
        Id = id;
        Kind = kind;
        Destination = destination;
        TotalFiles = totalFiles;
        SourceFolders = sourceFolders;
    }

    public event PropertyChangedEventHandler? PropertyChanged;

    public int Id { get; }

    public TransferKind Kind { get; }

    public string Destination { get; }

    public IReadOnlyCollection<string> SourceFolders { get; }

    public int TotalFiles { get; }

    public long TotalBytes { get; internal set; }

    internal CancellationTokenSource Cancellation { get; } = new();

    internal ConflictAnswer? StickyAnswer { get; set; }

    public string Title => string.Create(CultureInfo.CurrentCulture,
        $"{(Kind == TransferKind.Copy ? "复制到" : "移动到")} {DisplayFolder(Destination)}");

    public TransferState State
    {
        get => _state;
        internal set => Set(ref _state, value);
    }

    public bool IsRunning => _state == TransferState.Running;

    public int DoneFiles
    {
        get => _doneFiles;
        internal set => Set(ref _doneFiles, value);
    }

    public int SkippedFiles
    {
        get => _skippedFiles;
        internal set => Set(ref _skippedFiles, value);
    }

    public int FailedFiles
    {
        get => _failedFiles;
        internal set => Set(ref _failedFiles, value);
    }

    public long DoneBytes
    {
        get => _doneBytes;
        internal set => Set(ref _doneBytes, value);
    }

    public double BytesPerSecond
    {
        get => _bytesPerSecond;
        internal set => Set(ref _bytesPerSecond, value);
    }

    public string? Error
    {
        get => _error;
        internal set => Set(ref _error, value);
    }

    public string CurrentName
    {
        get => _currentName;
        internal set => Set(ref _currentName, value);
    }

    /// <summary>0..1 by bytes (files when the size is unknown).</summary>
    public double Progress => TotalBytes > 0
        ? Math.Clamp((double)DoneBytes / TotalBytes, 0, 1)
        : TotalFiles > 0 ? Math.Clamp((double)(DoneFiles + SkippedFiles + FailedFiles) / TotalFiles, 0, 1) : 1;

    public string DetailText
    {
        get
        {
            string files = string.Create(CultureInfo.InvariantCulture, $"{DoneFiles} / {TotalFiles} 张");
            return State switch
            {
                TransferState.Running when BytesPerSecond > 0 => string.Create(CultureInfo.InvariantCulture,
                    $"{files} · {BytesPerSecond / (1024 * 1024):0.0} MB/s"),
                TransferState.Running => files,
                TransferState.Cancelled => $"{files} · 已取消",
                TransferState.Failed => $"{files} · 失败：{Error}",
                _ => FailedFiles > 0
                    ? string.Create(CultureInfo.InvariantCulture, $"{files} · 完成，{FailedFiles} 个失败")
                    : SkippedFiles > 0
                        ? string.Create(CultureInfo.InvariantCulture, $"{files} · 完成，跳过 {SkippedFiles} 个")
                        : $"{files} · 完成",
            };
        }
    }

    private static string DisplayFolder(string folder)
    {
        string trimmed = Path.TrimEndingDirectorySeparator(folder);
        string name = Path.GetFileName(trimmed);
        return string.IsNullOrEmpty(name) ? trimmed : name;
    }

    private void Set<T>(ref T field, T value, [CallerMemberName] string? name = null)
    {
        if (EqualityComparer<T>.Default.Equals(field, value))
        {
            return;
        }
        field = value;
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Progress)));
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(DetailText)));
        if (name == nameof(State))
        {
            PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(IsRunning)));
        }
    }
}

/// <summary>
/// Phase 6 (decision Q20): non-blocking multi-task "copy to / move to" (card copy workflow).
/// <list type="bullet">
/// <item>Any number of tasks run at once in the background (browsing / viewing continues);
/// each can be cancelled at any time.</item>
/// <item>Chunked 1 MiB copies into a hidden "*.yaivpart" file next to the target, renamed into
/// place when complete (a cancelled / failed copy never leaves a half file behind); timestamps
/// are kept. Same-volume moves are a plain rename; cross-volume moves copy, verify the size,
/// then delete the source.</item>
/// <item>Name conflicts are asked on the UI thread (one dialog at a time across tasks): auto
/// rename (_1, _2, … — the same suffix for both files of a RAW+JPG pair) / skip / overwrite,
/// optionally for the rest of the task.</item>
/// <item>Live files / bytes / MB/s reported ~10 times per second.</item>
/// </list>
/// Windows-only UI glue (file APIs are portable); statically written, verified on Windows.
/// </summary>
internal sealed class FileTransferManager : IDisposable
{
    private const int BufferSize = 1 << 20;
    private const string PartSuffix = ".yaivpart";
    private static readonly long ReportIntervalTicks = Stopwatch.Frequency / 10;

    private readonly DispatcherQueue _dispatcher;
    private readonly Func<ConflictRequest, Task<ConflictAnswer>> _resolveConflict;
    private readonly SemaphoreSlim _conflictGate = new(1, 1);
    private int _nextId;
    private bool _disposed;

    public FileTransferManager(DispatcherQueue dispatcher, Func<ConflictRequest, Task<ConflictAnswer>> resolveConflict)
    {
        _dispatcher = dispatcher;
        _resolveConflict = resolveConflict;
    }

    /// <summary>All tasks (running first-in, finished ones until dismissed). UI thread.</summary>
    public ObservableCollection<TransferTask> Tasks { get; } = new();

    /// <summary>UI thread: a task reached Completed / Cancelled / Failed.</summary>
    public event Action<TransferTask>? TaskFinished;

    public bool HasRunning => Tasks.Any(t => t.IsRunning);

    /// <summary>
    /// UI thread: starts a task. <paramref name="groups"/>: the files of each card (a RAW+JPG
    /// pair is one group and is renamed consistently on conflicts).
    /// </summary>
    public TransferTask Start(TransferKind kind, IReadOnlyList<IReadOnlyList<string>> groups, string destination)
    {
        var folders = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (IReadOnlyList<string> g in groups)
        {
            foreach (string f in g)
            {
                if (Path.GetDirectoryName(f) is string d)
                {
                    folders.Add(Path.TrimEndingDirectorySeparator(d));
                }
            }
        }
        var task = new TransferTask(++_nextId, kind, destination, groups.Sum(g => g.Count), folders);
        Tasks.Add(task);
        _ = Task.Run(() => RunAsync(task, groups));
        return task;
    }

    public void Cancel(TransferTask task) => task.Cancellation.Cancel();

    /// <summary>UI thread: removes a finished task from the list.</summary>
    public void Dismiss(TransferTask task)
    {
        if (!task.IsRunning)
        {
            Tasks.Remove(task);
        }
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        _disposed = true;
        foreach (TransferTask t in Tasks)
        {
            t.Cancellation.Cancel();
        }
    }

    // ------------------------------------------------------------------ worker

    private sealed class Meter
    {
        public long Bytes;
        public int Done;
        public int Skipped;
        public int Failed;
        public string Current = string.Empty;
        public long LastReport;
        public long WindowStartTicks = Stopwatch.GetTimestamp();
        public long WindowStartBytes;
        public double Speed;
    }

    private async Task RunAsync(TransferTask task, IReadOnlyList<IReadOnlyList<string>> groups)
    {
        CancellationToken token = task.Cancellation.Token;
        var meter = new Meter();
        string? fatal = null;
        try
        {
            long total = 0;
            foreach (IReadOnlyList<string> g in groups)
            {
                foreach (string f in g)
                {
                    try
                    {
                        total += new FileInfo(f).Length;
                    }
                    catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
                    {
                    }
                }
            }
            Post(() => task.TotalBytes = total);
            Directory.CreateDirectory(task.Destination);

            for (int gi = 0; gi < groups.Count; gi++)
            {
                token.ThrowIfCancellationRequested();
                IReadOnlyList<string> group = groups[gi];
                await TransferGroupAsync(task, group, groups.Count - gi - 1, meter, token).ConfigureAwait(false);
                Report(task, meter, force: false);
            }
        }
        catch (OperationCanceledException)
        {
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
        {
            fatal = ex.Message;
        }

        Report(task, meter, force: true);
        Post(() =>
        {
            task.BytesPerSecond = 0;
            task.Error = fatal ?? task.Error;
            task.State = token.IsCancellationRequested ? TransferState.Cancelled
                : fatal is not null ? TransferState.Failed
                : TransferState.Completed;
            TaskFinished?.Invoke(task);
        });
    }

    private async Task TransferGroupAsync(TransferTask task, IReadOnlyList<string> group, int remaining, Meter meter,
                                          CancellationToken token)
    {
        string destination = task.Destination;
        var targets = group.Select(f => Path.Combine(destination, Path.GetFileName(f))).ToArray();

        bool sameFolder = group.Count > 0 && string.Equals(
            Path.TrimEndingDirectorySeparator(Path.GetDirectoryName(group[0]) ?? string.Empty),
            Path.TrimEndingDirectorySeparator(destination), StringComparison.OrdinalIgnoreCase);
        if (sameFolder && task.Kind == TransferKind.Move)
        {
            meter.Skipped += group.Count;  // moving onto itself: nothing to do
            return;
        }

        bool overwrite = false;
        if (sameFolder || targets.Any(File.Exists))
        {
            ConflictAnswer answer;
            if (sameFolder)
            {
                answer = new ConflictAnswer(ConflictChoice.AutoRename, false);  // a copy beside the original
            }
            else if (task.StickyAnswer is ConflictAnswer sticky)
            {
                answer = sticky;
            }
            else
            {
                string conflicting = targets.First(File.Exists);
                answer = await AskAsync(new ConflictRequest(task.Kind, group[Array.IndexOf(targets, conflicting)],
                                                            conflicting, remaining), token).ConfigureAwait(false);
                if (answer.ApplyToAll)
                {
                    task.StickyAnswer = answer;
                }
            }
            switch (answer.Choice)
            {
                case ConflictChoice.Skip:
                    meter.Skipped += group.Count;
                    foreach (string f in group)
                    {
                        meter.Bytes += SafeLength(f);
                    }
                    return;
                case ConflictChoice.Overwrite:
                    overwrite = true;
                    break;
                default:
                    targets = FreeNames(targets);
                    break;
            }
        }

        for (int i = 0; i < group.Count; i++)
        {
            token.ThrowIfCancellationRequested();
            meter.Current = Path.GetFileName(group[i]);
            try
            {
                if (string.Equals(group[i], targets[i], StringComparison.OrdinalIgnoreCase))
                {
                    meter.Skipped++;
                    continue;
                }
                TransferFile(task, group[i], targets[i], overwrite, meter, token);
                meter.Done++;
            }
            catch (OperationCanceledException)
            {
                throw;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
            {
                meter.Failed++;
                string message = $"{Path.GetFileName(group[i])}：{ex.Message}";
                Post(() => task.Error ??= message);
            }
        }
    }

    private void TransferFile(TransferTask task, string source, string target, bool overwrite, Meter meter,
                              CancellationToken token)
    {
        if (task.Kind == TransferKind.Move && SameVolume(source, target))
        {
            long length = SafeLength(source);
            File.Move(source, target, overwrite);  // same volume: a rename, instant
            meter.Bytes += length;
            Report(task, meter, force: false);
            return;
        }

        string part = target + "." + Guid.NewGuid().ToString("N")[..8] + PartSuffix;
        long copied = 0;
        try
        {
            using (var input = new FileStream(source, FileMode.Open, FileAccess.Read, FileShare.Read, BufferSize,
                                              FileOptions.SequentialScan))
            using (var output = new FileStream(part, FileMode.CreateNew, FileAccess.Write, FileShare.None, BufferSize,
                                               FileOptions.SequentialScan))
            {
                try
                {
                    output.SetLength(input.Length);  // one allocation on the target volume
                }
                catch (IOException)
                {
                }
                byte[] buffer = new byte[BufferSize];
                int read;
                while ((read = input.Read(buffer, 0, buffer.Length)) > 0)
                {
                    token.ThrowIfCancellationRequested();
                    output.Write(buffer, 0, read);
                    copied += read;
                    meter.Bytes += read;
                    Report(task, meter, force: false);
                }
                output.SetLength(copied);
                output.Flush(flushToDisk: true);
            }
            File.SetCreationTimeUtc(part, File.GetCreationTimeUtc(source));
            File.SetLastWriteTimeUtc(part, File.GetLastWriteTimeUtc(source));
            File.Move(part, target, overwrite);
        }
        catch
        {
            meter.Bytes -= copied;
            TryDelete(part);
            throw;
        }

        if (task.Kind == TransferKind.Move)
        {
            // Cross-volume move: the copy is verified before the source goes away.
            if (new FileInfo(target).Length != copied)
            {
                throw new IOException("复制后大小不一致，已保留源文件");
            }
            File.Delete(source);
        }
    }

    private async Task<ConflictAnswer> AskAsync(ConflictRequest request, CancellationToken token)
    {
        await _conflictGate.WaitAsync(token).ConfigureAwait(false);
        try
        {
            var completion = new TaskCompletionSource<ConflictAnswer>(TaskCreationOptions.RunContinuationsAsynchronously);
            bool queued = _dispatcher.TryEnqueue(async () =>
            {
                try
                {
                    completion.TrySetResult(await _resolveConflict(request));
                }
                catch (Exception ex)
                {
                    completion.TrySetException(ex);
                }
            });
            if (!queued)
            {
                return new ConflictAnswer(ConflictChoice.Skip, false);
            }
            using (token.Register(() => completion.TrySetCanceled(token)))
            {
                return await completion.Task.ConfigureAwait(false);
            }
        }
        finally
        {
            _conflictGate.Release();
        }
    }

    private void Report(TransferTask task, Meter meter, bool force)
    {
        long now = Stopwatch.GetTimestamp();
        if (!force && now - meter.LastReport < ReportIntervalTicks)
        {
            return;
        }
        meter.LastReport = now;
        double window = (double)(now - meter.WindowStartTicks) / Stopwatch.Frequency;
        if (window >= 0.5)
        {
            double instant = (meter.Bytes - meter.WindowStartBytes) / window;
            meter.Speed = meter.Speed <= 0 ? instant : meter.Speed * 0.6 + instant * 0.4;
            meter.WindowStartTicks = now;
            meter.WindowStartBytes = meter.Bytes;
        }
        long bytes = meter.Bytes;
        int done = meter.Done;
        int skipped = meter.Skipped;
        int failed = meter.Failed;
        double speed = meter.Speed;
        string current = meter.Current;
        Post(() =>
        {
            task.DoneBytes = Math.Max(0, bytes);
            task.DoneFiles = done;
            task.SkippedFiles = skipped;
            task.FailedFiles = failed;
            task.BytesPerSecond = Math.Max(0, speed);
            task.CurrentName = current;
        });
    }

    private void Post(Action action) => _dispatcher.TryEnqueue(DispatcherQueuePriority.Low, () => action());

    /// <summary>The smallest "_n" suffix that is free for every file of the group.</summary>
    private static string[] FreeNames(string[] targets)
    {
        for (int n = 1; n < 100000; n++)
        {
            string[] candidate = targets.Select(t =>
                Path.Combine(Path.GetDirectoryName(t) ?? string.Empty,
                             string.Create(CultureInfo.InvariantCulture,
                                           $"{Path.GetFileNameWithoutExtension(t)}_{n}{Path.GetExtension(t)}"))).ToArray();
            if (!candidate.Any(c => File.Exists(c) || Directory.Exists(c)))
            {
                return candidate;
            }
        }
        throw new IOException("无法生成不冲突的文件名");
    }

    private static bool SameVolume(string a, string b)
    {
        try
        {
            string? ra = Path.GetPathRoot(Path.GetFullPath(a));
            string? rb = Path.GetPathRoot(Path.GetFullPath(b));
            return !string.IsNullOrEmpty(ra) && string.Equals(ra, rb, StringComparison.OrdinalIgnoreCase);
        }
        catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return false;
        }
    }

    /// <summary>Same volume: drag-and-drop defaults to move; otherwise copy (decision Q20).</summary>
    public static bool IsSameVolume(string a, string b) => SameVolume(a, b);

    private static long SafeLength(string path)
    {
        try
        {
            return new FileInfo(path).Length;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
        {
            return 0;
        }
    }

    private static void TryDelete(string path)
    {
        try
        {
            File.Delete(path);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
        }
    }
}
