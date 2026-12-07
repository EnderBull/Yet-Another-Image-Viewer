// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6.2: "调整图像大小" dialog launched from the viewer context menu.
// Resizes in linear float (preserving HDR when requested) and saves to a new file
// via FileSavePicker so the original picture is never accidentally overwritten.
using System.Globalization;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

internal sealed record ResizeDialogResult(uint Width, uint Height, ExportFormat Format, bool Hdr, int Quality, bool KeepExif);

internal static class ResizeImageDialog
{
    private const uint MinEdge = 1;
    private const uint MaxEdge = 16384;

    private sealed record FormatChoice(ExportFormat Format, string Label);

    private static readonly FormatChoice[] HdrChoices =
    {
        new(ExportFormat.Jpeg, "Ultra HDR JPG（推荐，HDR 屏高亮 / SDR 屏自动适配）"),
        new(ExportFormat.Png, "HDR PNG（16-bit PQ）"),
        new(ExportFormat.Jxl, "HDR JXL（16-bit PQ）"),
        new(ExportFormat.Avif, "HDR AVIF"),
    };

    private static readonly FormatChoice[] SdrChoices =
    {
        new(ExportFormat.Jpeg, "JPG"),
        new(ExportFormat.Png, "PNG"),
        new(ExportFormat.Webp, "WebP"),
        new(ExportFormat.Tiff, "TIFF"),
        new(ExportFormat.Bmp, "BMP"),
        new(ExportFormat.Jxl, "JPEG XL"),
        new(ExportFormat.Avif, "AVIF"),
    };

    private static object? Resource(string key) =>
        Application.Current.Resources.TryGetValue(key, out object? value) ? value : null;

    private static bool IsLossy(ExportFormat f) =>
        f is ExportFormat.Jpeg or ExportFormat.Webp or ExportFormat.Jxl or ExportFormat.Avif;

    public static async Task<ResizeDialogResult?> ShowAsync(XamlRoot xamlRoot, ElementTheme theme, string sourcePath,
                                                            uint sourceWidth, uint sourceHeight, bool sourceHdr,
                                                            Action<bool>? onDimChanged)
    {
        uint origW = Math.Clamp(sourceWidth, MinEdge, MaxEdge);
        uint origH = Math.Clamp(sourceHeight, MinEdge, MaxEdge);
        double aspect = (double)origW / origH;
        ExportFormat? keep = NativeEdit.OverwriteFormat(sourcePath);

        var panel = new StackPanel { Spacing = 14, MinWidth = 420 };
        panel.Children.Add(new TextBlock
        {
            Text = string.Create(CultureInfo.InvariantCulture, $"原图尺寸：{origW} × {origH} 像素"),
            Opacity = 0.8,
        });

        var modeRadios = new RadioButtons { Header = "调整方式", MaxColumns = 2 };
        modeRadios.Items.Add("按像素");
        modeRadios.Items.Add("按百分比");
        modeRadios.SelectedIndex = 0;
        panel.Children.Add(modeRadios);

        // ---- pixel mode inputs
        var widthBox = new NumberBox
        {
            Header = "宽度（像素）",
            Minimum = MinEdge,
            Maximum = MaxEdge,
            Value = origW,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
            SmallChange = 10,
            LargeChange = 100,
        };
        var heightBox = new NumberBox
        {
            Header = "高度（像素）",
            Minimum = MinEdge,
            Maximum = MaxEdge,
            Value = origH,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
            SmallChange = 10,
            LargeChange = 100,
        };
        var pixelGrid = new Grid { ColumnSpacing = 12 };
        pixelGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        pixelGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        pixelGrid.Children.Add(widthBox);
        Grid.SetColumn(heightBox, 1);
        pixelGrid.Children.Add(heightBox);

        var lockAspect = new CheckBox { Content = "保持原始纵横比", IsChecked = true };
        var pixelPanel = new StackPanel { Spacing = 8 };
        pixelPanel.Children.Add(pixelGrid);
        pixelPanel.Children.Add(lockAspect);
        panel.Children.Add(pixelPanel);

        // ---- percent mode inputs
        var percentBox = new NumberBox
        {
            Header = "缩放比例（%）",
            Minimum = 1,
            Maximum = 400,
            Value = 50,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
            SmallChange = 5,
            LargeChange = 25,
            MaxWidth = 220,
            HorizontalAlignment = HorizontalAlignment.Left,
        };
        var presets = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
        foreach (int pct in new[] { 25, 50, 75, 150, 200 })
        {
            int p = pct;
            var btn = new Button
            {
                Content = string.Create(CultureInfo.InvariantCulture, $"{p}%"),
                Padding = new Thickness(10, 4, 10, 4),
                CornerRadius = new CornerRadius(12),
            };
            btn.Click += (_, _) => percentBox.Value = p;
            presets.Children.Add(btn);
        }
        var percentPanel = new StackPanel { Spacing = 8, Visibility = Visibility.Collapsed };
        percentPanel.Children.Add(percentBox);
        percentPanel.Children.Add(presets);
        panel.Children.Add(percentPanel);

        var outputSummary = new TextBlock { Opacity = 0.85 };
        if (Resource("BodyStrongTextBlockStyle") is Style bodyStrong)
        {
            outputSummary.Style = bodyStrong;
        }
        panel.Children.Add(outputSummary);

        // ---- export format / HDR / quality / EXIF
        RadioButtons? range = null;
        if (sourceHdr)
        {
            range = new RadioButtons { Header = "动态范围" };
            range.Items.Add("保留 HDR 输出（推荐）");
            range.Items.Add("转为普通 SDR 导出（自动 Tone Mapping）");
            range.SelectedIndex = 0;
            panel.Children.Add(range);
        }

        var formatBox = new ComboBox { Header = "保存格式", MinWidth = 340 };
        panel.Children.Add(formatBox);

        var quality = new Slider
        {
            Header = "质量",
            Minimum = 50,
            Maximum = 100,
            StepFrequency = 1,
            Value = 92,
            MinWidth = 340,
            HorizontalAlignment = HorizontalAlignment.Left,
        };
        panel.Children.Add(quality);

        var exif = new ToggleSwitch { Header = "保留 EXIF 元数据（方向已校正为正常）", IsOn = true };
        panel.Children.Add(exif);

        bool syncing = false;
        uint targetW = origW;
        uint targetH = origH;

        void UpdateOutputSummary()
        {
            if (modeRadios.SelectedIndex == 0)
            {
                targetW = (uint)Math.Clamp(double.IsFinite(widthBox.Value) ? Math.Round(widthBox.Value) : origW, MinEdge, MaxEdge);
                targetH = (uint)Math.Clamp(double.IsFinite(heightBox.Value) ? Math.Round(heightBox.Value) : origH, MinEdge, MaxEdge);
            }
            else
            {
                double pct = double.IsFinite(percentBox.Value) ? Math.Clamp(percentBox.Value, 1, 400) : 100;
                targetW = (uint)Math.Clamp(Math.Round(origW * pct / 100.0), MinEdge, MaxEdge);
                targetH = (uint)Math.Clamp(Math.Round(origH * pct / 100.0), MinEdge, MaxEdge);
            }
            outputSummary.Text = string.Create(CultureInfo.InvariantCulture, $"输出尺寸：{targetW} × {targetH} 像素");
        }

        widthBox.ValueChanged += (_, _) =>
        {
            if (syncing || !double.IsFinite(widthBox.Value))
            {
                return;
            }
            if (lockAspect.IsChecked == true)
            {
                syncing = true;
                heightBox.Value = Math.Clamp(Math.Round(widthBox.Value / aspect), MinEdge, MaxEdge);
                syncing = false;
            }
            UpdateOutputSummary();
        };
        heightBox.ValueChanged += (_, _) =>
        {
            if (syncing || !double.IsFinite(heightBox.Value))
            {
                return;
            }
            if (lockAspect.IsChecked == true)
            {
                syncing = true;
                widthBox.Value = Math.Clamp(Math.Round(heightBox.Value * aspect), MinEdge, MaxEdge);
                syncing = false;
            }
            UpdateOutputSummary();
        };
        lockAspect.Checked += (_, _) =>
        {
            if (double.IsFinite(widthBox.Value))
            {
                syncing = true;
                heightBox.Value = Math.Clamp(Math.Round(widthBox.Value / aspect), MinEdge, MaxEdge);
                syncing = false;
                UpdateOutputSummary();
            }
        };
        percentBox.ValueChanged += (_, _) => UpdateOutputSummary();
        modeRadios.SelectionChanged += (_, _) =>
        {
            bool byPixel = modeRadios.SelectedIndex == 0;
            pixelPanel.Visibility = byPixel ? Visibility.Visible : Visibility.Collapsed;
            percentPanel.Visibility = byPixel ? Visibility.Collapsed : Visibility.Visible;
            UpdateOutputSummary();
        };

        bool Hdr() => sourceHdr && (range?.SelectedIndex ?? 0) == 0;
        ExportFormat Selected() =>
            formatBox.SelectedItem is ComboBoxItem { Tag: ExportFormat f } ? f : ExportFormat.Jpeg;

        void UpdateQuality()
        {
            ExportFormat f = Selected();
            quality.Visibility = IsLossy(f) ? Visibility.Visible : Visibility.Collapsed;
            quality.Header = f is ExportFormat.Webp or ExportFormat.Jxl ? "质量（100 = 无损）" : "质量";
        }

        void PopulateFormats()
        {
            bool hdr = Hdr();
            bool hadSelection = formatBox.SelectedItem is not null;
            ExportFormat previous = Selected();
            formatBox.Items.Clear();
            ComboBoxItem? first = null, prev = null, kept = null;
            foreach (FormatChoice c in hdr ? HdrChoices : SdrChoices)
            {
                if (!NativeEdit.IsFormatSupported(c.Format, hdr))
                {
                    continue;
                }
                var item = new ComboBoxItem { Content = c.Label, Tag = c.Format };
                formatBox.Items.Add(item);
                first ??= item;
                if (hadSelection && c.Format == previous)
                {
                    prev = item;
                }
                if (keep == c.Format)
                {
                    kept = item;
                }
            }
            formatBox.SelectedItem = prev ?? (hdr ? null : kept) ?? first;
            UpdateQuality();
        }

        PopulateFormats();
        UpdateOutputSummary();
        formatBox.SelectionChanged += (_, _) => UpdateQuality();
        if (range is not null)
        {
            range.SelectionChanged += (_, _) => PopulateFormats();
        }

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            RequestedTheme = theme,
            Title = "调整图像大小",
            Content = new ScrollViewer
            {
                Content = panel,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollMode = ScrollMode.Disabled,
            },
            PrimaryButtonText = "另存为…",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Primary,
            IsPrimaryButtonEnabled = formatBox.Items.Count > 0,
        };
        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        if (await dialog.ShowAsync() != ContentDialogResult.Primary)
        {
            return null;
        }
        UpdateOutputSummary();
        return new ResizeDialogResult(targetW, targetH, Selected(), Hdr(), (int)Math.Round(quality.Value), exif.IsOn);
    }
}
