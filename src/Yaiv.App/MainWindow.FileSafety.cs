// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Controls;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private readonly record struct ViewedFile(string Path, NativeFileVersion Version)
    {
        public bool Matches(string path) => path == Path &&
            NativeMethods.GetFileVersion(path, out var current) != 0 && Version == current;
    }

    private ViewedFile? _displayedFile;
    private int _pendingDeleteSequence;
    private bool _deleteInProgress;
    private bool _confirmingClose;
    private bool _closing;
    private int _activeFileOperations;

    // Recheck at the point of action, including after a modal picker or a delayed delete retry.
    private bool IsShownFile(string path, int sequence)
    {
        if (!_viewerMode || !Viewer.HasPresentedImage || _playing || _editing || _editorStarting || _closing ||
            sequence != _sequence || sequence != _shownSequence || _currentIndex != _shownIndex ||
            path != _currentPath)
        {
            return false;
        }
        if (_displayedFile is { } displayed && displayed.Matches(path))
        {
            return true;
        }
        ShowHint("文件已变化或暂时无法读取，请重新打开后再操作");
        return false;
    }

    private sealed class FileOperation(MainWindow owner) : IDisposable
    {
        public void Dispose() => owner._activeFileOperations--;
    }

    private IDisposable TrackFileOperation()
    {
        _activeFileOperations++;
        return new FileOperation(this);
    }

    private void OnAppWindowClosing(AppWindow sender, AppWindowClosingEventArgs args)
    {
        if (_closing)
        {
            return;
        }
        if (AnyDialogOpen || _editor?.IsBusy == true || _deleteInProgress || _restoreInProgress ||
            _activeFileOperations != 0)
        {
            args.Cancel = true;
            if (!AnyDialogOpen)
            {
                ShowHint("请等待当前操作完成后再关闭窗口");
            }
            return;
        }
        bool dirty = _editing && _editor?.HasPendingChanges() == true;
        bool copying = _transfers?.HasRunning == true;
        if (_copyingImage && !dirty && !copying && !_closeAfterCopy)
        {
            // Finish handing off the pixels before the window handle goes away.
            args.Cancel = true;
            _closeAfterCopy = true;
            ShowHint("复制完成后自动关闭，再次关闭可取消复制");
            return;
        }
        if (_closeAfterCopy) _pendingCopy?.Cancel();
        if (!dirty && !copying)
        {
            return;
        }
        args.Cancel = true;
        _confirmingClose = true;
        ReleaseHeldKey();
        CancelPendingDeleteDoubleTap();
        _ = ConfirmCloseAsync(dirty, copying);
    }

    private async Task ConfirmCloseAsync(bool dirty, bool copying)
    {
        try
        {
            if (RootGrid.XamlRoot is not { } root)
            {
                return;
            }
            string edits = dirty ? "当前编辑尚未保存，关闭后将丢失这些修改。" : "";
            string transfers = copying ? "文件仍在传输。关闭将停止未完成的任务，已完成的文件会保留。" : "";
            var dialog = new ContentDialog
            {
                XamlRoot = root,
                RequestedTheme = RootGrid.ActualTheme,
                Title = "确定关闭盯帧吗？",
                Content = edits + (dirty && copying ? "\n\n" : "") + transfers,
                PrimaryButtonText = dirty && copying ? "放弃修改并停止传输" : dirty ? "放弃修改并关闭" : "停止传输并关闭",
                CloseButtonText = "取消",
                DefaultButton = ContentDialogButton.Close,
            };
            SettingsDialog.AttachSmoothDim(dialog, active => ModalScrim.Opacity = active ? 1.0 : 0.0);
            if (await dialog.ShowAsync() != ContentDialogResult.Primary)
            {
                return;
            }
            RootGrid.IsHitTestVisible = false;
            if (_transfers is not null)
            {
                await _transfers.CancelAllAndWaitAsync();
            }
            _closing = true;
            Close();
        }
        finally
        {
            if (!_closing)
            {
                RootGrid.IsHitTestVisible = true;
                ModalScrim.Opacity = 0.0;
            }
            _confirmingClose = false;
        }
    }
}
