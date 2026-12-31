// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Runtime.InteropServices;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Markup;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Animation;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.Foundation;
using Yaiv.App.Interop;
using Yaiv.App.Settings;
using Rectangle = Microsoft.UI.Xaml.Shapes.Rectangle;

namespace Yaiv.App.Controls;

/// <summary>What the unified settings dialog returns on "保存".</summary>
internal sealed record SettingsResult(CacheSettings Cache, BrowseSettings Browse, BackgroundMode TransparencyBackground,
                                      ThumbnailCacheSettings ThumbnailCache, Func<string?> CommitLibrary);

/// <summary>Category navigation keeps each page's controls alive until the dialog closes.</summary>
internal static partial class SettingsDialog
{
    public static async Task<SettingsResult?> ShowAsync(Window owner, ElementTheme theme, AppSettings current,
                                                        NativeFrameCache? cache, DispatcherQueue dispatcher,
                                                        Action<bool, double> previewZoomMap)
    {
        var library = new PreferenceLibrary();
        using var window = new SettingsWindow(owner, theme, LoadAppIcon(), library);
        using var panel = new Preferences(window, library, current, previewZoomMap, cache, dispatcher,
            (MainWindow)owner);
        if (!await window.ShowModalAsync(panel.Layout)) return null;
        return panel.Result();
    }

    private const string XamlNamespace = "http://schemas.microsoft.com/winfx/2006/xaml/presentation";

    private static Border CreateCard(string? title, params UIElement[] elements)
    {
        var card = new Border();
        var panel = new StackPanel { Spacing = 6 };
        if (title is not null)
        {
            TextBlock heading = WrappedText(title);
            heading.FontSize = 16;
            heading.FontWeight = FontWeights.SemiBold;
            AutomationProperties.SetHeadingLevel(heading, AutomationHeadingLevel.Level2);
            panel.Children.Add(heading);
        }
        foreach (UIElement element in elements)
        {
            panel.Children.Add(element);
        }
        card.Child = panel;
        return card;
    }

    private static Border CreateAboutCard(BitmapImage? icon)
    {
        var identity = new Grid();
        if (icon is not null)
        {
            identity.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(64) });
            identity.ColumnSpacing = 14;
            var image = new Image { Width = 64, Height = 64, Source = icon };
            AutomationProperties.SetName(image, "盯帧应用图标");
            identity.Children.Add(image);
        }
        identity.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });

        var details = new StackPanel { Spacing = 4, VerticalAlignment = VerticalAlignment.Center };
        TextBlock title = WrappedText("盯帧 | Yet Another Image Viewer");
        title.FontSize = 18;
        title.FontWeight = FontWeights.SemiBold;
        details.Children.Add(title);
        details.Children.Add(WrappedText($"版本 {ReleaseUpdates.LocalLabel}"));
        Grid.SetColumn(details, identity.ColumnDefinitions.Count - 1);
        identity.Children.Add(details);

        return CreateCard(null, identity,
            WrappedText("Windows 11 原生极速、全格式、真 HDR 看图软件"),
            WrappedText("GNU General Public License v3.0 (GPL-3.0)"),
            new HyperlinkButton
            {
                Content = "GitHub 项目主页",
                NavigateUri = new Uri("https://github.com/EnderBull/Yet-Another-Image-Viewer"),
            });
    }

    private static Border CreateShortcutsCard(bool quickRecycle)
    {
        var keycapStyle = (Style)XamlReader.Load($$"""
            <Style xmlns="{{XamlNamespace}}" TargetType="Border">
                <Setter Property="Background" Value="{ThemeResource SubtleFillColorSecondaryBrush}" />
                <Setter Property="BorderBrush" Value="{ThemeResource ControlStrokeColorDefaultBrush}" />

                <Setter Property="CornerRadius" Value="5" />
                <Setter Property="Padding" Value="7,3" />
            </Style>
            """);

        var general = CreateShortcutGroup(keycapStyle, "单图查看",
            (["Delete"], quickRecycle ? "移至回收站" : "删除至回收站，快速按两次可跳过确认"),
            (["Ctrl+Z"], "按批次撤回本窗口的删除、移动或复制"));
        var groups = new List<UIElement> { general };
        groups.Add(
            CreateShortcutGroup(keycapStyle, "缩略图图库与编辑",
                (["Ctrl+C", "Ctrl+X", "Ctrl+V"], "图库：复制、剪切、粘贴图片文件"),
                (["Ctrl+A", "Esc"], "图库：全选 / 取消选择"),
                (["Enter"], "图库：打开焦点图片或第一张已选图片"),
                (["F2"], "图库：重命名 / 批量重命名"),
                (["Ctrl+滚轮"], "图库：调节缩略图卡片大小"),
                (["Ctrl+Z", "Ctrl+Y"], "编辑：撤销 / 重做"),
                (["Ctrl+S"], "编辑：保存编辑结果"),
                (["V"], "编辑：切换到选择工具"),
                (["长按 Space"], "编辑：按住对比原图"),
                (["Esc"], "编辑：先取消批注选中或回到选择工具，再按可退出编辑")));
        return CreateCard("当前快捷键说明", [.. groups]);
    }

    private static StackPanel CreateShortcutGroup(Style keycapStyle, string title, params (string[] Keys, string Description)[] shortcuts)
    {
        var group = new StackPanel { Spacing = 8 };
        TextBlock heading = WrappedText(title);
        heading.FontWeight = FontWeights.SemiBold;
        AutomationProperties.SetHeadingLevel(heading, AutomationHeadingLevel.Level3);
        group.Children.Add(heading);
        foreach (var (keys, description) in shortcuts)
            group.Children.Add(ShortcutRow(keycapStyle, keys, description));
        return group;
    }

    private static Grid ShortcutRow(Style keycapStyle, string[] keys, string description)
    {
        var row = new Grid { ColumnSpacing = 10 };
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        var badges = new StackPanel { Spacing = 4, VerticalAlignment = VerticalAlignment.Center };
        foreach (string key in keys)
        {
            badges.Children.Add(new Border { Style = keycapStyle, HorizontalAlignment = HorizontalAlignment.Left,
                Child = new TextBlock { Text = key, FontSize = 12, TextWrapping = TextWrapping.Wrap } });
        }
        row.Children.Add(badges);
        TextBlock details = WrappedText(description);
        details.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(details, 1);
        row.Children.Add(details);
        return row;
    }

    internal static BitmapImage? LoadAppIcon()
    {
        string iconPath = Path.Combine(AppContext.BaseDirectory, "Assets", "app-icon-512.png");
        try
        {
            using FileStream file = File.OpenRead(iconPath);
            using var stream = file.AsRandomAccessStream();
            var icon = new BitmapImage();
            icon.SetSource(stream);
            return icon;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or COMException)
        {
            return null;
        }
    }

    private static TextBlock WrappedText(string text) => new() { Text = text, TextWrapping = TextWrapping.Wrap };

    internal static void AddRadioOption(RadioButtons group, string text)
    {
        var option = new RadioButton { Content = WrappedText(text) };
        AutomationProperties.SetName(option, text);
        group.Items.Add(option);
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

    private static FrameworkElement CreatePercentSliderRow(string group, string label, double initialPercent, double defaultPercent,
                                                           double min, double max, double? step, out Slider slider)
    {
        var formatter = new PercentFormatter { Continuous = step is null };
        var s = new Slider
        {
            Minimum = min,
            Maximum = max,
            // This WinUI build divides by StepFrequency, even when it is zero.
            // A binary step of 2^-52 preserves every double in the 10–100% range.
            StepFrequency = step ?? Math.ScaleB(1.0, -52),
            SmallChange = step ?? 1,
            LargeChange = step * 2 ?? 10,
            Value = Math.Clamp(initialPercent, min, max),
            MaxWidth = 360,
            HorizontalAlignment = HorizontalAlignment.Stretch,
            ThumbToolTipValueConverter = formatter,
        };
        var headerText = new TextBlock { VerticalAlignment = VerticalAlignment.Center, TextWrapping = TextWrapping.Wrap };
        AutomationProperties.SetName(s, group + label);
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
        AutomationProperties.SetName(resetButton, $"恢复{group}{label}默认值");

        void SyncState()
        {
            headerText.Text = $"{label}：{formatter.Format(s.Value)}";
            bool isDefault = step is null ? s.Value == defaultPercent : Math.Abs(s.Value - defaultPercent) < 0.5;
            resetButton.Opacity = isDefault ? 0.35 : 0.9;
            resetButton.IsEnabled = !isDefault;
        }
        SyncState();
        s.ValueChanged += (_, _) => SyncState();
        resetButton.Click += (_, _) => s.Value = defaultPercent;

        var headerRow = new Grid { ColumnSpacing = 8 };
        headerRow.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        headerRow.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        headerRow.Children.Add(headerText);
        Grid.SetColumn(resetButton, 1);
        headerRow.Children.Add(resetButton);

        var container = new Grid { ColumnSpacing = 8 };
        container.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        container.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        Grid.SetColumn(s, 1);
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
        public bool Continuous { get; init; }
        public string Format(double value) => value.ToString(Continuous ? "0.#" : "0", CultureInfo.InvariantCulture) + "%";

        public object Convert(object value, Type targetType, object parameter, string language) =>
            value is double d ? Format(d) : value;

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
        private readonly TextBlock _pathMessage = new() { TextWrapping = TextWrapping.Wrap, Visibility = Visibility.Collapsed };
        private readonly NumberBox _size;
        private readonly NumberBox _age;
        private readonly TextBlock _usage = new() { Opacity = 0.85, TextWrapping = TextWrapping.Wrap };
        private readonly Button _clear = new() { Content = "手动清理缓存" };
        private int _statsRequest;

        public ThumbnailCacheSection(ThumbnailCacheSettings current, nint owner, Action changed)
        {
            _settings = current.Clone();
            _settings.Normalize();
            _owner = owner;
            _enabled = new ToggleSwitch
            {
                Header = "本地磁盘缩略图缓存",
                OnContent = WrappedText("开启：再次打开同一文件夹时缩略图秒出"),
                OffContent = WrappedText("关闭：只使用内存缓存"),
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
                    if (NativeGallery.IsRemovableDrive(picked))
                    {
                        ShowPathMessage("请选择本机固定磁盘上的文件夹。");
                        return;
                    }
                    _settings.CacheDirectory = picked;
                    changed();
                    UpdatePath();
                }
            };
            reset.Click += (_, _) =>
            {
                _settings.CacheDirectory = string.Empty;
                changed();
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
            var usageRow = new Grid { ColumnSpacing = 12 };
            usageRow.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            usageRow.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            usageRow.Children.Add(_clear);
            _usage.VerticalAlignment = VerticalAlignment.Center;
            Grid.SetColumn(_usage, 1);
            usageRow.Children.Add(_usage);

            var element = new StackPanel { Spacing = 10 };
            element.Children.Add(_enabled);
            element.Children.Add(new TextBlock { Text = "缓存位置", Opacity = 0.85 });
            element.Children.Add(_path);
            element.Children.Add(buttons);
            element.Children.Add(_pathMessage);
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
            _enabled.Toggled += (_,_) => changed();
            _size.ValueChanged += (_,_) => changed();
            _age.ValueChanged += (_,_) => changed();
            UpdatePath();
        }

        public FrameworkElement Element { get; }

        private void UpdatePath()
        {
            _path.Text = string.IsNullOrWhiteSpace(_settings.CacheDirectory)
                ? $"{ThumbnailCacheSettings.DefaultDirectory}（默认）"
                : _settings.CacheDirectory;
            ShowPathMessage(NativeGallery.IsRemovableDrive(_settings.EffectiveDirectory)
                ? "该位置不可用于磁盘缓存，目前只使用内存缓存。"
                : null);
        }

        private void ShowPathMessage(string? message)
        {
            _pathMessage.Text = message ?? string.Empty;
            _pathMessage.Visibility = message is null ? Visibility.Collapsed : Visibility.Visible;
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
