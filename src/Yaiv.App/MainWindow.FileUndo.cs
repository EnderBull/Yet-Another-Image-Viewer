// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using WinRT.Interop;
using Yaiv.App.Interop;
using Yaiv.App.Transfers;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private sealed record FileUndo(string Action, DeletedRecord[] Deleted, TransferReceipt[] Transfers,
        bool FromViewer = false, int Excluded = 0);

    // Batches belong to the window that actually changed the files. Do not consume
    // an older operation when the last one was an irreversible explicit overwrite.
    private readonly List<FileUndo> _fileHistory = new();

    private void RememberFiles(FileUndo batch)
    {
        HideUndoToast();
        if (_fileHistory.Count == 20) _fileHistory.RemoveAt(0);
        _fileHistory.Add(batch);
    }

    private void RecordTransfer(TransferTask task)
    {
        if (task.DoneFiles > 0)
        {
            var receipts = task.Receipts.ToArray();
            task.Receipts.Clear();
            RememberFiles(new(task.Kind == TransferKind.Copy ? "复制" : "移动", [], receipts,
                Excluded: Math.Max(0, task.DoneFiles - receipts.Length)));
        }
        if (task.CutSequence is uint sequence)
        {
            _cutInProgress = null;
            // On partial success a stale cut would point at paths already moved.
            // The transfer tray retains retryable failures with the original identities.
            if (task.DoneFiles > 0)
            {
                FileClipboard.ClearCompletedCut(WindowNative.GetWindowHandle(this), sequence);
                ForgetExpiredCut();
            }
        }
    }

    private void UndoButton_Click(object sender, RoutedEventArgs e) => _ = UndoFilesAsync();

    private async Task UndoFilesAsync()
    {
        if (AnyDialogOpen || _editing || _editorStarting || _deleteInProgress || _restoreInProgress) return;
        if (_activeFileOperations > 0 || _transfers?.HasRunning == true || _preparingPaste)
        {
            ShowHint("请等当前文件操作结束后再撤回");
            return;
        }
        if (_fileHistory.Count == 0)
        {
            ShowHint("当前窗口没有可撤回的文件操作");
            return;
        }
        var batch = _fileHistory[^1];
        _fileHistory.RemoveAt(_fileHistory.Count - 1);
        HideUndoToast();
        if (batch.Deleted.Length + batch.Transfers.Length == 0)
        {
            ShowHint("上次操作涉及覆盖或特殊文件，无法安全撤回");
            return;
        }
        CancelFolderStep();
        _restoreInProgress = true;
        using var operation = TrackFileOperation();
        try
        {
            ReleaseHeldKey();
            ShowHint($"正在撤回{batch.Action}…");
            int restored = 0;
            string? firstError = null;
            foreach (var deleted in batch.Deleted)
            {
                var result = await RecycleBin.RestoreAsync(deleted.Path, deleted.DeletedUtc,
                    data => FileTransferManager.Matches(data, deleted.Version));
                if (result.Succeeded)
                {
                    _thumbnails?.Remove(deleted.Path);
                    restored++;
                }
                else firstError ??= result.Outcome == RecycleOutcome.AlreadyExists
                    ? "原位置已有同名文件" : "回收站中找不到原文件或文件已变化";
            }

            if (batch.Transfers.Length > 0)
            {
                var manager = EnsureTransfers();
                nint owner = WindowNative.GetWindowHandle(this);
                foreach (var receipt in batch.Transfers)
                {
                    _galleryThumbs?.Remove(receipt.Target);
                    _thumbnails?.Remove(receipt.Target);
                }
                (restored, firstError) = await Task.Run(() => ReverseTransfers(batch.Transfers, manager, owner));
            }

            if (restored > 0)
            {
                if (batch.FromViewer && !_galleryMode)
                    await ReopenAfterRestoreAsync(batch.Deleted[0]);
                else
                    await ReloadFolderAsync(batch.Deleted.FirstOrDefault()?.Path);
            }
            int missed = batch.Deleted.Length + batch.Transfers.Length + batch.Excluded - restored;
            string message = restored > 0 ? $"已撤回{batch.Action}，共 {restored} 个文件" : $"未能撤回{batch.Action}";
            if (missed > 0) message += $"。跳过 {missed} 个，{firstError ?? "已覆盖的文件无法恢复"}";
            ShowHint(message);
        }
        catch (Exception ex)
        {
            ShowHint($"撤回未完成，{ex.Message}");
        }
        finally { _restoreInProgress = false; }
    }

    private static (int Restored, string? Error) ReverseTransfers(TransferReceipt[] receipts,
                                                                 FileTransferManager manager, nint owner)
    {
        int restored = 0;
        string? error = null;
        foreach (var item in receipts.Reverse())
        {
            try
            {
                if (item.OriginalFolder.HasValue)
                {
                    manager.RestoreMove(item);
                }
                else
                {
                    if (!FileTransferManager.Matches(item.Target, item.Written))
                        throw new IOException("副本已被修改或替换");
                    var outcome = RecycleBin.MoveToRecycleBin(item.Target, owner);
                    if (!outcome.Succeeded) throw new IOException("副本无法移入回收站，已保留");
                }
                restored++;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
            {
                error ??= ex.Message;
            }
        }
        return (restored, error);
    }
}
