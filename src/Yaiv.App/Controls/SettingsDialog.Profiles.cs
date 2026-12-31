// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.Storage.Pickers;
using WinRT.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    private sealed partial class Preferences
    {
        private void Message(string text)
        {
            if (_disposed) return;
            _feedback.Text = text;
            _feedback.Visibility = Visibility.Visible;
        }

        private async Task<bool> Confirm(string title, string text, string verb)
        {
            var dialog = new ContentDialog { XamlRoot = _window.DialogRoot, Title = title, Content = text,
                PrimaryButtonText = verb, CloseButtonText = "取消", DefaultButton = ContentDialogButton.Close };
            return await dialog.ShowAsync() == ContentDialogResult.Primary;
        }

        private async Task Stage(string text)
        {
            ReadSections();
            var candidate = PreferenceLibrary.Import(_draft, text);
            var next = PreferenceLibrary.Snapshot(candidate);
            var names = _entries.DistinctBy(e => e.Id).Where(e => e.Fields.Any(f =>
                !System.Text.Json.Nodes.JsonNode.DeepEquals(_snapshot[f],next[f]))).Select(e => e.Name).ToArray();
            if (names.Length == 0) { Message("与当前设置相同。"); return; }
            string summary = string.Join("、", names.Take(8)) + (names.Length > 8 ? " 等" : "");
            if (!await Confirm($"载入 {names.Length} 项更改？", summary + "。将替换这些项目的当前编辑值。点击窗口底部的保存后生效。", "载入")) return;
            _review = !System.Text.Json.Nodes.JsonNode.DeepEquals(_baseline,next);
            _busy = true;
            _search.Text = "";
            _busy = false;
            Apply(candidate);
            if (!_review) Message("已载入方案，当前参数与已保存的设置一致。");
        }

        private void ShowLibrary()
        {
            Button Command(string text, Func<Task> command)
            {
                var button = new Button { Content = text };
                button.Click += async (_,_) =>
                {
                    button.IsEnabled = false;
                    try { await command(); }
                    catch (Exception ex) { Message("未完成操作，" + ex.Message); }
                    finally { if (!_disposed) button.IsEnabled = true; }
                };
                return button;
            }

            Heading("配置方案");
            _list.Children.Add(Hint("包含看图偏好、快捷键与缓存参数。保留本机缓存路径、最近目录、删除权限和忽略的版本。方案与收藏随窗口底部的保存一起提交。"));
            var editor = new Grid { ColumnSpacing = 8, Margin = new Thickness(0,10,0,10) };
            editor.ColumnDefinitions.Add(new ColumnDefinition());
            editor.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var name = new TextBox { PlaceholderText = "方案名称", MaxLength = 36 };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(name,"方案名称");
            editor.Children.Add(name);
            var create = Command("保存为方案", async () =>
            {
                string label = name.Text.Trim();
                if (label.Length == 0) { Message("请先输入方案名称。"); return; }
                if (_library.Profiles.ContainsKey(label))
                {
                    if (!await Confirm("覆盖已有方案？",label,"覆盖")) return;
                }
                else if (_library.Profiles.Count >= 40) { Message("最多保存 40 个方案。"); return; }
                ReadSections();
                _library.Profiles[label] = PreferenceLibrary.Export(_draft);
                _library.Edited = true;
                Draw();
            });
            create.IsEnabled = _library.Warning == null;
            Grid.SetColumn(create,1);
            editor.Children.Add(create);
            _list.Children.Add(editor);
            foreach (var (label,profile) in _library.Profiles)
            {
                var row = new Grid { ColumnSpacing = 8, Margin = new Thickness(0,3,0,3) };
                row.ColumnDefinitions.Add(new ColumnDefinition());
                row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                var title = WrappedText(label);
                title.VerticalAlignment = VerticalAlignment.Center;
                row.Children.Add(title);
                var use = Command("载入", () => Stage(profile!.ToJsonString()));
                Grid.SetColumn(use,1);
                row.Children.Add(use);
                var remove = Command("移除", async () =>
                {
                    if (!await Confirm("从方案列表移除？",label,"移除")) return;
                    _library.Profiles.Remove(label);
                    _library.Edited = true;
                    Draw();
                });
                Grid.SetColumn(remove,2);
                row.Children.Add(remove);
                _list.Children.Add(row);
            }
            Heading("导入与导出");
            var transfer = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
            transfer.Children.Add(Command("导入配置…", async () =>
            {
                var picker = new FileOpenPicker();
                InitializeWithWindow.Initialize(picker,_window.Hwnd);
                picker.FileTypeFilter.Add(".json");
                var file = await picker.PickSingleFileAsync();
                if (file == null || _disposed) return;
                if ((await file.GetBasicPropertiesAsync()).Size > 262144) throw new InvalidDataException("配置文件过大");
                await Stage(await Windows.Storage.FileIO.ReadTextAsync(file));
            }));
            transfer.Children.Add(Command("导出当前配置…", async () =>
            {
                var picker = new FileSavePicker { SuggestedFileName = "盯帧配置" };
                InitializeWithWindow.Initialize(picker,_window.Hwnd);
                picker.FileTypeChoices.Add("盯帧配置", new List<string> { ".json" });
                var file = await picker.PickSaveFileAsync();
                if (file == null || _disposed) return;
                if (string.Equals(Path.GetDirectoryName(file.Path),AppSettings.DataDirectory,StringComparison.OrdinalIgnoreCase))
                    throw new InvalidOperationException("请在应用数据目录之外保存");
                ReadSections();
                await Windows.Storage.FileIO.WriteTextAsync(file,PreferenceLibrary.Export(_draft).ToJsonString());
                Message("已导出当前配置。");
            }));
            _list.Children.Add(transfer);
            _list.Children.Add(Hint("导出包含当前未保存的调整，写入文件后不随取消撤销。"));
            Heading("最近修改");
            if (_library.History.Count == 0) _list.Children.Add(Hint("保存设置后，这里将显示最近 20 次修改的时间和项目。"));
            foreach (var record in _library.History)
            {
                var text = WrappedText(record!.GetValue<string>());
                text.Margin = new Thickness(0,5,0,5);
                _list.Children.Add(text);
            }
        }
    }
}
