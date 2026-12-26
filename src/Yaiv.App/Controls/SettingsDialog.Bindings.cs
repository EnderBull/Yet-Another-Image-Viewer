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
    private static Border CreateBindingsCard(ViewerBindings bindings, RadioButtons wheel, CheckBox autoWidth)
    {
        var panel = new StackPanel { Spacing = 8 };
        var mouse = new List<ComboBox>();
        var keys = new List<Button>();
        var hint = new TextBlock { TextWrapping = TextWrapping.Wrap, Opacity = .8 };
        const string help = "点击右侧按键后，按字母、数字、方向键或 F1–F12，可搭配 Ctrl、Shift。退格清空，Esc 取消。";
        hint.Text = help;
        void Row(string name, Control control)
        {
            var row = new Grid();
            row.Children.Add(new TextBlock { Text = name, VerticalAlignment = VerticalAlignment.Center });
            control.HorizontalAlignment = HorizontalAlignment.Right;
            control.HorizontalContentAlignment = HorizontalAlignment.Center;
            control.Width = 180;
            AutomationProperties.SetName(control, name);
            row.Children.Add(control);
            panel.Children.Add(row);
        }

        panel.Children.Add(wheel);
        panel.Children.Add(autoWidth);
        for (int i = 0; i < bindings.Mouse.Length; i++)
        {
            int slot = i;
            var combo = new ComboBox { ItemsSource = ViewerBindings.Names, SelectedIndex = (int)bindings.Mouse[i] };
            combo.SelectionChanged += (_, _) =>
            {
                if (combo.SelectedIndex >= 0) bindings.Mouse[slot] = (ViewAction)combo.SelectedIndex;
            };
            mouse.Add(combo);
            Row(ViewerBindings.MouseNames[i], combo);
        }

        panel.Children.Add(new TextBlock
        {
            Text = "侧键设为「无操作」时，后退键返回图库，前进键重新打开刚才的图片。",
            TextWrapping = TextWrapping.Wrap, Opacity = .8
        });
        panel.Children.Add(hint);
        Button? armed = null;
        void Refresh()
        {
            for (int i = 0; i < keys.Count; i++)
                keys[i].Content = keys[i] == armed ? "请按键…" :
                    bindings.Label((ViewAction)(i + 1)) is { Length: > 0 } text ? text : "未设置";
        }
        static bool Down(VirtualKey key) => InputKeyboardSource.GetKeyStateForCurrentThread(key).HasFlag(CoreVirtualKeyStates.Down);
        for (int i = 1; i < bindings.Keys.Length; i++)
        {
            int index = i;
            var button = new Button();
            keys.Add(button);
            Row(ViewerBindings.Names[i], button);
            button.Click += (_, _) =>
            {
                armed = armed == button ? null : button;
                hint.Text = help;
                button.Focus(FocusState.Programmatic);
                Refresh();
            };
            button.LostFocus += (_, _) => { if (armed == button) { armed = null; Refresh(); } };
            button.PreviewKeyDown += (_, e) =>
            {
                if (armed != button || e.Key == VirtualKey.Tab) return;
                e.Handled = true;
                if (e.KeyStatus.WasKeyDown || e.Key is VirtualKey.Control or VirtualKey.Shift) return;
                int chord = ViewerBindings.Chord(e.Key, Down(VirtualKey.Control), Down(VirtualKey.Shift));
                var existing = bindings.Lookup(chord);
                string? error = null;
                if (e.Key == VirtualKey.Back) bindings.Keys[index] = 0;
                else if (e.Key != VirtualKey.Escape)
                {
                    if (!ViewerBindings.Allowed(chord) || Down(VirtualKey.Menu) || Down(VirtualKey.LeftWindows) || Down(VirtualKey.RightWindows))
                        error = "该组合已保留或不受支持，请换一个按键。";
                    else if (existing != ViewAction.None && (int)existing != index)
                        error = $"已用于「{ViewerBindings.Names[(int)existing]}」，请先清空原绑定。";
                    else bindings.Keys[index] = chord;
                }
                hint.Text = error ?? help;
                if (error == null) armed = null;
                Refresh();
            };
        }
        Refresh();
        var reset = new Button { Content = "恢复本页默认设置" };
        reset.Click += (_, _) =>
        {
            var defaults = new ViewerBindings();
            bindings.Keys = defaults.Keys;
            for (int i = 0; i < mouse.Count; i++) mouse[i].SelectedIndex = (int)defaults.Mouse[i];
            wheel.SelectedIndex = (int)new BrowseSettings().Wheel;
            autoWidth.IsChecked = new BrowseSettings().AutoWidth;
            armed = null;
            hint.Text = help;
            Refresh();
        };
        panel.Children.Add(reset);
        return CreateCard("单图查看", panel);
    }
}
