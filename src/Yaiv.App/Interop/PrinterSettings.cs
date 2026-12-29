// SPDX-License-Identifier: GPL-3.0-or-later
using System.ComponentModel;
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

// Keep the driver's private DEVMODE bytes for this job only. Never set the
// system defaults. Only the preferences prompt needs the window's UI thread.
internal static class PrinterSettings
{
    internal sealed record Printer(string Name, string? Port);
    internal sealed record Paper(short Id, string Name);
    internal sealed record Settings(Printer Printer, byte[] Mode, Paper[] Papers, bool CanColor,
        bool CanRotate, bool Landscape, bool Color, short PaperId, short Copies, int CopyLimit, Page Page);

    internal readonly record struct Page(int Width, int Height, int Left, int Top,
        int PrintableWidth, int PrintableHeight, int DpiX, int DpiY)
    {
        internal static Page Read(nint dc)
        {
            int Cap(int index) => GetDeviceCaps(dc, index);
            int w = Cap(8), h = Cap(10), x = Cap(88), y = Cap(90);
            if (Math.Min(w, h) <= 0 || Math.Min(x, y) <= 0)
                throw new InvalidOperationException("Invalid printable area.");
            int left = Math.Max(0, Cap(112)), top = Math.Max(0, Cap(113));
            return new(Math.Max(Cap(110), w + left), Math.Max(Cap(111), h + top),
                       left, top, w, h, x, y);
        }
    }

    internal static Printer[] Installed()
    {
        const uint LocalAndConnected = 2 | 4;
        uint length = 0;
        GetDefaultPrinterW(null, ref length);
        var name = new System.Text.StringBuilder((int)length);
        string? preferred = length > 0 && GetDefaultPrinterW(name, ref length) ? name.ToString() : null;
        EnumPrintersW(LocalAndConnected, null, 5, 0, 0, out uint bytes, out _);
        if (bytes == 0) return [];
        nint buffer = Marshal.AllocHGlobal(checked((int)bytes));
        try
        {
            if (!EnumPrintersW(LocalAndConnected, null, 5, buffer, bytes, out _, out uint count))
                throw new Win32Exception();
            var result = new List<Printer>();
            for (int i = 0; i < count; i++)
            {
                var p = Marshal.PtrToStructure<PrinterInfo5>(buffer + i * Marshal.SizeOf<PrinterInfo5>());
                if (Marshal.PtrToStringUni(p.Name) is { Length: > 0 } printer)
                    result.Add(new(printer, Marshal.PtrToStringUni(p.Port)));
            }
            return result.OrderByDescending(p => p.Name.Equals(preferred, StringComparison.OrdinalIgnoreCase)).ToArray();
        }
        finally { Marshal.FreeHGlobal(buffer); }
    }

    internal static Settings Load(Printer printer) => Describe(printer, Properties(printer, null, 0)!);

    internal static Settings? Preferences(nint owner, Settings current)
    {
        byte[]? mode = Properties(current.Printer, current.Mode, owner);
        return mode == null ? null : Describe(current.Printer, mode);
    }

    internal static Settings Change(Settings current, short paper, bool landscape, bool color, short copies)
    {
        byte[] input = (byte[])current.Mode.Clone();
        ref var m = ref MemoryMarshal.AsRef<DevModePrefix>(input.AsSpan());
        if (current.CanRotate) m.Orientation = (short)(landscape ? 2 : 1);
        if (current.CanColor) m.Color = (short)(color ? 2 : 1);
        if (paper > 0 && paper != m.PaperSize)
        {
            m.Fields = (m.Fields | 2u) & ~(4u | 8u | 0x10000u); // replace custom dimensions and form name
            m.PaperSize = paper;
        }
        if ((m.Fields & 0x100) != 0) m.Copies = copies;
        byte[] validated = Properties(current.Printer, input, 0)!;
        var settings = Describe(current.Printer, validated, current);
        // Some color drivers (including Print to PDF) force dmColor back to
        // color. The rasterizer can still honor a grayscale request.
        return color ? settings : settings with { Color = false };
    }

    internal static nint CreateContext(Printer printer, byte[] mode)
    {
        nint dc = CreateDCW("WINSPOOL", printer.Name, null, mode);
        return dc != 0 ? dc : throw new Win32Exception();
    }

    private static byte[]? Properties(Printer printer, byte[]? input, nint owner)
    {
        if (!OpenPrinterW(printer.Name, out nint handle, 0)) throw new Win32Exception();
        try
        {
            int size = DocumentPropertiesW(0, handle, printer.Name, null, null, 0);
            if (size < Marshal.SizeOf<DevModePrefix>()) throw new Win32Exception();
            var output = new byte[size];
            const uint Output = 2, Prompt = 4, Input = 8;
            uint flags = Output | (input == null ? 0 : Input) | (owner == 0 ? 0 : Prompt);
            int result = DocumentPropertiesW(owner, handle, printer.Name, output, input, flags);
            if (result == 2 && owner != 0) return null;
            if (result != 1) throw new Win32Exception();
            return output;
        }
        finally { ClosePrinter(handle); }
    }

    private static Settings Describe(Printer printer, byte[] mode, Settings? previous = null)
    {
        var m = MemoryMarshal.Read<DevModePrefix>(mode);
        int Capability(ushort id) => DeviceCapabilitiesW(printer.Name, printer.Port, id, 0, mode);
        int limit = previous?.CopyLimit ?? ((m.Fields & 0x100) == 0 ? 1 : Math.Clamp(Capability(18), 1, 999));
        bool canColor = previous?.CanColor ?? ((m.Fields & 0x800) != 0 && Capability(32) == 1);
        var papers = previous?.Papers ?? ReadPapers(printer, mode, m.PaperSize);
        nint dc = CreateContext(printer, mode);
        try
        {
            return new(printer, mode, papers, canColor, (m.Fields & 1) != 0, m.Orientation == 2,
                canColor && m.Color == 2, m.PaperSize, (short)Math.Max(1, (int)m.Copies), limit, Page.Read(dc));
        }
        finally { DeleteDC(dc); }
    }

    private static Paper[] ReadPapers(Printer printer, byte[] mode, short current)
    {
        const ushort Ids = 2, Names = 16;
        int Read(ushort id, nint ptr) => DeviceCapabilitiesW(printer.Name, printer.Port, id, ptr, mode);
        int count = Read(Ids, 0);
        var papers = new List<Paper>();
        if (count is > 0 and <= 8192 && Read(Names, 0) == count)
        {
            const int NameChars = 64;
            nint data = Marshal.AllocHGlobal(count * (2 + NameChars * 2));
            try
            {
                nint names = data + count * 2;
                if (Read(Ids, data) == count && Read(Names, names) == count)
                {
                    for (int i = 0; i < count; i++)
                    {
                        short id = Marshal.ReadInt16(data, 2 * i);
                        string name = Marshal.PtrToStringUni(names + i * NameChars * 2, NameChars).Split('\0')[0].Trim();
                        if (name.Length > 0 && id > 0) papers.Add(new(id, name));
                    }
                }
            }
            finally { Marshal.FreeHGlobal(data); }
        }
        if (!papers.Any(p => p.Id == current)) papers.Insert(0, new(current, "驱动指定纸张"));
        return papers.ToArray();
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PrinterInfo5
    {
        public nint Name, Port;
        public uint Attributes, DeviceTimeout, RetryTimeout;
    }

    // Public prefix of DEVMODEW through dmColor.
    [StructLayout(LayoutKind.Sequential)]
    private unsafe struct DevModePrefix
    {
        public fixed ushort DeviceName[32];
        public ushort SpecVersion, DriverVersion, Size, DriverExtra;
        public uint Fields;
        public short Orientation, PaperSize, PaperLength, PaperWidth, Scale, Copies, DefaultSource, Quality, Color;
    }

    [DllImport("winspool.drv", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
    private static extern bool EnumPrintersW(uint flags, string? name, uint level, nint data, uint size,
        out uint needed, out uint count);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern bool GetDefaultPrinterW(System.Text.StringBuilder? name, ref uint length);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
    private static extern bool OpenPrinterW(string name, out nint handle, nint defaults);
    [DllImport("winspool.drv")] private static extern bool ClosePrinter(nint handle);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
    private static extern int DocumentPropertiesW(nint owner, nint printer, string name,
        [Out] byte[]? output, [In] byte[]? input, uint flags);
    [DllImport("winspool.drv", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern int DeviceCapabilitiesW(string name, string? port, ushort capability, nint data, byte[] mode);
    [DllImport("gdi32.dll", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
    private static extern nint CreateDCW(string driver, string device, string? output, byte[] mode);
    [DllImport("gdi32.dll")] private static extern int GetDeviceCaps(nint dc, int index);
    [DllImport("gdi32.dll")] internal static extern bool DeleteDC(nint dc);
}
