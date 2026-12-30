// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Text;

namespace Yaiv.App.Interop;

/// <summary>One card of the thumbnail grid (Phase 6, decisions Q19 / Q21).</summary>
internal sealed class GalleryEntry
{
    public required int EntryIndex { get; init; }
    public required string PrimaryPath { get; init; }
    /// <summary>The JPEG of a RAW+JPG card, null otherwise.</summary>
    public string? CompanionPath { get; init; }
    /// <summary>File the thumbnail is decoded from (the JPEG of a pair: fastest, in-camera look).</summary>
    public required string ThumbnailPath { get; init; }
    public required string Badge { get; init; }
    public required int GroupIndex { get; init; }
    public required int PrimaryListIndex { get; init; }
    public int CompanionListIndex { get; init; } = -1;
    public ulong TotalSize { get; init; }
    public DateTime ModifiedUtc { get; init; }

    public string Name => Imaging.ArchiveBook.For(PrimaryPath)?.Label(PrimaryPath) ?? Path.GetFileName(PrimaryPath);

    public bool IsPair => CompanionPath is not null;

    /// <summary>Every file the card stands for (copy / move / delete / rename act on all of them).</summary>
    public IEnumerable<string> Files
    {
        get
        {
            yield return PrimaryPath;
            if (CompanionPath is not null)
            {
                yield return CompanionPath;
            }
        }
    }

    public bool Contains(string path) =>
        string.Equals(PrimaryPath, path, StringComparison.OrdinalIgnoreCase) ||
        (CompanionPath is not null && string.Equals(CompanionPath, path, StringComparison.OrdinalIgnoreCase));
}

/// <summary>A format group of the grid ("ARW (124)"), independently collapsible.</summary>
internal sealed class GalleryGroup
{
    public required int GroupIndex { get; init; }
    public required string Key { get; init; }
    public required int FirstEntry { get; init; }
    public required int Count { get; init; }
    public bool Collapsed { get; set; }
}

internal sealed record GallerySnapshot(IReadOnlyList<GalleryEntry> Entries, IReadOnlyList<GalleryGroup> Groups)
{
    public static GallerySnapshot Empty { get; } = new(Array.Empty<GalleryEntry>(), Array.Empty<GalleryGroup>());
}

/// <summary>
/// Phase 6 managed side of the gallery ABI: card model from a <see cref="NativeImageList"/>
/// (RAW+JPG pairs, format groups), format badges, the on-disk thumbnail cache and the
/// native folder picker. Windows-only UI helpers; statically written, verified on Windows.
/// </summary>
internal static unsafe class NativeGallery
{
    /// <summary>Builds the cards of the list (its current sort order). Blocking but fast: worker thread preferred.</summary>
    public static GallerySnapshot Build(NativeImageList list, bool combineRawJpg, bool groupByFormat,
                                        IReadOnlyCollection<string> collapsedGroups)
    {
        NativeGalleryFlags flags = (combineRawJpg ? NativeGalleryFlags.CombineRawJpg : NativeGalleryFlags.None) |
                                   (groupByFormat ? NativeGalleryFlags.GroupByFormat : NativeGalleryFlags.None);
        string? collapsed = collapsedGroups.Count > 0 ? string.Join(';', collapsedGroups) : null;
        int status = NativeMethods.GalleryBuild(list.DangerousHandle, flags, collapsed, out nint gallery);
        if (status != NativeStatus.Ok || gallery == nint.Zero)
        {
            return GallerySnapshot.Empty;
        }
        try
        {
            int count = NativeMethods.GalleryEntryCount(gallery);
            var raw = new NativeGalleryEntry[Math.Max(count, 0)];
            if (count > 0)
            {
                fixed (NativeGalleryEntry* p = raw)
                {
                    if (NativeMethods.GalleryGetEntries(gallery, 0, p, count, (uint)sizeof(NativeGalleryEntry)) != NativeStatus.Ok)
                    {
                        return GallerySnapshot.Empty;
                    }
                }
            }
            var paths = new string?[list.Count];
            string? PathAt(int index)
            {
                if (index < 0 || index >= paths.Length)
                {
                    return null;
                }
                return paths[index] ??= list.GetPath(index);
            }

            var entries = new List<GalleryEntry>(count);
            for (int i = 0; i < count; i++)
            {
                NativeGalleryEntry e = raw[i];
                string? primary = PathAt(e.PrimaryIndex);
                if (primary is null)
                {
                    continue;
                }
                string? companion = e.CompanionIndex >= 0 ? PathAt(e.CompanionIndex) : null;
                int entryIndex = i;
                string badge = NativeMethods.GetUtf8String(
                    (byte* b, int s, out int r) => NativeMethods.GalleryGetBadge(gallery, entryIndex, b, s, out r)) ?? "?";
                entries.Add(new GalleryEntry
                {
                    EntryIndex = entries.Count,
                    PrimaryPath = primary,
                    CompanionPath = companion,
                    ThumbnailPath = PathAt(e.ThumbnailIndex) ?? primary,
                    Badge = badge,
                    GroupIndex = e.GroupIndex,
                    PrimaryListIndex = e.PrimaryIndex,
                    CompanionListIndex = e.CompanionIndex,
                    TotalSize = e.TotalSize,
                    ModifiedUtc = DateTime.UnixEpoch.AddTicks(e.MtimeUtcNs / 100),
                });
            }

            int groupCount = NativeMethods.GalleryGroupCount(gallery);
            var groups = new List<GalleryGroup>(Math.Max(groupCount, 0));
            for (int g = 0; g < groupCount; g++)
            {
                if (NativeMethods.GalleryGetGroup(gallery, g, out NativeGalleryGroup group) != NativeStatus.Ok)
                {
                    continue;
                }
                int groupIndex = g;
                string key = NativeMethods.GetUtf8String(
                    (byte* b, int s, out int r) => NativeMethods.GalleryGetGroupKey(gallery, groupIndex, b, s, out r)) ?? "?";
                groups.Add(new GalleryGroup
                {
                    GroupIndex = g,
                    Key = key,
                    FirstEntry = group.FirstEntry,
                    Count = group.EntryCount,
                    Collapsed = group.Collapsed != 0,
                });
            }
            return new GallerySnapshot(entries, groups);
        }
        finally
        {
            NativeMethods.GalleryDestroy(gallery);
        }
    }

    public static string FormatBadge(string path)
    {
        try
        {
            return NativeMethods.GetUtf8String(
                (byte* b, int s, out int r) => NativeMethods.FormatBadge(path, b, s, out r)) ?? "?";
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            string ext = Path.GetExtension(path).TrimStart('.').ToUpperInvariant();
            return ext.Length > 0 ? ext : "FILE";
        }
    }

    /// <summary>SD cards / USB sticks / optical / network drives: memory-only thumbnails.</summary>
    public static bool IsRemovableDrive(string path)
    {
        try
        {
            return NativeMethods.IsRemovableDrive(path) != 0;
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return true;
        }
    }

    public static void ConfigureThumbnailCache(bool enabled, string? directory, ulong maxBytes, uint maxAgeDays)
    {
        try
        {
            NativeMethods.ThumbCacheConfigure(enabled ? 1 : 0, string.IsNullOrWhiteSpace(directory) ? null : directory,
                                              maxBytes, maxAgeDays);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
        }
    }

    public static string? ThumbnailCacheDirectory()
    {
        try
        {
            return NativeMethods.GetUtf8String((byte* b, int s, out int r) => NativeMethods.ThumbCacheGetDirectory(b, s, out r));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return null;
        }
    }

    /// <summary>Blocking (indexes the cache folder on first use): call off the UI thread.</summary>
    public static (ulong Bytes, uint Entries) ThumbnailCacheStats()
    {
        try
        {
            NativeMethods.ThumbCacheStats(out ulong bytes, out uint entries);
            return (bytes, entries);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return (0, 0);
        }
    }

    /// <summary>Blocking: call off the UI thread.</summary>
    public static bool ClearThumbnailCache()
    {
        try
        {
            return NativeMethods.ThumbCacheClear() == NativeStatus.Ok;
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return false;
        }
    }

    /// <summary>
    /// Native folder picker opened exactly at <paramref name="initialDirectory"/> (the last
    /// choice). UI thread. Returns null when cancelled or unavailable.
    /// </summary>
    public static string? PickFolder(nint ownerHwnd, string title, string? initialDirectory)
    {
        const int Capacity = 65536;  // the dialog cannot be replayed: one generous buffer
        byte[] buffer = new byte[Capacity];
        try
        {
            fixed (byte* p = buffer)
            {
                int status = NativeMethods.PickFolder(ownerHwnd, title, initialDirectory, p, Capacity, out _);
                return status == NativeStatus.Ok ? Marshal.PtrToStringUTF8((nint)p) : null;
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return null;
        }
    }

    /// <summary>Thumbnail decode (disk cache on fixed disks only). Worker threads only.</summary>
    public static int DecodeThumbnail(string path, uint maxEdge, bool useDiskCache, DecodeCancellation? cancellation,
                                      out NativeImage? image, bool probeDng = false)
    {
        image = null;
        int* flag = cancellation is null ? null : cancellation.FlagPointer;
        nint raw;
        int status = probeDng
            ? NativeMethods.ProbeDngThumbnail(path, maxEdge, useDiskCache ? 1 : 0, flag, out raw)
            : NativeMethods.DecodeThumbnail(path, maxEdge, useDiskCache ? 1 : 0, flag, out raw);
        if (status != NativeStatus.Ok || raw == nint.Zero)
        {
            return status == NativeStatus.Ok ? NativeStatus.Failed : status;
        }
        return NativeImage.Adopt(raw, out image);
    }
}

/// <summary>Input of one batch rename item (a card: primary + optional RAW+JPG companion).</summary>
internal sealed record RenameInput(string Path, string? CompanionPath, DateTime? ModifiedLocal, uint Width, uint Height);

/// <summary>
/// Phase 6 (decision Q21): native batch rename session. Created off the UI thread (reads
/// EXIF capture time / camera model and lists the folders once); planning a template is fast.
/// </summary>
internal sealed unsafe class NativeBatchRename : IDisposable
{
    private nint _handle;

    private NativeBatchRename(nint handle, int count)
    {
        _handle = handle;
        Count = count;
    }

    public int Count { get; }

    /// <summary>Blocking: call on a worker thread.</summary>
    public static int Create(IReadOnlyList<RenameInput> inputs, DecodeCancellation? cancellation, out NativeBatchRename? session)
    {
        session = null;
        var pinned = new List<GCHandle>(inputs.Count * 2);
        try
        {
            var items = new NativeRenameItem[inputs.Count];
            for (int i = 0; i < inputs.Count; i++)
            {
                RenameInput input = inputs[i];
                byte[] path = Utf8Z(input.Path);
                GCHandle pathHandle = GCHandle.Alloc(path, GCHandleType.Pinned);
                pinned.Add(pathHandle);
                byte* companion = null;
                if (input.CompanionPath is not null)
                {
                    GCHandle companionHandle = GCHandle.Alloc(Utf8Z(input.CompanionPath), GCHandleType.Pinned);
                    pinned.Add(companionHandle);
                    companion = (byte*)companionHandle.AddrOfPinnedObject();
                }
                items[i] = new NativeRenameItem
                {
                    StructSize = (uint)sizeof(NativeRenameItem),
                    Utf8Path = (byte*)pathHandle.AddrOfPinnedObject(),
                    Utf8CompanionPath = companion,
                    ModifiedLocalSeconds = input.ModifiedLocal is DateTime local
                        ? (long)(DateTime.SpecifyKind(local, DateTimeKind.Unspecified) - DateTime.UnixEpoch).TotalSeconds
                        : long.MinValue,
                    Width = input.Width,
                    Height = input.Height,
                };
            }
            fixed (NativeRenameItem* p = items)
            {
                int status = NativeMethods.BatchRenameCreate(p, items.Length, NativeMethods.RenameReadMetadata,
                                                             cancellation is null ? null : cancellation.FlagPointer,
                                                             out nint handle);
                if (status != NativeStatus.Ok || handle == nint.Zero)
                {
                    return status == NativeStatus.Ok ? NativeStatus.Failed : status;
                }
                session = new NativeBatchRename(handle, items.Length);
                return NativeStatus.Ok;
            }
        }
        finally
        {
            foreach (GCHandle h in pinned)
            {
                h.Free();
            }
        }
    }

    /// <summary>Plans a template. Returns the status (InvalidArg = syntax error at <paramref name="errorOffset"/>).</summary>
    public int Plan(string template, out int okCount, out int conflictCount, out int errorOffset) =>
        NativeMethods.BatchRenamePlan(Handle, template, out okCount, out conflictCount, out errorOffset);

    public NativeRenameStatus StatusAt(int index) =>
        NativeMethods.BatchRenameGetStatus(Handle, index, out NativeRenameStatus status) == NativeStatus.Ok
            ? status
            : NativeRenameStatus.InvalidName;

    public string NewName(int index, bool companion)
    {
        nint h = Handle;
        return NativeMethods.GetUtf8String(
            (byte* b, int s, out int r) => NativeMethods.BatchRenameGetNewName(h, index, companion ? 1 : 0, b, s, out r)) ?? string.Empty;
    }

    public string GetRecoveryMapping()
    {
        nint handle = Handle;
        int count = NativeMethods.BatchRenameUnrecoveredCount(handle);
        var mapping = new StringBuilder();
        for (int i = 0; i < count; i++)
        {
            string? current = NativeMethods.GetUtf8String((byte* b, int s, out int r) =>
                NativeMethods.BatchRenameUnrecoveredPath(handle, i, 0, b, s, out r));
            string? original = NativeMethods.GetUtf8String((byte* b, int s, out int r) =>
                NativeMethods.BatchRenameUnrecoveredPath(handle, i, 1, b, s, out r));
            mapping.AppendLine($"{current} → {original}");
        }
        return mapping.ToString();
    }

    /// <summary>Blocking (renames files): worker thread.</summary>
    public int Execute(out int renamedFiles) => NativeMethods.BatchRenameExecute(Handle, out renamedFiles);

    private nint Handle => _handle != nint.Zero ? _handle : throw new ObjectDisposedException(nameof(NativeBatchRename));

    public void Dispose()
    {
        nint h = Interlocked.Exchange(ref _handle, nint.Zero);
        if (h != nint.Zero)
        {
            NativeMethods.BatchRenameDestroy(h);
        }
    }

    private static byte[] Utf8Z(string text)
    {
        int n = Encoding.UTF8.GetByteCount(text);
        byte[] bytes = new byte[n + 1];
        Encoding.UTF8.GetBytes(text, 0, text.Length, bytes, 0);
        return bytes;
    }
}
