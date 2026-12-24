// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Windows.System;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    private static Border CreateDefaultAppsCard(SettingsWindow window)
    {
        Uri? appSettingsPage = DefaultFileAssociations.FindAppSettingsPage();
        var manage = new Button
        {
            Content = appSettingsPage is null ? "打开 Windows 默认应用设置" : "管理盯帧的默认格式",
        };
        TextBlock guidance = WrappedText(appSettingsPage is null
            ? "安装并注册盯帧后，可直接进入盯帧的默认应用页。你也可以在 Windows 设置中按格式选择默认应用。"
            : "在 Windows 的盯帧页面选中要修改的格式，再选择盯帧作为默认应用。");
        TextBlock status = WrappedText("正在读取 Windows 的默认格式设置…");
        var formatGrid = new Grid { ColumnSpacing = 8, RowSpacing = 5, Visibility = Visibility.Collapsed };
        const int formatColumns = 6;
        for (int column = 0; column < formatColumns; column++)
        {
            formatGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        }
        TextBlock launchError = WrappedText("无法打开 Windows 默认应用设置。请从系统设置的「应用」页面进入。");
        launchError.Visibility = Visibility.Collapsed;

        manage.Click += async (_, _) =>
        {
            try
            {
                bool opened = await Launcher.LaunchUriAsync(appSettingsPage ?? DefaultFileAssociations.SettingsPage);
                if (!opened && appSettingsPage is not null)
                {
                    opened = await Launcher.LaunchUriAsync(DefaultFileAssociations.SettingsPage);
                }
                launchError.Visibility = opened ? Visibility.Collapsed : Visibility.Visible;
            }
            catch (COMException)
            {
                launchError.Visibility = Visibility.Visible;
            }
        };

        bool reading = false;
        window.Activated += async (_, args) =>
        {
            if (reading || args.WindowActivationState == WindowActivationState.Deactivated)
            {
                return;
            }

            reading = true;
            try
            {
                var formats = await Task.Run(() => NativeMethods.SupportedExtensions().Concat(new[] { "cbz", "cbr", "cb7", "cbt" })
                        // Compound FITS suffixes cannot be associated without taking over .gz.
                        .Where(extension => !extension.TrimStart('.').Contains('.'))
                        .Select(extension => extension.StartsWith('.') ? extension : "." + extension)
                        .Select(extension => (Extension: extension, IsDefault: DefaultFileAssociations.IsYaivDefault(extension)))
                        .ToArray());
                int associatedCount = formats.Count(format => format.IsDefault);
                status.Text = $"已关联为{associatedCount}/{formats.Length}种格式的默认应用。";

                formatGrid.Children.Clear();
                formatGrid.RowDefinitions.Clear();
                for (int index = 0; index < formats.Length; index++)
                {
                    int column = index % formatColumns;
                    if (column == 0)
                    {
                        formatGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                    }

                    var format = formats[index];
                    var label = new TextBlock
                    {
                        Text = format.Extension,
                        TextWrapping = TextWrapping.NoWrap,
                        Opacity = format.IsDefault ? 1.0 : 0.45,
                    };
                    AutomationProperties.SetItemStatus(label, format.IsDefault ? "已关联" : "未关联");
                    Grid.SetColumn(label, column);
                    Grid.SetRow(label, index / formatColumns);
                    formatGrid.Children.Add(label);
                }
                formatGrid.Visibility = formats.Length == 0 ? Visibility.Collapsed : Visibility.Visible;
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
            {
                status.Text = "当前无法读取支持的格式。你可以在 Windows 设置中查看默认应用。";
                formatGrid.Visibility = Visibility.Collapsed;
            }
            finally
            {
                reading = false;
            }
        };

        return CreateCard("系统文件关联与默认应用", guidance, manage, status, formatGrid, launchError);
    }
}
