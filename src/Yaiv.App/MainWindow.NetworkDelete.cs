// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Controls;
using Yaiv.App.Interop;
using Yaiv.App.Transfers;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private async Task<bool> ConfirmSmbAsync(string title, string message, string action)
    {
        if (RootGrid.XamlRoot == null || _closing) return false;
        var dialog = new ContentDialog
        {
            XamlRoot = RootGrid.XamlRoot, RequestedTheme = RootGrid.ActualTheme,
            Title = title, PrimaryButtonText = action, CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Close,
            Content = new TextBlock
            {
                Text = "不经过 Windows 回收站，无法用 Ctrl+Z 撤回，文件可能永久丢失。\n\n" + message,
                TextWrapping = TextWrapping.Wrap,
            }
        };
        SettingsDialog.AttachSmoothDim(dialog, active => ModalScrim.Opacity = active ? 1 : 0);
        try { return await dialog.ShowAsync() == ContentDialogResult.Primary; }
        finally { ModalScrim.Opacity = 0; }
    }

    internal static bool RequireSmbConfirmation(bool quick, bool key, bool viewer, int count) =>
        !quick || !key || !viewer || count != 1;

    // A timeout may mean the server already acted. Never retry or continue
    // down the selection after the first uncertain or rejected operation.
    internal static (int Completed, string? Error) RunSmbBatch(int count, Action<int> deleteOne)
    {
        int completed = 0;
        try
        {
            for (; completed < count; completed++) deleteOne(completed);
            return (completed, null);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or TimeoutException)
        {
            return (completed, ex.Message);
        }
    }

    private async Task DeleteNetworkAsync(string[] paths, bool fromKey, int index, int sequence)
    {
        if (_deleteInProgress || AnyDialogOpen || _book != null || !AppConfig.Browse.AllowSmbDelete ||
            paths.Length == 0 || _list == null) return;
        bool single = index >= 0;
        var list = _list;
        var generation = _openGeneration;
        bool Current() => !_closing && _book == null && AppConfig.Browse.AllowSmbDelete &&
            list == _list && generation == _openGeneration && (single
                ? index == _currentIndex && IsShownFile(paths[0], sequence)
                : _galleryMode && _gallery != null && _gallery.SelectedEntries.SelectMany(e => e.Files).SequenceEqual(paths));
        _deleteDialogOpen = _deleteInProgress = true;
        HideFilmstrip();
        UpdateGlassSuppression();
        int removed = 0;
        string? failure = null;
        try
        {
            string? directory = Path.GetDirectoryName(paths[0]);
            if (directory == null || paths.Any(f => Path.GetDirectoryName(f) != directory))
                throw new IOException("请仅选择同一共享目录下的文件");
            var versions = await Task.Run(() => paths.Select(FileTransferManager.InspectSmbPath).ToArray());
            if (!Current() || (single && _displayedFile?.Version != versions[0]))
                throw new IOException("当前文件或选择已变化，请刷新后重试");
            if (RequireSmbConfirmation(AppConfig.Browse.QuickSmbDelete, fromKey, single, paths.Length))
            {
                string names = string.Join("\n", paths.Take(5).Select(f => Path.GetFileName(f)));
                if (paths.Length > 5) names += $"\n… 共 {paths.Length} 个文件";
                if (!await ConfirmSmbAsync($"直接删除 {paths.Length} 个网络文件？",
                    directory + "\n\n" + names, "直接删除")) return;
            }
            if (!Current()) return;
            HideUndoToast();
            if (single)
            {
                StopAnimationPlayback();
                StopLivePhotoPlayback();
                _fitsCancel?.Cancel();
                _loader.CancelFull();
            }
            foreach (var path in paths)
            {
                _galleryThumbs?.Remove(path);
                _thumbnails?.Remove(path);
            }
            (removed, failure) = await Task.Run(() => RunSmbBatch(paths.Length,
                i => FileTransferManager.DeleteSmbFile(paths[i], versions[i])));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
        {
            failure = ex.Message;
        }
        finally
        {
            _deleteDialogOpen = _deleteInProgress = false;
            UpdateGlassSuppression();
            if (_viewerMode) Viewer.Focus(FocusState.Programmatic);
            else if (_galleryMode) _gallery?.Focus(FocusState.Programmatic);
        }
        if (removed > 0 && list == _list && generation == _openGeneration)
        {
            if (single) await RemoveShownEntryAsync(paths[0], index, sequence);
            else await ReloadFolderAsync(focusPath: null);
        }
        string summary = removed == 0 ? "" : $"已直接删除 {removed} 个网络文件，无法撤回。";
        ShowHint(failure == null ? summary : summary + "已停止，请核对共享目录。" + failure);
    }
}
