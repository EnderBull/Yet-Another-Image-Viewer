// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.Win32;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.WindowsRuntime;

namespace Yaiv.App.Interop;

/// <summary>Single-photo printing from the settings and layout shown in the preview.</summary>
internal static class DesktopPhotoPrinter
{
    internal static bool PreferDesktopDialog()
    {
        // Avoid the transient WinRT popup on systems running without admin approval mode.
        // If policy cannot be read, let the result of the print task decide.
        try
        {
            return Registry.GetValue(
                @"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System",
                "EnableLUA", null) is 0;
        }
        catch (Exception ex) when (ex is UnauthorizedAccessException or IOException or System.Security.SecurityException)
        {
            return false;
        }
    }

    internal static async Task PrintAsync(string title, WriteableBitmap bitmap, PrinterSettings.Settings settings,
        bool fill, int percent)
    {
        // Only called after confirmation. Read XAML pixels on the UI thread and
        // keep the device context on one worker for the entire print job.
        int width = bitmap.PixelWidth, height = bitmap.PixelHeight;
        byte[] bgra = GC.AllocateUninitializedArray<byte>(checked(width * height * 4));
        using (var input = bitmap.PixelBuffer.AsStream())
        {
            input.Position = 0;
            input.ReadExactly(bgra);
        }
        await Task.Run(() =>
        {
            nint dc = PrinterSettings.CreateContext(settings.Printer, settings.Mode);
            try
            {
                var page = PrinterSettings.Page.Read(dc);
                if (page != settings.Page)
                    throw new InvalidOperationException("The printer's page geometry changed after preview.");
                var box = FitPage(width, height, page, fill, percent);
                FlattenOnWhite(bgra, !settings.Color);
                PrintPage(dc, title, bgra, width, height, box);
            }
            finally { PrinterSettings.DeleteDC(dc); }
        });
    }

    internal static byte Gray(byte b, byte g, byte r) => (byte)((29 * b + 150 * g + 77 * r) >> 8);

    // The input is premultiplied BGRA. A printer DIB ignores alpha.
    private static void FlattenOnWhite(byte[] pixels, bool grayscale)
    {
        for (int i = 0; i < pixels.Length; i += 4)
        {
            int white = 255 - pixels[i + 3];
            if (grayscale)
                pixels[i] = pixels[i + 1] = pixels[i + 2] = Gray(pixels[i], pixels[i + 1], pixels[i + 2]);
            if (white == 0) continue;
            for (int c = i; c < i + 3; c++)
                pixels[c] = (byte)Math.Min(255, pixels[c] + white);
            pixels[i + 3] = 255;
        }
    }

    // Shared by the XAML preview and GDI output. Both origins are at the
    // printable area's top left, so negative coordinates mean center cropping.
    internal static (int X, int Y, int Width, int Height) FitPage(
        int width, int height, PrinterSettings.Page page, bool fill, int percent)
    {
        int w = page.PrintableWidth, h = page.PrintableHeight;
        if (width <= 0 || height <= 0 || w <= 0 || h <= 0 || page.DpiX <= 0 || page.DpiY <= 0 || percent <= 0)
            throw new InvalidOperationException("Invalid printable area.");
        double x = (double)width * page.DpiX, y = (double)height * page.DpiY;
        double scale = fill ? Math.Max(w / x, h / y) : Math.Min(w / x, h / y) * percent / 100;
        int px = Math.Max(1, checked((int)Math.Round(scale * x)));
        int py = Math.Max(1, checked((int)Math.Round(scale * y)));
        return ((w - px) / 2, (h - py) / 2, px, py);
    }

    private static void PrintPage(nint dc, string title, byte[] pixels, int width, int height,
        (int X, int Y, int Width, int Height) box)
    {
        var doc = new DocInfo { Size = Marshal.SizeOf<DocInfo>(), Name = title };
        if (StartDocW(dc, ref doc) <= 0) throw new Win32Exception();
        try
        {
            if (StartPage(dc) <= 0) throw new Win32Exception();
            DrawPhoto(dc, pixels, width, height, box);
            if (EndPage(dc) <= 0 || EndDoc(dc) <= 0) throw new Win32Exception();
        }
        catch
        {
            AbortDoc(dc);
            throw;
        }
    }

    private static unsafe void DrawPhoto(nint dc, byte[] pixels, int width, int height,
        (int X, int Y, int Width, int Height) box)
    {
        var header = new BitmapHeader
        {
            Size = (uint)sizeof(BitmapHeader), Width = width, Height = -height, // top down, BI_RGB
            Planes = 1, BitCount = 32, ImageSize = (uint)pixels.Length
        };
        const int Halftone = 4;
        if (SetStretchBltMode(dc, Halftone) != 0) SetBrushOrgEx(dc, 0, 0, 0);
        const uint SrcCopy = 0x00CC0020;
        fixed (byte* data = pixels)
        {
            if (StretchDIBits(dc, box.X, box.Y, box.Width, box.Height, 0, 0, width, height,
                              data, ref header, 0, SrcCopy) <= 0)
                throw new Win32Exception();
        }
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct DocInfo
    {
        public int Size;
        public string Name;
        public nint Output, DataType;
        public uint Flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct BitmapHeader
    {
        public uint Size;
        public int Width, Height;
        public ushort Planes, BitCount;
        public uint Compression, ImageSize;
        public int XPelsPerMeter, YPelsPerMeter;
        public uint ColorsUsed, ColorsImportant;
    }

    [DllImport("gdi32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern int StartDocW(nint dc, ref DocInfo info);
    [DllImport("gdi32.dll", SetLastError = true)] private static extern int StartPage(nint dc);
    [DllImport("gdi32.dll", SetLastError = true)] private static extern int EndPage(nint dc);
    [DllImport("gdi32.dll", SetLastError = true)] private static extern int EndDoc(nint dc);
    [DllImport("gdi32.dll")] private static extern int AbortDoc(nint dc);
    [DllImport("gdi32.dll")] private static extern int SetStretchBltMode(nint dc, int mode);
    [DllImport("gdi32.dll")] private static extern bool SetBrushOrgEx(nint dc, int x, int y, nint previous);
    [DllImport("gdi32.dll", SetLastError = true)]
    private static extern unsafe int StretchDIBits(nint dc, int x, int y, int w, int h,
        int sx, int sy, int sw, int sh, byte* pixels, ref BitmapHeader header, uint usage, uint operation);
}
