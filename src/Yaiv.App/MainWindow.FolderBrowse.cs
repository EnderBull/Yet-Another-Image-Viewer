// SPDX-License-Identifier: GPL-3.0-or-later
using System.IO;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private sealed class FolderStep(NativeImageList source, FolderPreview.Search search)
    {
        internal readonly NativeImageList Source = source;
        internal readonly FolderPreview.Search Search = search;
        internal readonly CancellationTokenSource Stop = new();
        internal readonly CancellationTokenSource StopAdjacent = new();
        internal readonly TaskCompletionSource Requested = new(TaskCreationOptions.RunContinuationsAsynchronously);
    }

    private TimeSpan? _folderTapStart;
    private string? _folderStart;
    private FolderStep? _folderStep;
    private SemaphoreSlim? _folderLane;

    private bool CanCrossFolder => AppConfig.Browse.FolderBrowse != FolderBrowseMode.Off &&
        _viewerMode && !_personalGallery && _book == null && !_editing && !_editorStarting && !AnyDialogOpen &&
        !_deleteInProgress && _currentIndex >= 0 && _list != null;

    private void CancelFolderStep(bool resetStart = false)
    {
        _folderTapStart = null;
        if (resetStart) _folderStart = null;
        if (_folderStep is not { } step) return;
        _folderStep = null;
        // Do not cancel an awaited Task.WaitAsync inline here. Its UI
        // continuation can dispose both token sources before Cancel returns.
        step.StopAdjacent.Cancel();
        step.Stop.Cancel();
        step.Requested.TrySetCanceled();
    }

    private void WarmFolder(int direction)
    {
        if (!CanCrossFolder) return;
        int left = direction > 0 ? _list!.Count - _currentIndex - 1 : _currentIndex;
        if (left > 3 || _folderStep?.Requested.Task.IsCompleted == true)
        {
            CancelFolderStep();
            return;
        }
        PlanFolderStep(direction, request: false);
    }

    private bool PlanFolderStep(int direction, bool request)
    {
        if (!CanCrossFolder || _list?.Directory is not string directory) return false;
        var browse = AppConfig.Browse;
        _folderStart ??= directory;
        var box = PreviewBox();
        var flags = _fitsLinear && AstroGridUsesCache ? NativeDecodeFlags.FitsLinear : NativeDecodeFlags.None;
        var search = new FolderPreview.Search(_folderStart, directory, browse.FolderBrowse, direction,
            browse.SortKey, browse.SortDescending, box.Width, box.Height, flags);
        var step = _folderStep;
        // Borderless windows resize between photos. Reuse an existing preview
        // of the same target rather than restarting I/O on every size change.
        if (step != null && (step.Source != _list ||
            step.Search != (search with { Width = step.Search.Width, Height = step.Search.Height })))
        {
            CancelFolderStep();
            step = null;
        }
        if (step == null)
        {
            ulong spare = 0;
            if (_cache != null)
            {
                var stats = _cache.GetStats();
                if (stats.BudgetBytes > stats.UsedBytes)
                    spare = Math.Min(stats.BudgetBytes - stats.UsedBytes, stats.NormalBudgetBytes / 8);
            }
            if (!request && spare < (ulong)box.Width * box.Height * 8) return false;
            step = _folderStep = new FolderStep(_list, search);
            _ = PrepareFolderAsync(step, request, spare);
        }
        if (request && !step.Requested.Task.IsCompleted)
        {
            step.StopAdjacent.Cancel();
            step.Requested.TrySetResult();
        }
        return true;
    }

    private async Task PrepareFolderAsync(FolderStep step, bool immediate, ulong spare)
    {
        var token = step.Stop.Token;
        var search = step.Search;
        FolderPreview? preview = null;
        var lane = _folderLane ??= new SemaphoreSlim(1, 1);
        try
        {
            // One worker per window, including when a network drive is slow
            // to cancel. Never queue a second decoder ahead of a foreground turn.
            await lane.WaitAsync(token);
            try
            {
                bool speculative = !immediate && !step.Requested.Task.IsCompleted;
                preview = await Task.Run(() => FolderPreview.Find(search, speculative, token), token);
                token.ThrowIfCancellationRequested();
                if (speculative && preview != null && preview.First.Info.PixelsSize > spare)
                {
                    preview.Dispose();
                    preview = null;
                }
                if (speculative && preview?.AdjacentPath != null && !step.Requested.Task.IsCompleted &&
                    spare - preview.First.Info.PixelsSize >= (ulong)search.Width * search.Height * 8)
                {
                    var adjacent = step.StopAdjacent.Token;
                    try
                    {
                        await Task.Run(() => preview.WarmAdjacent(search, spare - preview.First.Info.PixelsSize, adjacent), adjacent);
                    }
                    catch (OperationCanceledException) when (adjacent.IsCancellationRequested) { }
                }
                await step.Requested.Task;
                token.ThrowIfCancellationRequested();
                // Confirm prefetched files are still there before changing the
                // active source. A directory can be renamed or removed meanwhile.
                if (speculative && (preview == null || !await Task.Run(preview.IsCurrent, token)))
                {
                    preview?.Dispose();
                    preview = await Task.Run(() => FolderPreview.Find(search, false, token), token);
                }
            }
            finally { lane.Release(); }

            if (token.IsCancellationRequested || _folderStep != step || step.Source != _list || !CanCrossFolder ||
                _currentIndex != (search.Direction > 0 ? _list!.Count - 1 : 0) || _playing) return;
            _folderStep = null;
            if (preview == null)
            {
                ReleaseHeldKey();
                ShowHint(search.Direction > 0 ? "已经是最后一张" : "已经是第一张");
                return;
            }
            EnterAdjacentFolder(search, preview);
        }
        catch (OperationCanceledException) when (token.IsCancellationRequested) { }
        catch (Exception e) when (FolderTraversal.Unavailable(e) || e is OutOfMemoryException)
        {
            if (_folderStep == step && step.Requested.Task.IsCompleted && !_closing)
            {
                ReleaseHeldKey();
                ShowHint("暂时无法读取相邻文件夹");
            }
        }
        finally
        {
            if (_folderStep == step) _folderStep = null;
            preview?.Dispose();
            step.Stop.Dispose();
            step.StopAdjacent.Dispose();
        }
    }

    private void EnterAdjacentFolder(FolderPreview.Search search, FolderPreview preview)
    {
        var list = preview.List;
        int index = list.CurrentIndex;
        var image = preview.First.Retain();
        if (image == null) { ReleaseHeldKey(); ShowHint("无法加载下一张图片"); return; }
        var cache = EnsureCache();
        if (cache != null && !cache.EnterFolder(list, preview.First, search.Width, search.Height, search.Direction, preview.Adjacent))
        {
            image.Dispose();
            ReleaseHeldKey();
            ShowHint("无法切换文件夹");
            return;
        }

        ++_openGeneration;
        _ddsPending?.Cancel();
        _loader.CancelFull();
        CancelLuminance(clear: true);
        CancelPendingDeleteDoubleTap();
        _awaitIndex = _awaitFullIndex = _fullRequestedSequence = -1;
        _list?.Dispose();
        _list = list;
        preview.AdoptList();
        _emptyGalleryDirectory = null;
        _cacheListBound = cache != null;
        _currentPath = preview.Path;
        _currentIndex = index;
        _galleryReturn = null;
        InvalidateRescannedThumbnails();
        AdvanceViewSequence();
        RefreshFilmstripSource();
        PresentCachedFrame(index, preview.Path, NativeStatus.Ok, image, playback: false);
        RestartDwellTimer();
        if (_treeOpen && _tree != null) _ = _tree.RevealAsync(list.Directory);
        RememberBrowseFolder(list.Directory);
        ShowHint($"已进入 · {Path.GetFileName(list.Directory)}");
        WarmFolder(search.Direction);
    }
}
