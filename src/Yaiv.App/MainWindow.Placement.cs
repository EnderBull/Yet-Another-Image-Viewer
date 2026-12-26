// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Runtime.InteropServices;
using Microsoft.UI.Windowing;
using Windows.Graphics;
using WinRT.Interop;
using Yaiv.App.Interop;

namespace Yaiv.App;

internal sealed record SavedWindow(ulong Screen, int X, int Y, int Width, int Height,
                                   int WorkWidth, int WorkHeight, double Dpi, bool Maximized)
{
    internal RectInt32 Bounds(RectInt32 work, SizeInt32 min, double dpi)
    {
        static int Position(int offset, int oldFree, int free) =>
            oldFree <= 0 ? free / 2 : (int)Math.Round(free * Math.Clamp((double)offset / oldFree, 0, 1));
        double ratio = Dpi is >= 0.5 and <= 8 ? dpi / Dpi : 1;
        int w = (int)Math.Clamp(Math.Round(Width * ratio), min.Width, work.Width);
        int h = (int)Math.Clamp(Math.Round(Height * ratio), min.Height, work.Height);
        return new(work.X + Position(X, WorkWidth - Width, work.Width - w),
                   work.Y + Position(Y, WorkHeight - Height, work.Height - h), w, h);
    }
}

public sealed partial class MainWindow
{
    private SavedWindow? _lastWindow;

    // Only record normal windows. Never persist the borderless backing surface.
    private void TrackWindow()
    {
        if (_closing || _displayMode != 0 || AppWindow.Presenter is not OverlappedPresenter presenter) return;
        if (presenter.State == OverlappedPresenterState.Minimized) return;
        if (presenter.State == OverlappedPresenterState.Maximized)
        {
            if (_lastWindow != null) _lastWindow = _lastWindow with { Maximized = true };
            return;
        }
        var size = AppWindow.Size;
        var pos = AppWindow.Position;
        if (size.Width <= 0 || size.Height <= 0 || pos.X == -32000 ||
            DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest) is not { } area) return;
        var work = area.WorkArea;
        _lastWindow = new(area.DisplayId.Value, pos.X - work.X, pos.Y - work.Y, size.Width, size.Height,
                          work.Width, work.Height, WindowChrome.DpiScale(WindowNative.GetWindowHandle(this)), false);
    }

    private bool RestoreWindow()
    {
        if (!AppConfig.Browse.RememberWindow ||
            AppConfig.LastWindow is not { Width: > 0 and <= 100000, Height: > 0 and <= 100000,
                                         WorkWidth: > 0, WorkHeight: > 0 } saved) return false;
        var display = DisplayArea.Primary;
        if (display?.DisplayId.Value != saved.Screen)
        {
            try
            {
                display = DisplayArea.GetFromDisplayId(new Microsoft.UI.DisplayId { Value = saved.Screen }) ?? display;
            }
            catch (Exception ex) when (ex is ArgumentException or COMException or InvalidCastException)
            {
                // The stored display may have disconnected since the last run.
            }
        }
        if (display is null || display.WorkArea.Width <= 0 || display.WorkArea.Height <= 0) return false;
        var work = display.WorkArea;
        // Obtain the target monitor's scaling before applying the stored rectangle.
        if (DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Primary)?.DisplayId.Value != display.DisplayId.Value)
            AppWindow.Move(new PointInt32(work.X, work.Y));
        var rect = saved.Bounds(work, UpdateMinimumWindowSize(work), WindowChrome.DpiScale(WindowNative.GetWindowHandle(this)));
        AppWindow.MoveAndResize(saved.Maximized ? rect : Stagger(rect, work));
        TrackWindow();
        if (saved.Maximized && AppWindow.Presenter is OverlappedPresenter p) p.Maximize();
        return true;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct WindowRect { public int X, Y, Right, Bottom; }

    [DllImport("user32.dll", EntryPoint = "GetWindowRect")]
    private static extern bool ReadWindowRect(nint hwnd, out WindowRect bounds);

    private RectInt32 Stagger(RectInt32 target, RectInt32 work)
    {
        if (AppConfig.Browse.SingleInstance) return target;
        var occupied = new List<WindowRect>();
        foreach (var proc in Process.GetProcessesByName("Yaiv"))
        {
            using (proc)
            {
                try
                {
                    if (proc.Id != Environment.ProcessId && ReadWindowRect(proc.MainWindowHandle, out var rect))
                        occupied.Add(rect);
                }
                catch (Exception ex) when (ex is InvalidOperationException or System.ComponentModel.Win32Exception) { }
            }
        }
        int step = (int)Math.Round(32 * WindowChrome.DpiScale(WindowNative.GetWindowHandle(this)));
        for (int i = 0; i < occupied.Count && occupied.Any(r =>
            Math.Abs(r.X - target.X) < 10 && Math.Abs(r.Y - target.Y) < 10); i++)
        {
            target.X = target.X + target.Width + step <= work.X + work.Width ? target.X + step : work.X;
            target.Y = target.Y + target.Height + step <= work.Y + work.Height ? target.Y + step : work.Y;
        }
        return target;
    }
}
