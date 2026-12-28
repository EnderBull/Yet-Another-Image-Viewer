// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Dispatching;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;
using Yaiv.App.Imaging;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private DispatcherQueueTimer? _edgeTimer;
    private bool _photoInfoQueued;

    private void RefreshTreePictures()
    {
        if (_tree == null) return;
        if (_displayMode != 2 || !_viewerMode || !_treeOpen || _list is not { } list)
        {
            _tree.SetPictures(null);
            return;
        }
        _thumbnails ??= new ThumbnailCache(DispatcherQueue);
        _tree.SetPictures(_thumbnails, list.Count, _currentIndex,
            i => ReferenceEquals(list, _list) && i < list.Count ? list.GetPath(i) : null,
            path => _book?.Label(path) ?? System.IO.Path.GetFileName(path));
    }

    private double BarWidth => RootGrid.ActualWidth - AppTitleBar.Margin.Left - AppTitleBar.Margin.Right;
    private bool OverDrawer(double x) => x < AppTitleBar.Margin.Left || x >= RootGrid.ActualWidth - AppTitleBar.Margin.Right;

    // Reserve the whole drawer until its closing animation has actually finished.
    private void UpdateOverlayBounds()
    {
        if (_closing) return;
        double left = _displayMode != 0 && (_treeOpen || _tree?.IsVisuallyActive == true)
            ? Math.Max(260, TreeHost.ActualWidth) : 0;
        double right = _displayMode != 0 && (_infoOpen || _info?.IsVisuallyActive == true)
            ? Math.Max(320, InfoHost.ActualWidth) : 0;
        var margin = new Thickness(left, 0, right, 0);
        if (!AppTitleBar.Margin.Equals(margin))
            AppTitleBar.Margin = StatusBar.Margin = margin;
        UpdateFrameTitle();
        if (_displayMode != 0 && BarWidth < FrameButtons.ActualWidth)
            AppTitleBar.Visibility = Visibility.Collapsed;
        RefreshPhotoInfo();
    }

    private bool CanOpenFromEdge => !_closing && _displayMode == 2 && _viewerMode && !_editing &&
        !AnyDialogOpen && !_treeOpen && _tree?.IsVisuallyActive != true && AppConfig.Browse.FullScreenEdge;

    private void UpdateOverlayPointer(PointerRoutedEventArgs e)
    {
        if (AnyDialogOpen || _closing)
        {
            _edgeTimer?.Stop();
            return;
        }
        var point = e.GetCurrentPoint(RootGrid);
        var buttons = point.Properties;
        bool idleMouse = e.Pointer.PointerDeviceType == PointerDeviceType.Mouse && !buttons.IsLeftButtonPressed &&
            !buttons.IsRightButtonPressed && !buttons.IsMiddleButtonPressed && !buttons.IsXButton1Pressed &&
            !buttons.IsXButton2Pressed;
        UpdateOverlayAt(point.Position, idleMouse);
    }

    private void UpdateOverlayAt(Windows.Foundation.Point p, bool idleMouse)
    {
        if (_treeOpen && p.X >= AppTitleBar.Margin.Left) _tree?.PointerLeftPanel();
        bool free = !OverDrawer(p.X);
        var title = free && p.Y <= 36 && BarWidth >= (_displayMode == 1 ? 138 : 92)
            ? Visibility.Visible : Visibility.Collapsed;
        if (AppTitleBar.Visibility != title)
        {
            AppTitleBar.Visibility = title;
            RefreshPhotoInfo();
        }
        StatusBar.Visibility = free && p.Y >= RootGrid.ActualHeight - 43
            ? Visibility.Visible : Visibility.Collapsed;
        if (_displayMode == 2 && _viewerMode && !_editing) UpdateFilmstripProximity(p);

        if (!idleMouse || !CanOpenFromEdge || p.X < 0 || p.X > 4 || p.Y < 56 || p.Y >= RootGrid.ActualHeight - 48)
        {
            _edgeTimer?.Stop();
            return;
        }
        if (_edgeTimer == null)
        {
            _edgeTimer = DispatcherQueue.CreateTimer();
            _edgeTimer.Interval = TimeSpan.FromMilliseconds(180);
            _edgeTimer.IsRepeating = false;
            _edgeTimer.Tick += (_, _) =>
            {
                if (CanOpenFromEdge) SetTreeOpen(true, fromEdge: true);
            };
        }
        if (!_edgeTimer.IsRunning) _edgeTimer.Start();
    }

    private void QueuePhotoInfo()
    {
        if (_photoInfoQueued || _closing || _displayMode != 2 || !AppConfig.Browse.FullScreenInfo) return;
        _photoInfoQueued = DispatcherQueue.TryEnqueue(() =>
        {
            _photoInfoQueued = false;
            RefreshPhotoInfo();
        });
    }

    private void RefreshPhotoInfo()
    {
        if (_closing) return;
        if (_displayMode != 2 || !_viewerMode || !Viewer.HasImage || _editing ||
            !AppConfig.Browse.FullScreenInfo || AppTitleBar.Visibility == Visibility.Visible ||
            AppTitleBar.Margin.Left > 0 || AnyDialogOpen)
        {
            PhotoOverlay.Visibility = Visibility.Collapsed;
            return;
        }

        var fields = AppConfig.Browse.FullScreenFields;
        var (w, h) = FrameSource;
        List<string> details = [];
        bool resolution = fields.HasFlag(PhotoFields.Resolution);
        if (fields.HasFlag(PhotoFields.Megapixels)) details.Add($"{w * h / 1e6:0.##} MP");
        if (fields.HasFlag(PhotoFields.Size)) details.Add(FileSizeText.Text);
        if (fields.HasFlag(PhotoFields.Index)) details.Add(IndexText.Text);
        if (fields.HasFlag(PhotoFields.Zoom)) details.Add(ZoomText.Text);
        bool name = fields.HasFlag(PhotoFields.Name);
        PhotoHeading.Visibility = name || resolution ? Visibility.Visible : Visibility.Collapsed;
        PhotoHeading.ColumnSpacing = name && resolution ? 10 : 0;
        PhotoName.Text = TitleText.Text;
        PhotoName.Visibility = name ? Visibility.Visible : Visibility.Collapsed;
        PhotoResolution.Text = $"{w:0} × {h:0}";
        PhotoResolution.Visibility = resolution ? Visibility.Visible : Visibility.Collapsed;
        PhotoDetails.Text = string.Join("  ·  ", details);
        PhotoDetails.Visibility = details.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        PhotoOverlay.MaxWidth = Math.Max(0, Math.Min(520, BarWidth - 140));
        PositionPhotoInfo();
        PhotoOverlay.Visibility = Visibility.Visible;
    }

    private void PositionPhotoInfo()
    {
        double left = TreeGlassButton.IsRevealed ? 68 : 16;
        if (PhotoOverlay.Margin.Left != left) PhotoOverlay.Margin = new Thickness(left, 12, 16, 0);
    }
}
