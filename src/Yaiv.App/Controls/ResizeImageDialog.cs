// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6.2 / 6.3: "调整图像大小" / "批量调整图像大小" dialog for both Viewer and Gallery.
// - Single image + lock aspect: typing either width or height updates the other live in real time.
// - Multi-image + lock aspect: typing width disables (greys out) height, and vice versa;
//   clearing the filled box immediately re-enables the other box.
using System.Globalization;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

internal sealed record ResizeDialogResult(uint Width, uint Height, ExportFormat Format, bool Hdr, int Quality, bool KeepExif);

internal enum BatchResizeMode
{
    ByWidth,
    ByHeight,
    ExactPixels,
    Percent,
}

internal sealed record BatchResizeDialogResult(BatchResizeMode Mode, uint Width, uint Height, double Percent,
                                               ExportFormat SdrFormat, ExportFormat HdrFormat, bool KeepHdr,
                                               int Quality, bool KeepExif);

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

    private static TextBox CreateUnsignedIntBox(string header, string initialText, string placeholder)
    {
        var box = new TextBox
        {
            Header = header,
            Text = initialText,
            PlaceholderText = placeholder,
        };
        var scope = new InputScope();
        scope.Names.Add(new InputScopeName(InputScopeNameValue.Number));
        box.InputScope = scope;
        box.BeforeTextChanging += (_, args) =>
        {
            foreach (char ch in args.NewText)
            {
                if (ch < '0' || ch > '9')
                {
                    args.Cancel = true;
                    return;
                }
            }
            if (args.NewText.Length > 5)
            {
                args.Cancel = true;
            }
        };
        return box;
    }

    private static bool TryParseEdge(string text, out uint value)
    {
        if (uint.TryParse(text.Trim(), NumberStyles.None, CultureInfo.InvariantCulture, out uint v) &&
            v >= MinEdge && v <= MaxEdge)
        {
            value = v;
            return true;
        }
        value = 0;
        return false;
    }

    internal static (uint Width, uint Height) FitAspect(double width, double height)
    {
        double scale = Math.Min(1.0, MaxEdge / Math.Max(width, height));
        return ((uint)Math.Clamp(Math.Round(width * scale), MinEdge, MaxEdge),
                (uint)Math.Clamp(Math.Round(height * scale), MinEdge, MaxEdge));
    }

    // ------------------------------------------------------------------ single image

    public static async Task<ResizeDialogResult?> ShowAsync(XamlRoot xamlRoot, ElementTheme theme, string sourcePath,
                                                            uint sourceWidth, uint sourceHeight, bool sourceHdr,
                                                            Action<bool>? onDimChanged)
    {
        uint origW = Math.Max(sourceWidth, MinEdge);
        uint origH = Math.Max(sourceHeight, MinEdge);
        double aspect = (double)origW / origH;
        (uint initialW, uint initialH) = FitAspect(origW, origH);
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

        // ---- pixel mode inputs (live keystroke aspect coupling)
        TextBox widthBox = CreateUnsignedIntBox("宽度（像素）", initialW.ToString(CultureInfo.InvariantCulture), "1 - 16384");
        TextBox heightBox = CreateUnsignedIntBox("高度（像素）", initialH.ToString(CultureInfo.InvariantCulture), "1 - 16384");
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

        // ---- format / HDR / quality / EXIF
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
        };

        bool syncing = false;
        uint targetW = origW;
        uint targetH = origH;

        void UpdateSummaryAndButton()
        {
            bool valid;
            if (modeRadios.SelectedIndex == 0)
            {
                bool okW = TryParseEdge(widthBox.Text, out uint w);
                bool okH = TryParseEdge(heightBox.Text, out uint h);
                valid = okW && okH;
                if (valid)
                {
                    targetW = w;
                    targetH = h;
                    outputSummary.Text = string.Create(CultureInfo.InvariantCulture, $"输出尺寸：{targetW} × {targetH} 像素");
                }
                else
                {
                    outputSummary.Text = "请输入有效的宽高像素（1 - 16384）";
                }
            }
            else
            {
                valid = double.IsFinite(percentBox.Value) && percentBox.Value >= 1 && percentBox.Value <= 400;
                double pct = valid ? percentBox.Value : 100;
                (targetW, targetH) = FitAspect(origW * pct / 100.0, origH * pct / 100.0);
                outputSummary.Text = string.Create(CultureInfo.InvariantCulture, $"输出尺寸：{targetW} × {targetH} 像素");
            }
            dialog.IsPrimaryButtonEnabled = valid && formatBox.Items.Count > 0;
        }

        void SetLockedSize(double width, double height)
        {
            (uint w, uint h) = FitAspect(width, height);
            string wText = w.ToString(CultureInfo.InvariantCulture);
            string hText = h.ToString(CultureInfo.InvariantCulture);
            if (widthBox.Text != wText)
            {
                widthBox.Text = wText;
            }
            if (heightBox.Text != hText)
            {
                heightBox.Text = hText;
            }
        }

        widthBox.TextChanged += (_, _) =>
        {
            if (syncing)
            {
                return;
            }
            if (lockAspect.IsChecked == true)
            {
                syncing = true;
                if (TryParseEdge(widthBox.Text, out uint w))
                {
                    SetLockedSize(w, w / aspect);
                }
                else if (string.IsNullOrWhiteSpace(widthBox.Text))
                {
                    heightBox.Text = string.Empty;
                }
                syncing = false;
            }
            UpdateSummaryAndButton();
        };

        heightBox.TextChanged += (_, _) =>
        {
            if (syncing)
            {
                return;
            }
            if (lockAspect.IsChecked == true)
            {
                syncing = true;
                if (TryParseEdge(heightBox.Text, out uint h))
                {
                    SetLockedSize(h * aspect, h);
                }
                else if (string.IsNullOrWhiteSpace(heightBox.Text))
                {
                    widthBox.Text = string.Empty;
                }
                syncing = false;
            }
            UpdateSummaryAndButton();
        };

        lockAspect.Checked += (_, _) =>
        {
            syncing = true;
            if (TryParseEdge(widthBox.Text, out uint w))
            {
                SetLockedSize(w, w / aspect);
            }
            else if (TryParseEdge(heightBox.Text, out uint h))
            {
                SetLockedSize(h * aspect, h);
            }
            syncing = false;
            UpdateSummaryAndButton();
        };

        percentBox.ValueChanged += (_, _) => UpdateSummaryAndButton();
        modeRadios.SelectionChanged += (_, _) =>
        {
            bool byPixel = modeRadios.SelectedIndex == 0;
            pixelPanel.Visibility = byPixel ? Visibility.Visible : Visibility.Collapsed;
            percentPanel.Visibility = byPixel ? Visibility.Collapsed : Visibility.Visible;
            UpdateSummaryAndButton();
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
            UpdateSummaryAndButton();
        }

        PopulateFormats();
        formatBox.SelectionChanged += (_, _) => UpdateQuality();
        if (range is not null)
        {
            range.SelectionChanged += (_, _) => PopulateFormats();
        }

        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        if (await dialog.ShowAsync() != ContentDialogResult.Primary)
        {
            return null;
        }
        UpdateSummaryAndButton();
        return new ResizeDialogResult(targetW, targetH, Selected(), Hdr(), (int)Math.Round(quality.Value), exif.IsOn);
    }

    // ------------------------------------------------------------------ batch (multi-selection)

    public static async Task<BatchResizeDialogResult?> ShowBatchAsync(XamlRoot xamlRoot, ElementTheme theme, int count,
                                                                        Action<bool>? onDimChanged)
    {
        var panel = new StackPanel { Spacing = 14, MinWidth = 440 };
        panel.Children.Add(new TextBlock
        {
            Text = string.Create(CultureInfo.InvariantCulture, $"已选 {count} 张照片。导出到指定文件夹，不会覆盖原图。"),
            TextWrapping = TextWrapping.Wrap,
            Opacity = 0.8,
        });

        var modeRadios = new RadioButtons { Header = "调整方式", MaxColumns = 2 };
        modeRadios.Items.Add("按像素");
        modeRadios.Items.Add("按百分比");
        modeRadios.SelectedIndex = 0;
        panel.Children.Add(modeRadios);

        // ---- pixel mode inputs: when lockAspect is checked, filling one side disables the other
        TextBox widthBox = CreateUnsignedIntBox("宽度（像素）", string.Empty, "输入宽度");
        TextBox heightBox = CreateUnsignedIntBox("高度（像素）", string.Empty, "输入高度");
        var pixelGrid = new Grid { ColumnSpacing = 12 };
        pixelGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        pixelGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        pixelGrid.Children.Add(widthBox);
        Grid.SetColumn(heightBox, 1);
        pixelGrid.Children.Add(heightBox);

        var lockAspect = new CheckBox { Content = "保持原始纵横比（仅填宽或高，另一边按各自原图比例自动计算）", IsChecked = true };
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

        var outputSummary = new TextBlock { Opacity = 0.85, TextWrapping = TextWrapping.Wrap };
        if (Resource("BodyStrongTextBlockStyle") is Style bodyStrong)
        {
            outputSummary.Style = bodyStrong;
        }
        panel.Children.Add(outputSummary);

        var range = new RadioButtons { Header = "动态范围（含 HDR 照片时）" };
        range.Items.Add("保留 HDR 输出（HDR 与 SDR 分别按下方格式导出）");
        range.Items.Add("统一转为普通 SDR 导出");
        range.SelectedIndex = 0;
        panel.Children.Add(range);

        var hdrFormatBox = new ComboBox { Header = "HDR 照片保存格式", MinWidth = 340 };
        foreach (FormatChoice c in HdrChoices)
        {
            if (NativeEdit.IsFormatSupported(c.Format, true))
            {
                hdrFormatBox.Items.Add(new ComboBoxItem { Content = c.Label, Tag = c.Format });
            }
        }
        if (hdrFormatBox.Items.Count > 0)
        {
            hdrFormatBox.SelectedIndex = 0;
        }
        panel.Children.Add(hdrFormatBox);

        var sdrFormatBox = new ComboBox { Header = "SDR 照片保存格式", MinWidth = 340 };
        foreach (FormatChoice c in SdrChoices)
        {
            if (NativeEdit.IsFormatSupported(c.Format, false))
            {
                sdrFormatBox.Items.Add(new ComboBoxItem { Content = c.Label, Tag = c.Format });
            }
        }
        if (sdrFormatBox.Items.Count > 0)
        {
            sdrFormatBox.SelectedIndex = 0;
        }
        panel.Children.Add(sdrFormatBox);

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

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            RequestedTheme = theme,
            Title = "批量调整图像大小",
            Content = new ScrollViewer
            {
                Content = panel,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollMode = ScrollMode.Disabled,
            },
            PrimaryButtonText = "选择导出文件夹…",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Primary,
            IsPrimaryButtonEnabled = false,
        };

        bool syncing = false;
        BatchResizeMode resolvedMode = BatchResizeMode.ByWidth;
        uint resolvedW = 0;
        uint resolvedH = 0;
        double resolvedPct = 50;

        bool KeepHdr() => range.SelectedIndex == 0 && hdrFormatBox.Items.Count > 0;
        ExportFormat SelectedSdr() =>
            sdrFormatBox.SelectedItem is ComboBoxItem { Tag: ExportFormat f } ? f : ExportFormat.Jpeg;
        ExportFormat SelectedHdr() =>
            hdrFormatBox.SelectedItem is ComboBoxItem { Tag: ExportFormat f } ? f : ExportFormat.Jpeg;

        void SyncBatchPixelLocks()
        {
            bool locked = lockAspect.IsChecked == true;
            if (!locked)
            {
                widthBox.IsEnabled = true;
                heightBox.IsEnabled = true;
                widthBox.PlaceholderText = "输入宽度";
                heightBox.PlaceholderText = "输入高度";
                return;
            }
            bool hasW = !string.IsNullOrWhiteSpace(widthBox.Text);
            bool hasH = !string.IsNullOrWhiteSpace(heightBox.Text);
            if (hasW)
            {
                if (hasH)
                {
                    syncing = true;
                    heightBox.Text = string.Empty;
                    syncing = false;
                }
                widthBox.IsEnabled = true;
                heightBox.IsEnabled = false;
                widthBox.PlaceholderText = "输入宽度";
                heightBox.PlaceholderText = "按原图比例自动计算";
            }
            else if (hasH)
            {
                widthBox.IsEnabled = false;
                heightBox.IsEnabled = true;
                widthBox.PlaceholderText = "按原图比例自动计算";
                heightBox.PlaceholderText = "输入高度";
            }
            else
            {
                widthBox.IsEnabled = true;
                heightBox.IsEnabled = true;
                widthBox.PlaceholderText = "输入宽度";
                heightBox.PlaceholderText = "输入高度";
            }
        }

        void UpdateSummaryAndButton()
        {
            bool valid;
            if (modeRadios.SelectedIndex == 0)
            {
                SyncBatchPixelLocks();
                bool locked = lockAspect.IsChecked == true;
                bool okW = TryParseEdge(widthBox.Text, out uint w);
                bool okH = TryParseEdge(heightBox.Text, out uint h);
                if (locked)
                {
                    if (okW)
                    {
                        valid = true;
                        resolvedMode = BatchResizeMode.ByWidth;
                        resolvedW = w;
                        resolvedH = 0;
                        outputSummary.Text = string.Create(CultureInfo.InvariantCulture,
                            $"全部 {count} 张按宽度 {w} 像素等比缩放（清空宽度后可改填高度）");
                    }
                    else if (okH)
                    {
                        valid = true;
                        resolvedMode = BatchResizeMode.ByHeight;
                        resolvedW = 0;
                        resolvedH = h;
                        outputSummary.Text = string.Create(CultureInfo.InvariantCulture,
                            $"全部 {count} 张按高度 {h} 像素等比缩放（清空高度后可改填宽度）");
                    }
                    else
                    {
                        valid = false;
                        outputSummary.Text = "请输入目标宽度或高度（1 - 16384 像素）";
                    }
                }
                else
                {
                    valid = okW && okH;
                    resolvedMode = BatchResizeMode.ExactPixels;
                    resolvedW = w;
                    resolvedH = h;
                    outputSummary.Text = valid
                        ? string.Create(CultureInfo.InvariantCulture, $"全部 {count} 张将统一调整为 {w} × {h} 像素")
                        : "已取消纵横比锁定，请同时输入有效的宽度和高度（1 - 16384）";
                }
            }
            else
            {
                valid = double.IsFinite(percentBox.Value) && percentBox.Value >= 1 && percentBox.Value <= 400;
                resolvedMode = BatchResizeMode.Percent;
                resolvedPct = valid ? percentBox.Value : 100;
                outputSummary.Text = valid
                    ? string.Create(CultureInfo.InvariantCulture, $"全部 {count} 张按原图 {resolvedPct:0.#}% 等比缩放")
                    : "请输入有效的缩放百分比（1% - 400%）";
            }
            dialog.IsPrimaryButtonEnabled = valid && sdrFormatBox.Items.Count > 0;
        }

        void UpdateFormatVisibility()
        {
            bool keepHdr = KeepHdr();
            hdrFormatBox.Visibility = keepHdr ? Visibility.Visible : Visibility.Collapsed;
            sdrFormatBox.Header = keepHdr ? "SDR 照片保存格式" : "保存格式";
            ExportFormat sdrF = SelectedSdr();
            ExportFormat hdrF = SelectedHdr();
            bool anyLossy = IsLossy(sdrF) || (keepHdr && IsLossy(hdrF));
            quality.Visibility = anyLossy ? Visibility.Visible : Visibility.Collapsed;
            bool hasLosslessCapable = sdrF is ExportFormat.Webp or ExportFormat.Jxl ||
                                      (keepHdr && hdrF is ExportFormat.Webp or ExportFormat.Jxl);
            quality.Header = hasLosslessCapable ? "质量（100 = 无损）" : "质量";
            UpdateSummaryAndButton();
        }

        widthBox.TextChanged += (_, _) =>
        {
            if (!syncing)
            {
                UpdateSummaryAndButton();
            }
        };
        heightBox.TextChanged += (_, _) =>
        {
            if (!syncing)
            {
                UpdateSummaryAndButton();
            }
        };
        lockAspect.Checked += (_, _) => UpdateSummaryAndButton();
        lockAspect.Unchecked += (_, _) => UpdateSummaryAndButton();
        percentBox.ValueChanged += (_, _) => UpdateSummaryAndButton();
        modeRadios.SelectionChanged += (_, _) =>
        {
            bool byPixel = modeRadios.SelectedIndex == 0;
            pixelPanel.Visibility = byPixel ? Visibility.Visible : Visibility.Collapsed;
            percentPanel.Visibility = byPixel ? Visibility.Collapsed : Visibility.Visible;
            UpdateSummaryAndButton();
        };

        UpdateFormatVisibility();
        hdrFormatBox.SelectionChanged += (_, _) => UpdateFormatVisibility();
        sdrFormatBox.SelectionChanged += (_, _) => UpdateFormatVisibility();
        range.SelectionChanged += (_, _) => UpdateFormatVisibility();

        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        if (await dialog.ShowAsync() != ContentDialogResult.Primary)
        {
            return null;
        }
        UpdateSummaryAndButton();
        return new BatchResizeDialogResult(resolvedMode, resolvedW, resolvedH, resolvedPct,
                                           SelectedSdr(), SelectedHdr(), KeepHdr(),
                                           (int)Math.Round(quality.Value), exif.IsOn);
    }
}
