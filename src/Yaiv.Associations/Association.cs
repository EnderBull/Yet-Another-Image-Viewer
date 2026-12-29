// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.Win32;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;

namespace Yaiv.Associations;

internal sealed class Association
{
    private const string Registration = @"Software\YetAnotherImageViewer\Capabilities\FileAssociations";
    // Only image/document/comic extensions offered by the installer. A stale or
    // unrelated registry entry must not expand the scope of "Select all".
    private const string Common = "jpg jpeg png webp gif bmp tif tiff heic heif avif jfif";
    private const string Other = "apng jpe jif jfi dib ico cur jxr wdp hdp jxl hif " +
        "dng arw nef cr2 cr3 orf rw2 raf pef srw 3fr iiq rwl nrw fff gpr crw srf sr2 mrw x3f dcr kdc erf " +
        "fit fits fts fz xisf tga targa dds pcx qoi pbm pgm ppm pnm exr hdr jp2 j2k j2c jpc " +
        "svg svgz ai pdf eps emf wmf psd psb cbz cbr cb7 cbt";

    internal string Extension { get; }
    internal string ProgId { get; }
    internal string Name { get; }
    internal string Expected { get; }
    internal bool IsCommon { get; }
    internal bool IsDefault => IsYaiv(ProgId);
    internal string DisplayName => Name.Length == 0 || Same(ProgId, "Unknown") ? "待选择 / 未识别" : Name;

    private Association(string extension, string expected, bool common)
    {
        Extension = extension;
        Expected = expected;
        IsCommon = common;
        ProgId = Query(extension, 20); // ASSOCSTR_PROGID
        Name = Query(extension, 4);    // ASSOCSTR_FRIENDLYAPPNAME
    }

    internal static bool Same(string a, string b) => string.Equals(a, b, StringComparison.OrdinalIgnoreCase);
    internal static bool IsYaiv(string id) => Same(id, "Yaiv.Image") || Same(id, @"Applications\Yaiv.exe")
        || id.StartsWith("Yaiv.Image.", StringComparison.OrdinalIgnoreCase)
        || id.StartsWith("Yaiv.Comic.", StringComparison.OrdinalIgnoreCase);

    internal static Association[] ReadAll()
    {
        using var key = Registry.CurrentUser.OpenSubKey(Registration) ?? Registry.LocalMachine.OpenSubKey(Registration);
        if (key == null)
            throw new InvalidOperationException("未找到盯帧的格式登记。请先安装盯帧并勾选注册文件关联。");
        var common = new HashSet<string>(Common.Split(' '));
        var formats = new List<Association>();
        foreach (string suffix in (Common + " " + Other).Split(' '))
        {
            string extension = "." + suffix;
            if (key.GetValue(extension) is string expected && IsYaiv(expected))
                formats.Add(new Association(extension, expected, common.Contains(suffix)));
        }
        if (formats.Count == 0) throw new InvalidOperationException("没有找到盯帧已注册的格式。");
        return formats.ToArray();
    }

    internal void CheckBefore()
    {
        if (!Same(CurrentId(), ProgId) || !Same(Name, Query(Extension, 4)))
            throw new InvalidOperationException("当前默认应用已改变。请刷新后重新确认。");
        using var command = Registry.ClassesRoot.OpenSubKey(Expected + @"\shell\open\command");
        string line = command?.GetValue("") as string;
        string exe = line?.Split('"').ElementAtOrDefault(1);
        if (!Same(Path.GetFileName(exe), "Yaiv.exe") || !File.Exists(exe))
            throw new InvalidOperationException("未找到已安装的盯帧程序，请检查安装。");
    }

    internal string CurrentId() => Query(Extension, 20);
    internal bool IsApplied()
    {
        string id = CurrentId();
        return Same(id, Expected) || Same(id, "Yaiv.Image") || Same(id, @"Applications\Yaiv.exe");
    }

    private static string Query(string ext, uint kind)
    {
        uint size = 32768;
        var result = new StringBuilder((int)size);
        return AssocQueryString(0, kind, ext, null, result, ref size) == 0 ? result.ToString() : "";
    }

    [DllImport("shlwapi.dll", EntryPoint = "AssocQueryStringW", CharSet = CharSet.Unicode)]
    private static extern int AssocQueryString(uint flags, uint kind, string ext, string verb, StringBuilder result, ref uint size);
}

internal sealed class History : IDisposable
{
    internal static string DirectoryName => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "YetAnotherImageViewer", "AssociationHistory");
    private readonly StreamWriter _writer;

    internal History(Association[] plan)
    {
        Directory.CreateDirectory(DirectoryName);
        string file = Path.Combine(DirectoryName, $"关联-{DateTime.Now:yyyyMMdd-HHmmss-fff}.txt");
        _writer = new StreamWriter(new FileStream(file, FileMode.CreateNew, FileAccess.Write, FileShare.Read), new UTF8Encoding(true));
        try
        {
            _writer.WriteLine($"盯帧批量关联 · {DateTime.Now:yyyy-MM-dd HH:mm:ss}");
            _writer.WriteLine("以下为执行前的默认应用。需要恢复时，请在 Windows 设置 → 应用 → 默认应用中按后缀重新选择。");
            _writer.WriteLine("后缀\t原应用\t原标识\t盯帧登记");
            foreach (var row in plan)
                _writer.WriteLine($"{row.Extension}\t{row.DisplayName}\t{row.ProgId}\t{row.Expected}");
            _writer.WriteLine("\n执行过程");
            _writer.Flush();
            ((FileStream)_writer.BaseStream).Flush(true);
        }
        catch { _writer.Dispose(); throw; }
    }

    internal void Record(string message)
    {
        _writer.WriteLine($"{DateTime.Now:HH:mm:ss}  {message}");
        _writer.Flush();
    }
    public void Dispose() => _writer.Dispose();
}
