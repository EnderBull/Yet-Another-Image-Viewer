// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;

namespace Yaiv.App;

// Immutable file revision. Probing reads metadata only. The video bytes are
// materialized on explicit playback, never during scrolling or prefetch.
internal sealed record MotionSource(string PathName, long Size, long Modified, long Offset, long Length)
{
    private const int MiB = 1024 * 1024;
    private const int MaxClip = 128 * MiB;
    private static readonly SemaphoreSlim Readers = new(2);
    private static readonly SemaphoreSlim Writer = new(1);
    private static readonly Regex Identifier = new(
        @"[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}", RegexOptions.CultureInvariant);
    private static readonly Regex VivoId = new(
        """["]com\.android\.camera\.livephoto["]\s*:\s*["]([a-zA-Z0-9_-]{12,96})["]""",
        RegexOptions.CultureInvariant | RegexOptions.NonBacktracking);
    private static readonly Regex Lengths = new(
        """(?:MicroVideoOffset|MediaDataOffset|VideoLength|Item:Length)\s*(?:=\s*["']|>)\s*(\d{1,10})""",
        RegexOptions.CultureInvariant | RegexOptions.NonBacktracking);

    internal string Key => Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(
        $"v1|{PathName}|{Size}|{Modified}|{Offset}|{Length}")));
    internal bool Current()
    {
        var file = new FileInfo(PathName);
        return file.Exists && file.Length == Size && file.LastWriteTimeUtc.Ticks == Modified;
    }
    internal static bool Supported(string path) => Path.GetExtension(path).ToLowerInvariant()
        is ".jpg" or ".jpeg" or ".jpe" or ".heic" or ".heif" or ".avif";

    internal static async Task<MotionSource?> FindAsync(string path, CancellationToken token)
    {
        if (!Supported(path)) return null;
        await Readers.WaitAsync(token).ConfigureAwait(false);
        try { return await Task.Run(() => Find(path, token), token).ConfigureAwait(false); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
        { return null; }
        finally { Readers.Release(); }
    }

    private static FileStream Open(string path) => new(path, FileMode.Open, FileAccess.Read,
        FileShare.Read | FileShare.Delete, 4096, FileOptions.RandomAccess);
    private static byte[] Read(FileStream input, long pos, int length)
    {
        input.Position = pos;
        byte[] data = new byte[length];
        input.ReadExactly(data);
        return data;
    }

    private static MotionSource? Find(string path, CancellationToken token)
    {
        token.ThrowIfCancellationRequested();
        using var input = Open(path);
        long size = input.Length;
        if (size < 32) return null;
        var head = Read(input, 0, (int)Math.Min(size, 65536));
        var tail = size <= head.Length ? head : Read(input, size - 8192, 8192);
        bool jpeg = head.AsSpan().StartsWith(new byte[] { 255, 216 });
        bool heif = head.AsSpan(4, 4).SequenceEqual("ftyp"u8);
        if (!jpeg && !heif) return null;
        var seen = new HashSet<long>();
        MotionSource? Try(long start)
        {
            token.ThrowIfCancellationRequested();
            if (start < 16 || start > size - 32 || size - start > MaxClip || seen.Count >= 48 || !seen.Add(start))
                return null;
            return Inspect(input, start, null, token);
        }
        if (heif)
        {
            long pos = 0;
            for (int i = 0; i < 96 && Box(input, pos, size, out string type, out long next, out int skip); i++)
            {
                token.ThrowIfCancellationRequested();
                if (type == "mpvd" && Try(pos + skip) is { } mpvd && mpvd.Offset + mpvd.Length <= next) return mpvd;
                if (pos > 0 && type == "ftyp" && Try(pos) is { } appended) return appended;
                pos = next;
            }
        }
        bool marked = head.AsSpan().IndexOf("MotionPhoto"u8) >= 0 || head.AsSpan().IndexOf("MicroVideo"u8) >= 0 ||
                      head.AsSpan().IndexOf("MediaDataOffset"u8) >= 0 || head.AsSpan().IndexOf("VideoLength"u8) >= 0;
        if (marked)
        {
            foreach (Match m in Lengths.Matches(Encoding.Latin1.GetString(head)))
                if (long.TryParse(m.Groups[1].Value, out long n) && Try(size - n) is { } xmp) return xmp;
        }
        // Samsung SEF entries use little-endian offsets relative to the SEFH directory.
        int sef = tail.AsSpan().LastIndexOf("SEFH"u8);
        if (sef >= 0 && tail.AsSpan().EndsWith("SEFT"u8))
        {
            for (int j = sef + 12; j <= tail.Length - 20; j += 12)
            {
                if (BinaryPrimitives.ReadUInt16LittleEndian(tail.AsSpan(j + 2)) != 0x0a30) continue;
                long from = size - tail.Length + sef - BinaryPrimitives.ReadUInt32LittleEndian(tail.AsSpan(j + 4));
                if (Try(from + 24) is { } samsung) return samsung;
            }
        }
        // Legacy Huawei/Honor LIVE_ trailers, vendor padding and JPEG + MP4.
        // Never scan the full image on unmarked, ordinary photos.
        bool vendor = sef >= 0 || tail.AsSpan().IndexOf("LIVE_"u8) >= 0 ||
                      tail.AsSpan().IndexOf("MotionPhoto_Data"u8) >= 0 || tail.AsSpan().IndexOf("vivoMedia"u8) >= 0;
        bool endsJpeg = tail[^2] == 255 && tail[^1] == 217;
        if (marked || vendor || (jpeg && !endsJpeg && tail.AsSpan().IndexOf("moov"u8) >= 0))
        {
            for (long end = size; end > Math.Max(0, size - 32 * MiB); )
            {
                token.ThrowIfCancellationRequested();
                int length = (int)Math.Min(end, 256 * 1024);
                var block = Read(input, end - length, length);
                int cursor = length;
                while (cursor >= 4 && seen.Count < 48)
                {
                    int index = block.AsSpan(0, cursor).LastIndexOf("ftyp"u8);
                    if (index < 0) break;
                    long offset = end - length + index - 4;
                    if (Try(offset) is { } found && (marked || vendor ||
                        (offset >= 2 && Read(input, offset - 2, 2).AsSpan().SequenceEqual(new byte[]{255,217})))) return found;
                    cursor = index;
                }
                if (length <= 4 || seen.Count >= 48) break;
                end -= length - 3;
            }
        }
        // vivo Office Suite exports two files. Both carry the same livephoto
        // identifier in their camera trailers. A matching file name alone is insufficient.
        if (tail.AsSpan().IndexOf("com.android.camera.livephoto"u8) >= 0)
        {
            var id = VivoId.Match(Encoding.Latin1.GetString(tail));
            string sidecar = Path.ChangeExtension(path, ".mp4");
            if (!id.Success || !File.Exists(sidecar)) return null;
            token.ThrowIfCancellationRequested();
            using var mp4 = Open(sidecar);
            int bytes = (int)Math.Min(mp4.Length, 8192);
            var videoId = VivoId.Match(Encoding.Latin1.GetString(Read(mp4, mp4.Length - bytes, bytes)));
            return videoId.Success && videoId.Groups[1].Value == id.Groups[1].Value ? Inspect(mp4, 0, null, token) : null;
        }
        if (Path.GetExtension(path).Equals(".avif", StringComparison.OrdinalIgnoreCase)) return null;
        // Skip a network lookup for unrelated JPEG files on remote shares.
        bool apple = head.AsSpan().IndexOf("Apple"u8) >= 0;
        if (!apple && path.StartsWith(@"\\", StringComparison.Ordinal)) return null;
        string movie = Path.ChangeExtension(path, ".MOV");
        if (!File.Exists(movie)) return null;
        token.ThrowIfCancellationRequested();
        using var paired = Open(movie);
        return Inspect(paired, 0, head, token);
    }

    private static bool Box(FileStream f, long pos, long end, out string name, out long next, out int header)
    {
        next = 0; header = 8; name = "";
        if (pos < 0 || end - pos < 8) return false;
        Span<byte> b = stackalloc byte[8];
        f.Position = pos;
        f.ReadExactly(b);
        name = Encoding.ASCII.GetString(b[4..]);
        long size = BinaryPrimitives.ReadUInt32BigEndian(b);
        if (size == 1)
        {
            if (end - pos < 16) return false;
            f.ReadExactly(b);
            size = BinaryPrimitives.ReadInt64BigEndian(b);
            header = 16;
        }
        if (size < header || size > end - pos) return false;
        next = pos + size;
        return true;
    }

    private static MotionSource? Inspect(FileStream f, long start, byte[]? still, CancellationToken token)
    {
        long end = f.Length;
        if (end - start > MaxClip || !Box(f, start, end, out string kind, out long pos, out _) ||
            kind != "ftyp" || pos - start < 16) return null;
        bool media = false, video = false;
        for (int n = 0; n < 96 && Box(f, pos, end, out kind, out long next, out int header); n++)
        {
            token.ThrowIfCancellationRequested();
            if (kind == "mdat") media |= next - pos > header;
            else if (kind == "moov")
            {
                if (next - pos > 2 * MiB) return null;
                var meta = Read(f, pos, (int)(next - pos));
                if (meta.AsSpan().IndexOf("vide"u8) < 0 || meta.AsSpan().IndexOf("trak"u8) < 0) return null;
                if (still != null)
                {
                    int key = meta.AsSpan().IndexOf("com.apple.quicktime.content.identifier"u8);
                    if (key < 0 || meta.AsSpan().IndexOf("com.apple.quicktime.still-image-time"u8) < 0) return null;
                    var movieId = Identifier.Match(Encoding.Latin1.GetString(meta, key, meta.Length - key));
                    if (!movieId.Success) return null;
                    int apple = still.AsSpan().IndexOf("Apple iOS"u8);
                    int xmp = still.AsSpan().IndexOf("ContentIdentifier"u8);
                    int marker = xmp >= 0 ? xmp : apple;
                    if (marker >= 0)
                    {
                        var ids = Identifier.Matches(Encoding.Latin1.GetString(still, marker, Math.Min(8192, still.Length - marker)));
                        if (ids.Count > 0 && !ids.Any(id => string.Equals(id.Value, movieId.Value, StringComparison.OrdinalIgnoreCase))) return null;
                    }
                }
                video = true;
            }
            else if (kind is not ("free" or "skip" or "wide" or "uuid" or "moof" or "sidx" or "edts")) break;
            pos = next;
        }
        return media && video ? new(f.Name, end, File.GetLastWriteTimeUtc(f.Name).Ticks, start, pos - start) : null;
    }

    // One producer per process. Publish only closed, complete videos. Recent files and files locked by a player survive cache trimming.
    internal async Task<string> MaterializeAsync(string folder, bool bounce,
        Func<string, string, CancellationToken, Task<bool>>? render, CancellationToken token)
    {
        if (!Current()) throw new IOException("实况照片已变化");
        if (Offset == 0 && !bounce) return PathName;
        string original = !bounce || Offset == 0 ? PathName : await MaterializeAsync(folder, false, null, token);
        string target = Path.Combine(folder, Key + (bounce ? ".v3.bounce.mp4" : ".mp4"));
        await Writer.WaitAsync(token).ConfigureAwait(false);
        try
        {
            Directory.CreateDirectory(folder);
            using var writer = await LockAsync(target + ".lock", token);
            if (!Current()) throw new IOException("实况照片已变化");
            if (File.Exists(target) && new FileInfo(target).Length is > 0 and <= MaxClip)
            {
                File.SetLastWriteTimeUtc(target, DateTime.UtcNow);
                return target;
            }
            string part = Path.Combine(folder, $"{Guid.NewGuid():N}.part.mp4");
            try
            {
                if (bounce)
                {
                    if (render is null || !await render(original, part, token)) throw new IOException("视频生成失败");
                }
                else
                {
                    using var input = Open(PathName);
                    input.Position = Offset;
                    using var output = new FileStream(part, FileMode.CreateNew, FileAccess.Write, FileShare.None, 65536, true);
                    byte[] buffer = new byte[65536];
                    for (long remaining = Length; remaining > 0; )
                    {
                        int count = await input.ReadAsync(buffer.AsMemory(0, (int)Math.Min(remaining, buffer.Length)), token);
                        if (count <= 0) throw new EndOfStreamException();
                        await output.WriteAsync(buffer.AsMemory(0, count), token);
                        remaining -= count;
                    }
                }
                token.ThrowIfCancellationRequested();
                if (!Current() || new FileInfo(part).Length is <= 0 or > MaxClip) throw new IOException("实况视频不可用");
                File.Move(part, target, true);
            }
            finally { TryDelete(part); }
            Prune(folder, target, original);
            return target;
        }
        finally { Writer.Release(); }
    }

    private static async Task<FileStream> LockAsync(string path, CancellationToken token)
    {
        for (int i = 0; ; i++)
        {
            token.ThrowIfCancellationRequested();
            try { return new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None, 1, FileOptions.DeleteOnClose); }
            catch (IOException) when (i < 300) { await Task.Delay(100, token); }
        }
    }

    private static void TryDelete(string path)
    {
        try { File.Delete(path); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
    }

    private static void Prune(string folder, string target, string original)
    {
        try
        {
            long total = 0;
            var now = DateTime.UtcNow;
            foreach (var f in new DirectoryInfo(folder).EnumerateFiles("*.mp4").OrderByDescending(f => f.LastWriteTimeUtc))
            {
                if (!Regex.IsMatch(f.Name, @"^(?:[A-F0-9]{64}(?:(?:\.v[23])?\.bounce)?|[a-f0-9]{32}\.part)\.mp4$")) continue;
                total += f.Length;
                if (f.FullName == target || f.FullName == original || f.LastWriteTimeUtc > now.AddMinutes(-1)) continue;
                if (total > 512L * MiB || f.LastWriteTimeUtc < now.AddDays(-7) || f.Name.EndsWith(".part.mp4"))
                    TryDelete(f.FullName);
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
    }
}
