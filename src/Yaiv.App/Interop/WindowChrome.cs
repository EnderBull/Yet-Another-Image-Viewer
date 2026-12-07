// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

/// <summary>Phase 4 (decision Q15): Win32 window frame follows the app theme (dark / light).</summary>
internal static partial class WindowChrome
{
    private const int DWMWA_USE_IMMERSIVE_DARK_MODE = 20;
    private const int SW_RESTORE = 9;

    [LibraryImport("user32.dll")]
    private static partial int IsIconic(nint hwnd);

    [LibraryImport("user32.dll")]
    private static partial int ShowWindow(nint hwnd, int command);

    [LibraryImport("user32.dll")]
    private static partial int SetForegroundWindow(nint hwnd);

    [LibraryImport("user32.dll")]
    internal static partial int AllowSetForegroundWindow(uint processId);

    public static void BringToForeground(nint hwnd)
    {
        if (IsIconic(hwnd) != 0)
        {
            ShowWindow(hwnd, SW_RESTORE);
        }
        SetForegroundWindow(hwnd);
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
