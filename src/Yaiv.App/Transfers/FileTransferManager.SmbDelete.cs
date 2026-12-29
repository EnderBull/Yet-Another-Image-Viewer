// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
using Yaiv.App.Interop;

namespace Yaiv.App.Transfers;

internal sealed partial class FileTransferManager
{
    // A candidate only selects the UI path. Never infer permission to delete
    // from a failed recycle, a UNC prefix or the drive letter alone.
    internal static bool NetworkCandidate(string path)
    {
        if (!Path.IsPathFullyQualified(path)) return false;
        if (path.StartsWith(@"\\", StringComparison.Ordinal))
            return !path.StartsWith(@"\\.\", StringComparison.Ordinal) &&
                (!path.StartsWith(@"\\?\", StringComparison.Ordinal) ||
                 path.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase));
        try { return new DriveInfo(path[..3]).DriveType == DriveType.Network; }
        catch (Exception ex) when (ex is IOException or ArgumentException or UnauthorizedAccessException) { return false; }
    }

    [LibraryImport("kernel32.dll", SetLastError = true)]
    private static unsafe partial int GetFileInformationByHandleEx(SafeFileHandle handle, int kind, void* info, int size);

    [LibraryImport("kernel32.dll", EntryPoint = "GetFileAttributesW", SetLastError = true,
        StringMarshalling = StringMarshalling.Utf16)]
    private static partial uint ReadAttributesForCheck(string path);

    internal static bool CanDeleteSmb(uint protocol, uint flags, FileAttributes attributes, ulong id) =>
        protocol == 0x00020000 && (flags & 3) == 0 && id != 0 && // WNNC_NET_SMB, neither loopback nor offline
        (attributes & (FileAttributes.Directory | FileAttributes.ReparsePoint | FileAttributes.Offline |
            FileAttributes.ReadOnly | FileAttributes.System | FileAttributes.Device)) == 0;

    private static unsafe NativeFileVersion InspectSmb(SafeFileHandle handle)
    {
        if (handle.IsInvalid) throw FileError(Marshal.GetLastPInvokeError());
        var f = Snapshot(handle);
        ulong id = ((ulong)f.IndexHigh << 32) | f.IndexLow;
        const int FileRemoteProtocolInfo = 13, FileBasicInfo = 0;
        uint* remote = stackalloc uint[32];
        long* basic = stackalloc long[5];
        if (GetFileInformationByHandleEx(handle, FileRemoteProtocolInfo, remote, 128) == 0 ||
            !CanDeleteSmb(remote[1], remote[4], f.Attributes, id) ||
            GetFileInformationByHandleEx(handle, FileBasicInfo, basic, 40) == 0 || basic[3] == 0)
            throw new IOException("无法确认是可删除的 SMB 普通文件，已停止");
        return new(f.Volume, id, f.Length, (ulong)basic[0], (ulong)basic[2], (ulong)basic[3]);
    }

    internal static NativeFileVersion InspectSmbPath(string path)
    {
        if (!NetworkCandidate(path) || path[Path.GetPathRoot(path)!.Length..].Contains(':'))
            throw new IOException("不支持的位置或混合选择");
        using var handle = OpenFile(Win32Path(path), ReadAttributes, FileShare.ReadWrite | FileShare.Delete,
            0, OpenExisting, OpenReparsePoint, 0);
        return InspectSmb(handle);
    }

    internal static void DeleteSmbFile(string path, NativeFileVersion expected)
    {
        if (!NetworkCandidate(path)) throw new IOException("网络路径已变化");
        string full = Win32Path(path);
        // Check the exact handle that receives FileDispositionInfo. Deny writes,
        // renames and replacement from the final identity check until close.
        using (var handle = OpenFile(full, ReadAttributes | DeleteAccess, FileShare.Read, 0,
            OpenExisting, OpenReparsePoint, 0))
        {
            if (InspectSmb(handle) != expected) throw new IOException("文件已变化，请刷新后重新选择");
            byte remove = 1;
            if (!SetFileInformationByHandle(handle, FileDispositionInfo, in remove, sizeof(byte)))
                throw FileError(Marshal.GetLastPInvokeError());
        }
        if (ReadAttributesForCheck(full) != uint.MaxValue || Marshal.GetLastPInvokeError() != FileNotFound)
            throw new IOException("无法确认删除结果，请刷新并核对网络共享");
    }
}
