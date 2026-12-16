// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    // Same convention as yaiv_decode_options.sub_image_index. The normal
    // navigation cache always owns the primary face, never a user's selection.
    private const int DdsCrossBase = 65536;
    private static readonly string[] DdsFaces = ["右侧 +X", "左侧 −X", "上方 +Y", "下方 −Y", "前方 +Z", "后方 −Z"];
    private int _ddsCount;
    private int _ddsIndex;
    private bool _ddsCube;
    private bool _ddsVolume;
    private NativeImage? _ddsCurrent;
    private NativeImage? _ddsPrevious;
    private int _ddsPreviousIndex;
    private DecodeCancellation? _ddsPending;
    private NativeViewport? _ddsFaceView;

    private void ResetDds(NativeImage? image)
    {
        _ddsPending?.Cancel();
        _ddsPending = null;
        _ddsCurrent?.Dispose();
        _ddsCurrent = null;
        _ddsPrevious?.Dispose();
        _ddsPrevious = null;
        _ddsFaceView = null;
        _ddsCount = _ddsIndex = 0;
        if (image is not { FormatName: "DDS" } || image.Info.FrameCount <= 1)
        {
            return;
        }
        _ddsCount = (int)image.Info.FrameCount;
        _ddsCube = (image.Info.Flags & NativeImageFlags.DdsCube) != 0;
        _ddsVolume = (image.Info.Flags & NativeImageFlags.DdsVolume) != 0;
        DdsViewText.Text = DdsLabel(0);
    }

    private string DdsLabel(int index)
    {
        if (!_ddsCube) return $"{(_ddsVolume ? "切片" : "纹理")} {index + 1}/{_ddsCount}";
        bool cross = index >= DdsCrossBase;
        int cube = cross ? index - DdsCrossBase : index / 6;
        string face = cross ? "六面展开" : DdsFaces[index % 6];
        return _ddsCount == 6 ? face : $"{cube + 1} · {face}";
    }

    private void DdsFlyout_Opening(object sender, object e)
    {
        var items = DdsFlyout.Items;
        items.Clear();
        if (_ddsCount < 2 || _currentPath is not { } path) return;
        int sequence = _shownSequence;
        void Add(IList<MenuFlyoutItemBase> menu, int index)
        {
            var item = new ToggleMenuFlyoutItem { Text = DdsLabel(index), IsChecked = _ddsIndex == index };
            item.Click += (_, _) => SelectDds(path, sequence, index);
            menu.Add(item);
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
        if (image is null) ShowHint("无法读取所选纹理的原始尺寸");
        return image;
    }

    private async void SelectDds(string path, int sequence, int index)
    {
        if (!IsShownFile(path, sequence)) return;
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
                ShowHint("无法读取所选纹理，已保留当前画面");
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
            Viewer.SetTextureView(_ddsCurrent, wasCross, index >= DdsCrossBase, ref _ddsFaceView);
            DdsViewText.Text = DdsLabel(index);
            ResolutionText.Text = $"{_ddsCurrent.Info.SourceWidth} × {_ddsCurrent.Info.SourceHeight}";
            SyncZoomControls();
            UpdateImageTools();
            KeepInfoImage(_ddsCurrent);
            if (_infoOpen) RefreshInfoDrawer();
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or BadImageFormatException)
        {
            ShowHint("无法加载 DDS 解码组件");
        }
        finally
        {
            if (_ddsPending == cancel) _ddsPending = null;
            next?.Dispose();
        }
    }
}
