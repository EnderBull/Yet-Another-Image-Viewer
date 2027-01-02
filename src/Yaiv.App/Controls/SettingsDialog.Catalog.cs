// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    private sealed partial class Preferences
    {
        private void Register()
        {
            int page = 1;
            string group = "";
            var keys = B.Bindings;
            void Add(string id, string name, Func<UIElement> create, string tags = "", string note = "",
                Func<string>? reason = null, bool wide = false) =>
                _entries.Add(new(page,group,name,id,create,tags,note,reason,wide));

            void Toggle(string id, string name, Func<bool> get, Action<bool> set, string tags = "", string note = "",
                Func<string>? reason = null) => Add(id,name,() =>
            {
                var toggle = new ToggleSwitch { IsOn = get(), OnContent = "", OffContent = "",
                    MinWidth = 0, HorizontalAlignment = HorizontalAlignment.Right };
                toggle.Toggled += (_,_) =>
                {
                    if (_disposed || _busy || toggle.IsOn == get()) return;
                    set(toggle.IsOn);
                    Changed();
                };
                _sync.Add(() => { if (toggle.IsOn != get()) toggle.IsOn = get(); });
                return toggle;
            },tags,note,reason);

            void Choice(string id, string name, string[] options, Func<int> get, Action<int> set, string tags = "",
                string note = "", Func<string>? reason = null) => Add(id,name,() =>
            {
                var box = new SettingsComboBox(options) { SelectedIndex = Math.Clamp(get(),0,options.Length-1),
                    HorizontalAlignment = HorizontalAlignment.Stretch, VerticalAlignment = VerticalAlignment.Center, MinWidth = 0 };
                ToolTipService.SetToolTip(box, options[box.SelectedIndex]);
                box.SelectionChanged += (_,_) =>
                {
                    if (_busy || _disposed || box.SelectedIndex < 0 || get() == box.SelectedIndex) return;
                    ToolTipService.SetToolTip(box, options[box.SelectedIndex]);
                    set(box.SelectedIndex);
                    Changed();
                };
                return box;
            },tags + (id.StartsWith("Mouse") ? "" : " " + string.Join(' ', options)),note,reason);

            void Percent(string id, string label, Func<double> get, Action<double> set, double reset, double max,
                double? step, string tags = "")
            {
                string section = group;
                Add(id,label,() =>
                {
                    var row = CreatePercentSliderRow(section,label,get()*100,reset,
                        step == null ? BrowseSettings.MinZoomMapOpacity*100 : 0,max,step,out var slider);
                    if (step == null) _sync.Add(() => slider.IsEnabled = B.ShowZoomMap);
                    slider.ValueChanged += (_,_) =>
                    {
                        if (_busy || _disposed || Math.Abs(slider.Value - get()*100) < 1e-10) return;
                        set(slider.Value/100);
                        Changed();
                    };
                    return row;
                },tags,wide:true);
            }

            group = "打开图片";
            Choice("SingleInstance","窗口打开方式",["独立多窗口","单窗口复用"],()=>B.SingleInstance?1:0,i=>B.SingleInstance=i==1,"多开 启动 置顶");
            Choice("StartInPersonalGallery","直接启动时显示",["欢迎页","我的画廊"],()=>B.StartInPersonalGallery?1:0,i=>B.StartInPersonalGallery=i==1,"启动页面 收藏 图库");
            Choice("WindowDisplay","默认看图模式",["普通窗口","无边框窗口","全屏"],()=>B.WindowDisplay,i=>B.WindowDisplay=i,"启动");
            Toggle("RememberWindow","记住窗口位置、大小和最大化状态",()=>B.RememberWindow,v=>B.RememberWindow=v);
            group = "全屏看图";
            Toggle("FullScreenEdge","鼠标移到左边缘时展开目录和图片列表",()=>B.FullScreenEdge,v=>B.FullScreenEdge=v,"侧栏 缩略图");
            Toggle("FullScreenInfo","在左上角显示图片信息",()=>B.FullScreenInfo,v=>B.FullScreenInfo=v,"照片信息");
            Add("FullScreenFields","图片信息字段",() =>
            {
                var grid = new Grid { ColumnSpacing = 8 };
                for (int i=0;i<3;i++) grid.ColumnDefinitions.Add(new ColumnDefinition());
                for (int i=0;i<2;i++) grid.RowDefinitions.Add(new RowDefinition());
                foreach (var (flag,label) in new[] { (PhotoFields.Name,"文件名"),(PhotoFields.Resolution,"分辨率"),
                    (PhotoFields.Megapixels,"像素数"),(PhotoFields.Size,"文件大小"),(PhotoFields.Index,"图片序号"),(PhotoFields.Zoom,"缩放比例") })
                {
                    var check = new CheckBox { Content=label, IsChecked=B.FullScreenFields.HasFlag(flag), MinWidth=0 };
                    _sync.Add(()=>check.IsEnabled=B.FullScreenInfo);
                    check.Click += (_,_) =>
                    {
                        if (check.IsChecked == true) B.FullScreenFields |= flag;
                        else if (B.FullScreenFields == flag) check.IsChecked=true;
                        else B.FullScreenFields &= ~flag;
                        Changed();
                    };
                    Grid.SetRow(check,grid.Children.Count/3);
                    Grid.SetColumn(check,grid.Children.Count%3);
                    grid.Children.Add(check);
                }
                return grid;
            },"文件名 分辨率 像素数 文件大小 图片序号 缩放比例",wide:true);

            page=2;
            group="缩放与定位";
            Toggle("EnlargeSmall","适应窗口时允许放大小图",()=>B.EnlargeSmall,v=>B.EnlargeSmall=v);
            Toggle("ShowZoomMap","放大时显示缩略导航图",()=>B.ShowZoomMap,v=>{ B.ShowZoomMap=v; _preview(v,B.ZoomMapOpacity); },"小地图 右下角 缩略图");
            Percent("ZoomMapOpacity","缩略导航图不透明度",()=>B.ZoomMapOpacity,v=>{B.ZoomMapOpacity=v;_preview(B.ShowZoomMap,v);},
                BrowseSettings.DefaultZoomMapOpacity*100,100,null,"小地图 右下角 缩略图");
            group="连续浏览";
            Choice("FolderBrowse","跨文件夹连续浏览",["关闭","同级文件夹","递归浏览（优先子文件夹）"],()=>(int)B.FolderBrowse,i=>B.FolderBrowse=(FolderBrowseMode)i,
                "跨目录 切图","首尾短按方向键切换文件夹，长按仅在当前文件夹连播。");
            group="底部缩略图栏 · Dock";
            Toggle("DockMagnify","悬停时跟随放大",()=>B.DockMagnify,v=>B.DockMagnify=v,"胶片条 macOS");
            Add("DockScale","最大放大倍率",() =>
            {
                var slider = new Slider { Minimum=BrowseSettings.MinDockScale,Maximum=BrowseSettings.MaxDockScale,
                    Value=B.DockScale,StepFrequency=.1,SmallChange=.1,LargeChange=.2,ThumbToolTipValueConverter=new ScaleFormatter() };
                var label = WrappedText("");
                label.VerticalAlignment=VerticalAlignment.Center;
                var grid = new Grid { ColumnSpacing=8 };
                grid.ColumnDefinitions.Add(new ColumnDefinition());
                grid.ColumnDefinitions.Add(new ColumnDefinition());
                grid.Children.Add(label);
                Grid.SetColumn(slider,1);
                grid.Children.Add(slider);
                _sync.Add(()=>{slider.IsEnabled=B.DockMagnify;label.Text=$"最大放大倍率　{B.DockScale:0.0}×";});
                AutomationProperties.SetName(slider,"最大放大倍率");
                slider.ValueChanged+=(_,_)=>{if (!_busy) {B.DockScale=slider.Value;Changed();}};
                return grid;
            },"胶片条",wide:true);

            string LiveReason()=>B.DetectLivePhotos?"":"请先开启实况照片识别";
            string HoldReason()=>keys.HoldZoom?"左键已用于临时放大":LiveReason();
            void LiveHold()=>Toggle("LiveHold","左键长按播放实况照片",()=>B.LiveHold,v=>B.LiveHold=v,
                "按住 预览 Live","按住 0.3 秒播放，松开恢复原图。",HoldReason);
            page=3;
            group="识别与自动播放";
            Toggle("DetectLivePhotos","识别实况照片",()=>B.DetectLivePhotos,v=>B.DetectLivePhotos=v,"动态照片 live motion");
            Toggle("LiveAutoPlay","自动播放",()=>B.LiveAutoPlay,v=>B.LiveAutoPlay=v,"live","停留 0.5 秒后播放一次，随后恢复原图。",LiveReason);
            Toggle("LiveAutoMuted","自动播放时静音",()=>B.LiveAutoMuted,v=>B.LiveAutoMuted=v,"声音 live","",
                ()=>!B.LiveAutoPlay?"请先开启自动播放":LiveReason());
            group="手动播放";
            Choice("LivePhotoEffect","手动播放默认模式",["实况 Live","循环播放","来回播放","长曝光"],()=>B.LivePhotoEffect,
                i=>B.LivePhotoEffect=i,"倒放 反向","",LiveReason);
            Toggle("LivePhotoMuted","手动播放时静音",()=>B.LivePhotoMuted,v=>B.LivePhotoMuted=v,"声音 live","只有实况 Live 模式播放声音。",LiveReason);
            LiveHold();

            page=4;
            group="鼠标左键";
            Choice("Mouse4,DragPictureOut","左键操作",ViewerBindings.LeftButtonNames,()=>keys.LeftButtonIndex,i=>keys.LeftButtonIndex=i,
                "拖出图片 复制 拖拽 按住临时放大 文件夹 文档","整图拖出复制，放大后平移。无边框按 Alt 拖窗。");
            LiveHold();
            for(int slot=0;slot<ViewerBindings.SingleClick;slot++)
            {
                int index=slot;
                if (index == ViewerBindings.Middle)
                {
                    group = "中键与侧键";
                    Choice("Mouse1", "中键", ViewerBindings.MiddleButtonNames, () => keys.MiddleButtonIndex,
                        i => keys.MiddleButtonIndex = i, "按住临时放大 滚轮按下");
                    continue;
                }
                Choice("Mouse"+index,ViewerBindings.MouseNames[index],ViewerBindings.Names,()=>(int)keys.Mouse[index],
                    i=>keys.Mouse[index]=(ViewAction)i,"",index==2?"侧键设为无操作时，后退返回图库，前进重开原图。":"",
                    ()=>index==0 && keys.HoldZoom?"临时放大期间停用双击":"");
            }
            group = "按住临时放大";
            string ZoomReason()=>keys.HoldZoom || keys.MiddleHoldZoom ? "" : "请先为左键或中键选择「按住临时放大」";
            Choice("HoldZoomFactor","临时放大倍率",ViewerBindings.HoldFactorNames,()=>Array.IndexOf(ViewerBindings.HoldFactors,keys.HoldZoomFactor),
                i=>keys.HoldZoomFactor=ViewerBindings.HoldFactors[i],"倍数","",ZoomReason);
            Toggle("HideCursorOnHold","临时放大时隐藏鼠标指针",()=>keys.HideCursorOnHold,v=>keys.HideCursorOnHold=v,"光标","",ZoomReason);
            group="滚轮";
            Choice("Wheel","鼠标滚轮",["以指针为中心缩放","切换上一张 / 下一张","上下滚动图片"],()=>(int)B.Wheel,i=>B.Wheel=(WheelAction)i,
                "长图","Ctrl + 滚轮始终缩放。");
            Toggle("AutoWidth","长图自动适应宽度",()=>B.AutoWidth,v=>B.AutoWidth=v,"","",()=>B.Wheel==WheelAction.Scroll?"":"将滚轮设为上下滚动图片后可用");

            Add("@mouseReset","恢复鼠标默认设置",() =>
            {
                var reset = new Button {Content="恢复鼠标默认设置"};
                reset.Click+=(_,_)=>
                {
                    var defaults=new BrowseSettings();
                    keys.Mouse=defaults.Bindings.Mouse;
                    keys.DragPictureOut=false;
                    keys.HoldZoomFactor=defaults.Bindings.HoldZoomFactor;
                    keys.HideCursorOnHold=defaults.Bindings.HideCursorOnHold;
                    B.Wheel=defaults.Wheel;
                    B.AutoWidth=defaults.AutoWidth;
                    B.LiveHold=defaults.LiveHold;
                    Apply(_draft);
                };
                return reset;
            },wide:true);
            page=5;
            group="主键与备用键";
            Choice("Escape","按 Esc 时",ViewerBindings.EscapeNames,()=>(int)keys.Escape,i=>keys.Escape=(EscapeAction)i,
                "返回图库","点击键位后按新键，Delete 清空，Esc 取消。");
            foreach(var (title,actions) in ViewerBindings.Groups)
            {
                group=title;
                foreach(var action in actions)
                {
                    int i=(int)action;
                    Add($"Keys{i},AlternateKeys{i}",ViewerBindings.Names[i],()=>KeyPair(action),
                        action is ViewAction.LiveStop or ViewAction.PlayPause ? "空格 Space" : "");
                }
            }
            group="固定操作";
            Add("@fixed","图库与编辑快捷键",()=>CreateShortcutsCard(B.QuickRecycle),"图库 编辑 批量重命名 撤销 Ctrl+Z Delete F2",wide:true);
            Add("@reset","恢复键盘默认设置",() =>
            {
                var reset = new Button {Content="恢复键盘默认设置"};
                reset.Click+=(_,_)=>{var defaults=new ViewerBindings();keys.Keys=defaults.Keys;keys.AlternateKeys=defaults.AlternateKeys;keys.Escape=defaults.Escape;Apply(_draft);};
                return reset;
            },wide:true);

            page=6;
            group="主题与画布";
            Choice("Theme","界面主题",["跟随 Windows 系统","深色","浅色"],()=>(int)B.Theme,i=>B.Theme=(AppTheme)i);
            Choice("TransparencyBackground","透明图片底色",["柔和棋盘格","纯黑","纯白","深灰"],()=>(int)_draft.Viewer.TransparencyBackground,
                i=>_draft.Viewer.TransparencyBackground=(BackgroundMode)i,"透明通道");
            group="悬浮按钮";
            Percent("ButtonGlassOpacity","背景不透明度",()=>B.ButtonGlassOpacity,v=>B.ButtonGlassOpacity=v,BrowseSettings.DefaultButtonGlassOpacity*100,100,5);
            Percent("ButtonGlassBlur","模糊强度",()=>B.ButtonGlassBlur,v=>B.ButtonGlassBlur=v,BrowseSettings.DefaultButtonGlassBlur*100,200,10);
            Percent("ButtonGlassBrightness","明度",()=>B.ButtonGlassBrightness,v=>B.ButtonGlassBrightness=v,BrowseSettings.DefaultButtonGlassBrightness*100,200,5,"亮度");
            group="Dock 栏与侧边面板";
            Percent("PanelGlassOpacity","背景不透明度",()=>B.PanelGlassOpacity,v=>B.PanelGlassOpacity=v,BrowseSettings.DefaultPanelGlassOpacity*100,100,5);
            Percent("PanelGlassBlur","模糊强度",()=>B.PanelGlassBlur,v=>B.PanelGlassBlur=v,BrowseSettings.DefaultPanelGlassBlur*100,200,10);
            Percent("PanelGlassBrightness","明度",()=>B.PanelGlassBrightness,v=>B.PanelGlassBrightness=v,BrowseSettings.DefaultPanelGlassBrightness*100,200,5,"亮度");

            page=7;
            group="删除与撤回";
            Toggle("QuickRecycle","单图按一次 Delete 直接移至回收站",()=>B.QuickRecycle,v=>B.QuickRecycle=v,"本地 快速 删除","Ctrl + Z 可撤回。");
            group="网络文件删除";
            Toggle("AllowSmbDelete","允许删除 NAS / SMB 共享文件",()=>B.AllowSmbDelete,v=>{B.AllowSmbDelete=v;if(!v) B.QuickSmbDelete=false;},
                "局域网","不经过 Windows 回收站，不能撤回，文件可能永久丢失。");
            Toggle("QuickSmbDelete","单图按一次 Delete 直接删除网络文件",()=>B.QuickSmbDelete,v=>B.QuickSmbDelete=v,
                "NAS SMB","图库和右键删除始终确认。",()=>B.AllowSmbDelete?"":"请先允许删除网络共享文件");
            group="默认应用";
            Add("@apps","系统文件关联",()=>CreateDefaultAppsCard(_window),"打开方式 格式 注册",wide:true);
            page=8;
            group="解码";
            Toggle("RawAutoRefine","RAW 自动后台精解",()=>B.RawAutoRefine,v=>B.RawAutoRefine=v,
                "DNG 预览 LibRaw","开启后停留或放大时完整解码，关闭后保留相机预览。");
            group="缩略图磁盘缓存";
            Add("ThumbnailCache",group,()=>
            {
                _disk=new ThumbnailCacheSection(_draft.ThumbnailCache,_window.Hwnd,Changed);
                _disk.RefreshStats();
                return _disk.Element;
            },"路径 目录 清理 大小 保存时间 天",wide:true);
            group="内存与预读缓存";
            Add("Cache",group,()=>
            {
                _memory=new CacheSettingsSection(_draft.Cache,_native,Changed);
                return _memory.Element;
            },"临时 释放 连播 内存不足",wide:true);
            page=10;
            group="盯帧";
            Add("@about","关于盯帧",()=>CreateAboutCard(LoadAppIcon()),"版本 GitHub",wide:true);
            group="资源管理器";
            Add("@thumbnails","缩略图检测与修复",CreateThumbnailCheck,"资源管理器 注册 安装 修复 TIFF 缩略图",wide:true);
            group="检查更新";
            Add("CheckForUpdates,IgnoredRelease","软件更新",()=>CreateUpdateCard(B,_lifetime.Token,_owner,_window,Changed),"自动更新 忽略版本",wide:true);
        }
    }
}
