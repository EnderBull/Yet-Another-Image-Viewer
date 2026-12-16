// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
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

internal sealed record ConflictRequest(TransferKind Kind, IReadOnlyList<string> TargetPaths, int RemainingGroups,
                                       CancellationToken CancellationToken);

internal sealed record ConflictAnswer(ConflictChoice Choice, bool ApplyToAll);

internal enum TransferOutcome { Pending, Done, Skipped, SourceRetained }

// Captured from the open source (same-volume rename) or verified temporary copy,
// never from a later scan of a destination path that may have been reused.
internal sealed record TransferReceipt(string Source, string Target, FileTransferManager.SourceVersion Written,
    FileTransferManager.FileSnapshot? OriginalFolder);

internal sealed class TransferItem(string source, string? target = null)
{
    public string Source { get; } = source;
    public FileTransferManager.SourceVersion? Original { get; set; }
    public Func<string, bool>? MatchesShownFile { get; init; }
    public string? Target { get; set; } = target;
    public TransferOutcome Outcome { get; set; }
    public string? Error { get; set; }
    public bool KeepTargetName { get; init; }
}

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
    internal Task Worker { get; set; } = Task.CompletedTask;
    internal FileTransferManager.FileSnapshot? OriginalDestination { get; set; }

    internal List<TransferReceipt> Receipts { get; } = new();
    internal uint? CutSequence { get; set; }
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

    public IReadOnlyList<string>? FailureDetails { get; internal set; }

    internal IReadOnlyList<IReadOnlyList<TransferItem>>? Remaining { get; set; }
    internal int UnverifiedFiles { get; set; }
    internal bool CanRetry => !IsRunning && Remaining is { Count: > 0 };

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
                TransferState.Cancelled when FailedFiles > 0 => $"{files} · 已取消，{FailedFiles} 个失败",
                TransferState.Cancelled => $"{files} · 已取消",
                TransferState.Failed when FailedFiles > 0 => $"{files} · {FailedFiles} 个失败 · {Error}",
                TransferState.Failed => $"{files} · 失败：{Error}",
                _ when SkippedFiles > 0 => $"{files} · 完成，跳过 {SkippedFiles} 个",
                _ => $"{files} · 完成",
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
internal sealed partial class FileTransferManager : IDisposable
{
    private const int BufferSize = 1 << 20;
    private const uint ReadAttributes = 0x80;
    private const uint GenericRead = 0x80000000;
    private const uint DeleteAccess = 0x10000;
    private const uint OpenExisting = 3;
    private const uint OpenReparsePoint = 0x00200000;
    private const uint BackupSemantics = 0x02000000;
    private const uint SequentialScan = 0x08000000;
    private const uint MoveReplaceExisting = 1;
    private const int FileNotFound = 2;
    private const int PathNotFound = 3;
    private const int NotSameDevice = 17;
    private const int FileRenameInfo = 3;
    private const int FileDispositionInfo = 4;

    [StructLayout(LayoutKind.Sequential)]
    internal struct FileSnapshot
    {
        public uint AttributeBits;
        public uint CreatedLow, CreatedHigh, AccessedLow, AccessedHigh, WrittenLow, WrittenHigh;
        public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;

        public readonly FileAttributes Attributes => (FileAttributes)AttributeBits;
        public readonly long Length => Combine(SizeHigh, SizeLow);
        public readonly DateTime CreationTimeUtc => DateTime.FromFileTimeUtc(Combine(CreatedHigh, CreatedLow));
        public readonly DateTime LastWriteTimeUtc => DateTime.FromFileTimeUtc(Combine(WrittenHigh, WrittenLow));

        public readonly bool SameFile(FileSnapshot other) =>
            Volume == other.Volume && IndexHigh == other.IndexHigh && IndexLow == other.IndexLow;

        public readonly bool SameVersion(FileSnapshot other) =>
            SameFile(other) && Length == other.Length && CreatedHigh == other.CreatedHigh && CreatedLow == other.CreatedLow &&
            WrittenHigh == other.WrittenHigh && WrittenLow == other.WrittenLow;

        private static long Combine(uint high, uint low) => ((long)high << 32) | low;
    }

    internal readonly record struct SourceVersion(FileSnapshot Entry, FileSnapshot Data)
    {
        public void Verify(FileSnapshot entry, FileSnapshot data)
        {
            if (!Entry.SameVersion(entry) || !Data.SameVersion(data))
            {
                throw new IOException("源文件或来源磁盘已变化。请接回原盘并核对文件，或重新选择。");
            }
        }
    }

    [LibraryImport("kernel32.dll", EntryPoint = "CreateFileW", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    private static partial SafeFileHandle OpenFile(string path, uint access, FileShare share,
                                                   nint security, uint disposition, uint flags, nint templateFile);

    [LibraryImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool GetFileInformationByHandle(SafeFileHandle file, out FileSnapshot info);

    [LibraryImport("kernel32.dll", EntryPoint = "MoveFileExW", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool MoveFileEx(string source, string target, uint flags);

    [LibraryImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool SetFileInformationByHandle(SafeFileHandle file, int infoClass,
                                                          in byte deleteFile, uint size);

    [LibraryImport("kernel32.dll", EntryPoint = "SetFileInformationByHandle", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool RenameByHandle(SafeFileHandle file, int infoClass, byte[] info, uint size);

    private static bool TryRename(SafeFileHandle file, string target, bool overwrite)
    {
        // FILE_RENAME_INFO: DWORD flags, aligned HANDLE (null), byte length, UTF-16 path.
        // Rename the object whose identity we checked, even if its old path is reused.
        string path = Win32Path(target);
        int lengthOffset = 2 * IntPtr.Size;
        int nameOffset = lengthOffset + sizeof(uint);
        int byteCount = checked(path.Length * sizeof(char));
        var info = new byte[nameOffset + byteCount + sizeof(char)];
        info[0] = overwrite ? (byte)1 : (byte)0;
        BitConverter.TryWriteBytes(info.AsSpan(lengthOffset), byteCount);
        MemoryMarshal.AsBytes(path.AsSpan()).CopyTo(info.AsSpan(nameOffset));
        if (RenameByHandle(file, FileRenameInfo, info, (uint)info.Length))
        {
            return true;
        }
        int error = Marshal.GetLastPInvokeError();
        return error == NotSameDevice ? false : throw FileError(error);
    }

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
    public TransferTask Start(TransferKind kind, IReadOnlyList<IReadOnlyList<string>> groups, string destination,
                              Func<string, bool>? matchesShownFile = null)
        => StartWork(kind, groups.Select(g => (IReadOnlyList<TransferItem>)g.Select(f =>
            new TransferItem(f) { MatchesShownFile = matchesShownFile }).ToArray()).ToArray(), destination);

    private TransferTask StartWork(TransferKind kind, IReadOnlyList<IReadOnlyList<TransferItem>> groups, string destination,
                                   FileSnapshot? originalDestination = null)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        var folders = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (IReadOnlyList<TransferItem> g in groups)
        {
            foreach (TransferItem item in g)
            {
                if (Path.GetDirectoryName(item.Source) is string d)
                {
                    folders.Add(Path.TrimEndingDirectorySeparator(d));
                }
            }
        }
        var task = new TransferTask(++_nextId, kind, destination, groups.Sum(g => g.Count), folders)
        {
            OriginalDestination = originalDestination,
        };
        Tasks.Add(task);
        task.Worker = Task.Run(() => RunAsync(task, groups));
        return task;
    }

    public void Cancel(TransferTask task) => task.Cancellation.Cancel();

    public bool Retry(TransferTask task)
    {
        if (_disposed || !Tasks.Contains(task) || !task.CanRetry || task.Remaining is not { } groups)
        {
            return false;
        }
        StartWork(task.Kind, groups, task.Destination, task.OriginalDestination);
        Dismiss(task);
        return true;
    }

    /// <summary>UI thread: removes a finished task from the list.</summary>
    public void Dismiss(TransferTask task)
    {
        if (!task.IsRunning)
        {
            Tasks.Remove(task);
        }
    }

    /// <summary>UI thread, after exit confirmation. Leave the dispatcher free to close any conflict dialog.</summary>
    public Task CancelAllAndWaitAsync()
    {
        Dispose();
        return Task.WhenAll(Tasks.Select(t => t.Worker));
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        _disposed = true;
        foreach (TransferTask t in Tasks.ToArray())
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
        public string? FirstError;
        public string Current = string.Empty;
        public long LastReport;
        public long WindowStartTicks = Stopwatch.GetTimestamp();
        public long WindowStartBytes;
        public double Speed;
    }

    private async Task RunAsync(TransferTask task, IReadOnlyList<IReadOnlyList<TransferItem>> groups)
    {
        CancellationToken token = task.Cancellation.Token;
        var meter = new Meter();
        string? fatal = null;
        try
        {
            // Capture identity even for a file locked against reading. Never adopt the
            // object currently occupying a path as a new baseline during a retry.
            bool retry = task.OriginalDestination.HasValue;
            if (retry)
            {
                VerifyDestination(task);
            }
            else
            {
                task.OriginalDestination = ReadDestination(task.Destination);
            }
            long total = 0;
            foreach (IReadOnlyList<TransferItem> g in groups)
            {
                foreach (TransferItem item in g)
                {
                    token.ThrowIfCancellationRequested();
                    try
                    {
                        SourceVersion current = ReadSource(item.Source);
                        if (retry)
                        {
                            SourceVersion original = item.Original ?? throw new IOException("请重新选择原文件。");
                            original.Verify(current.Entry, current.Data);
                        }
                        else
                        {
                            item.Original = current;
                        }
                        total += current.Data.Length;
                    }
                    catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
                    {
                        if (retry)
                        {
                            throw new IOException($"无法核对源文件 {item.Source}。{ex.Message}", ex);
                        }
                        item.Error = $"无法确认原文件身份，请重新选择。{ex.Message}";
                        meter.FirstError ??= item.Error;
                    }
                }
            }
            Post(() => task.TotalBytes = total);
            for (int gi = 0; gi < groups.Count; gi++)
            {
                token.ThrowIfCancellationRequested();
                IReadOnlyList<TransferItem> group = groups[gi];
                if (group.Any(item => !item.Original.HasValue))
                {
                    meter.Failed += group.Count;
                    foreach (TransferItem item in group)
                    {
                        item.Error ??= "无法核对配对文件，请重新选择这组文件。";
                    }
                    continue;
                }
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

        bool cancelled = token.IsCancellationRequested;
        bool incomplete = cancelled || fatal is not null || meter.Failed > 0;
        int unverified = incomplete ? groups.Where(g => g.Any(f => !f.Original.HasValue)).Sum(g => g.Count) : 0;
        IReadOnlyList<IReadOnlyList<TransferItem>>? remaining = incomplete ? groups
            .Where(g => g.All(f => f.Original.HasValue))
            .Select(g =>
            {
                bool partialPair = g.Count > 1 && g.Any(f => f.Outcome is TransferOutcome.Done or TransferOutcome.SourceRetained);
                return (IReadOnlyList<TransferItem>)g.Where(f => f.Outcome == TransferOutcome.Pending)
                    .Select(f => new TransferItem(f.Source, f.Target)
                    {
                        Original = f.Original,
                        MatchesShownFile = f.MatchesShownFile,
                        KeepTargetName = f.KeepTargetName || partialPair,
                    })
                    .ToArray();
            })
            .Where(g => g.Count != 0).ToArray() : null;
        List<string>? details = incomplete ? groups.SelectMany(g => g).Select(item =>
        {
            string target = item.Target ?? Path.Combine(task.Destination, Path.GetFileName(item.Source));
            return item.Outcome switch
            {
                TransferOutcome.Done => $"已完成 · {target}",
                TransferOutcome.Skipped => $"已跳过 · {item.Source}",
                TransferOutcome.SourceRetained => $"副本已保存 · {target}\n原片已保留 · {item.Source}\n{item.Error}",
                _ when !item.Original.HasValue && item.Error is null => $"未核对 · {item.Source}\n请重新选择文件。",
                _ => $"未完成 · {item.Source}" + (item.Error is null ? "" : $"\n{item.Error}"),
            };
        }).ToList() : null;
        if (fatal is not null)
        {
            details?.Insert(0, fatal);
        }
        Report(task, meter, force: true);
        Post(() =>
        {
            task.BytesPerSecond = 0;
            task.Error = fatal ?? meter.FirstError;
            task.Remaining = remaining;
            task.UnverifiedFiles = unverified;
            task.FailureDetails = details;
            task.State = cancelled ? TransferState.Cancelled
                : fatal is not null || meter.Failed > 0 ? TransferState.Failed
                : TransferState.Completed;
            if (!_disposed)
            {
                TaskFinished?.Invoke(task);
            }
        });
    }

    private async Task TransferGroupAsync(TransferTask task, IReadOnlyList<TransferItem> group, int remaining, Meter meter,
                                          CancellationToken token)
    {
        string destination = task.Destination;
        var targets = group.Select(f => f.Target ?? Path.Combine(destination, Path.GetFileName(f.Source))).ToArray();
        bool planned = group.Any(f => f.Target is not null);

        bool sameFolder = group.Count > 0 && string.Equals(
            Path.TrimEndingDirectorySeparator(Path.GetDirectoryName(group[0].Source) ?? string.Empty),
            Path.TrimEndingDirectorySeparator(destination), StringComparison.Ordinal);
        if (sameFolder && task.Kind == TransferKind.Move)
        {
            meter.Skipped += group.Count;
            meter.Bytes += group.Sum(f => SafeLength(f.Source));
            foreach (TransferItem item in group)
            {
                item.Outcome = TransferOutcome.Skipped;
            }
            return;
        }

        var selfMoves = new bool[group.Count];
        var originalTargets = new FileSnapshot?[group.Count];
        var conflicts = new List<string>();
        for (int i = 0; i < group.Count; i++)
        {
            if (!File.Exists(targets[i]))
            {
                continue;
            }
            if (task.Kind == TransferKind.Move)
            {
                try
                {
                    selfMoves[i] = PathsAreSameFile(group[i].Source, targets[i]);
                }
                catch (IOException)
                {
                    // Retry the identity check immediately before the transfer.
                }
            }
            if (selfMoves[i])
            {
                meter.Skipped++;
                meter.Bytes += SafeLength(group[i].Source);
                group[i].Outcome = TransferOutcome.Skipped;
            }
            else
            {
                conflicts.Add(targets[i]);
                try
                {
                    originalTargets[i] = TryReadPath(targets[i], OpenReparsePoint);
                }
                catch (IOException)
                {
                    // An unverified target is never eligible for replacement.
                }
            }
        }

        bool overwrite = false;
        if ((sameFolder && !planned) || conflicts.Count > 0)
        {
            ConflictAnswer answer;
            if (sameFolder && !planned)
            {
                answer = new ConflictAnswer(ConflictChoice.AutoRename, false);  // a copy beside the original
            }
            else if (task.StickyAnswer is ConflictAnswer sticky)
            {
                answer = sticky;
            }
            else
            {
                answer = await AskAsync(new ConflictRequest(task.Kind, conflicts, remaining, token), token)
                    .ConfigureAwait(false);
                if (answer.ApplyToAll)
                {
                    task.StickyAnswer = answer;
                }
            }
            switch (answer.Choice)
            {
                case ConflictChoice.Skip:
                    for (int i = 0; i < group.Count; i++)
                    {
                        if (!selfMoves[i])
                        {
                            meter.Skipped++;
                            meter.Bytes += SafeLength(group[i].Source);
                            group[i].Outcome = TransferOutcome.Skipped;
                        }
                    }
                    return;
                case ConflictChoice.Overwrite:
                    overwrite = true;
                    break;
                default:
                    if (group.Any(f => f.KeepTargetName))
                    {
                        const string error = "配对文件的目标名称已被占用。请处理目标冲突后重试。";
                        foreach (TransferItem item in group.Where(f => f.Outcome == TransferOutcome.Pending))
                        {
                            item.Error = error;
                            meter.Failed++;
                        }
                        meter.FirstError ??= error;
                        return;
                    }
                    targets = FreeNames(targets);
                    break;
            }
        }

        for (int i = 0; i < group.Count; i++)
        {
            group[i].Target = targets[i];
        }
        for (int i = 0; i < group.Count; i++)
        {
            token.ThrowIfCancellationRequested();
            if (selfMoves[i])
            {
                continue;
            }
            TransferItem item = group[i];
            meter.Current = Path.GetFileName(item.Source);
            try
            {
                if (TransferFile(task, item, targets[i], overwrite ? originalTargets[i] : null, meter, token))
                {
                    meter.Done++;
                    item.Outcome = TransferOutcome.Done;
                }
                else
                {
                    meter.Skipped++;
                    meter.Bytes += SafeLength(item.Source);
                    item.Outcome = TransferOutcome.Skipped;
                }
            }
            catch (OperationCanceledException)
            {
                throw;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
            {
                meter.Failed++;
                meter.FirstError ??= $"{Path.GetFileName(item.Source)}：{ex.Message}";
                item.Error = ex.Message;
                if (ex is SourceRetainedException)
                {
                    item.Outcome = TransferOutcome.SourceRetained;
                    item.Error = ex.InnerException?.Message ?? ex.Message;
                }
            }
        }
    }

    private sealed class SourceRetainedException(Exception inner) : IOException("目标副本已保存，源文件已保留。", inner);

    private bool TransferFile(TransferTask task, TransferItem item, string target, FileSnapshot? overwriteTarget, Meter meter,
                              CancellationToken token)
    {
        string source = item.Source;
        SourceVersion original = item.Original ?? throw new IOException("无法核对原片，请重新选择文件。");
        VerifyDestination(task);
        bool move = task.Kind == TransferKind.Move;
        bool overwrite = overwriteTarget.HasValue;
        FileSnapshot? originalFolder = move ? ReadDestination(Path.GetDirectoryName(source)!) : null;
        if ((move || overwrite) && PathsAreSameFile(source, target))
        {
            return false;
        }

        uint moveFlags = overwrite ? MoveReplaceExisting : 0;
        // Keep the original handle through commit. Deny writes and renames, and request
        // delete access up front so deletion can only affect the object we actually read.
        using SafeFileHandle sourceHandle = OpenFile(Win32Path(source), GenericRead | (move ? DeleteAccess : 0),
            FileShare.Read, 0, OpenExisting, SequentialScan | OpenReparsePoint, 0);
        if (sourceHandle.IsInvalid)
        {
            throw FileError(Marshal.GetLastPInvokeError());
        }
        FileSnapshot sourceEntry = Snapshot(sourceHandle);
        // If the final component is a link, read the file it resolves to and
        // remove only the link entry after verifying both handles.
        using SafeFileHandle? resolvedHandle = sourceEntry.Attributes.HasFlag(FileAttributes.ReparsePoint)
            ? OpenFile(Win32Path(source), GenericRead, FileShare.Read | FileShare.Delete, 0, OpenExisting, SequentialScan, 0)
            : null;
        if (resolvedHandle?.IsInvalid == true)
        {
            throw FileError(Marshal.GetLastPInvokeError());
        }
        SafeFileHandle readHandle = resolvedHandle ?? sourceHandle;
        FileSnapshot snapshot = resolvedHandle is null ? sourceEntry : Snapshot(readHandle);
        original.Verify(sourceEntry, snapshot);
        // The user may have left a conflict prompt open. Check the original
        // displayed version while the source handle excludes writers, also on retry.
        if (item.MatchesShownFile is { } matches && !matches(source))
        {
            throw new IOException("原文件已变化或暂时无法读取，请重新打开后再操作。");
        }
        if (move && sourceEntry.Volume == task.OriginalDestination?.Volume)
        {
            token.ThrowIfCancellationRequested();
            VerifyOverwriteTarget(target, overwriteTarget);
            if (TryRename(sourceHandle, target, overwrite))
            {
                meter.Bytes += snapshot.Length;
                if (!overwrite) task.Receipts.Add(new(source, target, original, originalFolder));
                return true;
            }
        }
        using var input = new FileStream(readHandle, FileAccess.Read, BufferSize, isAsync: false);

        string part = target + "." + Guid.NewGuid().ToString("N")[..8] + PartSuffix;
        long copied = 0;
        bool partCreated = false;
        FileSnapshot destination = default;
        try
        {
            using (var output = new FileStream(part, FileMode.CreateNew, FileAccess.Write, FileShare.None, BufferSize,
                                               FileOptions.SequentialScan))
            {
                partCreated = true;
                try
                {
                    output.SetLength(snapshot.Length);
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
                if (copied != snapshot.Length || !snapshot.SameVersion(Snapshot(readHandle)))
                {
                    throw new IOException("未能完整读取原文件或原文件已变化，未替换目标文件。");
                }
                output.SetLength(copied);
                output.Flush(flushToDisk: true);
            }
            token.ThrowIfCancellationRequested();
            VerifyDestination(task);
            File.SetCreationTimeUtc(part, snapshot.CreationTimeUtc);
            File.SetLastWriteTimeUtc(part, snapshot.LastWriteTimeUtc);
            if (overwrite && TryReadPath(target) is FileSnapshot currentTarget && snapshot.SameFile(currentTarget))
            {
                TryDelete(part);
                meter.Bytes -= copied;
                return false;
            }
            destination = TryReadPath(part) ?? throw new IOException("无法核对写入的目标副本。");
            VerifyOverwriteTarget(target, overwriteTarget);
            if (!MoveFileEx(Win32Path(part), Win32Path(target), moveFlags))
            {
                throw FileError(Marshal.GetLastPInvokeError());
            }
        }
        catch
        {
            meter.Bytes -= copied;
            if (partCreated)
            {
                TryDelete(part);
            }
            throw;
        }

        if (move)
        {
            try
            {
                if (copied != snapshot.Length ||
                    TryReadPath(target) is not FileSnapshot saved || !destination.SameVersion(saved) || saved.Length != copied ||
                    !snapshot.SameVersion(Snapshot(readHandle)) ||
                    TryReadPath(source) is not FileSnapshot current || !snapshot.SameVersion(current) ||
                    TryReadPath(source, OpenReparsePoint) is not FileSnapshot entry || !sourceEntry.SameVersion(entry))
                {
                    throw new IOException("源文件身份、大小或修改时间已变化，或目标大小不一致。");
                }
                byte deleteFile = 1;
                if (!SetFileInformationByHandle(sourceHandle, FileDispositionInfo, in deleteFile, sizeof(byte)))
                {
                    throw FileError(Marshal.GetLastPInvokeError());
                }
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                throw new SourceRetainedException(ex);
            }
        }
        if (!overwrite && !(move && sourceEntry.Attributes.HasFlag(FileAttributes.ReparsePoint)))
            task.Receipts.Add(new(source, target, new SourceVersion(destination, destination), originalFolder));
        return true;
    }

    // Undo never asks to overwrite or picks another name. Reuse the exact same
    // handle checks and cross-volume copy/verify/delete path as an ordinary move.
    internal void RestoreMove(TransferReceipt receipt)
    {
        string folder = Path.GetDirectoryName(receipt.Source)!;
        var job = new TransferTask(0, TransferKind.Move, folder, 1, Array.Empty<string>())
        {
            OriginalDestination = receipt.OriginalFolder,
        };
        using var lifetime = job.Cancellation;
        var item = new TransferItem(receipt.Target) { Original = receipt.Written };
        if (File.Exists(receipt.Source) || Directory.Exists(receipt.Source) ||
            !TransferFile(job, item, receipt.Source, null, new Meter(), CancellationToken.None))
            throw new IOException("原位置已被占用，未覆盖文件。");
    }

    internal static bool Matches(string path, SourceVersion expected)
    {
        var actual = ReadSource(path);
        return expected.Entry.SameVersion(actual.Entry) && expected.Data.SameVersion(actual.Data);
    }

    internal static SourceVersion ReadSource(string source)
    {
        FileSnapshot entry = TryReadPath(source, OpenReparsePoint) ?? throw new FileNotFoundException("找不到原文件。");
        FileSnapshot data = entry.Attributes.HasFlag(FileAttributes.ReparsePoint)
            ? TryReadPath(source) ?? throw new FileNotFoundException("找不到链接指向的原文件。")
            : entry;
        return new SourceVersion(entry, data);
    }

    private static FileSnapshot ReadDestination(string path) =>
        TryReadPath(Path.TrimEndingDirectorySeparator(path), BackupSemantics) is FileSnapshot info &&
        info.Attributes.HasFlag(FileAttributes.Directory)
            ? info : throw new DirectoryNotFoundException("找不到原目标文件夹，请接回原盘或重新选择。");

    private static void VerifyDestination(TransferTask task)
    {
        // Folder write times change during the transfer. Check its volume and file ID.
        if (task.OriginalDestination is not FileSnapshot original || !original.SameFile(ReadDestination(task.Destination)))
        {
            throw new IOException("目标磁盘或文件夹已变化。请接回原盘或重新选择目标。");
        }
    }

    private static void VerifyOverwriteTarget(string target, FileSnapshot? expected)
    {
        if (expected is FileSnapshot original &&
            (TryReadPath(target, OpenReparsePoint) is not FileSnapshot current || !original.SameVersion(current)))
        {
            throw new IOException("目标文件在确认覆盖后发生变化，请重新处理。");
        }
    }

    private static string Win32Path(string path)
    {
        string full = Path.GetFullPath(path);
        if (full.Length < 248 || full.StartsWith(@"\\?\", StringComparison.Ordinal))
        {
            return full;
        }
        return full.StartsWith(@"\\", StringComparison.Ordinal) ? @"\\?\UNC\" + full[2..] : @"\\?\" + full;
    }

    private static bool PathsAreSameFile(string source, string target) =>
        TryReadPath(target) is FileSnapshot targetInfo &&
        TryReadPath(source) is FileSnapshot sourceInfo && sourceInfo.SameFile(targetInfo);

    private static FileSnapshot? TryReadPath(string path, uint flags = 0)
    {
        using SafeFileHandle handle = OpenFile(Win32Path(path), ReadAttributes, FileShare.ReadWrite | FileShare.Delete,
                                               0, OpenExisting, flags, 0);
        if (!handle.IsInvalid)
        {
            return Snapshot(handle);
        }
        int error = Marshal.GetLastPInvokeError();
        return error is FileNotFound or PathNotFound ? null : throw FileError(error);
    }

    private static FileSnapshot Snapshot(SafeFileHandle handle) =>
        GetFileInformationByHandle(handle, out FileSnapshot info) ? info : throw FileError(Marshal.GetLastPInvokeError());

    private static IOException FileError(int code) => new(new Win32Exception(code).Message,
                                                          unchecked((int)0x80070000) | code);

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
                    token.ThrowIfCancellationRequested();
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
            // The resolver uses request.CancellationToken to interrupt its wait or
            // dismiss its dialog. Keep the gate until the UI cleanup has completed.
            return await completion.Task.ConfigureAwait(false);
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
            {
                int cut = t.Length - Path.GetExtension(t).Length;
                if (t.EndsWith(".gz", StringComparison.OrdinalIgnoreCase) &&
                    Path.GetExtension(t[..cut]).ToLowerInvariant() is ".fit" or ".fits" or ".fts")
                    cut -= Path.GetExtension(t[..cut]).Length;
                return t.Insert(cut, "_" + n.ToString(CultureInfo.InvariantCulture));
            }).ToArray();
            if (!candidate.Any(c => File.Exists(c) || Directory.Exists(c)))
            {
                return candidate;
            }
        }
        throw new IOException("无法生成不冲突的文件名");
    }

    /// <summary>Drive-root hint used to choose the default drag-and-drop action.</summary>
    public static bool IsSameVolume(string a, string b)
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
