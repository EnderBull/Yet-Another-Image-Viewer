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
