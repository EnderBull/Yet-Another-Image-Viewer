// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml.Controls;
using WinRT.Interop;
using Yaiv.App.Interop;
using Yaiv.App.Transfers;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private sealed record GalleryClipboard(uint Sequence, bool Cut, string[][] Groups,
        Dictionary<string, FileTransferManager.SourceVersion> Versions);

    private GalleryClipboard? _publishedFiles;
    private uint? _cutInProgress;
    private bool _preparingPaste;
    private int _publishGeneration;
    private bool _publishingFiles;

    private void AddClipboardCommands(MenuFlyout menu, bool selection)
    {
        void Add(string name, string keys, string glyph, Action action, bool enabled = true)
        {
            var item = new MenuFlyoutItem
            {
                Text = name, KeyboardAcceleratorTextOverride = keys,
                Icon = new FontIcon { Glyph = glyph }, IsEnabled = enabled,
            };
            item.Click += (_, _) => action();
            menu.Items.Add(item);
        }

        if (selection)
        {
            Add("复制", "Ctrl+C", "\uE8C8", () => _ = PublishFilesAsync(false));
            Add("剪切", "Ctrl+X", "\uE8C6", () => _ = PublishFilesAsync(true));
        }
        Add("粘贴", "Ctrl+V", "\uE77F", () => _ = PasteFilesAsync(), FileClipboard.HasFiles);
        Add(_fileHistory.Count == 0 ? "撤回" : "撤回" + _fileHistory[^1].Action, "Ctrl+Z", "\uE7A7",
            () => _ = UndoFilesAsync(), _fileHistory.Count > 0 && _transfers?.HasRunning != true);
    }

    private async Task PublishFilesAsync(bool cut)
    {
        if (BlockBookChanges()) return;
        if (AnyDialogOpen || !_galleryMode || _gallery is null) return;
        var groups = _gallery.SelectedEntries.Select(e => e.Files.ToArray()).ToArray();
        if (groups.Length == 0) { ShowHint("请先选择要操作的图片"); return; }
        await PublishFileGroupsAsync(groups, cut);
    }

    private Task CopyDisplayedFileAsync(string path, int sequence)
    {
        bool Current() => _book is null && !AnyDialogOpen && IsShownFile(path, sequence);
        return Current() ? PublishFileGroupsAsync([[path]], false, Current) : Task.CompletedTask;
    }

    private async Task PublishFileGroupsAsync(string[][] groups, bool cut, Func<bool>? stillCurrent = null)
    {
        _pendingCopy?.Cancel();
        int generation = ++_publishGeneration;
        _publishingFiles = true;
        uint expected = GetClipboardSequenceNumber();
        string[] paths = groups.SelectMany(g => g).ToArray();
        try
        {
            var versions = await Task.Run(() => paths.ToDictionary(p => p, FileTransferManager.ReadSource,
                StringComparer.Ordinal));
            if (_closing || _confirmingClose || generation != _publishGeneration) return;
            if (stillCurrent is not null && !stillCurrent()) return;
            uint sequence = FileClipboard.Publish(WindowNative.GetWindowHandle(this), paths, cut, expected);
            _publishedFiles = new(sequence, cut, groups, versions);
            _gallery?.ShowCutFiles(cut ? paths.ToHashSet(StringComparer.OrdinalIgnoreCase) : null);
            ShowHint($"已{(cut ? "剪切" : "复制")} {paths.Length} 个文件，请到目标文件夹粘贴");
        }
        catch (Exception)
        {
            if (!_closing && generation == _publishGeneration) ShowHint("无法复制到剪贴板，请检查原文件或稍后重试");
        }
        finally
        {
            if (generation == _publishGeneration) _publishingFiles = false;
        }
    }

    private bool CancelCut()
    {
        if (_publishingFiles)
        {
            ++_publishGeneration;
            _publishingFiles = false;
            ShowHint("已取消准备文件");
            return true;
        }
        if (_publishedFiles is not { Cut: true } clip || _cutInProgress.HasValue) return false;
        bool current = clip.Sequence == GetClipboardSequenceNumber();
        if (current) FileClipboard.ClearCompletedCut(WindowNative.GetWindowHandle(this), clip.Sequence);
        ForgetExpiredCut();
        if (current) ShowHint("已取消剪切");
        return current;
    }

    private void ForgetExpiredCut(bool refresh = false)
    {
        if (_publishedFiles is not { } clip || clip.Sequence == GetClipboardSequenceNumber()) return;
        _publishedFiles = null;
        if (!clip.Cut) return;
        _gallery?.ShowCutFiles(null);
        if (refresh && _galleryMode && !AnyDialogOpen && BrowseDirectory is string folder &&
            clip.Versions.Keys.Any(p => string.Equals(Path.GetDirectoryName(p), Path.TrimEndingDirectorySeparator(folder),
                StringComparison.OrdinalIgnoreCase)))
            _ = ReloadFolderAsync(null);
    }

    private async Task PasteFilesAsync()
    {
        if (BlockBookChanges()) return;
        if (_preparingPaste || AnyDialogOpen || !_galleryMode || BrowseDirectory is not string folder) return;
        if (_publishingFiles) { ShowHint("正在准备文件，请稍后粘贴"); return; }
        int open = _openGeneration;
        _preparingPaste = true;
        try
        {
            var selection = await Task.Run(FileClipboard.Read);
            if (_closing || !_galleryMode || open != _openGeneration) return;
            if (selection == null) { ShowHint("剪贴板中没有图片文件"); return; }
            if (selection.Cut && _cutInProgress.HasValue) { ShowHint("正在移动文件，请稍候"); return; }
            bool valid = await Task.Run(() => selection.Paths.All(p =>
                Path.IsPathFullyQualified(p) && NativeMethods.IsSupportedPath(p) != 0 && File.Exists(p)));
            if (!_galleryMode || open != _openGeneration || folder != BrowseDirectory || AnyDialogOpen) return;
            if (!valid)
            {
                ShowHint("请只粘贴可访问的图片文件，不要包含文件夹或其他文件");
                return;
            }
            if (selection.Sequence != GetClipboardSequenceNumber())
            {
                ShowHint("剪贴板已改变，请重新粘贴");
                return;
            }
            var own = _publishedFiles;
            bool local = own != null && own.Sequence == selection.Sequence &&
                own.Groups.SelectMany(g => g).SequenceEqual(selection.Paths);
            var groups = local ? own!.Groups : selection.Paths.Select(p => new[] { p }).ToArray();
            if (selection.Cut && groups.All(g => string.Equals(Path.GetDirectoryName(g[0]),
                Path.TrimEndingDirectorySeparator(folder), StringComparison.OrdinalIgnoreCase)))
            {
                ShowHint("文件已在当前文件夹中，没有移动");
                return;
            }
            StartTransfer(selection.Cut ? TransferKind.Move : TransferKind.Copy, groups, folder, remember: false,
                matchesShownFile: local ? p => FileTransferManager.Matches(p, own!.Versions[p]) : null,
                cutSequence: selection.Cut ? selection.Sequence : null);
        }
        catch (Exception)
        {
            if (!_closing) ShowHint("无法读取剪贴板或目标文件夹，请稍后重试");
        }
        finally { _preparingPaste = false; }
    }
}
