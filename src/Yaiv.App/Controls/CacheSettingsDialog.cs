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
/// Decode cache settings section (decision Q8), hosted by the unified
/// <see cref="SettingsDialog"/> since Phase 4: live usage refreshed every 500 ms, normal
/// budget, burst policy (Auto = 50 % of RAM, e.g. 64 GB on a 128 GB machine, shown as the
/// suggested custom value until <c>BurstFixedCustomized</c>), and "release cache now" so the
/// memory drop can be checked against Task Manager.
/// </summary>
internal sealed class CacheSettingsSection
{
    private const int AutoItem = 0;
    private const int FixedItem = 1;
    private const int UnlimitedItem = 2;

    private readonly CacheSettings _edited;
    private readonly NativeFrameCache? _cache;
    private readonly TextBlock _usageText = new() { TextWrapping = TextWrapping.Wrap };
    private readonly TextBlock _detailText = new() { TextWrapping = TextWrapping.Wrap };
    private readonly NumberBox _normalBox;
    private readonly RadioButtons _burstRadios;
    private readonly NumberBox _fixedBox;
    private readonly double _suggestedBurstGiB;
    private Microsoft.UI.Dispatching.DispatcherQueueTimer? _timer;

    public CacheSettingsSection(CacheSettings current, NativeFrameCache? cache, Action changed)
    {
        _cache = cache;
        _edited = current.Clone();
        _edited.Normalize();
        CacheSettingsDialog.ApplyTextStyle(_usageText, "BodyStrongTextBlockStyle", null);
        CacheSettingsDialog.ApplyTextStyle(_detailText, "CaptionTextBlockStyle", "TextFillColorSecondaryBrush");

        _normalBox = new NumberBox
        {
            Header = "常规浏览缓存（GB）",
            Minimum = CacheSettings.MinNormalGiB,
            Maximum = CacheSettings.MaxNormalGiB,
            SmallChange = 0.25,
            LargeChange = 1,
            Value = _edited.NormalCacheGiB,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Compact,
            NumberFormatter = CacheSettingsDialog.CreateFormatter(),
            HorizontalAlignment = HorizontalAlignment.Stretch,
        };

        _burstRadios = new RadioButtons { Header = "连播突发缓存（按住方向键时）" };
        SettingsDialog.AddRadioOption(_burstRadios, "自动：本机物理内存的 50%（推荐）");
        SettingsDialog.AddRadioOption(_burstRadios, "自定义固定大小");
        SettingsDialog.AddRadioOption(_burstRadios, "动态不限（仅保留可用内存 15% 安全余量）");
        _burstRadios.SelectedIndex = _edited.BurstPolicy switch
        {
            BurstPolicy.Fixed => FixedItem,
            BurstPolicy.Unlimited => UnlimitedItem,
            _ => AutoItem,
        };

        _suggestedBurstGiB = CacheSettingsDialog.ResolveDefaultBurstFixedGiB(cache);
        double displayedBurstGiB = _edited.BurstFixedCustomized ? _edited.BurstFixedGiB : _suggestedBurstGiB;
        _fixedBox = new NumberBox
        {
            Header = "自定义突发上限（GB）",
            Minimum = CacheSettings.MinBurstFixedGiB,
            Maximum = CacheSettings.MaxBurstFixedGiB,
            SmallChange = 1,
            LargeChange = 8,
            Value = displayedBurstGiB,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Compact,
            NumberFormatter = CacheSettingsDialog.CreateFormatter(),
            IsEnabled = _burstRadios.SelectedIndex == FixedItem,
            HorizontalAlignment = HorizontalAlignment.Stretch,
        };
        _burstRadios.SelectionChanged += (_, _) => _fixedBox.IsEnabled = _burstRadios.SelectedIndex == FixedItem;

        var releaseButton = new Button
        {
            Content = "立即释放缓存",
            IsEnabled = cache is not null,
            VerticalAlignment = VerticalAlignment.Center,
        };
        ToolTipService.SetToolTip(releaseButton, "清空全部已解码帧，物理内存立即归还系统（可对照任务管理器）");
        releaseButton.Click += (_, _) =>
        {
            _cache?.Clear();
            Refresh();
        };

        var note = new TextBlock
        {
            Text = "突发缓存只在按住方向键连播时启用，松开约 0.5 秒后自动归还系统；切换文件夹时整体释放。",
            TextWrapping = TextWrapping.Wrap,
        };
        CacheSettingsDialog.ApplyTextStyle(note, "CaptionTextBlockStyle", "TextFillColorTertiaryBrush");

        var panel = new StackPanel { Spacing = 14 };
        var usagePanel = new StackPanel { Spacing = 2 };
        usagePanel.Children.Add(_usageText);
        usagePanel.Children.Add(_detailText);
        var usageRow = new Grid { ColumnSpacing = 12 };
        usageRow.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        usageRow.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        usageRow.Children.Add(usagePanel);
        Grid.SetColumn(releaseButton, 1);
        usageRow.Children.Add(releaseButton);
        panel.Children.Add(usageRow);
        panel.Children.Add(_normalBox);
        panel.Children.Add(_burstRadios);
        panel.Children.Add(_fixedBox);
        panel.Children.Add(note);
        Element = panel;
        _normalBox.ValueChanged += (_,_) => changed();
        _fixedBox.ValueChanged += (_,_) => changed();
        _burstRadios.SelectionChanged += (_,_) => changed();
    }

    public UIElement Element { get; }

    /// <summary>Starts the 500 ms live usage refresh (stop it with <see cref="Stop"/>).</summary>
    public void Start(Microsoft.UI.Dispatching.DispatcherQueue dispatcher)
    {
        if (_timer != null) { _timer.Start(); return; }
        _timer = dispatcher.CreateTimer();
        _timer.Interval = TimeSpan.FromMilliseconds(500);
        _timer.IsRepeating = true;
        _timer.Tick += (_, _) => Refresh();
        Refresh();
        _timer.Start();
    }

    public void Stop() => _timer?.Stop();

    /// <summary>The edited settings (validated).</summary>
    public CacheSettings Commit()
    {
        _edited.NormalCacheGiB = double.IsFinite(_normalBox.Value) ? _normalBox.Value : CacheSettings.DefaultNormalGiB;
        _edited.BurstPolicy = _burstRadios.SelectedIndex switch
        {
            FixedItem => BurstPolicy.Fixed,
            UnlimitedItem => BurstPolicy.Unlimited,
            _ => BurstPolicy.Auto,
        };
        if (_edited.BurstPolicy == BurstPolicy.Fixed)
        {
            _edited.BurstFixedGiB = double.IsFinite(_fixedBox.Value) ? _fixedBox.Value : _suggestedBurstGiB;
            _edited.BurstFixedCustomized = true;
        }
        _edited.Normalize();
        return _edited;
    }

    private void Refresh() => CacheSettingsDialog.UpdateUsage(_usageText, _detailText, _cache, _edited);
}

/// <summary>Shared helpers of the cache settings section.</summary>
internal static class CacheSettingsDialog
{
    internal static double ResolveDefaultBurstFixedGiB(NativeFrameCache? cache)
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

    internal static void UpdateUsage(TextBlock usageText, TextBlock detailText, NativeFrameCache? cache, CacheSettings settings)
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

    internal static void ApplyTextStyle(TextBlock text, string styleKey, string? brushKey)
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

    internal static Windows.Globalization.NumberFormatting.DecimalFormatter CreateFormatter()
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
