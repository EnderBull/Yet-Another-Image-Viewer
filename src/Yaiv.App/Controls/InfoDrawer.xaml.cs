// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Globalization;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;
using Windows.ApplicationModel.DataTransfer;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

/// <summary>Everything the info drawer shows about one picture (gathered off the UI thread).</summary>
internal sealed record InfoDrawerModel(
    string Path,
    string FormatLabel,
    uint SourceWidth,
    uint SourceHeight,
    NativeImageFlags Flags,
    float ContentPeakNits,
    long FileBytes,
    DateTime? ModifiedLocal,
    ImageMetadataInfo Metadata);

/// <summary>
/// Phase 4 (decision Q12): right drawer — RGB histogram, file info (copy path / reveal in
/// Explorer), colour profile + bit depth + HDR state, and EXIF or FITS header groups shown
/// only when present. Opening / closing slides it in from the right.
/// Windows-only UI: statically written, to be compiled and verified on Windows 11.
/// </summary>
public sealed partial class InfoDrawer : UserControl
{
    private static readonly TimeSpan AutoCollapseDelay = TimeSpan.FromSeconds(3);

    private readonly HistogramView _histogram = new();
    private readonly PanelMorphController _morph;
    private readonly DispatcherQueueTimer _autoHideTimer;
    private string? _path;
    private bool _pointerInside;

    public InfoDrawer()
    {
        InitializeComponent();
        HistogramHost.Child = _histogram;
        _morph = new PanelMorphController(PanelRoot, MorphBackdrop, ContentSurface, anchorRight: true,
                                          () => VisualChanged?.Invoke(this, EventArgs.Empty));
        _autoHideTimer = DispatcherQueue.CreateTimer();
        _autoHideTimer.Interval = AutoCollapseDelay;
        _autoHideTimer.IsRepeating = false;
        _autoHideTimer.Tick += (_, _) =>
        {
            if (IsOpen && !_pointerInside)
            {
                CloseRequested?.Invoke(this, EventArgs.Empty);
            }
        };

        PanelRoot.PointerEntered += (_, _) =>
        {
            _pointerInside = true;
            _autoHideTimer.Stop();
        };
        PanelRoot.PointerExited += (_, _) =>
        {
            _pointerInside = false;
            if (IsOpen)
            {
                RestartAutoHideTimer();
            }
        };
        Unloaded += (_, _) => _autoHideTimer.Stop();
        PanelRoot.IsHitTestVisible = false;
    }

    internal event EventHandler? CloseRequested;

    internal event EventHandler? VisualChanged;

    internal bool IsOpen => _morph.IsOpen;

    internal bool IsVisuallyActive => _morph.IsVisuallyActive;

    internal bool UseGpuBackdrop
    {
        get => _morph.UseGpuBackdrop;
        set => _morph.UseGpuBackdrop = value;
    }

    internal double FallbackOpacity
    {
        get => _morph.FallbackOpacity;
        set => _morph.FallbackOpacity = value;
    }

    internal double FallbackBrightness
    {
        get => _morph.FallbackBrightness;
        set => _morph.FallbackBrightness = value;
    }

    internal bool TryGetFrostedPanelIn(UIElement target, float scaleX, float scaleY, out NativeFrostedPanel panel) =>
        _morph.TryGetFrostedPanelIn(target, scaleX, scaleY, out panel);

    internal void SetOpen(bool open)
    {
        _morph.SetOpen(open);
        if (open)
        {
            if (!_pointerInside)
            {
                RestartAutoHideTimer();
            }
        }
        else
        {
            _autoHideTimer.Stop();
            _pointerInside = false;
        }
    }

    private void RestartAutoHideTimer()
    {
        _autoHideTimer.Stop();
        _autoHideTimer.Start();
    }

    /// <summary>Histogram of the picture on screen (null = computing / unavailable).</summary>
    internal void SetHistogram(HistogramData? data, string? placeholder = null) => _histogram.SetData(data, placeholder);

    internal void SetLuminance(NativeLuminanceStats? stats, string? qualifier = null)
    {
        static string Percent(double? value) => value?.ToString("0.0%", CultureInfo.CurrentCulture) ?? "—";
        LuminanceTitle.Text = qualifier is null ? "亮度统计" : $"亮度统计（{qualifier}）";
        LuminanceMax.Text = Percent(stats?.Maximum);
        LuminanceMin.Text = Percent(stats?.Minimum);
        LuminanceMean.Text = Percent(stats?.Mean);
        LuminanceDeviation.Text = Percent(stats?.Deviation);
    }

    internal void ShowEmpty(string message)
    {
        _path = null;
        SectionsPanel.Children.Clear();
        _histogram.SetData(null, message);
    }

    internal void ShowModel(InfoDrawerModel m)
    {
        var archive = ArchiveBook.For(m.Path);
        _path = archive?.Original ?? m.Path;
        SectionsPanel.Children.Clear();

        // ---- file
        var file = new List<InfoRow>
        {
            new("文件名", archive?.Label(m.Path) ?? System.IO.Path.GetFileName(m.Path)),
            new("格式", m.FormatLabel),
        };
        if (m.SourceWidth > 0 && m.SourceHeight > 0)
        {
            double mp = m.SourceWidth * (double)m.SourceHeight / 1_000_000.0;
            file.Add(new("分辨率", string.Create(CultureInfo.InvariantCulture,
                $"{m.SourceWidth} × {m.SourceHeight}（{mp:0.0} 百万像素）")));
        }
        if (m.FileBytes >= 0)
        {
            file.Add(new("文件大小", FormatBytes(m.FileBytes)));
        }
        if (archive == null && m.ModifiedLocal is DateTime modified)
        {
            file.Add(new("修改时间", modified.ToString("yyyy-MM-dd HH:mm:ss", CultureInfo.InvariantCulture)));
        }
        file.Add(new(archive == null ? "路径" : "压缩包", _path));
        StackPanel fileSection = AddSection("文件", file);
        fileSection.Children.Add(CreateFileButtons());

        // ---- colour & HDR
        ImageMetadataInfo md = m.Metadata;
        var color = new List<InfoRow>();
        bool isFits = (m.Flags & NativeImageFlags.Fits) != 0 || md.IsFits;
        string profile = md.ProfileLabel ?? (isFits ? "线性 (天文数据)" : "sRGB（未嵌入配置文件）");
        color.Add(new("色彩配置", profile));
        if (md.TransferName is { } transfer)
        {
            color.Add(new("传输特性", transfer));
        }
        string depth = md.BitDepthLabel ?? ((m.Flags & NativeImageFlags.HighBitDepth) != 0 ? "高位深（> 8 位 / 通道）" : "8 位 / 通道");
        color.Add(new("位深", depth));
        color.Add(new("动态范围", HdrLabel(m, md)));
        if (m.ContentPeakNits > 0.5f)
        {
            color.Add(new("峰值亮度", string.Create(CultureInfo.InvariantCulture, $"{m.ContentPeakNits:0} nits")));
        }
        else if (md.IntensityTargetNits > 0.5f)
        {
            color.Add(new("目标亮度", string.Create(CultureInfo.InvariantCulture, $"{md.IntensityTargetNits:0} nits")));
        }
        if (md.IsRaw)
        {
            color.Add(new("RAW", (m.Flags & NativeImageFlags.EmbeddedPreview) != 0 ? "当前显示机内嵌入预览"
                : (m.Flags & NativeImageFlags.SppDeveloped) != 0 ? "SIGMA Photo Pro 6.10 · 16 位"
                : "LibRaw 完整解码"));
        }
        AddSection("色彩与 HDR", color);

        // ---- EXIF / FITS (only when present)
        IReadOnlyList<InfoRow> exif = md.ExifRows();
        if (exif.Count > 0)
        {
            AddSection("拍摄参数", exif);
        }
        IReadOnlyList<InfoRow> fits = md.FitsRows();
        if (fits.Count > 0)
        {
            AddSection("天文参数（FITS 头）", fits);
        }
    }

    private static string HdrLabel(InfoDrawerModel m, ImageMetadataInfo md) => md.HdrKind switch
    {
        "gainmap" => "Ultra HDR · 增益图 (Gainmap)",
        "pq" => "HDR · PQ",
        "hlg" => "HDR · HLG",
        _ when (m.Flags & NativeImageFlags.Hdr) != 0 => "HDR · 浮点 / 扩展范围",
        _ => "SDR",
    };

    private StackPanel AddSection(string title, IReadOnlyList<InfoRow> rows)
    {
        var section = new StackPanel { Spacing = 6 };
        var header = new TextBlock { Text = title, FontSize = 13 };
        if (Application.Current.Resources.TryGetValue("BodyStrongTextBlockStyle", out object? style) && style is Style s)
        {
            header.Style = s;
        }
        section.Children.Add(header);
        var grid = new Grid { ColumnSpacing = 12, RowSpacing = 5 };
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(84) });
        grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        Brush? secondary = Application.Current.Resources.TryGetValue("TextFillColorSecondaryBrush", out object? b) ? b as Brush : null;
        for (int i = 0; i < rows.Count; i++)
        {
            grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            var label = new TextBlock { Text = rows[i].Label, FontSize = 12, TextWrapping = TextWrapping.Wrap };
            if (secondary is not null)
            {
                label.Foreground = secondary;
            }
            var value = new TextBlock
            {
                Text = rows[i].Value,
                FontSize = 12,
                TextWrapping = TextWrapping.Wrap,
                IsTextSelectionEnabled = true,
            };
            Grid.SetRow(label, i);
            Grid.SetRow(value, i);
            Grid.SetColumn(value, 1);
            grid.Children.Add(label);
            grid.Children.Add(value);
        }
        section.Children.Add(grid);
        SectionsPanel.Children.Add(section);
        return section;
    }

    private StackPanel CreateFileButtons()
    {
        var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Margin = new Thickness(0, 4, 0, 0) };
        var copy = new Button { Content = "复制路径" };
        copy.Click += (_, _) =>
        {
            if (_path is null)
            {
                return;
            }
            var package = new DataPackage();
            package.SetText(_path);
            Clipboard.SetContent(package);
        };
        var reveal = new Button { Content = "在资源管理器中显示" };
        reveal.Click += (_, _) => RevealInExplorer(_path);
        row.Children.Add(copy);
        row.Children.Add(reveal);
        return row;
    }

    private static void RevealInExplorer(string? path)
    {
        if (string.IsNullOrEmpty(path))
        {
            return;
        }
        try
        {
            // Explorer expects the quotes after the comma: /select,"C:\a b\c.jpg"
            var start = new ProcessStartInfo("explorer.exe", $"/select,\"{path}\"") { UseShellExecute = false };
            Process.Start(start)?.Dispose();
        }
        catch (Exception ex) when (ex is System.ComponentModel.Win32Exception or InvalidOperationException)
        {
            // Explorer unavailable: nothing to do.
        }
    }

    internal void LimitWidth(double available) => PanelRoot.Width = Math.Min(320, available);
    internal void FinishClosing() => _morph?.FinishClosing();

    internal void SetCloseTip(string text) => ToolTipService.SetToolTip(CloseButton, text);

    private void CloseButton_Click(object sender, RoutedEventArgs e) => CloseRequested?.Invoke(this, EventArgs.Empty);

    internal static string FormatBytes(long bytes)
    {
        if (bytes < 1024)
        {
            return $"{bytes} B";
        }
        double kb = bytes / 1024.0;
        if (kb < 1024)
        {
            return string.Create(CultureInfo.InvariantCulture, $"{kb:0.0} KB");
        }
        double mb = kb / 1024.0;
        if (mb < 1024)
        {
            return string.Create(CultureInfo.InvariantCulture, $"{mb:0.0} MB ({bytes:N0} 字节)");
        }
        return string.Create(CultureInfo.InvariantCulture, $"{mb / 1024.0:0.00} GB ({bytes:N0} 字节)");
    }
}
