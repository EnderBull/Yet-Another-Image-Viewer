// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.Concurrent;
using System.IO.Compression;
using System.Runtime.InteropServices;
using SharpCompress.Archives;
using SharpCompress.Readers;
using Yaiv.App.Interop;

namespace Yaiv.App.Imaging;

// A private flat index allows the existing native list, filmstrip, and codecs
// to share a page. Archive names are never used as extraction paths.
internal sealed class ArchiveBook : IDisposable
{
    private const long MaxPage = 512L << 20, Budget = 1536L << 20;
    internal static readonly string[] Extensions = [".zip",".cbz",".7z",".cb7",".rar",".cbr",".tar",".cbt",".tgz",".tar.gz"];
    internal static bool Accepts(string path) => Extensions.Any(e => path.EndsWith(e, StringComparison.OrdinalIgnoreCase));
    private static readonly ConcurrentDictionary<string, ArchiveBook> Books = new(StringComparer.OrdinalIgnoreCase);
    private readonly Dictionary<string, Page> _pages = new(StringComparer.OrdinalIgnoreCase);
    private sealed class Page(IArchiveEntry entry, string name)
    {
        internal readonly IArchiveEntry Entry = entry;
        internal readonly string Name = name;
        internal readonly long Size = entry.Size;
        internal long Used;
    }
    private readonly object _gate = new();
    private long _bytes;
    private Stream? _input;
    private IArchive? _archive;
    private volatile bool _disposed;
    private volatile string? _current;
    private readonly object _indexGate = new();
    private bool _indexed;
    private bool _networkZip;
    private int _previousIndex = -1, _direction = 1;
    private int _prefetch;
    public string Folder { get; }
    public string Original { get; }
    public string First => _pages.Keys.First();
    public string Label(string path) => _pages.TryGetValue(path, out var page) ? page.Name : Path.GetFileName(Original);
    internal static ArchiveBook? For(string path) =>
        !Books.IsEmpty && Books.TryGetValue(Path.GetDirectoryName(path) ?? "", out var book) ? book : null;
    internal static bool Ready(string path) => For(path)?.Ensure(path) ?? true;
    internal static string? ExportFolder(string path) => Path.GetDirectoryName(For(path)?.Original ?? path);

    [DllImport("shlwapi.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern int StrCmpLogicalW(string left, string right);

    private ArchiveBook(string path)
    {
        Original = path;
        Folder = Directory.CreateTempSubdirectory("Yaiv-pages-").FullName;
    }

    public static ArchiveBook Open(string path, string? password, CancellationToken token)
    {
        var b = new ArchiveBook(path);
        try
        {
            b.Load(password, token);
            Books[b.Folder] = b;
            return b;
        }
        catch { b.Dispose(); throw; }
    }

    private void Load(string? password, CancellationToken token)
    {
        _input = File.Open(Original, FileMode.Open, FileAccess.Read, FileShare.Read);
        _networkZip = (Original.EndsWith(".zip", StringComparison.OrdinalIgnoreCase) ||
                       Original.EndsWith(".cbz", StringComparison.OrdinalIgnoreCase)) && IsNetwork(Original);
        if (_networkZip) _input = new ZipReadWindow(_input);
        if (Original.EndsWith(".tgz", StringComparison.OrdinalIgnoreCase) ||
            Original.EndsWith(".tar.gz", StringComparison.OrdinalIgnoreCase))
        {
            // A gzip TAR has no seekable page directory. Bound the temporary backing stream.
            using var gz = new GZipStream(_input, CompressionMode.Decompress);
            _input = new FileStream(Path.Combine(Folder,"book.tmp"), FileMode.CreateNew, FileAccess.ReadWrite,
                FileShare.None, 65536, FileOptions.DeleteOnClose);
            CopyBounded(gz, _input, Budget, token);
            _input.Position = 0;
        }
        _archive = ArchiveFactory.OpenArchive(_input, new ReaderOptions { Password = password, LeaveStreamOpen = true });
        var entries = new List<(string Name, IArchiveEntry Entry)>();
        int count = 0;
        long total = 0;
        foreach (var e in _archive.Entries)
        {
            token.ThrowIfCancellationRequested();
            if (++count > 50000) throw new InvalidDataException("压缩包条目过多");
            if (e.IsDirectory || e.LinkTarget != null || e.Key is not { Length: > 0 and <= 1024 } name) continue;
            name = name.Replace('\\','/');
            if (name.StartsWith('/') || name.Contains(':') || name.Split('/').Any(s => s is ".." or "." or "") ||
                name.StartsWith("__MACOSX/") || Path.GetFileName(name).StartsWith("._") || name.Any(char.IsControl) ||
                NativeMethods.IsSupportedPath(name) == 0) continue;
            if (e.IsSplitAfter || !e.IsComplete) throw new InvalidDataException("不支持分卷压缩包");
            if (e.Size <= 0 || e.Size > MaxPage || (total += e.Size) > (32L << 30))
                throw new InvalidDataException("图片展开大小超出安全限制");
            if (e.IsEncrypted && password == null) throw new PasswordRequired();
            entries.Add((name,e));
        }
        if (entries.Count == 0) throw new InvalidDataException("包内没有可查看的图片");
        entries.Sort((a,b) => StrCmpLogicalW(a.Name,b.Name));
        foreach (var (name,entry) in entries)
        {
            token.ThrowIfCancellationRequested();
            string leaf = Path.GetFileName(name);
            if (leaf.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0) continue;
            if (leaf.Length > 100) leaf = leaf[^100..];
            string file = Path.Combine(Folder, $"{_pages.Count+1:D5} · {leaf}");
            if (_pages.Count == 0)
            {
                using var stub = new FileStream(file, FileMode.CreateNew, FileAccess.Write, FileShare.Read);
            }
            _pages.Add(file, new Page(entry,name));
        }
        if (_pages.Count == 0) throw new InvalidDataException("压缩包内图片名称不可用");
        if (password != null && _pages.FirstOrDefault(kv => kv.Value.Entry.IsEncrypted).Key is string encrypted &&
            !Ensure(encrypted)) throw new InvalidDataException("密码不正确或不支持该加密方式");
    }

    private static bool IsNetwork(string path)
    {
        if (path.StartsWith(@"\\", StringComparison.Ordinal)) return true;
        try { return new DriveInfo(Path.GetPathRoot(Path.GetFullPath(path))!).DriveType == DriveType.Network; }
        catch (Exception ex) when (ex is IOException or ArgumentException or UnauthorizedAccessException) { return false; }
    }

    // A first preview only needs First. Build the remaining filesystem entries
    // on the existing list worker while the foreground decoder reads that page.
    internal bool CompleteIndex()
    {
        lock (_indexGate)
        {
            if (_indexed) return !_disposed;
            try
            {
                foreach (var (file, page) in _pages.Skip(1))
                {
                    if (_disposed) return false;
                    // A password check may already have materialised this page.
                    if (page.Used != 0) continue;
                    using var stub = new FileStream(file, FileMode.CreateNew, FileAccess.Write, FileShare.Read);
                }
                _indexed = true;
                return !_disposed;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { return false; }
        }
    }

    internal sealed class PasswordRequired : Exception { }

    private void CopyBounded(Stream source, Stream target, long limit, CancellationToken token, int? speculative = null, string? path = null)
    {
        var buffer = new byte[65536];
        while (true)
        {
            token.ThrowIfCancellationRequested();
            ObjectDisposedException.ThrowIf(_disposed, this);
            if (speculative.HasValue && speculative.Value != Volatile.Read(ref _prefetch) && path != _current)
                throw new OperationCanceledException();
            int read = source.Read(buffer);
            if (read == 0) return;
            if ((limit -= read) < 0) throw new InvalidDataException("解压大小超过限制");
            target.Write(buffer,0,read);
        }
    }

    private bool Ensure(string path, int? speculative = null)
    {
        lock (_gate)
        {
            if (_disposed || !_pages.TryGetValue(path, out var page)) return false;
            if (speculative.HasValue && speculative.Value != Volatile.Read(ref _prefetch)) return false;
            if (page.Used != 0) { page.Used = Environment.TickCount64 + 1; return true; }
            string part = Path.Combine(Folder, Guid.NewGuid().ToString("N") + ".part");
            try
            {
                if (_bytes + page.Size > Budget)
                {
                    foreach (var pair in _pages.Where(k => k.Value.Used != 0 && k.Key != _current)
                                               .OrderBy(k => k.Value.Used))
                    {
                        if (_bytes + page.Size <= Budget) break;
                        if (Environment.TickCount64 - pair.Value.Used < 2000) continue;
                        // Replace the directory entry rather than truncating through a link.
                        using (File.Create(part)) { }
                        File.Move(part, pair.Key, true);
                        pair.Value.Used = 0;
                        _bytes -= pair.Value.Size;
                    }
                    if (_bytes + page.Size > Budget) return false;
                }
                using (var input = page.Entry.OpenEntryStream())
                using (var output = new FileStream(part, FileMode.CreateNew, FileAccess.Write, FileShare.None))
                {
                    CopyBounded(input, output, page.Size, default, speculative, path);
                    if (output.Length != page.Size) return false;
                }
                File.Move(part,path,true);
                _bytes += page.Size;
                page.Used = Environment.TickCount64 + 1;
                return true;
            }
            catch (Exception) { return false; }
            finally { try { File.Delete(part); } catch (IOException) { } catch (UnauthorizedAccessException) { } }
        }
    }

    internal void Focus(string path) { _current = path; Interlocked.Increment(ref _prefetch); }
    internal void Prefetch(NativeImageList list, int index)
    {
        int version = Volatile.Read(ref _prefetch);
        if (_previousIndex >= 0 && _previousIndex != index)
            _direction = index > _previousIndex ? 1 : -1;
        _previousIndex = index;
        // Never retain the native list on the worker. Limit speculative data,
        // especially for very large scans on a remote share.
        long remaining = _networkZip ? 16L << 20 : 64L << 20;
        var paths = new List<string>();
        foreach (int step in _networkZip ? new[] { 1, 2, -1, 3 } : new[] { 1, -1, 2 })
        {
            int next = index + step * _direction;
            if (next < 0 || next >= list.Count || list.GetPath(next) is not string path ||
                !_pages.TryGetValue(path, out var page)) continue;
            if (page.Size > remaining) break;
            remaining -= page.Size;
            paths.Add(path);
        }
        _ = Task.Run(() =>
        {
            foreach (var path in paths)
            {
                if (_disposed || version != _prefetch) return;
                Ensure(path, version);
            }
        });
    }

    public void Dispose()
    {
        _disposed = true;
        Books.TryRemove(Folder, out _);
        lock (_indexGate)
        lock (_gate)
        {
            try { _archive?.Dispose(); } catch (Exception) { }
            _input?.Dispose();
            foreach (var path in _pages.Keys)
                try { File.Delete(path); } catch (Exception) { }
            try { Directory.Delete(Folder); } catch (Exception) { }
        }
    }
}
