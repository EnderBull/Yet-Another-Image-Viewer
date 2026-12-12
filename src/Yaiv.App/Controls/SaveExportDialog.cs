// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decisions Q6 / Q14): save / export dialog of the editor plus the
// two confirmations (overwrite the original, discard unsaved edits). Every
// dialog reuses SettingsDialog.AttachSmoothDim (220 ms pure XAML entrance,
// ModalScrim fade, no MPO jump).
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

internal enum SaveAction
{
    Cancel = 0,
    SaveAs = 1,
    Overwrite = 2,
}

internal sealed record SaveDialogResult(SaveAction Action, ExportFormat Format, bool Hdr, int Quality, bool KeepExif);

internal static class SaveExportDialog
{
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

    private static bool IsLossy(ExportFormat f) => f is ExportFormat.Jpeg or ExportFormat.Webp or ExportFormat.Jxl or ExportFormat.Avif;

    public static async Task<SaveDialogResult?> ShowAsync(XamlRoot xamlRoot, ElementTheme theme, string sourcePath,
                                                         bool sourceHdr, bool sourceAnimated, Action<bool>? onDimChanged,
                                                         bool allowOverwriteOption = true, string? title = null)
    {
        ExportFormat? keep = sourceAnimated ? null : NativeEdit.OverwriteFormat(sourcePath);
        bool overwritable = allowOverwriteOption && keep is not null && NativeEdit.IsOverwritable(sourcePath);

        var panel = new StackPanel { Spacing = 14, MinWidth = 400 };
        RadioButtons? range = null;
        if (sourceHdr)
        {
            range = new RadioButtons { Header = "动态范围" };
            range.Items.Add("保留 HDR 输出（推荐）");
            range.Items.Add("转为普通 SDR 导出（自动 Tone Mapping）");
            range.SelectedIndex = 0;
            panel.Children.Add(range);
        }
        var formatBox = new ComboBox { Header = "格式", MinWidth = 320 };
        panel.Children.Add(formatBox);
        var quality = new Slider
        {
            Header = "质量",
            Minimum = 50,
            Maximum = 100,
            StepFrequency = 1,
            Value = 92,
            MinWidth = 320,
        };
        panel.Children.Add(quality);
        var exif = new ToggleSwitch { Header = "保留 EXIF 元数据（方向已校正为正常）", IsOn = true };
        panel.Children.Add(exif);
        var note = new TextBlock
        {
            TextWrapping = TextWrapping.Wrap,
            MaxWidth = 420,
        };
        if (Resource("CaptionTextBlockStyle") is Style caption)
        {
            note.Style = caption;
        }
        panel.Children.Add(note);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            RequestedTheme = theme,
            Title = title ?? "保存编辑结果",
            Content = new ScrollViewer { Content = panel, VerticalScrollBarVisibility = ScrollBarVisibility.Auto },
            PrimaryButtonText = "另存为…",
            SecondaryButtonText = overwritable ? "覆盖原图" : string.Empty,
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Primary,
        };

        bool Hdr() => sourceHdr && (range?.SelectedIndex ?? 0) == 0;

        ExportFormat Selected() =>
            formatBox.SelectedItem is ComboBoxItem { Tag: ExportFormat f } ? f : ExportFormat.Jpeg;

        void UpdateState()
        {
            bool hdr = Hdr();
            ExportFormat f = Selected();
            quality.Visibility = IsLossy(f) ? Visibility.Visible : Visibility.Collapsed;
            quality.Header = f is ExportFormat.Webp or ExportFormat.Jxl ? "质量（100 = 无损）" : "质量";
            bool pngDepthLoss = sourceHdr && keep == ExportFormat.Png && !hdr;
            bool canOverwrite = !pngDepthLoss && overwritable && keep is ExportFormat k && NativeEdit.IsFormatSupported(k, hdr);
            dialog.IsSecondaryButtonEnabled = canOverwrite;
            if (!allowOverwriteOption)
            {
                note.Text = sourceAnimated
                    ? "动图将导出当前帧为新文件，不会改动原文件。"
                    : "将另存为新文件，原图保持不变。";
                note.Foreground = Resource("TextFillColorSecondaryBrush") as Brush ?? note.Foreground;
            }
            else if (pngDepthLoss || (!overwritable && keep == ExportFormat.Png))
            {
                note.Text = "此 PNG 的原始数据受保护。普通 SDR PNG 将以 8 位导出，请另存为新文件。";
                note.Foreground = Resource("SystemFillColorCautionBrush") as Brush ?? note.Foreground;
            }
            else if (!overwritable)
            {
                note.Text = sourceAnimated
                    ? "动图仅导出当前帧，原文件受保护，请使用“另存为…”导出。"
                    : keep == ExportFormat.Tiff
                        ? "此 TIFF 的页面、位深或元数据需要保留，请另存为新文件。"
                        : "原文件受保护，请使用“另存为…”导出。";
                note.Foreground = Resource("SystemFillColorCautionBrush") as Brush ?? note.Foreground;
            }
            else if (!canOverwrite)
            {
                note.Text = "当前动态范围下原格式无法保留 HDR，覆盖原图请选择“转为普通 SDR 导出”。";
                note.Foreground = Resource("TextFillColorSecondaryBrush") as Brush ?? note.Foreground;
            }
            else
            {
                note.Text = $"“覆盖原图”会以原格式（{NativeEdit.Extension(keep!.Value).TrimStart('.').ToUpperInvariant()}）替换原文件，并再次确认。";
                note.Foreground = Resource("TextFillColorSecondaryBrush") as Brush ?? note.Foreground;
            }
        }

        void Populate()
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
                    continue;  // e.g. AVIF: no AV1 encoder in this build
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
            // Previous choice, else the original's own format (SDR), else the first entry.
            formatBox.SelectedItem = prev ?? (hdr ? null : kept) ?? first;
            UpdateState();
        }

        Populate();
        formatBox.SelectionChanged += (_, _) => UpdateState();
        if (range is not null)
        {
            range.SelectionChanged += (_, _) => Populate();
        }
        if (formatBox.Items.Count == 0)
        {
            dialog.IsPrimaryButtonEnabled = false;
            note.Text = "当前构建没有可用的编码器，请检查 Yaiv.Native.dll。";
        }

        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        ContentDialogResult result = await dialog.ShowAsync();
        if (result == ContentDialogResult.None)
        {
            return null;
        }
        bool hdrOut = Hdr();
        if (result == ContentDialogResult.Secondary && keep is ExportFormat original)
        {
            return new SaveDialogResult(SaveAction.Overwrite, original, hdrOut && NativeEdit.IsFormatSupported(original, true),
                                        (int)Math.Round(quality.Value), exif.IsOn);
        }
        return new SaveDialogResult(SaveAction.SaveAs, Selected(), hdrOut, (int)Math.Round(quality.Value), exif.IsOn);
    }

    public static async Task<bool> ConfirmOverwriteAsync(XamlRoot xamlRoot, ElementTheme theme, string fileName,
                                                         Action<bool>? onDimChanged)
    {
        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            RequestedTheme = theme,
            Title = "覆盖原图？",
            Content = $"将用编辑结果替换“{fileName}”。\n覆盖后无法在盯帧中撤销；如需保留原图，请改用“另存为…”。",
            PrimaryButtonText = "覆盖原图",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Close,
        };
        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        return await dialog.ShowAsync() == ContentDialogResult.Primary;
    }

    public static async Task<bool> ConfirmDiscardAsync(XamlRoot xamlRoot, ElementTheme theme, Action<bool>? onDimChanged)
    {
        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            RequestedTheme = theme,
            Title = "放弃未保存的编辑？",
            Content = "当前的裁剪、调色与批注尚未保存，退出后将丢失。",
            PrimaryButtonText = "放弃编辑",
            CloseButtonText = "继续编辑",
            DefaultButton = ContentDialogButton.Close,
        };
        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        return await dialog.ShowAsync() == ContentDialogResult.Primary;
    }
}
