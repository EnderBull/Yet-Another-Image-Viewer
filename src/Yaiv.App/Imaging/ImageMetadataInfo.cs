// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using Yaiv.App.Interop;

namespace Yaiv.App.Imaging;

/// <summary>One labelled row of the info drawer.</summary>
internal readonly record struct InfoRow(string Label, string Value);

/// <summary>
/// Phase 4 (decision Q12): parsed result of <c>yaiv_read_image_metadata</c> ("key\tvalue" lines)
/// with the Chinese labels / value mappings used by the info drawer and the status bar.
/// Only keys that are present produce rows, so the drawer never shows empty placeholders.
/// </summary>
internal sealed class ImageMetadataInfo
{
    private readonly Dictionary<string, string> _values;

    private ImageMetadataInfo(Dictionary<string, string> values) => _values = values;

    public static ImageMetadataInfo Empty { get; } = new(new Dictionary<string, string>(StringComparer.Ordinal));

    public static ImageMetadataInfo Parse(string? text)
    {
        var values = new Dictionary<string, string>(StringComparer.Ordinal);
        if (!string.IsNullOrEmpty(text))
        {
            foreach (string line in text.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                int tab = line.IndexOf('\t');
                if (tab > 0 && tab < line.Length - 1)
                {
                    values[line[..tab]] = line[(tab + 1)..];
                }
            }
        }
        return new ImageMetadataInfo(values);
    }

    /// <summary>Reads and parses the metadata of <paramref name="path"/> (blocking: off the UI thread).</summary>
    public static ImageMetadataInfo Read(string path)
    {
        try
        {
            return Parse(NativeImage.ReadMetadataText(path));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return Empty;
        }
    }

    public string? this[string key] => _values.TryGetValue(key, out string? v) ? v : null;

    public bool IsRaw => _values.ContainsKey("raw");

    public bool IsFits => _values.Keys.Any(k => k.StartsWith("fits.", StringComparison.Ordinal)) ||
                          string.Equals(this["container"], "FITS", StringComparison.Ordinal);

    // ---- colour ----------------------------------------------------------------------

    /// <summary>
    /// Status-bar / drawer profile label: ICC description, else the signalled colour space,
    /// else null (the caller falls back to the managed PNG / JPEG ICC reader).
    /// </summary>
    public string? ProfileLabel
    {
        get
        {
            string? profile = this["color.profile"];
            if (!string.IsNullOrWhiteSpace(profile))
            {
                return ColorProfileReader.NormalizeProfileLabel(profile);
            }
            string? space = SpaceName(this["color.space"]);
            if (space is not null)
            {
                return space;
            }
            return _values.ContainsKey("color.icc") ? "内嵌 ICC" : null;
        }
    }

    public string? TransferName => this["color.transfer"] switch
    {
        null => null,
        "srgb" => "sRGB",
        "bt709" => "BT.709",
        "linear" => "线性",
        "pq" => "PQ (SMPTE ST 2084)",
        "hlg" => "HLG (ARIB STD-B67)",
        "dci" => "DCI Gamma 2.6",
        var g when g.StartsWith("gamma", StringComparison.Ordinal) => "Gamma " + g[5..],
        var other => other,
    };

    public static string? SpaceName(string? token) => token switch
    {
        null => null,
        "srgb" => "sRGB",
        "display-p3" => "Display P3",
        "dci-p3" => "DCI-P3",
        "bt2020" => "BT.2020",
        "adobe-rgb" => "Adobe RGB",
        "linear" => "线性 (天文数据)",
        "grey" => "灰度",
        "custom" => "自定义原色",
        "xyb" => "XYB",
        var other => other,
    };

    /// <summary>"16 位 / 通道", "32 位浮点 / 通道"; null when the container did not say.</summary>
    public string? BitDepthLabel
    {
        get
        {
            string? depth = this["color.bit_depth"];
            if (string.IsNullOrEmpty(depth))
            {
                return null;
            }
            bool isFloat = depth.EndsWith('f');
            string bits = isFloat ? depth[..^1] : depth;
            return isFloat ? $"{bits} 位浮点 / 通道" : $"{bits} 位 / 通道";
        }
    }

    /// <summary>HDR signalling found in the container: gain map, PQ or HLG (null = none).</summary>
    public string? HdrKind => this["hdr.kind"];

    public float IntensityTargetNits =>
        float.TryParse(this["hdr.intensity_nits"], NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : 0f;

    // ---- EXIF / FITS rows --------------------------------------------------------------

    public IReadOnlyList<InfoRow> ExifRows()
    {
        var rows = new List<InfoRow>();
        string? make = this["exif.make"];
        string? model = this["exif.model"];
        string? camera = model is null ? make
            : make is not null && !model.StartsWith(make, StringComparison.OrdinalIgnoreCase) ? $"{make} {model}"
            : model;
        Add(rows, "相机", camera);
        Add(rows, "镜头", this["exif.lens"]);
        Add(rows, "拍摄时间", this["exif.datetime"]);
        Add(rows, "快门速度", this["exif.exposure"]);
        Add(rows, "光圈", this["exif.fnumber"]);
        Add(rows, "ISO", this["exif.iso"]);
        string? focal = this["exif.focal"];
        string? focal35 = this["exif.focal35"];
        Add(rows, "焦距", focal is not null && focal35 is not null && focal35 != focal
            ? $"{focal}（等效 {focal35}）"
            : focal ?? (focal35 is null ? null : $"等效 {focal35}"));
        Add(rows, "曝光补偿", this["exif.bias"]);
        Add(rows, "曝光程序", this["exif.program"] switch
        {
            "manual" => "手动 (M)",
            "program" => "程序自动 (P)",
            "aperture" => "光圈优先 (A / Av)",
            "shutter" => "快门优先 (S / Tv)",
            "creative" => "创意程序",
            "action" => "运动程序",
            "portrait" => "人像模式",
            "landscape" => "风景模式",
            var v => v,
        });
        Add(rows, "测光模式", this["exif.metering"] switch
        {
            "average" => "平均测光",
            "center" => "中央重点",
            "spot" => "点测光",
            "multi-spot" => "多点测光",
            "pattern" => "矩阵 / 评价测光",
            "partial" => "局部测光",
            "other" => "其他",
            var v => v,
        });
        Add(rows, "白平衡", this["exif.wb"] switch
        {
            "auto" => "自动",
            "manual" => "手动",
            var v => v,
        });
        Add(rows, "闪光灯", this["exif.flash"] switch
        {
            "fired" => "已闪光",
            "off" => "未闪光",
            var v => v,
        });
        Add(rows, "GPS 位置", this["exif.gps"]);
        Add(rows, "海拔", this["exif.altitude"]);
        Add(rows, "软件", this["exif.software"]);
        return rows;
    }

    public IReadOnlyList<InfoRow> FitsRows()
    {
        var rows = new List<InfoRow>();
        Add(rows, "目标", this["fits.object"]);
        Add(rows, "望远镜", this["fits.telescope"]);
        Add(rows, "相机 / 仪器", this["fits.instrument"]);
        Add(rows, "曝光时间", this["fits.exposure"]);
        Add(rows, "滤镜", this["fits.filter"]);
        Add(rows, "增益", this["fits.gain"]);
        Add(rows, "偏置", this["fits.offset"]);
        Add(rows, "传感器温度", this["fits.ccd_temp"]);
        Add(rows, "设定温度", this["fits.set_temp"]);
        Add(rows, "观测时间", this["fits.date_obs"]);
        Add(rows, "拜耳阵列", this["fits.bayer"]);
        Add(rows, "数据类型", this["fits.bitpix"] switch
        {
            "8" => "8 位无符号整数",
            "16" => "16 位整数",
            "32" => "32 位整数",
            "64" => "64 位整数",
            "-32" => "32 位浮点",
            "-64" => "64 位浮点",
            var v => v,
        });
        Add(rows, "数据尺寸", this["fits.size"]);
        Add(rows, "像素合并", this["fits.binning"]);
        Add(rows, "焦距", this["fits.focal"]);
        Add(rows, "赤经 (RA)", this["fits.ra"]);
        Add(rows, "赤纬 (Dec)", this["fits.dec"]);
        return rows;
    }

    private static void Add(List<InfoRow> rows, string label, string? value)
    {
        if (!string.IsNullOrWhiteSpace(value))
        {
            rows.Add(new InfoRow(label, value));
        }
    }
}
