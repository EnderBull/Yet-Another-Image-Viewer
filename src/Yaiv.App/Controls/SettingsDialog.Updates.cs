// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    private static Border CreateUpdateCard(BrowseSettings browse, CancellationToken lifetime)
    {
        var automatic = new CheckBox { Content = "自动检查更新", IsChecked = browse.CheckForUpdates };
        automatic.Checked += (_, _) => browse.CheckForUpdates = true;
        automatic.Unchecked += (_, _) => browse.CheckForUpdates = false;
        var check = new Button { Content = "检查更新" };
        var status = WrappedText("每天最多自动检查一次正式版，仅从 GitHub 获取版本信息。");
        var download = new HyperlinkButton { Visibility = Visibility.Collapsed };
        var details = new HyperlinkButton { Content = "更新说明", Visibility = Visibility.Collapsed };
        var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
        row.Children.Add(check);
        row.Children.Add(download);
        row.Children.Add(details);
        check.Click += async (_, _) =>
        {
            check.IsEnabled = false;
            download.Visibility = details.Visibility = Visibility.Collapsed;
            status.Text = "正在检查 GitHub 最新正式版…";
            try
            {
                var latest = await ReleaseUpdates.FetchAsync(lifetime);
                if (lifetime.IsCancellationRequested) return;
                if (!latest.IsNewerThan(ReleaseUpdates.Local))
                {
                    status.Text = $"没有更新的正式版。GitHub 最新版本为 {latest.Tag}。";
                    return;
                }
                status.Text = $"发现新版本 {latest.Tag}";
                download.Content = latest.HasInstaller ? "从 GitHub 下载" : "打开 GitHub 发布页";
                download.NavigateUri = latest.Download;
                download.Visibility = Visibility.Visible;
                details.NavigateUri = latest.Page;
                details.Visibility = latest.HasInstaller ? Visibility.Visible : Visibility.Collapsed;
            }
            catch (Exception)
            {
                if (!lifetime.IsCancellationRequested)
                    status.Text = "暂时无法检查更新，请检查网络或稍后重试。";
            }
            finally
            {
                if (!lifetime.IsCancellationRequested) check.IsEnabled = true;
            }
        };
        return CreateCard("软件更新", automatic, status, row);
    }
}
