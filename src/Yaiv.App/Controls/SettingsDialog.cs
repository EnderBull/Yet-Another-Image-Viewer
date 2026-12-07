// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Numerics;
using Microsoft.UI;
using Microsoft.UI.Composition;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Hosting;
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
                                                        UIElement? modalScrim = null)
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
        AttachSmoothDim(dialog, modalScrim);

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
    /// Replaces ContentDialog's abrupt built-in SmokeLayerBackground snap with a synchronized
    /// 240ms GPU Composition entrance (dialog 0.95x bloom + fade locked 1:1 with the backdrop
    /// scrim fade) starting on Loaded (frame 0 of popup presentation), and a 180ms smooth exit.
    /// </summary>
    internal static void AttachSmoothDim(ContentDialog dialog, UIElement? modalScrim)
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

        bool entranceStarted = false;
        void StartEntrance(DependencyObject root)
        {
            ClearSmokeRectangle(root);
            if (entranceStarted)
            {
                return;
            }
            entranceStarted = true;
            AnimateModalScrim(modalScrim, show: true);

            if (FindNamedElement<FrameworkElement>(root, "BackgroundElement") is FrameworkElement card)
            {
                Visual cardVisual = ElementCompositionPreview.GetElementVisual(card);
                Compositor compositor = cardVisual.Compositor;
                CubicBezierEasingFunction easeOut = compositor.CreateCubicBezierEasingFunction(
                    new Vector2(0.16f, 1.0f), new Vector2(0.30f, 1.0f));
                TimeSpan duration = TimeSpan.FromMilliseconds(240);

                float w = (float)Math.Max(card.ActualWidth, 320.0);
                float h = (float)Math.Max(card.ActualHeight, 184.0);
                cardVisual.CenterPoint = new Vector3(w * 0.5f, h * 0.5f, 0f);

                ScalarKeyFrameAnimation opacityAnim = compositor.CreateScalarKeyFrameAnimation();
                opacityAnim.InsertKeyFrame(0.0f, 0.0f);
                opacityAnim.InsertKeyFrame(1.0f, 1.0f, easeOut);
                opacityAnim.Duration = duration;

                Vector3KeyFrameAnimation scaleAnim = compositor.CreateVector3KeyFrameAnimation();
                scaleAnim.InsertKeyFrame(0.0f, new Vector3(0.95f, 0.95f, 1.0f));
                scaleAnim.InsertKeyFrame(1.0f, Vector3.One, easeOut);
                scaleAnim.Duration = duration;

                cardVisual.StartAnimation(nameof(Visual.Opacity), opacityAnim);
                cardVisual.StartAnimation(nameof(Visual.Scale), scaleAnim);
            }
        }

        dialog.Loaded += (_, _) => StartEntrance(dialog);
        dialog.Opened += (sender, _) => StartEntrance(sender);
        dialog.Closing += (_, _) => AnimateModalScrim(modalScrim, show: false);
    }

    internal static void AnimateModalScrim(UIElement? scrim, bool show, bool immediate = false)
    {
        if (scrim is null)
        {
            return;
        }
        Visual visual = ElementCompositionPreview.GetElementVisual(scrim);
        float target = show ? 1.0f : 0.0f;
        if (immediate)
        {
            visual.StopAnimation(nameof(Visual.Opacity));
            visual.Opacity = target;
            return;
        }
        Compositor compositor = visual.Compositor;
        CubicBezierEasingFunction easing = show
            ? compositor.CreateCubicBezierEasingFunction(new Vector2(0.16f, 1.0f), new Vector2(0.30f, 1.0f))
            : compositor.CreateCubicBezierEasingFunction(new Vector2(0.40f, 0.0f), new Vector2(0.20f, 1.0f));
        ScalarKeyFrameAnimation anim = compositor.CreateScalarKeyFrameAnimation();
        anim.InsertKeyFrame(1.0f, target, easing);
        anim.Duration = TimeSpan.FromMilliseconds(show ? 240 : 180);
        visual.StartAnimation(nameof(Visual.Opacity), anim);
    }

    private static T? FindNamedElement<T>(DependencyObject root, string name) where T : FrameworkElement
    {
        int count = VisualTreeHelper.GetChildrenCount(root);
        for (int i = 0; i < count; i++)
        {
            DependencyObject child = VisualTreeHelper.GetChild(root, i);
            if (child is T match && string.Equals(match.Name, name, StringComparison.Ordinal))
            {
                return match;
            }
            if (FindNamedElement<T>(child, name) is T nested)
            {
                return nested;
            }
        }
        return null;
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
