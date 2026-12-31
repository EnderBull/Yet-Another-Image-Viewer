// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Text;

namespace Yaiv.App.Interop;

// Use the same file list and preferred action as Explorer. No image decoding,
// temporary files or delayed providers that depend on the viewer staying open.
internal static partial class FileClipboard
{
    internal sealed record Selection(uint Sequence, bool Cut, string[] Paths);
    private const uint DropFiles = 15;
    private static readonly uint PreferredEffect = RegisterClipboardFormat("Preferred DropEffect");
    internal static bool HasFiles => IsClipboardFormatAvailable(DropFiles);

    private static nint AllocateFileList(string[] paths)
    {
        if (paths.Length == 0 || PreferredEffect == 0) throw new IOException();
        byte[] names = Encoding.Unicode.GetBytes(string.Join('\0', paths) + "\0\0");
        // DROPFILES contains a 20-byte header followed by double-NUL terminated names.
        return Allocate(checked(20 + names.Length), p =>
        {
            Marshal.WriteInt32(p, 20);
            Marshal.WriteInt32(p, 16, 1);
            Marshal.Copy(names, 0, p + 20, names.Length);
        });
    }

    public static uint Publish(nint owner, string[] paths, bool cut, uint expected)
    {
        nint list = 0, effect = 0;
        try
        {
            list = AllocateFileList(paths);
            effect = Allocate(4, p => Marshal.WriteInt32(p, cut ? 2 : 1));
            if (!OpenClipboard(owner)) throw new IOException();
            try
            {
                if (GetClipboardSequenceNumber() != expected || !EmptyClipboard()) throw new IOException();
                if (SetClipboardData(DropFiles, list) == 0) throw new IOException();
                list = 0; // Ownership transfers to Windows on successful SetClipboardData.
                if (SetClipboardData(PreferredEffect, effect) == 0)
                {
                    EmptyClipboard();
                    throw new IOException();
                }
                effect = 0;
                return GetClipboardSequenceNumber();
            }
            finally { CloseClipboard(); }
        }
        finally
        {
            if (list != 0) GlobalFree(list);
            if (effect != 0) GlobalFree(effect);
        }
    }

    private static nint Allocate(int size, Action<nint> fill)
    {
        nint handle = GlobalAlloc(0x42, (nuint)size); // GMEM_MOVEABLE | GMEM_ZEROINIT
        if (handle == 0) throw new OutOfMemoryException();
        try
        {
            nint p = GlobalLock(handle);
            if (p == 0) throw new IOException();
            try { fill(p); }
            finally { GlobalUnlock(handle); }
            return handle;
        }
        catch
        {
            GlobalFree(handle);
            throw;
        }
    }

    public static Selection? Read()
    {
        if (!OpenClipboard(0)) throw new IOException();
        try
        {
            nint list = GetClipboardData(DropFiles);
            if (list == 0) return null;
            uint count = DragQueryFile(list, uint.MaxValue, null, 0);
            if (count is 0 or > 100000) throw new InvalidDataException();
            var paths = new string[count];
            for (uint i = 0; i < count; i++)
            {
                uint length = DragQueryFile(list, i, null, 0);
                if (length is 0 or > 32767) throw new InvalidDataException();
                var name = new StringBuilder((int)length + 1);
                if (DragQueryFile(list, i, name, length + 1) != length) throw new InvalidDataException();
                paths[i] = name.ToString();
            }

            bool cut = false;
            nint effect = GetClipboardData(PreferredEffect);
            if (effect != 0 && GlobalSize(effect) >= 4)
            {
                nint p = GlobalLock(effect);
                if (p == 0) throw new IOException();
                try { cut = Marshal.ReadInt32(p) == 2; }
                finally { GlobalUnlock(effect); }
            }
            return new(GetClipboardSequenceNumber(), cut, paths);
        }
        finally { CloseClipboard(); }
    }

    public static void ClearCompletedCut(nint owner, uint sequence)
    {
        if (!OpenClipboard(owner)) return;
        try
        {
            if (GetClipboardSequenceNumber() == sequence) EmptyClipboard();
        }
        finally { CloseClipboard(); }
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern uint RegisterClipboardFormat(string name);
    [DllImport("user32.dll")] private static extern uint GetClipboardSequenceNumber();
    [DllImport("user32.dll")] private static extern bool IsClipboardFormatAvailable(uint format);
    [DllImport("user32.dll")] private static extern bool OpenClipboard(nint owner);
    [DllImport("user32.dll")] private static extern bool CloseClipboard();
    [DllImport("user32.dll")] private static extern bool EmptyClipboard();
    [DllImport("user32.dll")] private static extern nint SetClipboardData(uint format, nint data);
    [DllImport("user32.dll")] private static extern nint GetClipboardData(uint format);
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern uint DragQueryFile(nint list, uint index, StringBuilder? name, uint capacity);
    [DllImport("kernel32.dll")] private static extern nint GlobalAlloc(uint flags, nuint size);
    [DllImport("kernel32.dll")] private static extern nint GlobalFree(nint handle);
    [DllImport("kernel32.dll")] private static extern nint GlobalLock(nint handle);
    [DllImport("kernel32.dll")] private static extern bool GlobalUnlock(nint handle);
    [DllImport("kernel32.dll")] private static extern nuint GlobalSize(nint handle);
}
