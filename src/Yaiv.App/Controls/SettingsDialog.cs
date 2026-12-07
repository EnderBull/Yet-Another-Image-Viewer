// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

/// <summary>What the unified settings dialog returns on "保存".</summary>
internal sealed record SettingsResult(CacheSettings Cache, BrowseSettings Browse, BackgroundMode TransparencyBackground);

/// <summary>
/// Phase 4: unified settings dialog (status-bar gear or Ctrl+,), replacing the Phase 2 cache
/// dialog. Sections: appearance (Q15 theme + transparency background), controls (Q3 / Q10
/// wheel behaviour + RAW auto refinement), bottom filmstrip (Q11 Dock magnification switch
/// and 1.2x - 2.4x factor) and memory / prefetch cache (Q8, unchanged behaviour incl. the
/// live usage refresh and "release cache now"). The caller persists the result atomically.
/// Windows-only UI: statically written, to be compiled and verified on Windows 11.
/// </summary>
internal static partial class SettingsDialog
{
    public static async Task<SettingsResult?> ShowAsync(XamlRoot xamlRoot, ElementTheme theme, AppSettings current,
                                                        NativeFrameCache? cache, DispatcherQueue dispatcher,
                                                        Action<bool>? onDimChanged = null)
    {
        BrowseSettings browse = current.Browse.Clone();
        browse.Normalize();

        var panel = new StackPanel { Spacing = 12, MinWidth = 400, Padding = new Thickness(0, 0, 12, 0) };

        // ---- appearance
        panel.Children.Add(SectionHeader("外观", first: true));
        var themeRadios = new RadioButtons { Header = "界面主题" };
        themeRadios.Items.Add("跟随 Windows 系统");
        themeRadios.Items.Add("深色");
        themeRadios.Items.Add("浅色");
        themeRadios.SelectedIndex = (int)browse.Theme;
        panel.Children.Add(themeRadios);

        var backgroundBox = new ComboBox { Header = "透明图片底色", MinWidth = 200 };
        backgroundBox.Items.Add("柔和棋盘格");
        backgroundBox.Items.Add("纯黑");
        backgroundBox.Items.Add("纯白");
        backgroundBox.Items.Add("深灰");
        backgroundBox.SelectedIndex = Math.Clamp((int)current.Viewer.TransparencyBackground, 0, 3);
        panel.Children.Add(backgroundBox);

        // ---- frosted glass (4 floating buttons vs. Dock + Left/Right panels)
        panel.Children.Add(SectionHeader("毛玻璃与透明度"));
        Slider btnOpacitySlider = CreatePercentSlider("悬浮按钮（4 个）背景不透明度", browse.ButtonGlassOpacity * 100.0, 0, 100, 5);
        Slider btnBlurSlider = CreatePercentSlider("悬浮按钮（4 个）模糊强度", browse.ButtonGlassBlur * 100.0, 0, 200, 10);
        Slider btnBrightnessSlider = CreatePercentSlider("悬浮按钮（4 个）明度", browse.ButtonGlassBrightness * 100.0, 0, 200, 5);
        Slider panelOpacitySlider = CreatePercentSlider("Dock 栏与侧边面板背景不透明度", browse.PanelGlassOpacity * 100.0, 0, 100, 5);
        Slider panelBlurSlider = CreatePercentSlider("Dock 栏与侧边面板模糊强度", browse.PanelGlassBlur * 100.0, 0, 200, 10);
        Slider panelBrightnessSlider = CreatePercentSlider("Dock 栏与侧边面板明度", browse.PanelGlassBrightness * 100.0, 0, 200, 5);
        panel.Children.Add(btnOpacitySlider);
        panel.Children.Add(btnBlurSlider);
        panel.Children.Add(btnBrightnessSlider);
        panel.Children.Add(panelOpacitySlider);
        panel.Children.Add(panelBlurSlider);
        panel.Children.Add(panelBrightnessSlider);

        // ---- controls & browsing
        panel.Children.Add(SectionHeader("操控与浏览"));
        var wheelRadios = new RadioButtons { Header = "鼠标滚轮" };
        wheelRadios.Items.Add("以鼠标为中心缩放（默认）");
        wheelRadios.Items.Add("切换上一张 / 下一张（按住 Ctrl + 滚轮仍可缩放）");
        wheelRadios.SelectedIndex = browse.Wheel == WheelAction.Navigate ? 1 : 0;
        panel.Children.Add(wheelRadios);

        var rawToggle = new ToggleSwitch
        {
            Header = "RAW 自动后台精解",
            OnContent = "开启：停留或放大后切换为 LibRaw 完整解码",
            OffContent = "关闭：始终显示机内嵌入预览",
            IsOn = browse.RawAutoRefine,
        };
        panel.Children.Add(rawToggle);

        // ---- filmstrip
        panel.Children.Add(SectionHeader("底部缩略图栏"));
        var dockToggle = new ToggleSwitch
        {
            Header = "启用 macOS Dock 风格跟随放大",
            IsOn = browse.DockMagnify,
        };
        var dockSlider = new Slider
        {
            Minimum = BrowseSettings.MinDockScale,
            Maximum = BrowseSettings.MaxDockScale,
            StepFrequency = 0.1,
            SmallChange = 0.1,
            LargeChange = 0.2,
            TickFrequency = 0.2,
            TickPlacement = TickPlacement.Outside,
            Value = browse.DockScale,
            IsEnabled = browse.DockMagnify,
            MaxWidth = 360,
            HorizontalAlignment = HorizontalAlignment.Left,
            MinWidth = 280,
        };
        dockSlider.ThumbToolTipValueConverter = new ScaleFormatter();
        var dockHeader = new TextBlock();
        void UpdateDockHeader() => dockHeader.Text = string.Create(CultureInfo.InvariantCulture, $"放大倍率：{dockSlider.Value:0.0}x");
        UpdateDockHeader();
        dockSlider.Header = dockHeader;
        dockSlider.ValueChanged += (_, _) => UpdateDockHeader();
        dockToggle.Toggled += (_, _) => dockSlider.IsEnabled = dockToggle.IsOn;
        panel.Children.Add(dockToggle);
        panel.Children.Add(dockSlider);

        // ---- memory & prefetch cache (Phase 2 dialog content)
        panel.Children.Add(SectionHeader("内存与预读缓存"));
        var cacheSection = new CacheSettingsSection(current.Cache, cache);
        panel.Children.Add(cacheSection.Element);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            RequestedTheme = theme,
            Title = "设置",
            Content = new ScrollViewer
            {
                Content = panel,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollMode = ScrollMode.Disabled,
            },
            PrimaryButtonText = "保存",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Primary,
        };
        AttachSmoothDim(dialog, onDimChanged);

        cacheSection.Start(dispatcher);
        ContentDialogResult result;
        try
        {
            result = await dialog.ShowAsync();
        }
        finally
        {
            cacheSection.Stop();
        }
        if (result != ContentDialogResult.Primary)
        {
            return null;
        }

        browse.Theme = themeRadios.SelectedIndex switch
        {
            1 => AppTheme.Dark,
            2 => AppTheme.Light,
            _ => AppTheme.System,
        };
        browse.Wheel = wheelRadios.SelectedIndex == 1 ? WheelAction.Navigate : WheelAction.Zoom;
        browse.RawAutoRefine = rawToggle.IsOn;
        browse.DockMagnify = dockToggle.IsOn;
        browse.DockScale = dockSlider.Value;
        browse.ButtonGlassOpacity = btnOpacitySlider.Value / 100.0;
        browse.ButtonGlassBlur = btnBlurSlider.Value / 100.0;
        browse.ButtonGlassBrightness = btnBrightnessSlider.Value / 100.0;
        browse.PanelGlassOpacity = panelOpacitySlider.Value / 100.0;
        browse.PanelGlassBlur = panelBlurSlider.Value / 100.0;
        browse.PanelGlassBrightness = panelBrightnessSlider.Value / 100.0;
        browse.Normalize();
        var background = (BackgroundMode)Math.Clamp(backgroundBox.SelectedIndex, 0, 3);
        return new SettingsResult(cacheSection.Commit(), browse, background);
    }

    /// <summary>
    /// Replaces ContentDialog's abrupt built-in SmokeLayerBackground snap with a smooth fade on
    /// our own ModalScrim. Leaves ContentDialog's built-in entrance animation and RenderTransform
    /// completely untouched so XAML pointer hit-testing and scrolling remain 100% native.
    /// </summary>
    internal static void AttachSmoothDim(ContentDialog dialog, Action<bool>? onDimChanged)
    {
        var clear = new SolidColorBrush(Colors.Transparent);
        dialog.Resources["ContentDialogSmokeFill"] = clear;
        foreach (string key in new[] { "Default", "Dark", "Light" })
        {
            if (dialog.Resources.ThemeDictionaries.TryGetValue(key, out object? existing) && existing is ResourceDictionary rd)
            {
                rd["ContentDialogSmokeFill"] = clear;
            }
            else
            {
                var dict = new ResourceDictionary();
                dict["ContentDialogSmokeFill"] = clear;
                dialog.Resources.ThemeDictionaries[key] = dict;
            }
        }

        // Loading fires right before Loaded/Opened as WinUI starts the built-in DialogShowing
        // transition, keeping the 220ms ModalScrim fade synchronized with the dialog appearance.
        dialog.Loading += (_, _) => onDimChanged?.Invoke(true);
        dialog.Loaded += (_, _) => ClearSmokeRectangle(dialog);
        dialog.Opened += (sender, _) => ClearSmokeRectangle(sender);
        dialog.Closing += (_, _) => onDimChanged?.Invoke(false);
    }

    private static void ClearSmokeRectangle(DependencyObject root)
    {
        int count = VisualTreeHelper.GetChildrenCount(root);
        for (int i = 0; i < count; i++)
        {
            DependencyObject child = VisualTreeHelper.GetChild(root, i);
            if (child is Rectangle rect && string.Equals(rect.Name, "SmokeLayerBackground", StringComparison.Ordinal))
            {
                rect.Fill = new SolidColorBrush(Colors.Transparent);
                return;
            }
            ClearSmokeRectangle(child);
        }
    }

    private static TextBlock SectionHeader(string text, bool first = false)
    {
        var header = new TextBlock { Text = text, Margin = new Thickness(0, first ? 0 : 12, 0, 0) };
        if (Application.Current.Resources.TryGetValue("SubtitleTextBlockStyle", out object? style) && style is Style s)
        {
            header.Style = s;
            header.FontSize = 16;
        }
        return header;
    }

    private static Slider CreatePercentSlider(string label, double initialPercent, double min, double max, double step)
    {
        var slider = new Slider
        {
            Minimum = min,
            Maximum = max,
            StepFrequency = step,
            SmallChange = step,
            LargeChange = step * 2,
            Value = Math.Clamp(initialPercent, min, max),
            MaxWidth = 360,
            MinWidth = 280,
            HorizontalAlignment = HorizontalAlignment.Left,
            ThumbToolTipValueConverter = new PercentFormatter(),
        };
        var header = new TextBlock();
        void UpdateHeader() => header.Text = string.Create(CultureInfo.InvariantCulture, $"{label}：{Math.Round(slider.Value):0}%");
        UpdateHeader();
        slider.Header = header;
        slider.ValueChanged += (_, _) => UpdateHeader();
        return slider;
    }

    /// <summary>Slider thumb tooltip: "1.6x".</summary>
    private sealed partial class ScaleFormatter : Microsoft.UI.Xaml.Data.IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, string language) =>
            value is double d ? string.Create(CultureInfo.InvariantCulture, $"{d:0.0}x") : value;

        public object ConvertBack(object value, Type targetType, object parameter, string language) => value;
    }

    /// <summary>Slider thumb tooltip: "50%".</summary>
    private sealed partial class PercentFormatter : Microsoft.UI.Xaml.Data.IValueConverter
    {
        public object Convert(object value, Type targetType, object parameter, string language) =>
            value is double d ? string.Create(CultureInfo.InvariantCulture, $"{Math.Round(d):0}%") : value;

        public object ConvertBack(object value, Type targetType, object parameter, string language) => value;
    }
}
