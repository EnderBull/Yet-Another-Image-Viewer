// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media.Imaging;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    // Same convention as yaiv_decode_options.sub_image_index. The normal
    // navigation cache always owns the primary face, never a user's selection.
    private const int DdsCrossBase = 65536;
    private static readonly string[] DdsFaces = ["右侧 +X", "左侧 −X", "上方 +Y", "下方 −Y", "前方 +Z", "后方 −Z"];
    // Documents share the sub-image selector, retained snapshots and export
    // path with DDS. Their pages can have different intrinsic dimensions.
    private string? _pageLabel;
    private int _ddsCount;
    private int _ddsIndex;
    private bool _ddsCube;
    private bool _ddsVolume;
    private NativeImage? _ddsCurrent;
    private NativeImage? _ddsPrevious;
    private int _ddsPreviousIndex;
    private DecodeCancellation? _ddsPending;
    private NativeViewport? _ddsFaceView;
    private readonly Dictionary<int, WriteableBitmap> _ddsIcons = new();
    private readonly SemaphoreSlim _ddsIconSlot = new(1, 1);
    private DecodeCancellation? _ddsIconRequest;
    private int _ddsMenuGeneration;

    private ToggleMenuFlyoutItem? _ddsHoveredFace;
    private int _ddsHoverVersion;

    // A separate ToolTip popup can overlap the flyout and take over its cursor.
    // Keep the preview inside the viewer, outside the pointer hit-test tree.
    private async void DdsFaceEntered(object sender, Microsoft.UI.Xaml.Input.PointerRoutedEventArgs e)
    {
        HideDdsPreview();
        var item = (ToggleMenuFlyoutItem)sender;
        int version = _ddsHoverVersion;
        await Task.Delay(280);
        if (version != _ddsHoverVersion || !item.IsLoaded || !DdsFlyout.IsOpen) return;
        _ddsHoveredFace = item;
        ShowDdsPreview(item);
    }

    private void ShowDdsPreview(ToggleMenuFlyoutItem item)
    {
        if (item.Icon is not ImageIcon { Source: WriteableBitmap bitmap }) return;
        const double size = 142, gap = 14;
        if (RootGrid.ActualHeight < size) return;
        var origin = item.TransformToVisual(RootGrid).TransformPoint(default);
        double x = origin.X - gap - size;
        if (x < 0) x = origin.X + item.ActualWidth + gap;
        if (x + size > RootGrid.ActualWidth) return;
        double y = Math.Clamp(origin.Y + (item.ActualHeight - size) / 2, 0, RootGrid.ActualHeight - size);
        Canvas.SetLeft(DdsPreviewCard, x);
        Canvas.SetTop(DdsPreviewCard, y);
        DdsPreviewImage.Source = bitmap;
        DdsPreviewCard.Visibility = Visibility.Visible;
    }

    private void HideDdsPreview()
    {
        ++_ddsHoverVersion;
        _ddsHoveredFace = null;
        DdsPreviewCard.Visibility = Visibility.Collapsed;
        DdsPreviewImage.Source = null;
    }

    private void CancelDdsIcons()
    {
        HideDdsPreview();
        _ddsMenuGeneration++;
        _ddsIconRequest?.Cancel();
    }

    private void ResetDds(NativeImage? image)
    {
        _ddsPending?.Cancel();
        _ddsPending = null;
        CancelDdsIcons();
        _ddsIcons.Clear();
        _ddsCurrent?.Dispose();
        _ddsCurrent = null;
        _ddsPrevious?.Dispose();
        _ddsPrevious = null;
        _ddsFaceView = null;
        _ddsCount = _ddsIndex = 0;
        _pageLabel = image?.FormatName switch { "PDF" => "页", "AI" => "画板", _ => null };
        if (image is null || image.Info.FrameCount <= 1 || (_pageLabel is null && image.FormatName != "DDS"))
        {
            return;
        }
        string hint = _pageLabel is null ? "选择 DDS 纹理面、数组或切片" : "选择" + (_pageLabel == "页" ? "页面" : "画板");
        ToolTipService.SetToolTip(DdsViewButton, hint);
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(DdsViewButton, hint);
        _ddsCount = (int)image.Info.FrameCount;
        _ddsCube = (image.Info.Flags & NativeImageFlags.DdsCube) != 0;
        _ddsVolume = (image.Info.Flags & NativeImageFlags.DdsVolume) != 0;
        DdsViewText.Text = DdsLabel(0);
    }

    private string DdsLabel(int index)
    {
        if (_pageLabel is not null) return $"{_pageLabel} {index + 1}/{_ddsCount}";
        if (!_ddsCube) return $"{(_ddsVolume ? "切片" : "纹理")} {index + 1}/{_ddsCount}";
        bool cross = index >= DdsCrossBase;
        int cube = cross ? index - DdsCrossBase : index / 6;
        string face = cross ? "六面展开" : DdsFaces[index % 6];
        return _ddsCount == 6 ? face : $"{cube + 1} · {face}";
    }

    // Use the standard icon column. Decode only the visible cube, never all
    // array items or volume slices, and give an explicit selection priority.
    private async void LoadDdsIcon(ToggleMenuFlyoutItem item, string path, int sequence, int index, int generation)
    {
        bool Current() => generation == _ddsMenuGeneration && item.IsLoaded && IsShownFile(path, sequence);
        await _ddsIconSlot.WaitAsync();
        try
        {
            if (!Current() || item.Icon is not ImageIcon icon) return;
            if (!_ddsIcons.TryGetValue(index, out var bitmap))
            {
                using var cancel = new DecodeCancellation();
                _ddsIconRequest = cancel;
                using var frame = await Task.Run(() =>
                {
                    NativeImage.DecodeEx(path, 128, 128, index, 0, null, cancel, out var decoded,
                                         thumbnail: true);
                    return decoded;
                });
                if (!Current() || frame is null || cancel.IsCancelled) return;
                bitmap = BitmapBridge.ToWriteableBitmap(frame, null);
                if (bitmap is null) return;
                if (_ddsIcons.Count >= 24) _ddsIcons.Clear();
                _ddsIcons[index] = bitmap;
            }
            icon.Source = bitmap;
            if (item == _ddsHoveredFace) ShowDdsPreview(item);
        }
        catch (Exception ex) when (ex is OutOfMemoryException or System.Runtime.InteropServices.COMException
                                   or DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
        {
            // An unavailable preview must not prevent selecting the face.
        }
        finally
        {
            _ddsIconRequest = null;
            _ddsIconSlot.Release();
        }
    }

    private void DdsFlyout_Closed(object sender, object e) => CancelDdsIcons();

    private void DdsFlyout_Opening(object sender, object e)
    {
        CancelDdsIcons();
        int generation = _ddsMenuGeneration;
        var items = DdsFlyout.Items;
        items.Clear();
        if (_ddsCount < 2 || _currentPath is not { } path) return;
        int sequence = _shownSequence;
        void Add(IList<MenuFlyoutItemBase> menu, int index)
        {
            var item = new ToggleMenuFlyoutItem { Text = DdsLabel(index), IsChecked = _ddsIndex == index };
            if (_ddsCube && index < DdsCrossBase)
            {
                item.Icon = new ImageIcon();
                item.PointerEntered += DdsFaceEntered;
                item.PointerExited += (_, _) => HideDdsPreview();
                item.Unloaded += (_, _) => HideDdsPreview();
                item.Loaded += (sender, _) => LoadDdsIcon((ToggleMenuFlyoutItem)sender, path, sequence, index, generation);
            }
            else if (_ddsCube)
            {
                item.Icon = new SymbolIcon(Symbol.AllApps);
            }
            item.Click += (_, _) => SelectDds(path, sequence, index);
            menu.Add(item);
        }

        if (_pageLabel is not null)
        {
            // Keep the flyout bounded even for very long documents.
            void Range(IList<MenuFlyoutItemBase> menu, int from, int end)
            {
                if (end - from <= 20)
                {
                    for (int i = from; i < end; i++) Add(menu, i);
                    return;
                }
                int step = 20;
                while (step * 20 < end - from) step *= 20;
                for (int i = from; i < end; i += step)
                {
                    int first = i, last = Math.Min(i + step, end);
                    var sub = new MenuFlyoutSubItem { Text = $"{first + 1} – {last}" };
                    sub.Items.Add(new MenuFlyoutItem { Text = "…" });
                    sub.Loaded += (_, _) =>
                    {
                        if (sub.Items.Count == 1 && sub.Items[0] is MenuFlyoutItem { Text: "…" })
                        {
                            sub.Items.Clear();
                            Range(sub.Items, first, last);
                        }
                    };
                    menu.Add(sub);
                }
            }
            Range(items, 0, _ddsCount);
            return;
        }

        int groups = _ddsCube ? _ddsCount / 6 : _ddsCount;
        int pageSize = _ddsCube ? 1 : 32;
        for (int start = 0; start < groups; start += pageSize)
        {
            int end = Math.Min(groups, start + pageSize);
            var target = items;
            if (groups > pageSize)
            {
                var group = new MenuFlyoutSubItem
                {
                    Text = _ddsCube ? $"立方体 {start + 1}" : $"{start + 1} – {end}"
                };
                items.Add(group);
                target = group.Items;
            }
            if (_ddsCube)
            {
                Add(target, DdsCrossBase + start);
                target.Add(new MenuFlyoutSeparator());
                for (int i = 0; i < 6; i++) Add(target, start * 6 + i);
            }
            else
            {
                for (int i = start; i < end; i++) Add(target, i);
            }
        }
    }

    // Re-read the selected face for export if the GPU required a smaller rendition.
    private async Task<NativeImage?> GetDdsSourceAsync(string path)
    {
        if (_ddsCurrent is null) return null;
        if ((_ddsCurrent.Info.Flags & NativeImageFlags.Downscaled) == 0) return _ddsCurrent.Retain();
        int index = _ddsIndex;
        var image = await Task.Run(() =>
        {
            NativeImage.DecodeEx(path, 0, 0, index, 0, null, null, out var source);
            return source;
        });
        if (image is null) ShowHint(_pageLabel is null ? "无法读取所选纹理的原始尺寸" : "无法读取所选页面");
        return image;
    }

    private async void SelectDds(string path, int sequence, int index)
    {
        if (!IsShownFile(path, sequence)) return;
        CancelDdsIcons();
        _ddsPending?.Cancel();
        if (_ddsIndex == index) return;
        using var cancel = new DecodeCancellation();
        _ddsPending = cancel;
        NativeImage? next = null;
        try
        {
            if (index == _ddsPreviousIndex) next = _ddsPrevious?.Retain();
            if (next is null)
            {
                next = await Task.Run(() =>
                {
                    NativeImage.DecodeEx(path, ImageLoader.MaxTextureEdge, ImageLoader.MaxTextureEdge,
                                         index, 0, null, cancel, out var decoded);
                    return decoded;
                });
            }
            if (cancel.IsCancelled || _ddsPending != cancel || !IsShownFile(path, sequence)) return;
            if (next is null)
            {
                ShowHint(_pageLabel is null ? "无法读取所选纹理，已保留当前画面" : "无法读取所选页面，已保留当前画面");
                return;
            }

            _awaitFullIndex = -1;
            _fullRequestedSequence = sequence;
            _loader.CancelFull();
            _ddsPrevious?.Dispose();
            _ddsPrevious = null;
            if (_ddsCurrent is { } old && old.Info.PixelsSize <= 64UL << 20)
            {
                _ddsPrevious = old;
                _ddsPreviousIndex = _ddsIndex;
            }
            else
            {
                _ddsCurrent?.Dispose();
            }
            bool wasCross = _ddsIndex >= DdsCrossBase;
            _ddsIndex = index;
            _ddsCurrent = next;
            next = null;
            if (_pageLabel is not null)
            {
                _vectorRequest?.Cancel();
                Viewer.BeginImage(_ddsCurrent.Info.SourceWidth, _ddsCurrent.Info.SourceHeight, restoreLock: true);
                Viewer.SetPreview(_ddsCurrent);
                _infoRenderedSequence = -1;
                if (_displayMode == 1) FitBorderless();
            }
            else Viewer.SetTextureView(_ddsCurrent, wasCross, index >= DdsCrossBase, ref _ddsFaceView);
            DdsViewText.Text = DdsLabel(index);
            ResolutionText.Text = $"{_ddsCurrent.Info.SourceWidth} × {_ddsCurrent.Info.SourceHeight}";
            SyncZoomControls();
            UpdateImageTools();
            KeepInfoImage(_ddsCurrent);
            if (_infoOpen) RefreshInfoDrawer();
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
        {
            ShowHint(_pageLabel is null ? "无法加载 DDS 解码组件" : "无法加载文档解码组件");
        }
        finally
        {
            if (_ddsPending == cancel) _ddsPending = null;
            next?.Dispose();
        }
    }
}
