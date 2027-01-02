// SPDX-License-Identifier: GPL-3.0-or-later
using System.Text;

namespace Yaiv.App.Interop;

/// <summary>
/// Naturally sorted image list of one folder plus the navigation state machine
/// (implemented in Yaiv.Core, exposed through the C ABI). The native object is
/// internally synchronised; Open() does blocking I/O and belongs on a worker thread.
/// </summary>
internal sealed unsafe class NativeImageList : IDisposable
{
    private nint _handle;

    public NativeImageList()
    {
        _handle = NativeMethods.ListCreate();
        if (_handle == nint.Zero)
        {
            throw new OutOfMemoryException("yaiv_list_create failed");
        }
    }

    public int Count => NativeMethods.ListCount(Handle);

    public int CurrentIndex => NativeMethods.ListCurrent(Handle);

    public string? CurrentPath => CurrentIndex >= 0 ? GetPath(CurrentIndex) : null;

    public string? Directory => NativeMethods.GetUtf8String(
        (byte* b, int s, out int r) => NativeMethods.ListGetDirectory(Handle, b, s, out r));

    private nint Handle => _handle != nint.Zero ? _handle : throw new ObjectDisposedException(nameof(NativeImageList));

    /// <summary>Raw <c>yaiv_list*</c> for other native calls (e.g. yaiv_cache_set_list). Valid until Dispose.</summary>
    internal nint DangerousHandle => Handle;

    /// <summary>Opens an image (selects it) or a folder (selects the first image). Returns a NativeStatus code.</summary>
    public int Open(string path) => NativeMethods.ListOpen(Handle, path);

    public int SetPaths(IReadOnlyList<string> paths)
    {
        var encoded = new byte[paths.Sum(path => Encoding.UTF8.GetByteCount(path) + 1)];
        int offset = 0;
        foreach (string path in paths)
        {
            offset += Encoding.UTF8.GetBytes(path, encoded.AsSpan(offset)) + 1;
        }
        fixed (byte* buffer = encoded)
        {
            return NativeMethods.ListSetPaths(Handle, buffer, encoded.Length);
        }
    }

    public void SetWrap(bool wrap) => NativeMethods.ListSetWrap(Handle, wrap ? 1 : 0);

    public NavResult Navigate(NavCommand command, out int index) => NativeMethods.ListNavigate(Handle, command, out index);

    public bool Select(int index) => NativeMethods.ListSelect(Handle, index) == NativeStatus.Ok;

    /// <summary>Phase 4: re-sorts in place; the current image stays selected (its index moves).</summary>
    public bool SetSort(SortKey key, bool descending) =>
        NativeMethods.ListSetSort(Handle, key, descending ? 1 : 0) == NativeStatus.Ok;

    public (SortKey Key, bool Descending) GetSort()
    {
        NativeMethods.ListGetSort(Handle, out SortKey key, out int descending);
        return (key, descending != 0);
    }

    /// <summary>Phase 4: removes one entry (deleted file). Returns the new current index, -1 when empty.</summary>
    public int Remove(int index)
    {
        int status = NativeMethods.ListRemove(Handle, index, out int current);
        return status == NativeStatus.Ok ? current : CurrentIndex;
    }

    /// <summary>Index of a path (case / separator insensitive), -1 when not listed.</summary>
    public int IndexOf(string path) => NativeMethods.ListIndexOf(Handle, path);

    /// <summary>
    /// Phase 6: size and modified time captured by the folder scan (no file system access,
    /// so thousands of SD card photos never cause a FileInfo I/O storm).
    /// </summary>
    public bool TryGetItemMeta(int index, out ulong size, out DateTime modifiedUtc)
    {
        modifiedUtc = default;
        if (NativeMethods.ListGetItemMeta(Handle, index, out size, out long ns) != NativeStatus.Ok)
        {
            return false;
        }
        modifiedUtc = DateTime.UnixEpoch.AddTicks(ns / 100);
        return true;
    }

    public string? GetPath(int index)
    {
        nint h = Handle;
        return NativeMethods.GetUtf8String((byte* b, int s, out int r) => NativeMethods.ListGetPath(h, index, b, s, out r));
    }

    public void Dispose()
    {
        nint h = Interlocked.Exchange(ref _handle, nint.Zero);
        if (h != nint.Zero)
        {
            NativeMethods.ListDestroy(h);
        }
    }
}
