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

    private const nuint PresenterFrame = 2, GallerySurface = 3;
    private const uint WM_WINDOWPOSCHANGING = 0x0046;

    private static unsafe nint FrameCallback =>
        (nint)(delegate* unmanaged<nint, uint, nuint, nint, nuint, nuint, nint>)&BorderlessProc;

    [UnmanagedCallersOnly]
    private static nint BorderlessProc(nint hwnd, uint message, nuint wParam, nint lParam, nuint id, nuint data)
    {
        // SetPresenter can restore an intermediate window, even when the
        // gallery was maximized. Keep the monitor rectangle for the whole
        // synchronous change, including recalculation of the native frame.
        if (id == PresenterFrame && message == WM_WINDOWPOSCHANGING)
        {
            nint result = DefSubclassProc(hwnd, message, wParam, lParam);
            unsafe
            {
                var position = (WindowPosition*)lParam;
                position->X = _target.X;
                position->Y = _target.Y;
                position->Width = _target.Width;
                position->Height = _target.Height;
                position->Flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
            }
            return result;
        }

        // Keep native sizing (WS_THICKFRAME) but give the viewer the whole
        // proposed window rectangle, including the otherwise visible top strip.
        if (message == WM_NCCALCSIZE)
        {
            if (id != GallerySurface) return 0;
            var result = DefSubclassProc(hwnd, message, wParam, lParam);
            unsafe
            {
                var client = (ClientRect*)lParam;
                client->Right = client->Left + _target.Width;
                client->Bottom = client->Top + _target.Height;
            }
            return result;
        }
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

    [StructLayout(LayoutKind.Sequential)]
    private struct WindowPosition
    {
        public nint Window, InsertAfter;
        public int X, Y, Width, Height;
        public uint Flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ClientRect
    {
        public int Left, Top, Right, Bottom;
    }

    // Only valid while the corresponding synchronous subclass is installed.
    [ThreadStatic] private static Windows.Graphics.RectInt32 _target;

    internal static void ChangeGalleryPresenter(nint hwnd, AppWindow window, Windows.Graphics.RectInt32 target, bool entering)
    {
        var previous = _target;
        _target = target;
        bool pinned = SetWindowSubclass(hwnd, FrameCallback, PresenterFrame, 0) != 0;
        try
        {
            // Move before the presenter does its own style/layout work.
            // Otherwise the translated grid may be presented in the small
            // window while Windows is still calculating its frame.
            // A maximized window already covers the monitor's work area.
            // Moving it here would briefly expose the invisible resize margins.
            if (entering && pinned && window.Presenter is OverlappedPresenter { State: OverlappedPresenterState.Restored })
                SetWindowPos(hwnd, 0, target.X, target.Y, target.Width, target.Height,
                    SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER);
            window.SetPresenter(entering ? AppWindowPresenterKind.FullScreen : AppWindowPresenterKind.Default);
        }
        finally
        {
            if (pinned) RemoveWindowSubclass(hwnd, FrameCallback, PresenterFrame);
            _target = previous;
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Placement
    {
        public int Length, Flags, Show;
        public int MinX, MinY, MaxX, MaxY;
        public int Left, Top, Right, Bottom;
    }

    [LibraryImport("user32.dll")]
    private static partial int GetWindowPlacement(nint hwnd, ref Placement info);

    [LibraryImport("user32.dll")]
    private static partial int SetWindowPlacement(nint hwnd, ref Placement info);

    internal static Placement GetPlacement(nint hwnd)
    {
        Placement info = new() { Length = Marshal.SizeOf<Placement>() };
        return GetWindowPlacement(hwnd, ref info) != 0 ? info : default;
    }

    internal static void RestorePlacement(nint hwnd, Placement info)
    {
        if (info.Length == 0 || IsIconic(hwnd) != 0) return;
        SetWindowPlacement(hwnd, ref info);
        SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE);
    }

    // Enlarge the drawing surface for one layout pass without changing
    // the visible frame, monitor selection or the normal restore bounds.
    internal static void ReserveSurface(nint hwnd, int width, int height)
    {
        if (SetWindowSubclass(hwnd, FrameCallback, GallerySurface, 0) == 0) return;
        var previous = _target;
        _target = new(0, 0, width, height);
        try
        {
            SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE);
        }
        finally
        {
            RemoveWindowSubclass(hwnd, FrameCallback, GallerySurface);
            _target = previous;
        }
    }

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
