// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.Win32.SafeHandles;
using System.ComponentModel;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.WindowsRuntime;
using System.Security.Principal;
using System.Text;
using Windows.Graphics;
using WinRT.Interop;

namespace Yaiv.App.Interop;

// Only Unavailable permits another UI. An unexpected exit must never trigger a retry.
internal enum PrintResult { Finished = 0, Unavailable = 20, Failed = 21 }

/// <summary>
/// Windows.PrintDialog can fail with E_ACCESSDENIED getting a print task from a
/// high-integrity window. Run just the original Windows preview at medium integrity,
/// in the same session, without changing the viewer or machine policy.
/// </summary>
internal static class PrintPreviewHost
{
    private const string Switch = "--yaiv-print-preview";
    private const int TokenIntegrityLevel = 25;
    private const string Medium = "S-1-16-8192";
    private const string High = "S-1-16-12288";
    private const int HeaderBytes = 4096;

    internal static Guid? RequestId { get; } =
        Environment.GetCommandLineArgs() is [_, Switch, var id] && Guid.TryParseExact(id, "N", out var guid)
        ? guid : null;

    private static string MapName(Guid id) => $@"Local\Yaiv.Print.{id:N}";

    internal static bool IsHighIntegrity()
    {
        using var identity = WindowsIdentity.GetCurrent(TokenAccessLevels.Query);
        return Integrity(identity.AccessToken) == High;
    }

    internal static async Task<PrintResult> ShowAsync(Window owner, string title, WriteableBitmap image)
    {
        var hwnd = WindowNative.GetWindowHandle(owner);
        var id = Guid.NewGuid();
        int bytes = checked(image.PixelWidth * image.PixelHeight * 4);
        // Share only the selected, already rotated BGRA frame. No file path, temporary
        // image, inherited handles or viewer state are passed to the child.
        using var memory = MemoryMappedFile.CreateNew(MapName(id), HeaderBytes + bytes);
        using (var output = memory.CreateViewStream(0, HeaderBytes + bytes, MemoryMappedFileAccess.Write))
        using (var writer = new BinaryWriter(output))
        using (var pixels = image.PixelBuffer.AsStream())
        {
            writer.Write(image.PixelWidth);
            writer.Write(image.PixelHeight);
            var app = owner.AppWindow;
            writer.Write(app.Position.X + app.Size.Width / 2);
            writer.Write(app.Position.Y + app.Size.Height / 2);
            writer.Write(title);
            output.Position = HeaderBytes;
            pixels.Position = 0;
            pixels.CopyTo(output);
        }

        SafeProcessHandle process;
        try { process = StartPreview(id); }
        catch (Win32Exception) { return PrintResult.Unavailable; }
        using (process)
        {
            WindowChrome.SetEnabled(hwnd, false);
            try
            {
                return await Task.Run(() =>
                {
                    if (WaitForSingleObject(process, uint.MaxValue) != 0 ||
                        !GetExitCodeProcess(process, out int code)) return PrintResult.Failed;
                    return (PrintResult)code;
                });
            }
            finally
            {
                WindowChrome.SetEnabled(hwnd, true);
                WindowChrome.BringToForeground(hwnd);
            }
        }
    }

    // Called only in the short-lived print process, on the WinUI thread.
    internal static async void Run(Guid id)
    {
        Window? anchor = null;
        var result = PrintResult.Unavailable;
        try
        {
            using var me = WindowsIdentity.GetCurrent(TokenAccessLevels.Query);
            if (Integrity(me.AccessToken) != Medium) return;
            using var memory = MemoryMappedFile.OpenExisting(MapName(id), MemoryMappedFileRights.Read);
            using var input = memory.CreateViewStream(0, 0, MemoryMappedFileAccess.Read);
            using var reader = new BinaryReader(input);
            int width = reader.ReadInt32(), height = reader.ReadInt32();
            int x = reader.ReadInt32(), y = reader.ReadInt32();
            if (width is < 1 or > 16384 || height is < 1 or > 16384) return;
            int bytes = checked(width * height * 4);
            if (bytes > 256 << 20 || input.Length < HeaderBytes + bytes) return;
            int length = reader.Read7BitEncodedInt();
            if (length < 0 || length > HeaderBytes - input.Position) return;
            string title = Encoding.UTF8.GetString(reader.ReadBytes(length));
            var bitmap = new WriteableBitmap(width, height);
            using (var output = bitmap.PixelBuffer.AsStream())
            {
                using var view = memory.CreateViewStream(HeaderBytes, bytes, MemoryMappedFileAccess.Read);
                view.CopyTo(output);
            }
            bitmap.Invalidate();

            // PrintManager needs an HWND on the correct monitor in the calling process.
            anchor = new Window();
            var app = anchor.AppWindow;
            app.IsShownInSwitchers = false;
            if (app.Presenter is OverlappedPresenter presenter)
                presenter.SetBorderAndTitleBar(false, false);
            app.MoveAndResize(new RectInt32(x, y, 1, 1));
            anchor.Activate();
            result = PrintResult.Failed;
            result = await MainWindow.ShowWindowsPrintAsync(WindowNative.GetWindowHandle(anchor), title, bitmap);
        }
        catch (Exception) { /* Return the status for the last completed stage to the viewer. */ }
        finally
        {
            Environment.ExitCode = (int)result;
            if (anchor != null) anchor.Close();
            else Application.Current.Exit();
        }
    }

    private static SafeProcessHandle StartPreview(Guid id)
    {
        string exe = Environment.ProcessPath ?? throw new InvalidOperationException();
        using var me = WindowsIdentity.GetCurrent(TokenAccessLevels.Query | TokenAccessLevels.Duplicate |
            TokenAccessLevels.AdjustDefault | TokenAccessLevels.AssignPrimary);
        const uint LuaToken = 4;
        if (!CreateRestrictedToken(me.AccessToken, LuaToken, 0, 0, 0, 0, 0, 0, out var limited))
            throw new Win32Exception();
        using (limited)
        {
            // With admin approval mode off, a restricted token can still have the
            // original high integrity label. Lower only our new token, never raise it.
            if (Integrity(limited) == High) SetMediumIntegrity(limited);
            if (Integrity(limited) != Medium) throw new Win32Exception(5);
            var start = new StartupInfo { Size = Marshal.SizeOf<StartupInfo>() };
            var args = new StringBuilder($"\"{exe}\" {Switch} {id:N}");
            if (!CreateProcessAsUserW(limited, exe, args, 0, 0, false, 0, 0, AppContext.BaseDirectory,
                                      ref start, out var info)) throw new Win32Exception();
            CloseHandle(info.Thread);
            WindowChrome.AllowSetForegroundWindow(info.ProcessId);
            return new SafeProcessHandle(info.Process, ownsHandle: true);
        }
    }

    private static unsafe string Integrity(SafeAccessTokenHandle token)
    {
        byte* info = stackalloc byte[128]; // TOKEN_MANDATORY_LABEL and its integrity SID
        if (!GetTokenInformation(token, TokenIntegrityLevel, (nint)info, 128, out _)) throw new Win32Exception();
        return new SecurityIdentifier(*(nint*)info).Value;
    }

    private static unsafe void SetMediumIntegrity(SafeAccessTokenHandle token)
    {
        var sid = new SecurityIdentifier(Medium);
        var data = new byte[sizeof(MandatoryLabel) + sid.BinaryLength];
        sid.GetBinaryForm(data, sizeof(MandatoryLabel));
        fixed (byte* buffer = data)
        {
            var label = (MandatoryLabel*)buffer;
            label->Sid = (nint)(buffer + sizeof(MandatoryLabel));
            label->Attributes = 0x20; // SE_GROUP_INTEGRITY
            if (!SetTokenInformation(token, TokenIntegrityLevel, (nint)buffer, data.Length))
                throw new Win32Exception();
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct MandatoryLabel { public nint Sid; public uint Attributes; }

    [StructLayout(LayoutKind.Sequential)]
    private struct StartupInfo
    {
        public int Size;
        public nint Reserved, Desktop, Title;
        public int X, Y, Width, Height, XChars, YChars, Fill, Flags;
        public short ShowWindow, ReservedSize;
        public nint ReservedBytes, StandardInput, StandardOutput, StandardError;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ProcessInfo { public nint Process, Thread; public uint ProcessId, ThreadId; }

    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool CreateRestrictedToken(SafeAccessTokenHandle source, uint flags,
        uint disableCount, nint disable, uint deleteCount, nint delete, uint restrictCount, nint restrict,
        out SafeAccessTokenHandle token);
    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool GetTokenInformation(SafeAccessTokenHandle token, int kind, nint data,
        int length, out int needed);
    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool SetTokenInformation(SafeAccessTokenHandle token, int kind, nint data, int length);
    [DllImport("advapi32.dll", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
    private static extern bool CreateProcessAsUserW(SafeAccessTokenHandle token, string exe, StringBuilder args,
        nint processAttributes, nint threadAttributes, bool inherit, uint flags, nint environment, string directory,
        ref StartupInfo startup, out ProcessInfo info);
    [DllImport("kernel32.dll")] private static extern bool CloseHandle(nint handle);
    [DllImport("kernel32.dll")] private static extern uint WaitForSingleObject(SafeProcessHandle process, uint ms);
    [DllImport("kernel32.dll")] private static extern bool GetExitCodeProcess(SafeProcessHandle process, out int code);
}
