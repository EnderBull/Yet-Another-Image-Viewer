// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    private static Border CreateUpdateCard(BrowseSettings browse, CancellationToken lifetime, MainWindow owner, SettingsWindow window, Action changed)
    {
        var automatic = new CheckBox { Content = "自动检查更新", IsChecked = browse.CheckForUpdates };
        automatic.Checked += (_, _) => { browse.CheckForUpdates = true; changed(); };
        automatic.Unchecked += (_, _) => { browse.CheckForUpdates = false; changed(); };
        var check = new Button { Content = "检查更新" };
        var (cached, time) = ReleaseUpdates.LastSuccess();
        static string CheckedAt(DateTime utc) => $"上次成功检查　{utc.ToLocalTime():yyyy-MM-dd HH:mm}";
        var last = WrappedText(cached is null ? "尚无成功检查记录" : CheckedAt(time));
        var status = WrappedText("仅检查 GitHub 正式版，检查成功后 24 小时内不会重复自动查询。");
        var ignore = new CheckBox { Visibility = Visibility.Collapsed };
        string selected = "";
        void ShowIgnore(PublishedRelease version)
        {
            selected = version.Version.ToString();
            ignore.Content = $"忽略 {version.Tag} 的自动提醒";
            ignore.IsChecked = browse.IgnoredRelease == selected;
            ignore.Visibility = Visibility.Visible;
        }
        ignore.Click += (_, _) => { browse.IgnoredRelease = ignore.IsChecked == true ? selected : ""; changed(); };
        if (cached?.IsUpdate == true) ShowIgnore(cached);
        var details = new HyperlinkButton { Content = "更新说明", Visibility = Visibility.Collapsed };
        var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
        row.Children.Add(check);
        row.Children.Add(details);
        var bar = new ProgressBar { Maximum = 100, Visibility = Visibility.Collapsed };
        UpdatePackage? candidate = null;
        CancellationTokenSource? transfer = null;
        void Present(UpdatePackage pkg)
        {
            var latest = pkg.Release;
            candidate = null;
            ignore.Visibility = details.Visibility = Visibility.Collapsed;
            check.Content = "检查更新";
            if (!latest.IsUpdate)
            {
                status.Text = $"没有更新的正式版。GitHub 最新版本为 {latest.Tag}。";
                return;
            }
            ShowIgnore(latest);
            details.NavigateUri = latest.Page;
            details.Visibility = Visibility.Visible;
            if (!pkg.Available)
            {
                status.Text = $"发现 {latest.Tag}，缺少可验证的安装包，请查看更新说明。";
                return;
            }
            candidate = pkg;
            bool ready = owner.ReadyUpdate != null;
            check.Content = ready ? "安装更新" : "下载新版本";
            check.Style = (Style)Application.Current.Resources["AccentButtonStyle"];
            status.Text = ready ? $"{latest.Tag} 已下载并通过验证。" :
                $"发现新版本 {latest.Tag}　{pkg.Size / 1048576d:F1} MB";
        }
        if (owner.ReadyUpdate is { } pending) Present(pending);
        check.Click += async (_, _) =>
        {
            if (transfer != null) { transfer.Cancel(); return; }
            if (owner.ReadyUpdate != null)
            {
                if (window.HasChanges?.Invoke() == true)
                {
                    status.Text = "请先保存或取消设置，然后点击主窗口的「安装更新」。";
                    return;
                }
                owner.QueueUpdateAfterSettings();
                window.CloseForInstallOrCancel();
                return;
            }
            if (candidate is { } pkg)
            {
                using var cancel = CancellationTokenSource.CreateLinkedTokenSource(lifetime);
                transfer = cancel;
                check.Content = "取消下载";
                bar.Value = 0;
                bar.Visibility = Visibility.Visible;
                status.Text = "正在连接 GitHub…";
                var progress = new Progress<(long Bytes,double Speed)>(v =>
                {
                    if (transfer != cancel || cancel.IsCancellationRequested) return;
                    bar.Value = 100d*v.Bytes/pkg.Size;
                    status.Text = $"下载更新  {bar.Value:F0}%    {v.Speed / 1048576:F1} MB/s";
                });
                try
                {
                    await owner.DownloadFromSettingsAsync(pkg,progress,cancel.Token);
                    if (!lifetime.IsCancellationRequested && owner.ReadyUpdate is { } ready) Present(ready);
                }
                catch (Exception ex)
                {
                    if (lifetime.IsCancellationRequested) return;
                    check.Content = "重新下载";
                    status.Text = cancel.IsCancellationRequested ? "下载已取消" :
                        ex is InvalidDataException or InvalidOperationException ? ex.Message : "下载失败，请检查网络和可用磁盘空间。";
                }
                finally
                {
                    transfer = null;
                    if (!lifetime.IsCancellationRequested) bar.Visibility = Visibility.Collapsed;
                }
                return;
            }
            check.IsEnabled = false;
            status.Text = "正在检查 GitHub 最新正式版…";
            try
            {
                var latest = await ReleaseUpdates.CheckPackageNowAsync(lifetime);
                if (lifetime.IsCancellationRequested) return;
                last.Text = CheckedAt(DateTime.UtcNow);
                Present(latest);
            }
            catch (Exception)
            {
                if (!lifetime.IsCancellationRequested) status.Text = "暂时无法检查更新，请检查网络或稍后重试。";
            }
            finally { if (!lifetime.IsCancellationRequested) check.IsEnabled = true; }
        };
        return CreateCard("软件更新", automatic, last, status, row, bar, ignore);
    }
}
