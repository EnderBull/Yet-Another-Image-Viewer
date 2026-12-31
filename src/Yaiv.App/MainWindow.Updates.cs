// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private CancellationTokenSource? _download;
    private string? _pendingInstaller;
    private UpdatePackage? _pendingPackage;
    private byte[]? _signature;

    internal void RequestUpdate() => _ = ShowUpdateAsync();

    private async Task<bool> UpdatePrompt(string title, string text, string? confirm, Uri? page)
    {
        if (AnyDialogOpen || _editing || _editorStarting || RootGrid.XamlRoot == null) return false;
        _galleryDialogOpen = true;
        ReleaseHeldKey();
        try
        {
            var panel = new StackPanel { Spacing = 12 };
            panel.Children.Add(new ScrollViewer { MaxHeight = 330,
                Content = new TextBlock { Text = text, TextWrapping = TextWrapping.Wrap, IsTextSelectionEnabled = true } });
            if (page != null) panel.Children.Add(new HyperlinkButton { Content = "在 GitHub 查看", NavigateUri = page });
            var prompt = new ContentDialog { XamlRoot = RootGrid.XamlRoot, Title = title,
                RequestedTheme = RootGrid.ActualTheme, Content = panel,
                CloseButtonText = "稍后", PrimaryButtonText = confirm ?? "" };
            return await prompt.ShowAsync() == ContentDialogResult.Primary;
        }
        finally { _galleryDialogOpen = false; }
    }

    private async Task ShowUpdateAsync()
    {
        if (AnyDialogOpen || _editing || _download != null) return;
        if (_pendingInstaller != null) { await InstallPendingAsync(); return; }
        using var cancel = new CancellationTokenSource();
        _download = cancel;
        var token = cancel.Token;
        try
        {
            ShowHint("正在读取更新说明…");
            var pkg = await ReleaseUpdates.FetchPackageAsync(token);
            if (!pkg.Release.IsUpdate) { ShowHint("当前已是最新版本"); return; }
            if (!pkg.Available)
            {
                await UpdatePrompt("无法在应用内安装","此版本没有完整的签名和校验信息，请前往 GitHub 查看。",null,pkg.Release.Page);
                return;
            }
            if (!await UpdatePrompt($"盯帧 {pkg.Release.Version}   ·   {pkg.Size / 1048576d:F1} MB",
                pkg.Notes, "下载更新", pkg.Release.Page)) return;
            token.ThrowIfCancellationRequested();
            var progress = new Progress<(long Bytes,double Speed)>(v =>
            {
                if (_download != cancel || token.IsCancellationRequested) return;
                UpdateBar.Value = 100d*v.Bytes/pkg.Size;
                UpdateProgressText.Text = $"下载更新  {UpdateBar.Value:F0}%    {v.Speed / 1048576:F1} MB/s";
            });
            UpdateProgress.Visibility = Visibility.Visible;
            UpdateProgressText.Text = "正在连接 GitHub…";
            UpdateBar.Value = 0;
            await ReceiveUpdateAsync(pkg, progress, token);
        }
        catch (OperationCanceledException) when (token.IsCancellationRequested)
        {
            if (!_closing) ShowHint("下载已取消");
        }
        catch (Exception ex)
        {
            if (!_closing && !token.IsCancellationRequested)
            {
                string reason = ex is InvalidDataException ? ex.Message : "请检查网络连接和可用磁盘空间。";
                if (await UpdatePrompt("更新失败", reason, "重试", new Uri("https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/latest")))
                    DispatcherQueue.TryEnqueue(RequestUpdate);
            }
        }
        finally
        {
            _download = null;
            if (!_closing) UpdateProgress.Visibility = Visibility.Collapsed;
        }
        if (_pendingInstaller != null && !_closing) await InstallPendingAsync();
    }

    internal UpdatePackage? ReadyUpdate => _pendingInstaller == null ? null : _pendingPackage;

    internal async Task DownloadFromSettingsAsync(UpdatePackage package,
        IProgress<(long Bytes,double Speed)> progress, CancellationToken token)
    {
        if (_download != null) throw new InvalidOperationException("已有下载任务正在进行");
        if (ReadyUpdate != null) return;
        using var cancel = CancellationTokenSource.CreateLinkedTokenSource(token);
        _download = cancel;
        try { await ReceiveUpdateAsync(package, progress, cancel.Token); }
        finally { _download = null; }
    }

    private async Task ReceiveUpdateAsync(UpdatePackage pkg, IProgress<(long Bytes,double Speed)> progress,
        CancellationToken token)
    {
        string dir = Path.Combine(AppSettings.DataDirectory, "Updates");
        Directory.CreateDirectory(dir);
        FileStream guard;
        try { guard = File.Open(Path.Combine(dir,"download.lock"), FileMode.OpenOrCreate, FileAccess.Write, FileShare.None); }
        catch (IOException) { throw new InvalidDataException("另一窗口正在下载更新，请稍后再试"); }
        using (guard)
        {
            string file = Path.Combine(dir, Guid.NewGuid().ToString("N") + "-" + pkg.Release.FileName);
            try
            {
                var signature = await pkg.DownloadAsync(file, progress, token);
                token.ThrowIfCancellationRequested();
                _signature = signature;
                _pendingPackage = pkg;
                _pendingInstaller = file;
                ReleaseLink.Visibility = Visibility.Visible;
                ReleaseLink.Content = "安装更新";
            }
            finally { if (file != _pendingInstaller) try { File.Delete(file); } catch (IOException) { } catch (UnauthorizedAccessException) { } }
        }
    }

    private bool InstallBlocked()
    {
        if (AnyDialogOpen || _editing || _editorStarting || _activeFileOperations > 0 || _deleteInProgress ||
            _transfers?.HasRunning == true || _printJob != null || _copyingImage || _openingBook != null)
        {
            ShowHint("更新已就绪，请先完成编辑、打印或文件操作，再点击安装更新");
            return true;
        }
        foreach (var process in Process.GetProcessesByName("Yaiv"))
        {
            using (process)
            {
                if (process.Id == Environment.ProcessId || process.HasExited) continue;
                ShowHint("请先关闭其他盯帧窗口，然后点击安装更新");
                return true;
            }
        }
        return false;
    }

    private async Task InstallPendingAsync()
    {
        if (_pendingInstaller is not string path || _pendingPackage is not { } pkg || _signature is not { } signature) return;
        try
        {
            if (InstallBlocked() || !await UpdatePrompt("更新已就绪",
                "已验证安装包。将关闭本窗口并启动 Windows 安装向导，安装完成后可重新打开盯帧。",
                "关闭并安装", pkg.Release.Page) || InstallBlocked()) return;
            using var held = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.Read);
            using (TrackFileOperation())
            {
                if (!await Task.Run(() => pkg.Authentic(held, signature)))
                {
                    _pendingInstaller = null;
                    ReleaseLink.Content = "重新下载";
                    ShowHint("安装包已改变，已阻止安装");
                    return;
                }
            }
            if (InstallBlocked()) return;
            using var process = Process.Start(new ProcessStartInfo(path)
            {
                UseShellExecute = true, WorkingDirectory = AppContext.BaseDirectory,
                Arguments = "/NOCLOSEAPPLICATIONS /NORESTARTAPPLICATIONS /NORESTART"
            });
            if (process == null) throw new IOException();
            _closing = true;
            Close();
        }
        catch (Exception)
        {
            if (!File.Exists(path)) { _pendingInstaller = null; ReleaseLink.Content = "重新下载"; }
            ShowHint("未能启动安装，请重试或前往 GitHub 手动安装");
        }
    }

    private void ReleaseClick(object sender, RoutedEventArgs e) => RequestUpdate();
    private void CancelDownload(object sender, RoutedEventArgs e) => _download?.Cancel();
}
