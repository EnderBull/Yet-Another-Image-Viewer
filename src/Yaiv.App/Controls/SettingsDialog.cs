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
                                      ThumbnailCacheSettings ThumbnailCache);

/// <summary>Category navigation keeps each page's controls alive until the dialog closes.</summary>
internal static partial class SettingsDialog
{
    public static async Task<SettingsResult?> ShowAsync(Window owner, ElementTheme theme, AppSettings current,
                                                        NativeFrameCache? cache, DispatcherQueue dispatcher,
                                                        Action<bool, double> previewZoomMap)
    {
        BrowseSettings browse = current.Browse.Clone();
        browse.Normalize();

        var windowModeRadios = new RadioButtons();
        AutomationProperties.SetName(windowModeRadios, "窗口打开方式");
        AddRadioOption(windowModeRadios, "独立多窗口（默认，方便并排对比）");
        AddRadioOption(windowModeRadios, "单窗口复用（新打开的图片在已有窗口中切换并置顶）");
        windowModeRadios.SelectedIndex = browse.SingleInstance ? 1 : 0;

        var themeRadios = new RadioButtons { Header = "界面主题" };
        themeRadios.Items.Add("跟随 Windows 系统");
        themeRadios.Items.Add("深色");
        themeRadios.Items.Add("浅色");
        themeRadios.SelectedIndex = (int)browse.Theme;

        var backgroundBox = new SettingsComboBox(["柔和棋盘格", "纯黑", "纯白", "深灰"])
            { Header = "透明图片底色", MinWidth = 144 };
        backgroundBox.SelectedIndex = Math.Clamp((int)current.Viewer.TransparencyBackground, 0, 3);

        // ---- frosted glass (4 floating buttons vs. Dock + Left/Right panels)
        const string buttons = "悬浮按钮（4 个）";
        const string panels = "Dock 栏与侧边面板";
        FrameworkElement btnOpacityRow = CreatePercentSliderRow(buttons, "背景不透明度", browse.ButtonGlassOpacity * 100.0, BrowseSettings.DefaultButtonGlassOpacity * 100.0, 0, 100, 5, out Slider btnOpacitySlider);
        FrameworkElement btnBlurRow = CreatePercentSliderRow(buttons, "模糊强度", browse.ButtonGlassBlur * 100.0, BrowseSettings.DefaultButtonGlassBlur * 100.0, 0, 200, 10, out Slider btnBlurSlider);
        FrameworkElement btnBrightnessRow = CreatePercentSliderRow(buttons, "明度", browse.ButtonGlassBrightness * 100.0, BrowseSettings.DefaultButtonGlassBrightness * 100.0, 0, 200, 5, out Slider btnBrightnessSlider);
        FrameworkElement panelOpacityRow = CreatePercentSliderRow(panels, "背景不透明度", browse.PanelGlassOpacity * 100.0, BrowseSettings.DefaultPanelGlassOpacity * 100.0, 0, 100, 5, out Slider panelOpacitySlider);
        FrameworkElement panelBlurRow = CreatePercentSliderRow(panels, "模糊强度", browse.PanelGlassBlur * 100.0, BrowseSettings.DefaultPanelGlassBlur * 100.0, 0, 200, 10, out Slider panelBlurSlider);
        FrameworkElement panelBrightnessRow = CreatePercentSliderRow(panels, "明度", browse.PanelGlassBrightness * 100.0, BrowseSettings.DefaultPanelGlassBrightness * 100.0, 0, 200, 5, out Slider panelBrightnessSlider);

        // ---- controls & browsing
        var wheelRadios = new RadioButtons { Header = "鼠标滚轮" };
        AddRadioOption(wheelRadios, "以鼠标为中心缩放（默认）");
        AddRadioOption(wheelRadios, "切换上一张 / 下一张（按住 Ctrl + 滚轮仍可缩放）");
        AddRadioOption(wheelRadios, "上下滚动图片（Ctrl + 滚轮缩放）");
        wheelRadios.SelectedIndex = (int)browse.Wheel;
        var autoWidth = new CheckBox { Content = "上下滚动模式下，长图自动适应宽度", IsChecked = browse.AutoWidth };
        var remember = new CheckBox { Content = "记住上次窗口的位置、大小和最大化状态", IsChecked = browse.RememberWindow };
        var folders = new RadioButtons { Header = "跨文件夹连续浏览" };
        AddRadioOption(folders, "关闭（默认）");
        AddRadioOption(folders, "连续浏览同级文件夹");
        AddRadioOption(folders, "递归浏览文件夹（优先浏览子文件夹）");
        folders.SelectedIndex = (int)browse.FolderBrowse;
        var folderNote = WrappedText("开启后，在首张或末张短按左右键可切换文件夹。长按连播只在当前文件夹内进行。");
        folderNote.FontSize = 12;
        folderNote.Opacity = 0.75;
        var enlarge = new CheckBox { Content = "适应窗口时允许放大小图", IsChecked = browse.EnlargeSmall };
        var zoomMap = new CheckBox { Content = "放大时显示缩略导航图", IsChecked = browse.ShowZoomMap };
        var mapOpacityRow = CreatePercentSliderRow("", "缩略导航图不透明度", browse.ZoomMapOpacity * 100,
            BrowseSettings.DefaultZoomMapOpacity * 100, BrowseSettings.MinZoomMapOpacity * 100, 100, null, out var mapOpacity);
        mapOpacityRow.Margin = new Thickness(28, 0, 0, 0);
        void UpdateMapToggle()
        {
            bool enabled = zoomMap.IsChecked == true;
            mapOpacityRow.Visibility = enabled ? Visibility.Visible : Visibility.Collapsed;
            previewZoomMap(enabled, mapOpacity.Value / 100);
        }
        UpdateMapToggle();
        zoomMap.Checked += (_, _) => UpdateMapToggle();
        zoomMap.Unchecked += (_, _) => UpdateMapToggle();
        mapOpacity.ValueChanged += (_, _) => previewZoomMap(zoomMap.IsChecked == true, mapOpacity.Value / 100);
        var recycle = new CheckBox { Content = "单图查看时，按一次 Delete 直接移至回收站（Ctrl+Z 撤回）", IsChecked = browse.QuickRecycle };
        var smb = new CheckBox { Content = "允许直接删除 NAS / SMB 网络共享中的文件", IsChecked = browse.AllowSmbDelete };
        var quickSmb = new CheckBox { Content = "单图按一次 Delete 直接删除网络文件，不再确认",
            IsEnabled = browse.AllowSmbDelete, IsChecked = browse.QuickSmbDelete };
        smb.Checked += (_, _) => quickSmb.IsEnabled = true;
        smb.Unchecked += (_, _) => { quickSmb.IsEnabled = false; quickSmb.IsChecked = false; };
        var display = new RadioButtons { Header = "默认看图模式" };
        foreach (var mode in new[] { "普通窗口", "无边框窗口", "全屏" }) AddRadioOption(display, mode);
        display.SelectedIndex = Math.Clamp(browse.WindowDisplay, 0, 2);

        var edge = new CheckBox { Content = "鼠标停在左边缘时展开目录和图片列表", IsChecked = browse.FullScreenEdge };
        var photoInfo = new CheckBox { Content = "在左上角显示图片信息", IsChecked = browse.FullScreenInfo };
        var fields = new Grid { ColumnSpacing = 12, Margin = new Thickness(28, 0, 0, 0) };
        for (int i = 0; i < 3; i++) fields.ColumnDefinitions.Add(new ColumnDefinition());
        fields.RowDefinitions.Add(new RowDefinition());
        fields.RowDefinitions.Add(new RowDefinition());
        foreach (var (flag, label) in new[] {
            (PhotoFields.Name, "文件名"), (PhotoFields.Resolution, "分辨率"), (PhotoFields.Megapixels, "像素数"),
            (PhotoFields.Size, "文件大小"), (PhotoFields.Index, "图片序号"), (PhotoFields.Zoom, "缩放比例") })
        {
            var field = new CheckBox { Content = label, IsChecked = browse.FullScreenFields.HasFlag(flag), MinWidth = 0 };
            Grid.SetRow(field, fields.Children.Count / 3);
            Grid.SetColumn(field, fields.Children.Count % 3);
            field.Click += (_, _) =>
            {
                if (field.IsChecked == true) browse.FullScreenFields |= flag;
                else if (browse.FullScreenFields == flag) field.IsChecked = true;
                else browse.FullScreenFields &= ~flag;
            };
            fields.Children.Add(field);
        }

        var liveToggle = new ToggleSwitch { Header = "识别实况照片", IsOn = browse.DetectLivePhotos && browse.LivePhotoEffect != 4 };
        var liveMode = new ComboBox
        {
            Header = "手动播放默认模式",
            ItemsSource = new[] { "实况 Live", "循环播放", "来回播放", "长曝光" },
            SelectedIndex = browse.LivePhotoEffect is >= 0 and <= 3 ? browse.LivePhotoEffect : 0,
            IsEnabled = liveToggle.IsOn,
        };
        var liveMute = new CheckBox { Content = "手动播放时静音", IsChecked = browse.LivePhotoMuted, IsEnabled = liveToggle.IsOn };
        var liveAuto = new ToggleSwitch { Header = "自动播放（停留 0.5 秒后播放一次，随后恢复原图）", IsOn = browse.LiveAutoPlay };
        var autoMute = new CheckBox { Content = "自动播放时静音", IsChecked = browse.LiveAutoMuted };
        var liveHold = new CheckBox { Content = "左键长按播放实况照片", IsChecked = browse.LiveHold };
        var mouseHold = new CheckBox { Content = liveHold.Content, IsChecked = browse.LiveHold };
        void SyncHold(CheckBox target, CheckBox source)
        {
            if (target.IsChecked != source.IsChecked) target.IsChecked = source.IsChecked;
        }
        liveHold.Checked += (_, _) => SyncHold(mouseHold, liveHold);
        liveHold.Unchecked += (_, _) => SyncHold(mouseHold, liveHold);
        mouseHold.Checked += (_, _) => SyncHold(liveHold, mouseHold);
        mouseHold.Unchecked += (_, _) => SyncHold(liveHold, mouseHold);
        void UpdateLiveOptions()
        {
            liveAuto.IsEnabled = liveMode.IsEnabled = liveMute.IsEnabled = liveToggle.IsOn;
            autoMute.IsEnabled = liveToggle.IsOn && liveAuto.IsOn;
            liveHold.IsEnabled = mouseHold.IsEnabled = liveToggle.IsOn && !browse.Bindings.HoldZoom;
            liveHold.Content = mouseHold.Content = browse.Bindings.HoldZoom
                ? "左键长按播放（按住临时放大优先）" : "左键长按播放实况照片，松开恢复原图";
        }
        liveToggle.Toggled += (_, _) => UpdateLiveOptions();
        liveAuto.Toggled += (_, _) => UpdateLiveOptions();
        var rawToggle = new ToggleSwitch
        {
            Header = "RAW 自动后台精解",
            OnContent = WrappedText("开启：停留或放大后切换为 LibRaw 完整解码"),
            OffContent = WrappedText("关闭：始终显示机内嵌入预览"),
            IsOn = browse.RawAutoRefine,
        };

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
            HorizontalAlignment = HorizontalAlignment.Stretch,
        };
        dockSlider.ThumbToolTipValueConverter = new ScaleFormatter();
        var dockHeader = new TextBlock();
        void UpdateDockHeader() => dockHeader.Text = string.Create(CultureInfo.InvariantCulture, $"放大倍率：{dockSlider.Value:0.0}x");
        UpdateDockHeader();
        dockSlider.Header = dockHeader;
        dockSlider.ValueChanged += (_, _) => UpdateDockHeader();
        dockToggle.Toggled += (_, _) => dockSlider.IsEnabled = dockToggle.IsOn;
        var cacheSection = new CacheSettingsSection(current.Cache, cache);
        BitmapImage? icon = LoadAppIcon();
        using var updates = new CancellationTokenSource();
        using var window = new SettingsWindow(owner, theme, icon);
        var thumbSection = new ThumbnailCacheSection(current.ThumbnailCache, window.Hwnd);

        var shortcutHost = new ContentPresenter { HorizontalContentAlignment = HorizontalAlignment.Stretch };
        Grid layout = CreateLayout(cards =>
            {
                if (cards.Contains(shortcutHost))
                    shortcutHost.Content = CreateShortcutsCard(browse.Bindings, (WheelAction)wheelRadios.SelectedIndex,
                        recycle.IsChecked == true);
            },
            ("常规与窗口", "\uE713", [CreateCard("窗口打开方式", windowModeRadios, remember, display),
                CreateCard("全屏看图", edge, photoInfo, fields), CreateDefaultAppsCard(window)]),
            ("外观与毛玻璃", "\uE790", [CreateCard("主题与画布底色", themeRadios, backgroundBox),
                CreateCard(buttons + "毛玻璃", btnOpacityRow, btnBlurRow, btnBrightnessRow),
                CreateCard(panels + "毛玻璃", panelOpacityRow, panelBlurRow, panelBrightnessRow)]),
            ("浏览与操控", "\uE962", [CreateCard("看图与文件", enlarge, zoomMap, mapOpacityRow, recycle, rawToggle, folders, folderNote),
                CreateCard("实况照片", liveToggle, liveAuto, autoMute, liveMode, liveMute, liveHold),
                CreateCard("网络文件删除", smb, quickSmb,
                    WrappedText("不经过 Windows 回收站，无法用 Ctrl+Z 撤回，文件可能永久丢失。图库和右键删除始终确认。")),
                CreateCard("底部缩略图栏（胶片条）", dockToggle, dockSlider)]),
            ("快捷键与鼠标", "\uE765", CreateBindingsPage(browse.Bindings, wheelRadios, autoWidth, mouseHold, UpdateLiveOptions)),
            ("缓存管理", "\uE7F8", [CreateCard("本地缩略图磁盘缓存", thumbSection.Element),
                CreateCard("内存与预读缓存", cacheSection.Element)]),
            ("关于", "\uE946", [CreateAboutCard(icon), CreateUpdateCard(browse, updates.Token, () => { ((MainWindow)owner).QueueUpdateAfterSettings(); window.SaveAndClose(); }), shortcutHost]));

        bool save;
        try
        {
            cacheSection.Start(dispatcher);
            thumbSection.RefreshStats();
            save = await window.ShowModalAsync(layout);
        }
        finally
        {
            updates.Cancel();
            cacheSection.Stop();
        }
        if (!save)
        {
            return null;
        }

        browse.SingleInstance = windowModeRadios.SelectedIndex == 1;
        browse.Theme = themeRadios.SelectedIndex switch
        {
            1 => AppTheme.Dark,
            2 => AppTheme.Light,
            _ => AppTheme.System,
        };
        browse.Wheel = (WheelAction)Math.Max(0, wheelRadios.SelectedIndex);
        browse.RememberWindow = remember.IsChecked == true;
        browse.FolderBrowse = (FolderBrowseMode)Math.Max(0, folders.SelectedIndex);
        browse.EnlargeSmall = enlarge.IsChecked == true;
        browse.ShowZoomMap = zoomMap.IsChecked == true;
        browse.ZoomMapOpacity = mapOpacity.Value / 100;
        browse.QuickRecycle = recycle.IsChecked == true;
        browse.AllowSmbDelete = smb.IsChecked == true;
        browse.QuickSmbDelete = quickSmb.IsChecked == true;
        browse.AutoWidth = autoWidth.IsChecked == true;
        browse.WindowDisplay = Math.Max(0, display.SelectedIndex);
        browse.FullScreenEdge = edge.IsChecked == true;
        browse.FullScreenInfo = photoInfo.IsChecked == true;
        browse.DetectLivePhotos = liveToggle.IsOn;
        browse.LiveAutoPlay = liveAuto.IsOn;
        browse.LiveAutoMuted = autoMute.IsChecked == true;
        browse.LiveHold = liveHold.IsChecked == true;
        browse.LivePhotoEffect = liveMode.SelectedIndex;
        browse.LivePhotoMuted = liveMute.IsChecked == true;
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

    private const string XamlNamespace = "http://schemas.microsoft.com/winfx/2006/xaml/presentation";

    private static Grid CreateLayout(Action<UIElement[]> prepare, params (string Title, string Glyph, UIElement[] Cards)[] categories)
    {
        var layout = new Grid();
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(168) });
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1) });
        layout.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });

        // The WinUI ListViewItem template supplies the subtle hover pill and 3 px accent indicator.
        var rail = new ListView { SelectionMode = ListViewSelectionMode.Single, Padding = new Thickness(0, 0, 8, 0) };
        AutomationProperties.SetName(rail, "设置分类");
        ScrollViewer.SetHorizontalScrollMode(rail, ScrollMode.Disabled);
        layout.Children.Add(rail);

        var divider = (Border)XamlReader.Load($$"""
            <Border xmlns="{{XamlNamespace}}" Background="{ThemeResource DividerStrokeColorDefaultBrush}" />
            """);
        Grid.SetColumn(divider, 1);
        layout.Children.Add(divider);

        var pages = new ScrollViewer[categories.Length];
        for (int i = 0; i < categories.Length; i++)
        {
            var (title, glyph, cards) = categories[i];
            var navContent = new Grid { ColumnSpacing = 9 };
            navContent.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            navContent.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            navContent.Children.Add(new FontIcon { Glyph = glyph, FontSize = 16 });
            TextBlock navLabel = WrappedText(title);
            navLabel.VerticalAlignment = VerticalAlignment.Center;
            Grid.SetColumn(navLabel, 1);
            navContent.Children.Add(navLabel);
            var item = new CategoryItem
            {
                Content = navContent,
                HorizontalContentAlignment = HorizontalAlignment.Stretch,
                MinHeight = 42,
                Padding = new Thickness(12, 3, 4, 3),
            };
            AutomationProperties.SetName(item, title);
            rail.Items.Add(item);

            var content = new StackPanel { Spacing = 10, Padding = new Thickness(18, 2, 16, 12) };
            TextBlock heading = WrappedText(title);
            heading.FontSize = 24;
            heading.FontWeight = FontWeights.SemiBold;
            heading.Margin = new Thickness(0, 0, 0, 4);
            AutomationProperties.SetHeadingLevel(heading, AutomationHeadingLevel.Level1);
            content.Children.Add(heading);
            foreach (UIElement card in cards)
            {
                content.Children.Add(card);
            }

            var page = new ScrollViewer
            {
                Content = content,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollMode = ScrollMode.Disabled,
                HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
                Visibility = Visibility.Collapsed,
            };
            pages[i] = page;
            Grid.SetColumn(page, 2);
            layout.Children.Add(page);
        }

        rail.SelectionChanged += (_, _) =>
        {
            if (rail.SelectedIndex >= 0) prepare(categories[rail.SelectedIndex].Cards);
            for (int i = 0; i < pages.Length; i++)
            {
                pages[i].Visibility = i == rail.SelectedIndex ? Visibility.Visible : Visibility.Collapsed;
            }
        };
        rail.SelectedIndex = 0;
        return layout;
    }

    private static Border CreateCard(string? title, params UIElement[] elements)
    {
        var card = (Border)XamlReader.Load($$"""
            <Border xmlns="{{XamlNamespace}}" CornerRadius="8" Padding="16,14" BorderThickness="1"
                    Background="{ThemeResource CardBackgroundFillColorDefaultBrush}"
                    BorderBrush="{ThemeResource CardStrokeColorDefaultBrush}" />
            """);
        var panel = new StackPanel { Spacing = 12 };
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

    private static Border CreateShortcutsCard(ViewerBindings bindings, WheelAction wheelAction, bool quickRecycle)
    {
        var keycapStyle = (Style)XamlReader.Load($$"""
            <Style xmlns="{{XamlNamespace}}" TargetType="Border">
                <Setter Property="Background" Value="{ThemeResource SubtleFillColorSecondaryBrush}" />
                <Setter Property="BorderBrush" Value="{ThemeResource ControlStrokeColorDefaultBrush}" />
                <Setter Property="BorderThickness" Value="1" />
                <Setter Property="CornerRadius" Value="5" />
                <Setter Property="Padding" Value="7,3" />
            </Style>
            """);

        string wheel = wheelAction switch
        {
            WheelAction.Navigate => "切换图片", WheelAction.Scroll => "上下滚动图片", _ => "以指针为中心缩放"
        };
        string escape = bindings.Escape == EscapeAction.Back
            ? "全屏和无边框直接返回图库，普通窗口先收起侧栏。" : ViewerBindings.EscapeNames[(int)bindings.Escape];
        var general = CreateShortcutGroup(keycapStyle, "单图查看",
            (["Esc"], escape), (["鼠标滚轮"], wheel + "，Ctrl+滚轮始终缩放。"),
            (["Delete"], quickRecycle ? "移至回收站" : "删除至回收站，快速按两次可跳过确认"),
            (["Ctrl+Z"], "按批次撤回本窗口的删除、移动或复制"));
        var groups = new List<UIElement> { general };
        for (int i = 0; i < bindings.Mouse.Length; i++)
        {
            var action = bindings.Mouse[i];
            string label = i == ViewerBindings.SingleClick && bindings.DragPictureOut
                ? "拖出图片（复制），放大后拖动平移"
                : i == ViewerBindings.SingleClick && bindings.HoldZoom
                ? $"按住临时放大（{ViewerBindings.HoldFactorNames[Array.IndexOf(ViewerBindings.HoldFactors, bindings.HoldZoomFactor)]}），松开恢复"
                : i == 0 && bindings.HoldZoom ? "已启用按住临时放大，双击暂停"
                : action == ViewAction.None && i is 2 or 3 ? (i == 2 ? "返回图库" : "重开原图")
                : ViewerBindings.Names[(int)action];
            general.Children.Add(ShortcutRow(keycapStyle, [ViewerBindings.MouseNames[i]], label));
        }
        foreach (var (title, actions) in ViewerBindings.Groups)
        {
            var rows = new List<(string[], string)>();
            foreach (var action in actions)
            {
                int i = (int)action;
                var labels = new[] { bindings.Keys[i], bindings.AlternateKeys[i] }
                    .Where(key => key != 0).Select(ViewerBindings.Format).ToArray();
                string description = ViewerBindings.Names[i];
                if (action is ViewAction.Previous or ViewAction.Next) description += "，长按连播";
                rows.Add((labels.Length == 0 ? ["未设置"] : labels, description));
            }
            groups.Add(CreateShortcutGroup(keycapStyle, title, [.. rows]));
        }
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

        var container = new StackPanel { Spacing = 2, MaxWidth = 360 };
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

        public ThumbnailCacheSection(ThumbnailCacheSettings current, nint owner)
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
