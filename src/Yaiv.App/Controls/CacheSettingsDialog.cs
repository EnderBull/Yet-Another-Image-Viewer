// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Settings;
using BurstPolicy = Yaiv.App.Interop.BurstPolicy;
using NativeCacheStats = Yaiv.App.Interop.NativeCacheStats;
using NativeFrameCache = Yaiv.App.Interop.NativeFrameCache;
using NativeMethods = Yaiv.App.Interop.NativeMethods;

namespace Yaiv.App.Controls;

/// <summary>
/// Lightweight Win11 ContentDialog for the decode cache (Ctrl+, or the status bar
/// gear): live usage, normal budget, burst policy, and "release cache now" so the
/// memory drop can be checked against Task Manager.
/// </summary>
internal static class CacheSettingsDialog
{
    private const int AutoItem = 0;
    private const int FixedItem = 1;
    private const int UnlimitedItem = 2;

    /// <summary>Returns the new settings, or null when the dialog was cancelled.</summary>
    public static async Task<CacheSettings?> ShowAsync(XamlRoot xamlRoot, CacheSettings current, NativeFrameCache? cache,
                                                       DispatcherQueue dispatcher)
    {
        CacheSettings edited = current.Clone();
        edited.Normalize();

        var usageText = new TextBlock { TextWrapping = TextWrapping.Wrap };
        ApplyTextStyle(usageText, "BodyStrongTextBlockStyle", null);
        var detailText = new TextBlock { TextWrapping = TextWrapping.Wrap };
        ApplyTextStyle(detailText, "CaptionTextBlockStyle", "TextFillColorSecondaryBrush");

        var normalBox = new NumberBox
        {
            Header = "常规浏览缓存（GB）",
            Minimum = CacheSettings.MinNormalGiB,
            Maximum = CacheSettings.MaxNormalGiB,
            SmallChange = 0.25,
            LargeChange = 1,
            Value = edited.NormalCacheGiB,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Compact,
            NumberFormatter = CreateFormatter(),
            HorizontalAlignment = HorizontalAlignment.Stretch,
        };

        var burstRadios = new RadioButtons { Header = "连播突发缓存（按住方向键时）" };
        burstRadios.Items.Add("自动：本机物理内存的 50%（推荐）");
        burstRadios.Items.Add("自定义固定大小");
        burstRadios.Items.Add("动态不限（仅保留可用内存 15% 安全余量）");
        burstRadios.SelectedIndex = edited.BurstPolicy switch
        {
            BurstPolicy.Fixed => FixedItem,
            BurstPolicy.Unlimited => UnlimitedItem,
            _ => AutoItem,
        };

        double suggestedBurstGiB = ResolveDefaultBurstFixedGiB(cache);
        double displayedBurstGiB = edited.BurstFixedCustomized ? edited.BurstFixedGiB : suggestedBurstGiB;

        var fixedBox = new NumberBox
        {
            Header = "自定义突发上限（GB）",
            Minimum = CacheSettings.MinBurstFixedGiB,
            Maximum = CacheSettings.MaxBurstFixedGiB,
            SmallChange = 1,
            LargeChange = 8,
            Value = displayedBurstGiB,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Compact,
            NumberFormatter = CreateFormatter(),
            IsEnabled = burstRadios.SelectedIndex == FixedItem,
            HorizontalAlignment = HorizontalAlignment.Stretch,
        };
        burstRadios.SelectionChanged += (_, _) => fixedBox.IsEnabled = burstRadios.SelectedIndex == FixedItem;

        var releaseButton = new Button
        {
            Content = "立即释放缓存",
            IsEnabled = cache is not null,
        };
        ToolTipService.SetToolTip(releaseButton, "清空全部已解码帧，物理内存立即归还系统（可对照任务管理器）");

        var note = new TextBlock
        {
            Text = "突发缓存只在按住方向键连播时启用，松开约 0.5 秒后自动归还系统；切换文件夹时整体释放。",
            TextWrapping = TextWrapping.Wrap,
        };
        ApplyTextStyle(note, "CaptionTextBlockStyle", "TextFillColorTertiaryBrush");

        var panel = new StackPanel { Spacing = 14, MinWidth = 380 };
        var usagePanel = new StackPanel { Spacing = 2 };
        usagePanel.Children.Add(usageText);
        usagePanel.Children.Add(detailText);
        var usageRow = new Grid { ColumnSpacing = 12 };
        usageRow.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        usageRow.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        usageRow.Children.Add(usagePanel);
        releaseButton.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(releaseButton, 1);
        usageRow.Children.Add(releaseButton);
        panel.Children.Add(usageRow);
        panel.Children.Add(normalBox);
        panel.Children.Add(burstRadios);
        panel.Children.Add(fixedBox);
        panel.Children.Add(note);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            Title = "缓存设置",
            Content = new ScrollViewer { Content = panel },
            PrimaryButtonText = "保存",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Primary,
        };

        void Refresh() => UpdateUsage(usageText, detailText, cache, edited);
        releaseButton.Click += (_, _) =>
        {
            cache?.Clear();
            Refresh();
        };

        Microsoft.UI.Dispatching.DispatcherQueueTimer timer = dispatcher.CreateTimer();
        timer.Interval = TimeSpan.FromMilliseconds(500);
        timer.IsRepeating = true;
        timer.Tick += (_, _) => Refresh();
        Refresh();
        timer.Start();

        ContentDialogResult result;
        try
        {
            result = await dialog.ShowAsync();
        }
        finally
        {
            timer.Stop();
        }
        if (result != ContentDialogResult.Primary)
        {
            return null;
        }

        edited.NormalCacheGiB = double.IsFinite(normalBox.Value) ? normalBox.Value : CacheSettings.DefaultNormalGiB;
        edited.BurstPolicy = burstRadios.SelectedIndex switch
        {
            FixedItem => BurstPolicy.Fixed,
            UnlimitedItem => BurstPolicy.Unlimited,
            _ => BurstPolicy.Auto,
        };
        if (edited.BurstPolicy == BurstPolicy.Fixed)
        {
            edited.BurstFixedGiB = double.IsFinite(fixedBox.Value) ? fixedBox.Value : suggestedBurstGiB;
            edited.BurstFixedCustomized = true;
        }
        edited.Normalize();
        return edited;
    }

    private static double ResolveDefaultBurstFixedGiB(NativeFrameCache? cache)
    {
        ulong total = 0;
        if (cache is not null)
        {
            total = cache.GetStats().TotalPhysicalBytes;
        }
        if (total == 0)
        {
            try
            {
                NativeMethods.QuerySystemMemory(out total, out _);
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
            {
                total = 0;
            }
        }
        if (total == 0)
        {
            return CacheSettings.DefaultBurstFixedGiB;
        }
        const double GiB = 1024.0 * 1024.0 * 1024.0;
        double halfGiB = Math.Round((total / GiB) * 0.5);
        return Math.Clamp(halfGiB, CacheSettings.MinBurstFixedGiB, CacheSettings.MaxBurstFixedGiB);
    }

    private static void UpdateUsage(TextBlock usageText, TextBlock detailText, NativeFrameCache? cache, CacheSettings settings)
    {
        ulong total = 0;
        ulong available = 0;
        try
        {
            NativeMethods.QuerySystemMemory(out total, out available);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            total = 0;
        }

        string totalText = total > 0 ? FormatBytes(total) : "未知";
        if (cache is null)
        {
            usageText.Text = $"当前缓存：0 MB / 常规上限 {FormatGiB(settings.NormalCacheGiB)} | 本机总内存：{totalText}";
            detailText.Text = "打开图片后开始缓存";
            return;
        }

        NativeCacheStats stats = cache.GetStats();
        if (stats.TotalPhysicalBytes > 0)
        {
            totalText = FormatBytes(stats.TotalPhysicalBytes);
        }
        usageText.Text =
            $"当前缓存：{FormatBytes(stats.UsedBytes)} / 常规上限 {FormatBytes(stats.NormalBudgetBytes)} | 本机总内存：{totalText}";
        string mode = stats.InBurst != 0 ? "连播中" : "常规浏览";
        string availableText = stats.AvailablePhysicalBytes > 0 ? FormatBytes(stats.AvailablePhysicalBytes) : (available > 0 ? FormatBytes(available) : "未知");
        detailText.Text = string.Create(CultureInfo.InvariantCulture,
            $"{mode} · 已缓存 {stats.FrameCount} 帧 · 连播突发上限 {FormatBytes(stats.BurstBudgetBytes)} · 可用内存 {availableText} · 解码线程 {stats.WorkerThreads}");
    }

    private static void ApplyTextStyle(TextBlock text, string styleKey, string? brushKey)
    {
        ResourceDictionary resources = Application.Current.Resources;
        if (resources.TryGetValue(styleKey, out object? style) && style is Style s)
        {
            text.Style = s;
        }
        if (brushKey is not null && resources.TryGetValue(brushKey, out object? brush) &&
            brush is Microsoft.UI.Xaml.Media.Brush b)
        {
            text.Foreground = b;
        }
    }

    private static Windows.Globalization.NumberFormatting.DecimalFormatter CreateFormatter()
    {
        var formatter = new Windows.Globalization.NumberFormatting.DecimalFormatter
        {
            IntegerDigits = 1,
            FractionDigits = 2,
            NumberRounder = new Windows.Globalization.NumberFormatting.IncrementNumberRounder { Increment = 0.01 },
        };
        return formatter;
    }

    private static string FormatGiB(double gib) => string.Create(CultureInfo.InvariantCulture, $"{gib:0.##} GB");

    internal static string FormatBytes(ulong bytes)
    {
        const double MiB = 1024.0 * 1024.0;
        const double GiB = MiB * 1024.0;
        if (bytes >= (ulong)GiB)
        {
            return string.Create(CultureInfo.InvariantCulture, $"{bytes / GiB:0.0} GB");
        }
        return string.Create(CultureInfo.InvariantCulture, $"{bytes / MiB:0} MB");
    }
}
