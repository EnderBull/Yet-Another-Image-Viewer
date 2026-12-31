// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Windows.System;
using Windows.UI.Core;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    private static UIElement[] CreateBindingsPage(ViewerBindings bindings, RadioButtons wheel, CheckBox autoWidth, CheckBox liveHold, Action updateLive)
    {
        var defaults = new ViewerBindings();
        var mouse = new List<ComboBox>();
        var keys = new List<(Button Button, ViewAction Action, bool Alternate)>();
        Button? armed = null;
        TextBlock? message = null;

        static Button RestoreButton(string name, Action restore)
        {
            var button = new Button
            {
                Content = new FontIcon { Glyph = "\uE72C", FontSize = 14 },
                Width = 32, Height = 32, Padding = new Thickness(0)
            };
            string label = $"恢复「{name}」默认设置";
            AutomationProperties.SetName(button, label);
            ToolTipService.SetToolTip(button, label);
            button.Click += (_, _) => restore();
            return button;
        }

        static Grid Row(string name, Button reset)
        {
            var row = new Grid { ColumnSpacing = 6 };
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(2, GridUnitType.Star) });
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var label = WrappedText(name);
            label.VerticalAlignment = VerticalAlignment.Center;
            row.Children.Add(label);
            Grid.SetColumn(reset, 2);
            row.Children.Add(reset);
            return row;
        }

        static ComboBox Choice(Panel parent, string name, string[] choices, int selected, int original, Action<int> change)
        {
            var combo = new SettingsComboBox(choices) { SelectedIndex = selected, HorizontalAlignment = HorizontalAlignment.Stretch };
            AutomationProperties.SetName(combo, name);
            combo.SelectionChanged += (_, _) =>
            {
                if (combo.SelectedIndex >= 0) change(combo.SelectedIndex);
            };
            var row = Row(name, RestoreButton(name, () => combo.SelectedIndex = original));
            Grid.SetColumn(combo, 1);
            row.Children.Add(combo);
            parent.Children.Add(row);
            return combo;
        }

        var escapeRow = new StackPanel { Spacing = 6 };
        var escape = Choice(escapeRow, "按 Esc 时", ViewerBindings.EscapeNames, (int)bindings.Escape, 0,
            value => bindings.Escape = (EscapeAction)value);
        var detail = WrappedText("默认全屏和无边框按一次 Esc 返回图库，普通窗口先收起侧栏。直接关闭适用于普通、无边框和全屏看图。");
        detail.Opacity = 0.75;
        detail.FontSize = 12;
        escapeRow.Children.Add(detail);

        var pointer = new StackPanel { Spacing = 8 };
        pointer.Children.Add(wheel);
        pointer.Children.Add(autoWidth);
        for (int i = 0; i < ViewerBindings.SingleClick; i++)
        {
            int slot = i;
            mouse.Add(Choice(pointer, ViewerBindings.MouseNames[i], ViewerBindings.Names,
                (int)bindings.Mouse[i], (int)defaults.Mouse[i], value => bindings.Mouse[slot] = (ViewAction)value));
        }
        pointer.Children.Add(WrappedText("侧键设为「无操作」时，后退返回图库，前进重开原图。"));
        pointer.Children.Add((Border)Microsoft.UI.Xaml.Markup.XamlReader.Load($$"""
            <Border xmlns="{{XamlNamespace}}" Background="{ThemeResource DividerStrokeColorDefaultBrush}"
                    Height="1" Margin="0,6" />
            """));
        var left = Choice(pointer, ViewerBindings.MouseNames[ViewerBindings.SingleClick], ViewerBindings.LeftButtonNames,
            bindings.LeftButtonIndex, defaults.LeftButtonIndex, value => bindings.LeftButtonIndex = value);
        var hold = new StackPanel { Spacing = 6 };
        var factors = ViewerBindings.HoldFactors;
        var factor = Choice(hold, "临时放大倍率", ViewerBindings.HoldFactorNames,
            Array.IndexOf(factors, bindings.HoldZoomFactor), Array.IndexOf(factors, defaults.HoldZoomFactor),
            value => bindings.HoldZoomFactor = factors[value]);
        var hideCursor = new CheckBox { Content = "临时放大时隐藏鼠标指针", IsChecked = bindings.HideCursorOnHold };
        hideCursor.Checked += (_, _) => bindings.HideCursorOnHold = true;
        hideCursor.Unchecked += (_, _) => bindings.HideCursorOnHold = false;
        hold.Children.Add(hideCursor);
        hold.Children.Add(WrappedText("按住左键放大指针所在区域，移动查看细节，松开恢复。图片超出窗口时可拖动平移。启用此功能后暂停左键双击。"));
        pointer.Children.Add(hold);
        var dragNote = WrappedText("整张图片可见时，按住左键拖到文件夹可复制原文件，拖到支持图片的文档可插入图片。放大后优先平移，无边框窗口可按住 Alt 拖动窗口。");
        pointer.Children.Add(dragNote);
        pointer.Children.Add(liveHold);
        var clickNote = WrappedText("其他左键操作在单击时触发。单击和双击动作不同时，单击会等待双击判定。拖动图片不会触发单击。");
        pointer.Children.Add(clickNote);
        void UpdateLeftButton()
        {
            hold.Visibility = bindings.HoldZoom ? Visibility.Visible : Visibility.Collapsed;
            dragNote.Visibility = bindings.DragPictureOut ? Visibility.Visible : Visibility.Collapsed;
            clickNote.Visibility = bindings.HoldZoom || bindings.DragPictureOut ? Visibility.Collapsed : Visibility.Visible;
            mouse[0].IsEnabled = !bindings.HoldZoom;
            updateLive();
        }
        left.SelectionChanged += (_, _) => UpdateLeftButton();
        UpdateLeftButton();

        void Refresh(Button? capture = null, TextBlock? error = null, string? text = null)
        {
            armed = capture;
            if (message != null) message.Visibility = Visibility.Collapsed;
            message = error;
            if (message != null && text != null)
            {
                message.Text = text;
                message.Visibility = Visibility.Visible;
            }
            foreach (var (button, action, alternate) in keys)
            {
                int key = (alternate ? bindings.AlternateKeys : bindings.Keys)[(int)action];
                string label = button == armed ? "请按键…" : key == 0 ? "未设置" : ViewerBindings.Format(key);
                if (button.Content is TextBlock block && block.Text != label)
                {
                    block.Text = label;
                    AutomationProperties.SetName(button, $"{ViewerBindings.Names[(int)action]}{(alternate ? "备用键" : "主键")} {label}");
                }
            }
        }

        static bool Down(VirtualKey key) => InputKeyboardSource.GetKeyStateForCurrentThread(key).HasFlag(CoreVirtualKeyStates.Down);
        Button KeyButton(ViewAction action, bool alternate, TextBlock feedback)
        {
            var button = new Button
            {
                HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Center,
                Padding = new Thickness(3, 5, 3, 5), MinHeight = 32,
                Content = new TextBlock { FontSize = 12, TextWrapping = TextWrapping.Wrap, TextAlignment = TextAlignment.Center }
            };
            keys.Add((button, action, alternate));
            ToolTipService.SetToolTip(button, (alternate ? "备用键" : "主键") + " · 可搭配 Ctrl、Shift，Delete 清空，Esc 取消");
            button.Click += (_, _) =>
            {
                button.Focus(FocusState.Programmatic);
                Refresh(armed == button ? null : button);
            };
            button.LostFocus += (_, _) => { if (armed == button) Refresh(); };
            button.PreviewKeyDown += (_, e) =>
            {
                if (armed != button || e.Key == VirtualKey.Tab) return;
                e.Handled = true;
                if (e.KeyStatus.WasKeyDown || e.Key is VirtualKey.Control or VirtualKey.Shift) return;
                if (e.Key == VirtualKey.Escape) { Refresh(); return; }
                bool ctrl = Down(VirtualKey.Control), shift = Down(VirtualKey.Shift);
                int chord = e.Key == VirtualKey.Delete && !ctrl && !shift ? 0 : ViewerBindings.Chord(e.Key, ctrl, shift);
                string? error = Down(VirtualKey.Menu) || Down(VirtualKey.LeftWindows) || Down(VirtualKey.RightWindows)
                    ? "请使用 Ctrl 或 Shift 组合键。"
                    : e.Key == VirtualKey.Insert ? "不支持 Insert。使用小键盘数字时，请先开启 Num Lock。"
                    : bindings.Assign(action, alternate, chord);
                if (error == null) Refresh();
                else Refresh(button, feedback, error);
            };
            return button;
        }

        var template = CreateSectionTemplate();
        var page = new List<UIElement>
        {
            CreateSection(template, "鼠标与滚轮", pointer),
            WrappedText("点击主键或备用键后按新键。Delete 清空，Esc 取消，右侧按钮恢复本项。")
        };
        foreach (var (title, actions) in ViewerBindings.Groups)
        {
            var group = new StackPanel { Spacing = 8 };
            if (actions.Contains(ViewAction.FullScreen)) group.Children.Add(escapeRow);
            foreach (var action in actions)
            {
                string name = ViewerBindings.Names[(int)action];
                var feedback = WrappedText("");
                feedback.Visibility = Visibility.Collapsed;
                var row = Row(name, RestoreButton(name, () => Refresh(null, feedback, bindings.Restore(action))));
                var pair = new Grid { ColumnSpacing = 6 };
                pair.ColumnDefinitions.Add(new ColumnDefinition());
                pair.ColumnDefinitions.Add(new ColumnDefinition());
                pair.Children.Add(KeyButton(action, false, feedback));
                var second = KeyButton(action, true, feedback);
                Grid.SetColumn(second, 1);
                pair.Children.Add(second);
                Grid.SetColumn(pair, 1);
                row.Children.Add(pair);
                group.Children.Add(row);
                group.Children.Add(feedback);
            }
            page.Add(CreateSection(template, title, group));
        }
        Refresh();
        var reset = new Button { Content = "恢复本页默认设置" };
        reset.Click += (_, _) =>
        {
            bindings.Keys = [.. defaults.Keys];
            bindings.AlternateKeys = [.. defaults.AlternateKeys];
            escape.SelectedIndex = (int)defaults.Escape;
            for (int i = 0; i < mouse.Count; i++) mouse[i].SelectedIndex = (int)defaults.Mouse[i];
            left.SelectedIndex = defaults.LeftButtonIndex;
            factor.SelectedIndex = Array.IndexOf(factors, defaults.HoldZoomFactor);
            hideCursor.IsChecked = defaults.HideCursorOnHold;
            var browse = new BrowseSettings();
            wheel.SelectedIndex = (int)browse.Wheel;
            autoWidth.IsChecked = browse.AutoWidth;
            Refresh();
        };
        page.Add(reset);
        return [.. page];
    }
}
