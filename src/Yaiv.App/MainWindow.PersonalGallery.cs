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
    private bool OnPersonalGalleryPage => _personalGallery && _galleryMode;

    private async void PersonalGalleryButton_Click(object sender, RoutedEventArgs e) => await ShowPersonalGalleryAsync();

    private async Task ShowPersonalGalleryAsync()
    {
        if (_editing || _editorStarting || AnyDialogOpen || (_viewerMode && _deleteInProgress) || OnPersonalGalleryPage) return;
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
        RebuildGallery(null, resetScroll: true);
        _gallery!.Focus(FocusState.Programmatic);
        if (!VerifyNative()) return;

        await _galleryEdits.WaitAsync();
        try
        {
            var rows = await Task.Run(PersonalGalleryStore.Read);
            if (OnPersonalGalleryPage && generation == _openGeneration)
            {
                SetPersonalGalleryRows(rows, resetScroll: true);
            }
        }
        catch (Exception ex) when (IsGalleryStorageError(ex))
        {
            if (OnPersonalGalleryPage) ShowHint("无法读取画廊记录");
        }
        finally
        {
            _galleryEdits.Release();
        }
    }

    private void SetPersonalGalleryRows(PersonalGalleryRow[] rows, bool resetScroll = false)
    {
        var list = new NativeImageList();
        int status;
        try
        {
            status = list.SetPaths(rows.SelectMany(row => row.Paths).ToArray());
        }
        catch (EntryPointNotFoundException)
        {
            list.Dispose();
            ShowHint("当前 Yaiv.Native.dll 不支持启动画廊，请更新盯帧");
            return;
        }
        if (status != NativeStatus.Ok)
        {
            list.Dispose();
            ShowHint("无法更新画廊图片列表");
            return;
        }
        _list?.Dispose();
        _list = list;
        _personalRows = rows;
        _cache?.Clear();
        _cacheListBound = false;
        _galleryReturn = null;
        RebuildGallery(null, resetScroll);
    }

    private GallerySnapshot BuildPersonalGallery()
    {
        var entries = new List<GalleryEntry>();
        var groups = new List<GalleryGroup>();
        foreach (var row in _personalRows)
        {
            groups.Add(new GalleryGroup
            {
                GroupIndex = groups.Count, Key = row.Id.ToString(), FirstEntry = entries.Count, Count = row.Paths.Length,
            });
            foreach (string path in row.Paths)
            {
                entries.Add(new GalleryEntry
                {
                    EntryIndex = entries.Count, PrimaryPath = path, ThumbnailPath = path,
                    Badge = NativeGallery.FormatBadge(path), GroupIndex = groups.Count - 1,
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
        if (_closing || !VerifyNative()) return;
        await _galleryEdits.WaitAsync();
        var copies = new List<StorageFile>();
        bool saved = false;
        try
        {
            var sources = new List<string>();
            foreach (IStorageItem item in items)
            {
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
            var (rows, added) = await Task.Run(() =>
                PersonalGalleryStore.Append(targetRow, FindGalleryPhotos(sources)));
            saved = true;
            if (OnPersonalGalleryPage && !_closing)
            {
                SetPersonalGalleryRows(rows);
                ShowHint(added > 0 ? $"已添加 {added} 张照片" : "没有可添加的新照片");
            }
            else if (_personalGallery && !_closing)
            {
                _pendingPersonalRows = rows;
            }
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
                _galleryEdits.Release();
            }
        }
    }

    private static List<string> FindGalleryPhotos(IEnumerable<string> sources)
    {
        var photos = new List<string>();
        var options = new EnumerationOptions
        {
            RecurseSubdirectories = true, IgnoreInaccessible = true, AttributesToSkip = System.IO.FileAttributes.ReparsePoint,
        };
        foreach (string source in sources)
        {
            string path = Path.GetFullPath(source);
            if (Directory.Exists(path))
            {
                var contents = Directory.EnumerateFiles(path, "*", options)
                    .Where(file => NativeMethods.IsSupportedPath(file) != 0).ToList();
                contents.Sort(NativeMethods.NaturalCompare);
                photos.AddRange(contents);
            }
            else if (NativeMethods.IsSupportedPath(path) != 0 && File.Exists(path))
            {
                photos.Add(path);
            }
        }
        return photos;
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
            SetPersonalGalleryRows(rows);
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
        ex is IOException or UnauthorizedAccessException or JsonException or COMException;
}
