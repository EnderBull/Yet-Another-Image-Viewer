// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Animation;
using Microsoft.UI.Xaml.Shapes;
using Windows.Foundation;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

/// <summary>What the unified settings dialog returns on "保存".</summary>
internal sealed record SettingsResult(CacheSettings Cache, BrowseSettings Browse, BackgroundMode TransparencyBackground,
                                      ThumbnailCacheSettings ThumbnailCache);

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
                                                        Action<bool>? onDimChanged = null, nint ownerHwnd = 0)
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
        FrameworkElement btnOpacityRow = CreatePercentSliderRow("悬浮按钮（4 个）背景不透明度", browse.ButtonGlassOpacity * 100.0, BrowseSettings.DefaultButtonGlassOpacity * 100.0, 0, 100, 5, out Slider btnOpacitySlider);
        FrameworkElement btnBlurRow = CreatePercentSliderRow("悬浮按钮（4 个）模糊强度", browse.ButtonGlassBlur * 100.0, BrowseSettings.DefaultButtonGlassBlur * 100.0, 0, 200, 10, out Slider btnBlurSlider);
        FrameworkElement btnBrightnessRow = CreatePercentSliderRow("悬浮按钮（4 个）明度", browse.ButtonGlassBrightness * 100.0, BrowseSettings.DefaultButtonGlassBrightness * 100.0, 0, 200, 5, out Slider btnBrightnessSlider);
        FrameworkElement panelOpacityRow = CreatePercentSliderRow("Dock 栏与侧边面板背景不透明度", browse.PanelGlassOpacity * 100.0, BrowseSettings.DefaultPanelGlassOpacity * 100.0, 0, 100, 5, out Slider panelOpacitySlider);
        FrameworkElement panelBlurRow = CreatePercentSliderRow("Dock 栏与侧边面板模糊强度", browse.PanelGlassBlur * 100.0, BrowseSettings.DefaultPanelGlassBlur * 100.0, 0, 200, 10, out Slider panelBlurSlider);
        FrameworkElement panelBrightnessRow = CreatePercentSliderRow("Dock 栏与侧边面板明度", browse.PanelGlassBrightness * 100.0, BrowseSettings.DefaultPanelGlassBrightness * 100.0, 0, 200, 5, out Slider panelBrightnessSlider);
        panel.Children.Add(btnOpacityRow);
        panel.Children.Add(btnBlurRow);
        panel.Children.Add(btnBrightnessRow);
        panel.Children.Add(panelOpacityRow);
        panel.Children.Add(panelBlurRow);
        panel.Children.Add(panelBrightnessRow);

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

        // ---- Phase 6 (decision Q23): on-disk thumbnail cache
        panel.Children.Add(SectionHeader("缩略图磁盘缓存"));
        var thumbSection = new ThumbnailCacheSection(current.ThumbnailCache, ownerHwnd);
        panel.Children.Add(thumbSection.Element);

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
        thumbSection.RefreshStats();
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
        return new SettingsResult(cacheSection.Commit(), browse, background, thumbSection.Commit());
    }

    /// <summary>
    /// Replaces ContentDialog's abrupt built-in SmokeLayerBackground snap with a smooth 220ms
    /// fade on ModalScrim and a synchronized pure-XAML Storyboard entrance (0 -> 1 opacity,
    /// 0.95 -> 1.0 ScaleTransform bloom) triggered on Opened after initial layout finishes.
    /// Avoids ElementCompositionPreview completely so XAML hit-testing and scrolling stay 100% native.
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

        // Start hidden so initial first-open layout never flashes opaque before the 220ms open animation.
        dialog.Opacity = 0.0;
        Storyboard? openStoryboard = null;

        dialog.Loaded += (_, _) => ClearSmokeRectangle(dialog);
        dialog.Opened += (sender, _) =>
        {
            ClearSmokeRectangle(sender);
            onDimChanged?.Invoke(true);

            var duration = new Duration(TimeSpan.FromMilliseconds(220));
            var ease = new CubicEase { EasingMode = EasingMode.EaseOut };
            var sb = new Storyboard { FillBehavior = FillBehavior.Stop };

            dialog.Opacity = 1.0;
            var opacityAnim = new DoubleAnimation
            {
                From = 0.0,
                To = 1.0,
                Duration = duration,
                EasingFunction = ease,
            };
            Storyboard.SetTarget(opacityAnim, dialog);
            Storyboard.SetTargetProperty(opacityAnim, "Opacity");
            sb.Children.Add(opacityAnim);

            if (FindNamedElement<FrameworkElement>(sender, "BackgroundElement") is FrameworkElement card)
            {
                ScaleTransform? scale = card.RenderTransform as ScaleTransform;
                if (scale is null && card.RenderTransform is null)
                {
                    scale = new ScaleTransform { ScaleX = 1.0, ScaleY = 1.0 };
                    card.RenderTransformOrigin = new Point(0.5, 0.5);
                    card.RenderTransform = scale;
                }
                if (scale is not null)
                {
                    scale.ScaleX = 1.0;
                    scale.ScaleY = 1.0;
                    var sx = new DoubleAnimation
                    {
                        From = 0.95,
                        To = 1.0,
                        Duration = duration,
                        EasingFunction = ease,
                    };
                    Storyboard.SetTarget(sx, scale);
                    Storyboard.SetTargetProperty(sx, "ScaleX");
                    sb.Children.Add(sx);

                    var sy = new DoubleAnimation
                    {
                        From = 0.95,
                        To = 1.0,
                        Duration = duration,
                        EasingFunction = ease,
                    };
                    Storyboard.SetTarget(sy, scale);
                    Storyboard.SetTargetProperty(sy, "ScaleY");
                    sb.Children.Add(sy);
                }
            }

            openStoryboard = sb;
            sb.Begin();
        };
        dialog.Closing += (_, _) =>
        {
            openStoryboard?.Stop();
            openStoryboard = null;
            dialog.Opacity = 1.0;
            onDimChanged?.Invoke(false);
        };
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

    private static FrameworkElement CreatePercentSliderRow(string label, double initialPercent, double defaultPercent,
                                                           double min, double max, double step, out Slider slider)
    {
        var s = new Slider
        {
            Minimum = min,
            Maximum = max,
            StepFrequency = step,
            SmallChange = step,
            LargeChange = step * 2,
            Value = Math.Clamp(initialPercent, min, max),
            MaxWidth = 360,
            MinWidth = 280,
            HorizontalAlignment = HorizontalAlignment.Stretch,
            ThumbToolTipValueConverter = new PercentFormatter(),
        };
        var headerText = new TextBlock { VerticalAlignment = VerticalAlignment.Center };
        var resetButton = new Button
        {
            Width = 26,
            Height = 26,
            Padding = new Thickness(0),
            VerticalAlignment = VerticalAlignment.Center,
            HorizontalAlignment = HorizontalAlignment.Right,
            Background = new SolidColorBrush(Colors.Transparent),
            BorderThickness = new Thickness(0),
            CornerRadius = new CornerRadius(4),
            Content = new FontIcon { Glyph = "\uE7A7", FontSize = 12 },
        };
        ToolTipService.SetToolTip(resetButton, string.Create(CultureInfo.InvariantCulture, $"恢复默认 ({Math.Round(defaultPercent):0}%)"));
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(resetButton, $"恢复{label}默认值");

        void SyncState()
        {
            headerText.Text = string.Create(CultureInfo.InvariantCulture, $"{label}：{Math.Round(s.Value):0}%");
            bool isDefault = Math.Abs(s.Value - defaultPercent) < 0.5;
            resetButton.Opacity = isDefault ? 0.35 : 0.9;
            resetButton.IsEnabled = !isDefault;
        }
        SyncState();
        s.ValueChanged += (_, _) => SyncState();
        resetButton.Click += (_, _) => s.Value = defaultPercent;

        var headerRow = new Grid { ColumnSpacing = 8, MaxWidth = 360, HorizontalAlignment = HorizontalAlignment.Left };
        headerRow.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        headerRow.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        headerRow.Children.Add(headerText);
        Grid.SetColumn(resetButton, 1);
        headerRow.Children.Add(resetButton);

        var container = new StackPanel { Spacing = 2, MaxWidth = 360, HorizontalAlignment = HorizontalAlignment.Left };
        container.Children.Add(headerRow);
        container.Children.Add(s);
        slider = s;
        return container;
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

    /// <summary>
    /// Phase 6 (decision Q23): switch, folder (browse / default), size and age limits, live
    /// usage and "clear now" of the on-disk thumbnail cache.
    /// </summary>
    private sealed class ThumbnailCacheSection
    {
        private readonly ThumbnailCacheSettings _settings;
        private readonly nint _owner;
        private readonly ToggleSwitch _enabled;
        private readonly TextBlock _path = new() { TextWrapping = TextWrapping.Wrap, IsTextSelectionEnabled = true, Opacity = 0.85 };
        private readonly NumberBox _size;
        private readonly NumberBox _age;
        private readonly TextBlock _usage = new() { Opacity = 0.85 };
        private readonly Button _clear = new() { Content = "手动清理缓存" };
        private int _statsRequest;

        public ThumbnailCacheSection(ThumbnailCacheSettings current, nint owner)
        {
            _settings = current.Clone();
            _settings.Normalize();
            _owner = owner;
            _enabled = new ToggleSwitch
            {
                Header = "本地磁盘缩略图缓存",
                OnContent = "开启：再次打开同一文件夹时缩略图秒出",
                OffContent = "关闭：只使用内存缓存",
                IsOn = _settings.DiskCacheEnabled,
            };
            _size = new NumberBox
            {
                Header = "缓存大小上限（MB）",
                Minimum = ThumbnailCacheSettings.MinMaxSizeMB,
                Maximum = ThumbnailCacheSettings.MaxMaxSizeMB,
                Value = _settings.MaxSizeMB,
                SmallChange = 64,
                LargeChange = 512,
                SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
                MaxWidth = 280,
                HorizontalAlignment = HorizontalAlignment.Left,
            };
            _age = new NumberBox
            {
                Header = "保存时间上限（天，0 为不限）",
                Minimum = 0,
                Maximum = ThumbnailCacheSettings.MaxMaxAgeDays,
                Value = _settings.MaxAgeDays,
                SmallChange = 1,
                LargeChange = 30,
                SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
                MaxWidth = 280,
                HorizontalAlignment = HorizontalAlignment.Left,
            };
            var browse = new Button { Content = "浏览…" };
            var reset = new Button { Content = "恢复默认" };
            browse.Click += (_, _) =>
            {
                string? picked = NativeGallery.PickFolder(_owner, "选择缩略图缓存文件夹", _settings.EffectiveDirectory);
                if (!string.IsNullOrEmpty(picked))
                {
                    _settings.CacheDirectory = picked;
                    UpdatePath();
                }
            };
            reset.Click += (_, _) =>
            {
                _settings.CacheDirectory = string.Empty;
                UpdatePath();
            };
            _clear.Click += async (_, _) =>
            {
                _clear.IsEnabled = false;
                _usage.Text = "正在清理…";
                bool ok = await Task.Run(NativeGallery.ClearThumbnailCache);
                _clear.IsEnabled = true;
                RefreshStats(ok ? null : "清理未完全成功（部分文件可能正被占用）");
            };
            var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
            buttons.Children.Add(browse);
            buttons.Children.Add(reset);
            var usageRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12 };
            usageRow.Children.Add(_clear);
            _usage.VerticalAlignment = VerticalAlignment.Center;
            usageRow.Children.Add(_usage);

            var element = new StackPanel { Spacing = 10 };
            element.Children.Add(_enabled);
            element.Children.Add(new TextBlock { Text = "缓存位置", Opacity = 0.85 });
            element.Children.Add(_path);
            element.Children.Add(buttons);
            element.Children.Add(_size);
            element.Children.Add(_age);
            element.Children.Add(usageRow);
            element.Children.Add(new TextBlock
            {
                Text = "SD 卡、U 盘、光盘与网络位置上的照片只使用内存缓存，绝不写入磁盘缓存，也绝不向照片所在目录写入任何文件。",
                TextWrapping = TextWrapping.Wrap,
                Opacity = 0.7,
                FontSize = 12,
            });
            Element = element;
            UpdatePath();
        }

        public FrameworkElement Element { get; }

        private void UpdatePath()
        {
            _path.Text = string.IsNullOrWhiteSpace(_settings.CacheDirectory)
                ? $"{ThumbnailCacheSettings.DefaultDirectory}（默认）"
                : _settings.CacheDirectory;
        }

        /// <summary>Usage of the cache in force (reads the folder index off the UI thread).</summary>
        public async void RefreshStats(string? prefix = null)
        {
            int request = ++_statsRequest;
            (ulong bytes, uint entries) = await Task.Run(NativeGallery.ThumbnailCacheStats);
            if (request != _statsRequest)
            {
                return;
            }
            string usage = string.Create(CultureInfo.CurrentCulture,
                $"当前占用：{bytes / (1024.0 * 1024.0):0.0} MB · {entries} 条");
            _usage.Text = prefix is null ? usage : $"{prefix} {usage}";
        }

        public ThumbnailCacheSettings Commit()
        {
            _settings.DiskCacheEnabled = _enabled.IsOn;
            if (!double.IsNaN(_size.Value))
            {
                _settings.MaxSizeMB = (int)Math.Round(_size.Value);
            }
            if (!double.IsNaN(_age.Value))
            {
                _settings.MaxAgeDays = (int)Math.Round(_age.Value);
            }
            _settings.Normalize();
            return _settings;
        }
    }
}
