// SPDX-License-Identifier: GPL-3.0-or-later
using System.IO;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App;

// This list is private to a directory search until it is adopted by the viewer.
// Never mutate the current list or borrow any of its handles on the worker.
internal sealed class FolderPreview : IDisposable
{
    internal readonly record struct Search(string Start, string Directory, FolderBrowseMode Mode, int Direction,
        Interop.SortKey Sort, bool Descending, uint Width, uint Height, NativeDecodeFlags Flags);

    private readonly record struct Stamp(long Length, long Modified)
    {
        public static Stamp? Read(string path)
        {
            try
            {
                var file = new FileInfo(path);
                return file.Exists && (file.Attributes & FileAttributes.ReparsePoint) == 0
                    ? new Stamp(file.Length, file.LastWriteTimeUtc.Ticks) : null;
            }
            catch (Exception e) when (FolderTraversal.Unavailable(e)) { return null; }
        }
    }

    private readonly Stamp _stamp;
    private readonly DateTime _folderTime;
    private NativeImageList? _list;
    internal NativeImageList List => _list!;
    internal string Path { get; }
    internal NativeImage First { get; }
    internal string? AdjacentPath { get; }
    internal NativeImage? Adjacent { get; private set; }
    private Stamp? _adjacentStamp;

    private FolderPreview(NativeImageList list, string path, Stamp stamp, NativeImage image, int direction)
    {
        _list = list;
        Path = path;
        _stamp = stamp;
        First = image;
        _folderTime = Directory.GetLastWriteTimeUtc(list.Directory!);
        int next = list.CurrentIndex + direction;
        if (next >= 0 && next < list.Count) AdjacentPath = list.GetPath(next);
    }

    internal static FolderPreview? Find(Search search, bool speculative, CancellationToken token)
    {
        using var cancel = new DecodeCancellation();
        using var registration = token.Register(cancel.Cancel);
        int visited = 0;
        foreach (var folder in FolderTraversal.Candidates(search.Start, search.Directory, search.Mode, search.Direction, token))
        {
            // Explicit navigation can continue past a long run of empty directories.
            if (speculative && ++visited > 24) break;
            token.ThrowIfCancellationRequested();
            NativeImageList? list = new();
            try
            {
                list.SetSort(search.Sort, search.Descending);
                if (list.Open(folder) != NativeStatus.Ok || list.Count == 0) continue;
                int count = list.Count;
                for (int offset = 0; offset < count; offset++)
                {
                    token.ThrowIfCancellationRequested();
                    if (speculative && offset >= 2) return null;
                    int index = search.Direction > 0 ? offset : count - 1 - offset;
                    if (list.GetPath(index) is not string path || Stamp.Read(path) is not Stamp stamp) continue;
                    using var image = Decode(search, path, cancel);
                    if (image == null || !list.Select(index)) continue;
                    if (image.Retain() is not { } retained) continue;
                    FolderPreview result;
                    try { result = new FolderPreview(list, path, stamp, retained, search.Direction); }
                    catch { retained.Dispose(); throw; }
                    list = null;
                    return result;
                }
            }
            catch (Exception e) when (FolderTraversal.Unavailable(e)) { }
            finally { list?.Dispose(); }
        }
        return null;
    }

    private static NativeImage? Decode(Search search, string path, DecodeCancellation cancel)
    {
        int status = NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, search.Width, search.Height,
                                        cancel, out var image, preferEmbeddedPreview: true, decodeFlags: search.Flags);
        return status == NativeStatus.Ok ? image : null;
    }

    internal void WarmAdjacent(Search search, ulong remaining, CancellationToken token)
    {
        if (AdjacentPath is not string path || Stamp.Read(path) is not Stamp stamp) return;
        using var cancel = new DecodeCancellation();
        using var registration = token.Register(cancel.Cancel);
        token.ThrowIfCancellationRequested();
        using var image = Decode(search, path, cancel);
        if (image != null && image.Info.PixelsSize <= remaining && !token.IsCancellationRequested)
        {
            _adjacentStamp = stamp;
            Adjacent = image.Retain();
        }
    }

    internal bool IsCurrent()
    {
        try
        {
            if (Stamp.Read(Path) != _stamp || Directory.GetLastWriteTimeUtc(List.Directory!) != _folderTime) return false;
            return Adjacent == null || Stamp.Read(AdjacentPath!) == _adjacentStamp;
        }
        catch (Exception e) when (FolderTraversal.Unavailable(e)) { return false; }
    }

    internal void AdoptList() => _list = null;
    public void Dispose()
    {
        _list?.Dispose();
        First.Dispose();
        Adjacent?.Dispose();
    }
}
