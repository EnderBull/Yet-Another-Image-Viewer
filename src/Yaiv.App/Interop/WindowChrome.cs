// SPDX-License-Identifier: GPL-3.0-or-later
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.UI;
using Microsoft.UI.Windowing;
using Windows.UI;

namespace Yaiv.App.Interop;

/// <summary>Phase 4 (decision Q15): Win32 window frame follows the app theme (dark / light).</summary>
internal static partial class WindowChrome
{
    private const int DWMWA_USE_IMMERSIVE_DARK_MODE = 20;
    private const int SW_RESTORE = 9;
    private const int GWLP_HWNDPARENT = -8;

    [LibraryImport("user32.dll")]
    private static partial int IsIconic(nint hwnd);

    [LibraryImport("user32.dll")]
    private static partial int ShowWindow(nint hwnd, int command);

    [LibraryImport("user32.dll")]
    private static partial int SetForegroundWindow(nint hwnd);

    [LibraryImport("user32.dll")]
    internal static partial int AllowSetForegroundWindow(uint processId);

    [LibraryImport("user32.dll", EntryPoint = "SetWindowLongPtrW", SetLastError = true)]
    private static partial nint SetWindowLongPtr(nint hwnd, int index, nint value);

    [LibraryImport("user32.dll")]
    private static partial int EnableWindow(nint hwnd, int enable);

    [LibraryImport("user32.dll", EntryPoint = "IsWindowEnabled")]
    private static partial int IsWindowEnabledNative(nint hwnd);

    [LibraryImport("user32.dll")]
    private static partial uint GetDpiForWindow(nint hwnd);

    public static void SetOwner(nint hwnd, nint owner)
    {
        Marshal.SetLastPInvokeError(0);
        nint previousOwner = SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, owner);
        int error = Marshal.GetLastPInvokeError();
        if (previousOwner == 0 && error != 0)
        {
            throw new Win32Exception(error);
        }
    }

    public static void SetEnabled(nint hwnd, bool enabled) => EnableWindow(hwnd, enabled ? 1 : 0);

    public static bool IsWindowEnabled(nint hwnd) => IsWindowEnabledNative(hwnd) != 0;

    public static double DpiScale(nint hwnd)
    {
        uint dpi = GetDpiForWindow(hwnd);
        return dpi == 0 ? 1.0 : dpi / 96.0;
    }

    public static void BringToForeground(nint hwnd)
    {
        if (IsIconic(hwnd) != 0)
        {
            ShowWindow(hwnd, SW_RESTORE);
        }
        SetForegroundWindow(hwnd);
    }

    public static void ApplyCaptionButtonColors(AppWindowTitleBar titleBar, bool dark)
    {
        Color foreground = dark ? Colors.White : Colors.Black;
        titleBar.ButtonBackgroundColor = Colors.Transparent;
        titleBar.ButtonInactiveBackgroundColor = Colors.Transparent;
        titleBar.ButtonForegroundColor = foreground;
        titleBar.ButtonHoverForegroundColor = foreground;
        titleBar.ButtonPressedForegroundColor = foreground;
        titleBar.ButtonInactiveForegroundColor = dark ? Color.FromArgb(0x80, 0xFF, 0xFF, 0xFF) : Color.FromArgb(0x80, 0, 0, 0);
        titleBar.ButtonHoverBackgroundColor = dark ? Color.FromArgb(0x18, 0xFF, 0xFF, 0xFF) : Color.FromArgb(0x12, 0, 0, 0);
        titleBar.ButtonPressedBackgroundColor = dark ? Color.FromArgb(0x10, 0xFF, 0xFF, 0xFF) : Color.FromArgb(0x0C, 0, 0, 0);
    }

    [LibraryImport("dwmapi.dll")]
    private static partial int DwmSetWindowAttribute(nint hwnd, int attribute, ref int value, int size);

    [LibraryImport("dwmapi.dll")]
    internal static partial int DwmFlush();

    // Per-window DWM policy only. Fullscreen changes must not animate the
    // intermediate overlapped window on the way back to the grid.
    internal static void SuppressTransitions(nint hwnd, bool suppress)
    {
        const int DWMWA_TRANSITIONS_FORCEDISABLED = 3;
        int flag = suppress ? 1 : 0;
        DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, ref flag, sizeof(int));
    }

    internal static bool Cloak(nint hwnd, bool hide)
    {
        const int DWMWA_CLOAK = 13;
        int flag = hide ? 1 : 0;
        return DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, ref flag, sizeof(int)) >= 0;
    }

    [LibraryImport("user32.dll", EntryPoint = "CreateWindowExW", StringMarshalling = StringMarshalling.Utf16)]
    private static partial nint CreateWindowEx(uint extended, string name, string title, uint style,
        int x, int y, int width, int height, nint owner, nint menu, nint instance, nint param);

    [LibraryImport("user32.dll")]
    internal static partial int DestroyWindow(nint hwnd);

    [StructLayout(LayoutKind.Sequential)]
    private struct ClientPoint { public int X, Y; }

    [LibraryImport("user32.dll")]
    private static partial int ClientToScreen(nint hwnd, ref ClientPoint point);

    internal static Windows.Graphics.PointInt32 ClientOrigin(nint hwnd)
    {
        ClientPoint point = default;
        ClientToScreen(hwnd, ref point);
        return new(point.X, point.Y);
    }

    [LibraryImport("user32.dll")]
    private static partial nint GetWindow(nint hwnd, uint command);

    [LibraryImport("user32.dll", EntryPoint = "GetWindowLongPtrW")]
    private static partial nint GetWindowLongPtr(nint hwnd, int index);

    // A window with an owner inherits its owner's DWM cloak, even when
    // explicitly uncloaked. This short-lived tool surface must stay independent.
    internal static nint CreateFrameWindow(Windows.Graphics.RectInt32 bounds)
    {
        const uint WS_POPUP = 0x80000000;
        const uint WS_EX_NOACTIVATE = 0x08000000, WS_EX_TOOLWINDOW = 0x80,
            WS_EX_TRANSPARENT = 0x20, WS_EX_NOREDIRECTIONBITMAP = 0x00200000;
        var hwnd = CreateWindowEx(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT |
            WS_EX_NOREDIRECTIONBITMAP, "Static", "", WS_POPUP,
            bounds.X, bounds.Y, bounds.Width, bounds.Height, 0, 0, 0, 0);
        if (hwnd != 0)
        {
            SuppressTransitions(hwnd, true);
            int corner = DWMWCP_DONOTROUND;
            DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, ref corner, sizeof(int));
        }
        return hwnd;
    }

    [LibraryImport("user32.dll")]
    private static partial nint GetForegroundWindow();

    private const int GWL_EXSTYLE = -20, WS_EX_TOPMOST = 8;

    // Only the foreground viewer can cover the taskbar. Don't acquire
    // ownership of a pre-existing topmost flag or activate a background app.
    internal static bool IsForeground(nint hwnd) => GetForegroundWindow() == hwnd && IsIconic(hwnd) == 0;

    internal static bool RaiseActiveFullscreen(nint hwnd) =>
        GetForegroundWindow() == hwnd && IsIconic(hwnd) == 0 &&
        (GetWindowLongPtr(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0 &&
        SetWindowPos(hwnd, -1, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE) != 0;

    internal static bool LowerFullscreen(nint hwnd) =>
        SetWindowPos(hwnd, -2, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE) != 0;

    internal static bool ShowFrameWindow(nint hwnd, nint viewer, bool fullscreen)
    {
        const uint SWP_SHOWWINDOW = 0x0040, GW_HWNDPREV = 3;
        // Keep the original stacking order with other applications.
        nint above = GetWindow(viewer, GW_HWNDPREV);
        uint flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW;
        // Until the fullscreen presenter takes over, the taskbar can
        // still cover the last strip of an otherwise complete photo.
        // Only raise the temporary surface of the active fullscreen viewer.
        if (fullscreen && GetForegroundWindow() == viewer) above = -1; // HWND_TOPMOST
        else if (above == hwnd) flags |= SWP_NOZORDER;
        else if (above != 0 && (GetWindowLongPtr(above, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) above = 0;
        return SetWindowPos(hwnd, above, 0, 0, 0, 0, flags) != 0;
    }

    private const int DWMWA_WINDOW_CORNER_PREFERENCE = 33;
    private const int DWMWA_BORDER_COLOR = 34;
    private const int DWMWA_COLOR_NONE = -2, DWMWA_COLOR_DEFAULT = -1;
    private const int DWMWCP_DONOTROUND = 1, DWMWCP_DEFAULT = 0;
    private const uint WM_NCCALCSIZE = 0x0083, WM_NCDESTROY = 0x0082;
    private const uint SWP_FRAMECHANGED = 0x20, SWP_NOACTIVATE = 0x10,
        SWP_NOZORDER = 4, SWP_NOMOVE = 2, SWP_NOSIZE = 1;

    [LibraryImport("comctl32.dll")]
    private static partial int SetWindowSubclass(nint hwnd, nint callback, nuint id, nuint data);

    [LibraryImport("comctl32.dll")]
    private static partial int RemoveWindowSubclass(nint hwnd, nint callback, nuint id);

    [LibraryImport("comctl32.dll")]
    private static partial nint DefSubclassProc(nint hwnd, uint message, nuint wParam, nint lParam);

    [LibraryImport("user32.dll")]
    private static partial int SetWindowPos(nint hwnd, nint after, int x, int y, int width, int height, uint flags);

    private static unsafe nint FrameCallback =>
        (nint)(delegate* unmanaged<nint, uint, nuint, nint, nuint, nuint, nint>)&BorderlessProc;

    // Switching presenters makes WinAppSDK restore the overlapped window
    // internally, even if our code never calls Restore. Ignore only that
    // transient shrink during the synchronous maximized/fullscreen exchange.
    [StructLayout(LayoutKind.Sequential)]
    private struct WindowPos
    {
        public nint Window, After;
        public int X, Y, Width, Height;
        public uint Flags;
    }

    private static unsafe nint GuardCallback =>
        (nint)(delegate* unmanaged<nint, uint, nuint, nint, nuint, nuint, nint>)&GuardMaximized;

    [UnmanagedCallersOnly]
    private static unsafe nint GuardMaximized(nint hwnd, uint message, nuint wParam, nint lParam, nuint id, nuint data)
    {
        const uint WM_WINDOWPOSCHANGING = 0x0046;
        // The old monitor-sized rectangle briefly acquires a resize border
        // before maximization. Keep its client area unchanged for that step.
        if (message == WM_NCCALCSIZE && lParam != 0)
        {
            int* rect = (int*)lParam;
            if (rect[2] - rect[0] == (int)(data >> 32) && rect[3] - rect[1] >= (int)(data & 0xffffffff))
                return 0;
        }
        nint result = DefSubclassProc(hwnd, message, wParam, lParam);
        if (message == WM_WINDOWPOSCHANGING && lParam != 0 && id == 2)
        {
            WindowPos* pos = (WindowPos*)lParam;
            if ((pos->Flags & SWP_NOSIZE) == 0 &&
                (pos->Width < (int)(data >> 32) || pos->Height < (int)(data & 0xffffffff)))
                pos->Flags |= SWP_NOMOVE | SWP_NOSIZE;
        }
        return result;
    }

    internal static void GuardSize(nint hwnd, int width, int height, bool maximized) =>
        SetWindowSubclass(hwnd, GuardCallback, maximized ? 2u : 3u, ((nuint)width << 32) | (uint)height);

    // The maximized HWND includes an invisible resize border above the
    // monitor. Move that border off the client before the presenter removes
    // the maximized style, or the old client jumps up by one frame thickness.
    internal static void AlignMaximizedClient(nint hwnd, Windows.Graphics.RectInt32 rect) =>
        SetWindowPos(hwnd, 0, rect.X, rect.Y, rect.Width, rect.Height,
            SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER);
    internal static void EndGuard(nint hwnd)
    {
        RemoveWindowSubclass(hwnd, GuardCallback, 2);
        RemoveWindowSubclass(hwnd, GuardCallback, 3);
    }

    // WINDOWPLACEMENT uses work-area coordinates. Round-trip them without
    // converting to screen coordinates (taskbars may be on the left or top).
    [StructLayout(LayoutKind.Sequential)]
    internal struct Placement
    {
        internal int Length, Flags, Show, MinX, MinY, MaxX, MaxY, Left, Top, Right, Bottom;
    }

    [LibraryImport("user32.dll")]
    private static partial int GetWindowPlacement(nint hwnd, ref Placement placement);
    [LibraryImport("user32.dll")]
    private static partial int SetWindowPlacement(nint hwnd, ref Placement placement);

    internal static Placement? ReadPlacement(nint hwnd)
    {
        Placement placement = new() { Length = Marshal.SizeOf<Placement>() };
        return GetWindowPlacement(hwnd, ref placement) != 0 ? placement : null;
    }

    internal static void RestoreMaximizedPlacement(nint hwnd, Placement saved)
    {
        saved.Show = 3; // SW_SHOWMAXIMIZED
        SetWindowPlacement(hwnd, ref saved);
    }

    [UnmanagedCallersOnly]
    private static nint BorderlessProc(nint hwnd, uint message, nuint wParam, nint lParam, nuint id, nuint data)
    {
        // Keep native sizing (WS_THICKFRAME) but give the viewer the whole
        // proposed window rectangle, including the otherwise visible top strip.
        if (message == WM_NCCALCSIZE) return 0;
        // WinUI owns every pixel. A separate GDI erase can briefly cover
        // the swap chain when the visible region grows.
        const uint WM_ERASEBKGND = 0x0014;
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, FrameCallback, id);
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }

    [LibraryImport("gdi32.dll")]
    private static partial nint CreateRectRgn(int left, int top, int right, int bottom);

    [LibraryImport("gdi32.dll")]
    private static partial int DeleteObject(nint obj);

    [LibraryImport("user32.dll")]
    private static partial int SetWindowRgn(nint hwnd, nint region, int redraw);

    internal static bool ClipFrame(nint hwnd, int x, int y, int width, int height)
    {
        nint region = CreateRectRgn(x, y, x + width, y + height);
        if (region == 0) return false;
        if (SetWindowRgn(hwnd, region, 0) != 0) return true; // Windows owns it now.
        DeleteObject(region);
        return false;
    }

    internal static void UnclipFrame(nint hwnd) => SetWindowRgn(hwnd, 0, 0);

    internal static void SetBorderless(nint hwnd, bool enabled)
    {
        if (enabled) SetWindowSubclass(hwnd, FrameCallback, 1, 0);
        else RemoveWindowSubclass(hwnd, FrameCallback, 1);
        int border = enabled ? DWMWA_COLOR_NONE : DWMWA_COLOR_DEFAULT;
        int corner = enabled ? DWMWCP_DONOTROUND : DWMWCP_DEFAULT;
        DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, ref border, sizeof(int));
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, ref corner, sizeof(int));
        SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE);
    }

    /// <summary>Dark / light immersive frame (border, system menu, snap layouts) for <paramref name="hwnd"/>.</summary>
    public static void SetImmersiveDarkMode(nint hwnd, bool dark)
    {
        if (hwnd == nint.Zero)
        {
            return;
        }
        int value = dark ? 1 : 0;
        try
        {
            DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, ref value, sizeof(int));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            // Pre-Windows 10 20H1 DWM: the caption keeps the system colours.
        }
    }
}
