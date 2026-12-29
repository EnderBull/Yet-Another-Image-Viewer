// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Dispatching;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Yaiv.App.Imaging;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private DispatcherQueueTimer? _edgeTimer, _barHideTimer;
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

    private const double CaptionMinimum = 138, TreeWidth = 260, InfoWidth = 320;
    private bool _lastDrawerRight, _updatingBounds, _stackedDrawer;
    private bool DualDrawerRoom => RootGrid.ActualWidth >= TreeWidth + InfoWidth + CaptionMinimum;
    private double BarWidth => RootGrid.ActualWidth - AppTitleBar.Margin.Left - AppTitleBar.Margin.Right;
    private double CanvasWidth => RootGrid.ActualWidth - StatusBar.Margin.Left - StatusBar.Margin.Right;
    private bool OverDrawer(double x) => x < StatusBar.Margin.Left || x >= RootGrid.ActualWidth - StatusBar.Margin.Right;
    private bool CanShowStatus => CanvasWidth >= CaptionMinimum && RootGrid.ActualHeight >= 90;
    private bool CanShowDock => _displayMode == 0 || (CanvasWidth >= 200 && RootGrid.ActualHeight >= 260);
    private double DockZone => _displayMode == 0 ? FilmstripSenseHeight + FilmstripHost.Margin.Bottom :
        Math.Min(FilmstripSenseHeight + FilmstripHost.Margin.Bottom, RootGrid.ActualHeight * 0.48);
    private bool HasViewerPopup => RootGrid.XamlRoot is { } root &&
        VisualTreeHelper.GetOpenPopupsForXamlRoot(root).Any(p => p.IsLightDismissEnabled);

    private void PrepareDrawer(bool right)
    {
        _lastDrawerRight = right;
        if (_displayMode == 0 || DualDrawerRoom) return;
        if (right)
        {
            SetTreeOpen(false);
            _tree?.FinishClosing();
        }
        else
        {
            SetInfoOpen(false);
            _info?.FinishClosing();
        }
    }

    private void UpdateOverlayBounds()
    {
        if (_closing || _updatingBounds) return;
        _updatingBounds = true;
        try
        {
            double width = RootGrid.ActualWidth;
            bool floating = _displayMode != 0;
            if (floating && width > 0 && !DualDrawerRoom &&
                _tree?.IsVisuallyActive == true && _info?.IsVisuallyActive == true)
                PrepareDrawer(_infoOpen && (!_treeOpen || _lastDrawerRight));

            // Keep the closing drawer's space until its last visible frame.
            double available = floating && width > 0 ? width : double.PositiveInfinity;
            _tree?.LimitWidth(available);
            _info?.LimitWidth(available);
            double left = _tree?.IsVisuallyActive == true ? Math.Min(available, TreeWidth) : 0;
            double right = _info?.IsVisuallyActive == true ? Math.Min(available, InfoWidth) : 0;
            var margin = floating ? new Thickness(left, 0, right, 0) : new Thickness(0);
            if (!StatusBar.Margin.Equals(margin)) StatusBar.Margin = margin;
            // Very narrow pictures need a separate caption row above the drawer.
            _stackedDrawer = floating && left + right > 0 && CanvasWidth < CaptionMinimum;
            var inset = _stackedDrawer ? new Thickness(0, AppTitleBar.Height, 0, 0) : new Thickness(0);
            if (!TreeHost.Margin.Equals(inset)) TreeHost.Margin = InfoHost.Margin = inset;
            if (_stackedDrawer) margin = new Thickness(0);
            if (!AppTitleBar.Margin.Equals(margin)) AppTitleBar.Margin = margin;
            if (floating && !CanShowStatus) StatusBar.Visibility = Visibility.Collapsed;
            UpdateFrameTitle();
            UpdateFilmstripMargins();
            RefreshPhotoInfo();
            UpdateZoomMap();
        }
        finally { _updatingBounds = false; }
    }

    private void HideFloatingBars()
    {
        _edgeTimer?.Stop();
        if (_displayMode == 0 || _closing) return;
        _barHideTimer?.Stop();
        AppTitleBar.Visibility = StatusBar.Visibility = Visibility.Collapsed;
        _pointerInFilmstripZone = false;
        HideFilmstrip();
        UpdateGlassSuppression();
    }

    private bool CanOpenFromEdge => !_closing && _displayMode == 2 && _viewerMode && !_editing && !Viewer.HoldingZoom &&
        !AnyDialogOpen && !_treeOpen && _tree?.IsVisuallyActive != true && AppConfig.Browse.FullScreenEdge;

    private void UpdateOverlayPointer(PointerRoutedEventArgs e)
    {
        if (AnyDialogOpen || _closing || Viewer.HoldingZoom)
        {
            _edgeTimer?.Stop();
            return;
        }
        var point = e.GetCurrentPoint(RootGrid);
        var buttons = point.Properties;
        bool idleMouse = e.Pointer.PointerDeviceType == PointerDeviceType.Mouse && !buttons.IsLeftButtonPressed &&
            !buttons.IsRightButtonPressed && !buttons.IsMiddleButtonPressed && !buttons.IsXButton1Pressed &&
            !buttons.IsXButton2Pressed;
        if (idleMouse) _barPressed = false; // release outside an uncaptured button
        UpdateOverlayAt(point.Position, idleMouse);
    }

    private void UpdateOverlayAt(Windows.Foundation.Point p, bool idleMouse)
    {
        if (!idleMouse || _barPressed || _menuOpen)
        {
            _barHideTimer?.Stop();
            _edgeTimer?.Stop();
            return;
        }
        if (_treeOpen && p.X >= StatusBar.Margin.Left) _tree?.PointerLeftPanel();
        bool free = !OverDrawer(p.X);
        bool top = (free || _stackedDrawer) && p.Y <= (_stackedDrawer ? AppTitleBar.Height - 1 : 36);
        bool bottom = free && CanShowStatus && p.Y >= RootGrid.ActualHeight - 43;
        var title = top ? Visibility.Visible : Visibility.Collapsed;
        var status = bottom ? Visibility.Visible : Visibility.Collapsed;
        if (top || bottom) _barHideTimer?.Stop();
        if (!top && !bottom && (AppTitleBar.Visibility == Visibility.Visible || StatusBar.Visibility == Visibility.Visible))
        {
            // Briefly tolerate a pointer straying off a button. Keep Dock tracking independent.
            _barHideTimer ??= CreateTimer(TimeSpan.FromMilliseconds(120), () =>
            {
                if (_displayMode == 0 || _closing || _barPressed || _menuOpen || HasViewerPopup) return;
                AppTitleBar.Visibility = StatusBar.Visibility = Visibility.Collapsed;
                UpdateGlassSuppression();
            });
            if (!_barHideTimer.IsRunning) _barHideTimer.Start();
        }
        else if (AppTitleBar.Visibility != title || StatusBar.Visibility != status)
        {
            if (HasViewerPopup) return;
            AppTitleBar.Visibility = title;
            StatusBar.Visibility = status;
            UpdateGlassSuppression();
        }
        if (_viewerMode && !_editing) UpdateFilmstripProximity(p);

        if (!CanOpenFromEdge || !free || p.X < 0 || p.X > 4 || p.Y < 64 ||
            p.Y >= RootGrid.ActualHeight - (CanShowDock ? DockZone : 48) ||
            Math.Abs(p.Y - RootGrid.ActualHeight / 2) <= PrevGlassButton.MagneticRadius)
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
            _treeOpen || _tree?.IsVisuallyActive == true || TreeGlassButton.IsRevealed || AnyDialogOpen)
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
        PhotoOverlay.Visibility = Visibility.Visible;
    }
}
