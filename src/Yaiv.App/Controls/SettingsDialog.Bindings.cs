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
    private sealed partial class Preferences
    {
        private StackPanel KeyPair(ViewAction action)
        {
            var bindings = B.Bindings;
            var group = new StackPanel { Spacing = 2 };
            var feedback = WrappedText("");
            feedback.Visibility = Visibility.Collapsed;
            var keys = new List<(Button Button, ViewAction Action, bool Alternate)>();
            Button? armed = null;
            TextBlock? message = null;

            static Button RestoreButton(string name, Action restore)
            {
                var button = new Button
                {
                    Content = new FontIcon { Glyph = "\uE72C", FontSize = 14 },
                    Width = 32, Height = 32, Padding = new Thickness(0), Style = Subtle
                };
                string label = $"恢复「{name}」默认设置";
                AutomationProperties.SetName(button, label);
                ToolTipService.SetToolTip(button, label);
                button.Click += (_, _) => restore();
                return button;
            }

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
                    if (error == null) { Refresh(); Changed(); }
                    else Refresh(button, feedback, error);
                };
                return button;
            }


            var pair = new Grid { ColumnSpacing = 6 };
            pair.ColumnDefinitions.Add(new ColumnDefinition());
            pair.ColumnDefinitions.Add(new ColumnDefinition());
            pair.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            pair.Children.Add(KeyButton(action, false, feedback));
            var second = KeyButton(action, true, feedback);
            Grid.SetColumn(second, 1);
            pair.Children.Add(second);
            var restore = RestoreButton(ViewerBindings.Names[(int)action], () =>
            {
                Refresh(null, feedback, bindings.Restore(action));
                Changed();
            });
            Grid.SetColumn(restore, 2);
            pair.Children.Add(restore);
            group.Children.Add(pair);
            group.Children.Add(feedback);
            Refresh();
            return group;
        }
    }
}
