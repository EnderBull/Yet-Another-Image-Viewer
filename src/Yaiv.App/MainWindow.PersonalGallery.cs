// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Text.Json;
using Microsoft.UI.Xaml;
using Windows.Storage;
using Windows.Storage.Pickers;
using WinRT.Interop;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private readonly SemaphoreSlim _galleryEdits = new(1);
    private PersonalGalleryRow[] _personalRows = [];
    private PersonalGalleryRow[]? _pendingPersonalRows;
    // Stays true in the single-image viewer opened from this collection.
    private bool _personalGallery;
    private bool _personalTreeCollapsed = true;
    private GallerySnapshot _personalSnapshot = GallerySnapshot.Empty;
    private CancellationTokenSource? _galleryImport;
    private int _personalRevision;
    private bool _committingGallery;

    private void CancelGalleryImport()
    {
        if (_committingGallery || _galleryImport == null) return;
        _galleryImport.Cancel();
        _gallery?.SetImportStatus("正在取消…", false);
    }

    private void LeavePersonalGallery()
    {
        if (!_personalGallery) return;
        CancelGalleryImport();
        ++_personalRevision;
        _personalGallery = false;
        _personalSnapshot = GallerySnapshot.Empty;
        _personalRows = [];
        _pendingPersonalRows = null;
    }

    private bool OnPersonalGalleryPage => _personalGallery && _galleryMode;

    private async void PersonalGalleryButton_Click(object sender, RoutedEventArgs e) => await ShowPersonalGalleryAsync();

    private async Task ShowPersonalGalleryAsync()
    {
        if (_closing || _editing || _editorStarting || AnyDialogOpen || _deleteInProgress || OnPersonalGalleryPage) return;
        _openingBook?.Cancel();
        _openingPreview?.TrySetResult(null);
        _backWhenIndexed = null;
        int generation = ++_openGeneration;
        _personalGallery = true;
        _galleryReturn = null;
        _emptyGalleryDirectory = null;
        SetBook(null);
        EnsureGallery();
        ShowGalleryVisuals();
        _cache?.Clear();
        _cacheListBound = false;
        _list?.Dispose();
        _list = null;
        _currentIndex = -1;
        _currentPath = null;
        RefreshFilmstripSource();
        _personalRows = [];
        _pendingPersonalRows = null;
        _personalSnapshot = GallerySnapshot.Empty;
        RebuildGallery(null, resetScroll: true);
        _gallery!.Focus(FocusState.Programmatic);
        if (!VerifyNative()) return;

        await _galleryEdits.WaitAsync();
        try
        {
            var rows = await Task.Run(PersonalGalleryStore.Read);
            if (!_closing && OnPersonalGalleryPage && generation == _openGeneration)
            {
                await SetPersonalGalleryRowsAsync(rows, resetScroll: true);
            }
        }
        catch (Exception ex) when (IsGalleryStorageError(ex))
        {
            if (!_closing && OnPersonalGalleryPage && generation == _openGeneration)
            {
                ReturnToWelcome();
                EnsureWelcomePanel().ShowError(ex is InvalidDataException
                    ? "画廊记录损坏，已单独备份。再次打开可新建画廊，原照片不受影响。"
                    : "无法读取画廊记录，请检查访问权限。");
            }
        }
        finally
        {
            _galleryEdits.Release();
        }
    }

    private async Task SetPersonalGalleryRowsAsync(PersonalGalleryRow[] rows, bool resetScroll = false)
    {
        int revision = ++_personalRevision;
        var list = new NativeImageList();
        bool bound = false;
        try
        {
            var snapshot = await Task.Run(() =>
            {
                if (list.SetPaths(rows.SelectMany(row => row.Paths).ToArray()) != NativeStatus.Ok)
                    throw new IOException("Cannot create ordered list");
                return BuildPersonalGallery(rows);
            });
            if (_closing || !_personalGallery || revision != _personalRevision) return;
            if (!OnPersonalGalleryPage)
            {
                _pendingPersonalRows = rows;
                return;
            }
            _personalSnapshot = snapshot;
            bound = true;
        }
        catch (Exception ex) when (ex is IOException or EntryPointNotFoundException)
        {
            if (!_closing) ShowHint("无法更新画廊图片列表");
            return;
        }
        finally
        {
            if (!bound) list.Dispose();
        }
        _list?.Dispose();
        _list = list;
        _personalRows = rows;
        _cache?.Clear();
        _cacheListBound = false;
        _galleryReturn = null;
        RebuildGallery(null, resetScroll);
    }

    private static GallerySnapshot BuildPersonalGallery(PersonalGalleryRow[] rows)
    {
        var entries = new List<GalleryEntry>(rows.Sum(row => row.Paths.Length));
        var badges = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        var groups = new List<GalleryGroup>();
        foreach (var row in rows)
        {
            groups.Add(new GalleryGroup
            {
                GroupIndex = groups.Count, Key = row.Id.ToString(), FirstEntry = entries.Count, Count = row.Paths.Length,
            });
            foreach (string path in row.Paths)
            {
                string suffix = path.EndsWith(".fits.gz", StringComparison.OrdinalIgnoreCase) ? ".fits.gz" : Path.GetExtension(path);
                if (!badges.TryGetValue(suffix, out string? badge)) badges[suffix] = badge = NativeGallery.FormatBadge(path);
                entries.Add(new GalleryEntry
                {
                    EntryIndex = entries.Count, PrimaryPath = path, ThumbnailPath = path,
                    Badge = badge, GroupIndex = groups.Count - 1,
                    PrimaryListIndex = entries.Count,
                });
            }
        }
        return new GallerySnapshot(entries, groups);
    }

    private async Task PickPersonalGalleryItemsAsync(bool folder)
    {
        if (!OnPersonalGalleryPage || !VerifyNative()) return;
        if (folder)
        {
            var picker = new FolderPicker { SuggestedStartLocation = PickerLocationId.PicturesLibrary };
            picker.FileTypeFilter.Add("*");
            InitializeWithWindow.Initialize(picker, WindowNative.GetWindowHandle(this));
            if (await picker.PickSingleFolderAsync() is StorageFolder selected)
            {
                await ImportPersonalGalleryAsync([selected], null);
            }
        }
        else
        {
            var picker = CreateImagePicker(NativeMethods.SupportedExtensions(), includeBooks: false);
            IReadOnlyList<StorageFile> files = await picker.PickMultipleFilesAsync();
            if (files.Count > 0) await ImportPersonalGalleryAsync(files, null);
        }
    }

    private async Task ImportPersonalGalleryAsync(IReadOnlyList<IStorageItem> items, Guid? targetRow)
    {
        if (_closing || !OnPersonalGalleryPage || _galleryImport != null || !VerifyNative()) return;
        using var import = new CancellationTokenSource();
        _galleryImport = import;
        var token = import.Token;
        _gallery!.SetImportStatus("正在扫描…");
        var progress = new Progress<int>(count =>
        {
            if (!_closing && !token.IsCancellationRequested && !_committingGallery && _galleryImport == import)
                _gallery.SetImportStatus($"已找到 {count} 张");
        });
        await _galleryEdits.WaitAsync();
        var copies = new List<StorageFile>();
        bool saved = false;
        try
        {
            var sources = new List<string>();
            foreach (IStorageItem item in items)
            {
                token.ThrowIfCancellationRequested();
                string path = item.Path;
                if (string.IsNullOrEmpty(path) && item is StorageFile file && NativeMethods.IsSupportedPath(file.Name) != 0)
                {
                    // Some providers offer a readable item without a usable filesystem path.
                    string importPath = PersonalGalleryStore.ImportsDirectory;
                    await Task.Run(() => Directory.CreateDirectory(importPath));
                    var folder = await StorageFolder.GetFolderFromPathAsync(importPath);
                    StorageFile copy = await file.CopyAsync(folder, file.Name, NameCollisionOption.GenerateUniqueName);
                    copies.Add(copy);
                    path = copy.Path;
                }
                if (!string.IsNullOrEmpty(path)) sources.Add(path);
            }
            var photos = await Task.Run(() => PersonalGalleryStore.FindGalleryPhotos(sources, token, progress), token);
            token.ThrowIfCancellationRequested();
            _committingGallery = true;
            _gallery.SetImportStatus("正在保存…", false);
            var (rows, added) = await Task.Run(() => PersonalGalleryStore.Append(targetRow, photos));
            saved = true;
            if (OnPersonalGalleryPage && !_closing)
            {
                await SetPersonalGalleryRowsAsync(rows);
                ShowHint(added > 0 ? $"已添加 {added} 张照片" : "没有可添加的新照片");
            }
            else if (_personalGallery && !_closing)
            {
                _pendingPersonalRows = rows;
            }
        }
        catch (OperationCanceledException) when (token.IsCancellationRequested)
        {
            if (!_closing && OnPersonalGalleryPage) ShowHint("已取消添加，画廊未更改");
        }
        catch (Exception ex) when (IsGalleryStorageError(ex))
        {
            if (!_closing) ShowHint("无法添加照片到画廊");
        }
        finally
        {
            try
            {
                if (!saved)
                {
                    foreach (StorageFile copy in copies)
                    {
                        try { await copy.DeleteAsync(StorageDeleteOption.PermanentDelete); }
                        catch (Exception ex) when (IsGalleryStorageError(ex)) { }
                    }
                }
            }
            finally
            {
                _committingGallery = false;
                _galleryImport = null;
                if (!_closing) _gallery.SetImportStatus(null);
                _galleryEdits.Release();
            }
        }
    }

    private async Task RemovePersonalGalleryItemsAsync(IReadOnlyCollection<string> paths)
    {
        if (paths.Count == 0) return;
        await _galleryEdits.WaitAsync();
        try
        {
            var rows = await Task.Run(() => PersonalGalleryStore.Remove(paths));
            if (_closing || !_personalGallery) return;
            if (_viewerMode) BackToGallery();
            await SetPersonalGalleryRowsAsync(rows);
            ShowHint("已从画廊移除");
        }
        catch (Exception ex) when (IsGalleryStorageError(ex))
        {
            if (!_closing) ShowHint("无法更新画廊记录");
        }
        finally
        {
            _galleryEdits.Release();
        }
    }

    private static bool IsGalleryStorageError(Exception ex) =>
        ex is IOException or InvalidDataException or UnauthorizedAccessException or JsonException or COMException;
}
