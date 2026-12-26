// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Text;

namespace Yaiv.App.Interop;

/// <summary>Outcome of a recycle / restore request.</summary>
internal enum RecycleOutcome
{
    Ok,
    NotFound,
    Unsupported,     // the location has no recycle bin (network / removable drive): nothing was deleted
    Cancelled,       // the user declined a shell prompt
    Failed,
    AlreadyExists,   // restore: a file with the original name exists again
}

internal readonly record struct RecycleResult(RecycleOutcome Outcome, string? Message = null)
{
    public bool Succeeded => Outcome == RecycleOutcome.Ok;
}

/// <summary>
/// Phase 4 (decision Q16): moves pictures to the real Windows Recycle Bin and restores
/// the most recent one.
/// <list type="bullet">
/// <item>Delete: <c>SHFileOperationW(FO_DELETE)</c> with <c>FOF_ALLOWUNDO</c> (recycle, never a
/// permanent delete), <c>FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI</c> (our own dialog
/// already asked) and <c>FOF_WANTNUKEWARNING</c>, so if Windows ever wanted to destroy the file
/// instead of recycling it the user gets the system warning. Drives without a recycle bin
/// (network, removable) are refused up front.</item>
/// <item>Restore: the per-user <c>$Recycle.Bin\&lt;SID&gt;\$I…</c> records are parsed to find the
/// newest entry deleted from the exact original path; the matching Shell item of the Recycle
/// Bin folder (<c>Shell.Application.NameSpace(10)</c>) is restored with the canonical
/// <c>undelete</c> verb (what Explorer's "Restore" does). If the verb is unavailable the
/// <c>$R…</c> file is moved back and its <c>$I…</c> record removed, exactly like Restore.</item>
/// </list>
/// Not unit-testable on Linux: Windows-only, static code review only.
/// </summary>
internal static partial class RecycleBin
{
    private const uint FO_DELETE = 0x0003;
    private const ushort FOF_SILENT = 0x0004;
    private const ushort FOF_NOCONFIRMATION = 0x0010;
    private const ushort FOF_ALLOWUNDO = 0x0040;
    private const ushort FOF_NOERRORUI = 0x0400;
    private const ushort FOF_WANTNUKEWARNING = 0x4000;

    private const int SHCNE_CREATE = 0x00000002;
    private const int SHCNE_UPDATEDIR = 0x00001000;
    private const uint SHCNF_PATHW = 0x0005;

    private const int ShellBitBucket = 10;  // ssfBITBUCKET

    // x64 layout (natural alignment); every field is blittable.
    [StructLayout(LayoutKind.Sequential)]
    private struct SHFILEOPSTRUCTW
    {
        public nint hwnd;
        public uint wFunc;
        public nint pFrom;
        public nint pTo;
        public ushort fFlags;
        public int fAnyOperationsAborted;
        public nint hNameMappings;
        public nint lpszProgressTitle;
    }

    [LibraryImport("shell32.dll", EntryPoint = "SHFileOperationW")]
    private static partial int SHFileOperation(ref SHFILEOPSTRUCTW operation);

    [LibraryImport("shell32.dll", EntryPoint = "SHChangeNotify", StringMarshalling = StringMarshalling.Utf16)]
    private static partial void SHChangeNotify(int eventId, uint flags, string? item1, nint item2);

    /// <summary>Moves <paramref name="path"/> to the Recycle Bin. Call on the UI thread (owner window for prompts).</summary>
    public static RecycleResult MoveToRecycleBin(string path, nint ownerWindow, bool strict = false)
    {
        string fullPath;
        try
        {
            fullPath = Path.GetFullPath(path);
        }
        catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return new RecycleResult(RecycleOutcome.Failed, ex.Message);
        }
        if (!File.Exists(fullPath))
        {
            return new RecycleResult(RecycleOutcome.NotFound);
        }
        if (!SupportsRecycleBin(fullPath))
        {
            return new RecycleResult(RecycleOutcome.Unsupported);
        }

        if (strict) return RecycleOnly(fullPath, ownerWindow);

        // pFrom must be double NUL terminated.
        nint from = Marshal.StringToHGlobalUni(fullPath + "\0");
        try
        {
            var op = new SHFILEOPSTRUCTW
            {
                hwnd = ownerWindow,
                wFunc = FO_DELETE,
                pFrom = from,
                fFlags = (ushort)(FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOF_WANTNUKEWARNING),
            };
            int result = SHFileOperation(ref op);
            if (op.fAnyOperationsAborted != 0)
            {
                return new RecycleResult(RecycleOutcome.Cancelled);
            }
            if (result != 0)
            {
                return new RecycleResult(RecycleOutcome.Failed, $"0x{result:X}");
            }
            return File.Exists(fullPath)
                ? new RecycleResult(RecycleOutcome.Failed, "文件仍在原位置")
                : new RecycleResult(RecycleOutcome.Ok);
        }
        finally
        {
            Marshal.FreeHGlobal(from);
        }
    }

    /// <summary>Fixed local volumes have a per-user Recycle Bin; network / removable / optical ones do not.</summary>
    public static bool SupportsRecycleBin(string fullPath)
    {
        try
        {
            string? root = Path.GetPathRoot(fullPath);
            if (string.IsNullOrEmpty(root) || root.StartsWith(@"\\", StringComparison.Ordinal))
            {
                return false;  // UNC share
            }
            return new DriveInfo(root).DriveType == DriveType.Fixed;
        }
        catch (Exception ex) when (ex is ArgumentException or IOException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    /// <summary>
    /// Restores the newest Recycle Bin entry that was deleted from <paramref name="originalPath"/>
    /// at or after <paramref name="deletedAfterUtc"/> (minus a small clock tolerance). Runs the
    /// Shell work on a dedicated STA thread.
    /// </summary>
    public static Task<RecycleResult> RestoreAsync(string originalPath, DateTime deletedAfterUtc, Func<string, bool>? matches = null)
    {
        var completion = new TaskCompletionSource<RecycleResult>(TaskCreationOptions.RunContinuationsAsynchronously);
        var thread = new Thread(() =>
        {
            try
            {
                completion.SetResult(Restore(originalPath, deletedAfterUtc, matches));
            }
            catch (Exception ex)
            {
                completion.SetResult(new RecycleResult(RecycleOutcome.Failed, ex.Message));
            }
        })
        {
            IsBackground = true,
            Name = "Yaiv recycle bin restore",
        };
        thread.SetApartmentState(ApartmentState.STA);
        thread.Start();
        return completion.Task;
    }

    private static RecycleResult Restore(string originalPath, DateTime deletedAfterUtc, Func<string, bool>? matches)
    {
        string fullPath = Path.GetFullPath(originalPath);
        if (File.Exists(fullPath))
        {
            return new RecycleResult(RecycleOutcome.AlreadyExists);
        }
        (string? infoFile, string? dataFile) = FindRecord(fullPath, deletedAfterUtc - TimeSpan.FromMinutes(2));
        if (infoFile is null || dataFile is null || !File.Exists(dataFile) || matches?.Invoke(dataFile) == false)
        {
            return new RecycleResult(RecycleOutcome.NotFound);
        }

        if (TryShellUndelete(dataFile))
        {
            for (int i = 0; i < 40 && !File.Exists(fullPath); i++)
            {
                Thread.Sleep(50);  // the shell restores asynchronously on some builds
            }
            if (File.Exists(fullPath))
            {
                return new RecycleResult(RecycleOutcome.Ok);
            }
        }

        // Fallback = what "Restore" does internally: move $R back, drop its $I record.
        try
        {
            if (!File.Exists(dataFile))
            {
                return File.Exists(fullPath) ? new RecycleResult(RecycleOutcome.Ok) : new RecycleResult(RecycleOutcome.NotFound);
            }
            string? directory = Path.GetDirectoryName(fullPath);
            if (!string.IsNullOrEmpty(directory))
            {
                Directory.CreateDirectory(directory);
            }
            File.Move(dataFile, fullPath, overwrite: false);
            try
            {
                File.Delete(infoFile);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                // An orphaned $I record is ignored by the Recycle Bin.
            }
            SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, fullPath, nint.Zero);
            SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, Path.GetDirectoryName(dataFile), nint.Zero);
            return new RecycleResult(RecycleOutcome.Ok);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return File.Exists(fullPath)
                ? new RecycleResult(RecycleOutcome.AlreadyExists)
                : new RecycleResult(RecycleOutcome.Failed, ex.Message);
        }
    }

    /// <summary>
    /// Scans <c>&lt;root&gt;\$Recycle.Bin\&lt;user SID&gt;\$I*</c> (version 1: fixed 260-char path,
    /// version 2: length-prefixed path) for the newest record of <paramref name="fullPath"/>.
    /// </summary>
    private static (string? InfoFile, string? DataFile) FindRecord(string fullPath, DateTime notBeforeUtc)
    {
        string? root = Path.GetPathRoot(fullPath);
        string? sid = WindowsIdentity.GetCurrent().User?.Value;
        if (string.IsNullOrEmpty(root) || string.IsNullOrEmpty(sid))
        {
            return (null, null);
        }
        string folder = Path.Combine(root, "$Recycle.Bin", sid);
        if (!Directory.Exists(folder))
        {
            return (null, null);
        }
        string? best = null;
        DateTime bestTime = DateTime.MinValue;
        var options = new EnumerationOptions { IgnoreInaccessible = true, AttributesToSkip = 0 };
        foreach (string info in Directory.EnumerateFiles(folder, "$I*", options))
        {
            if (!TryReadInfoRecord(info, out string? original, out DateTime deletedUtc) || original is null)
            {
                continue;
            }
            if (!string.Equals(original, fullPath, StringComparison.OrdinalIgnoreCase) || deletedUtc < notBeforeUtc)
            {
                continue;
            }
            if (deletedUtc >= bestTime)
            {
                best = info;
                bestTime = deletedUtc;
            }
        }
        if (best is null)
        {
            return (null, null);
        }
        string name = Path.GetFileName(best);
        string data = Path.Combine(folder, "$R" + name[2..]);
        return (best, data);
    }

    private static bool TryReadInfoRecord(string infoFile, out string? originalPath, out DateTime deletedUtc)
    {
        originalPath = null;
        deletedUtc = DateTime.MinValue;
        try
        {
            byte[] bytes = File.ReadAllBytes(infoFile);
            if (bytes.Length < 24)
            {
                return false;
            }
            long version = BitConverter.ToInt64(bytes, 0);
            long fileTime = BitConverter.ToInt64(bytes, 16);
            deletedUtc = fileTime > 0 ? DateTime.FromFileTimeUtc(fileTime) : DateTime.MinValue;
            if (version == 1 && bytes.Length >= 24 + 2)
            {
                int max = Math.Min(260 * 2, bytes.Length - 24);
                originalPath = Encoding.Unicode.GetString(bytes, 24, max).Split('\0')[0];
            }
            else if (version == 2 && bytes.Length >= 28)
            {
                int chars = BitConverter.ToInt32(bytes, 24);
                if (chars <= 0 || 28L + chars * 2L > bytes.Length)
                {
                    return false;
                }
                originalPath = Encoding.Unicode.GetString(bytes, 28, chars * 2).TrimEnd('\0');
            }
            return !string.IsNullOrEmpty(originalPath);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException)
        {
            return false;
        }
    }

    /// <summary>Invokes the canonical "undelete" verb on the Recycle Bin item backed by <paramref name="dataFile"/>.</summary>
    private static bool TryShellUndelete(string dataFile)
    {
        object? shell = null;
        try
        {
            Type? type = Type.GetTypeFromProgID("Shell.Application");
            if (type is null)
            {
                return false;
            }
            shell = Activator.CreateInstance(type);
            if (shell is null)
            {
                return false;
            }
            dynamic shellApp = shell;
            dynamic? bin = shellApp.NameSpace(ShellBitBucket);
            if (bin is null)
            {
                return false;
            }
            dynamic items = bin.Items();
            int count = items.Count;
            for (int i = 0; i < count; i++)
            {
                dynamic? item = items.Item(i);
                if (item is null)
                {
                    continue;
                }
                string? itemPath = item.Path as string;
                if (string.Equals(itemPath, dataFile, StringComparison.OrdinalIgnoreCase))
                {
                    item.InvokeVerb("undelete");
                    return true;
                }
            }
            return false;
        }
        catch (Exception ex) when (ex is COMException or InvalidCastException or
                                       Microsoft.CSharp.RuntimeBinder.RuntimeBinderException or
                                       NotSupportedException or MemberAccessException)
        {
            return false;
        }
        finally
        {
            if (shell is not null && Marshal.IsComObject(shell))
            {
                Marshal.ReleaseComObject(shell);
            }
        }
    }
}
