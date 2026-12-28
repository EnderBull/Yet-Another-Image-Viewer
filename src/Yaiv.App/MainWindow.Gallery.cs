// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Media;
using Windows.ApplicationModel.DataTransfer;
using Windows.Foundation;
using WinRT.Interop;
using Yaiv.App.Controls;
using Yaiv.App.Editing;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;
using Yaiv.App.Settings;
using Yaiv.App.Transfers;
using SortKey = Yaiv.App.Interop.SortKey;

namespace Yaiv.App;

/// <summary>
/// Phase 6 (decisions Q17-Q23): thumbnail grid mode of the main window.
/// <list type="bullet">
/// <item>Opening a folder (button, drag &amp; drop, folder tree, command line) shows the grid;
/// a single picture still opens the viewer directly.</item>
/// <item>Grid → viewer (double click / Enter) and viewer → grid ("← 返回", Backspace, Esc) with
/// the photo flying between its card and the canvas (non-linear ease-out), falling back to a
/// fade when a rectangle cannot be measured.</item>
/// <item>Docked, resizable folder tree with pinned folders; photos dragged onto a folder are
/// copied (other volume) or moved (same volume; Ctrl = copy, Shift = move).</item>
/// <item>Context menu: open, copy to / move to (folder picker opened at the last target +
/// up to five recent targets), batch rename (F2), delete to the Recycle Bin (Delete),
/// reveal in Explorer, copy path.</item>
/// <item>Background multi-task transfers with the collapsible progress tray; the grid and the
/// image list refresh when a task touches the open folder.</item>
/// </list>
/// Windows-only UI: statically written, to be compiled and verified on Windows 11.
/// </summary>
public sealed partial class MainWindow
{
    private static readonly TimeSpan EnterTransition = TimeSpan.FromMilliseconds(280);
    private static readonly TimeSpan ReturnTransition = TimeSpan.FromMilliseconds(260);

    private bool _galleryMode;
    private ThumbnailGalleryView? _gallery;
    private GalleryThumbnailService? _galleryThumbs;
    private NativeImageList? _galleryModelList;
    private (int Count, SortKey Key, bool Descending) _galleryModelOrder;
    private GalleryBuildOptions? _galleryModelOptions;
    private GallerySnapshot? _galleryModel;

    private sealed record GalleryBuildOptions(bool Combine, bool Group, string Collapsed)
    {
        public static GalleryBuildOptions Capture(GallerySettings settings) =>
            new(settings.CombineRawJpg, settings.GroupByFormat, string.Join(';', settings.CollapsedGroups));

        public GallerySnapshot Build(NativeImageList list) =>
            NativeGallery.Build(list, Combine, Group, Collapsed.Split(';', StringSplitOptions.RemoveEmptyEntries));
    }
    private FolderTreePanel? _dockedTree;
    private bool? _welcomeTreeCollapsed;
    private string? _emptyGalleryDirectory;
    private FileTransferManager? _transfers;
    private TransferProgressTray? _tray;
    private GalleryTransitionOverlay? _transition;
    private bool _cacheListBound;
    private bool _galleryDialogOpen;
    private bool _transitionFrameShown;
    private bool _waitingWithGallery;
    private readonly CompositeTransform _entryTransform = new();
    private bool _revealingViewer;
    private sealed record GalleryOrigin(string Path, Point ScreenOrigin, double Dpi, Rect Card,
        double Width, double Height, double Top, WindowChrome.Placement Placement);
    private GalleryOrigin? _galleryOrigin;
    private GalleryOrigin? _fullScreenGallery;
    private bool _returningToGrid;
    private long _layoutDeadline;
    private bool _presenterPending;

    private void EnterFullScreenAfterLayout(object? sender, object args)
    {
        var hwnd = WindowNative.GetWindowHandle(this);
        CancelPendingPresenter();
        if (!_closing && _displayMode == 2 && _viewerMode)
        {
            var area = DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest);
            if (area != null) WindowChrome.ChangeGalleryPresenter(hwnd, AppWindow, area.OuterBounds, true);
            else AppWindow.SetPresenter(AppWindowPresenterKind.FullScreen);
        }
    }

    private void CancelPendingPresenter()
    {
        if (!_presenterPending) return;
        _presenterPending = false;
        CompositionTarget.Rendered -= EnterFullScreenAfterLayout;
    }

    [DllImport("user32.dll")]
    private static extern bool ClientToScreen(nint hwnd, ref Windows.Graphics.PointInt32 point);

    // WinUI coordinates are local logical pixels. The client origin, monitor
    // and DPI can all change while switching presenters.
    private bool TryContentOrigin(out Point origin, out double dpi)
    {
        dpi = RootGrid.XamlRoot?.RasterizationScale ?? 1;
        origin = default;
        Windows.Graphics.PointInt32 client = default;
        if (!ClientToScreen(WindowNative.GetWindowHandle(this), ref client)) return false;
        var offset = ContentHost.TransformToVisual(RootGrid).TransformPoint(default);
        origin = new(client.X + offset.X * dpi, client.Y + offset.Y * dpi);
        return true;
    }

    private void PinGallery(string path, Rect card)
    {
        if (!TryContentOrigin(out var origin, out double dpi) || GalleryHost.ActualWidth <= 0 ||
            GalleryHost.ActualHeight <= 0) return;
        var offset = ContentHost.TransformToVisual(RootGrid).TransformPoint(default);
        _galleryOrigin = new(path, origin, dpi, card, GalleryHost.ActualWidth, GalleryHost.ActualHeight, offset.Y,
            WindowChrome.GetPlacement(WindowNative.GetWindowHandle(this)));
        _fullScreenGallery = _galleryOrigin;
        SizePinnedGallery(_galleryOrigin);
    }

    private void SizePinnedGallery(GalleryOrigin layout)
    {
        // Keep the original grid and scroll position behind the moving photo.
        GalleryHost.Width = layout.Width;
        GalleryHost.Height = layout.Height;
        GalleryHost.HorizontalAlignment = HorizontalAlignment.Left;
        GalleryHost.VerticalAlignment = VerticalAlignment.Top;
    }

    private Rect PositionPinnedGallery()
    {
        if (_galleryOrigin is not { } saved ||
            DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest) is not { } area)
            return default;
        double dpi = RootGrid.XamlRoot?.RasterizationScale ?? 1;
        var bounds = area.OuterBounds;
        // The round trip goes through physical pixels. Round the edges
        // once, rather than accumulating rounded logical translations.
        double x = (Math.Round(saved.ScreenOrigin.X) - bounds.X) / dpi;
        double y = (Math.Round(saved.ScreenOrigin.Y) - bounds.Y) / dpi;
        double scale = saved.Dpi / dpi;
        if (_presenterPending && !_maximized)
        {
            // A card at the far edge can fall outside the original backing
            // surface after translation. Reserve space for one render pass,
            // keeping the visible window region and saved placement intact.
            var client = AppWindow.ClientSize;
            int w = (int)Math.Min(bounds.Width, Math.Ceiling(x * dpi + GalleryHost.Width * saved.Dpi));
            int h = (int)Math.Min(bounds.Height, Math.Ceiling(y * dpi + GalleryHost.Height * saved.Dpi));
            bool outside = x * dpi + saved.Card.Right * saved.Dpi > client.Width ||
                           y * dpi + saved.Card.Bottom * saved.Dpi > client.Height;
            if (outside && (w > client.Width || h > client.Height))
            {
                WindowChrome.ReserveSurface(WindowNative.GetWindowHandle(this), Math.Max(client.Width, w), Math.Max(client.Height, h));
            }
        }
        GalleryHost.RenderTransform = new CompositeTransform
        {
            TranslateX = x, TranslateY = y, ScaleX = scale, ScaleY = scale,
        };
        Rect card = saved.Card;
        double Pixel(double value) => Math.Round(value * saved.Dpi) / dpi;
        return new(x + Pixel(card.Left), y + Pixel(card.Top),
            Pixel(card.Right) - Pixel(card.Left), Pixel(card.Bottom) - Pixel(card.Top));
    }

    private void UnpinGallery()
    {
        CancelPendingPresenter();
        if (_layoutDeadline != 0)
        {
            CompositionTarget.Rendering -= WaitForFullScreenLayout;
            _layoutDeadline = 0;
        }
        if (_galleryOrigin == null) return;
        _galleryOrigin = null;
        GalleryHost.RenderTransform = null;
        GalleryHost.Width = GalleryHost.Height = double.NaN;
        GalleryHost.HorizontalAlignment = HorizontalAlignment.Stretch;
        GalleryHost.VerticalAlignment = VerticalAlignment.Stretch;
    }

    private bool FullScreenLayoutReady()
    {
        if (_presenterPending) return false;
        var area = DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest);
        if (area == null) return false;
        var bounds = area.OuterBounds;
        double dpi = RootGrid.XamlRoot?.RasterizationScale ?? 1;
        return Math.Abs(ContentHost.ActualWidth * dpi - bounds.Width) <= 2 &&
               Math.Abs(ContentHost.ActualHeight * dpi - bounds.Height) <= 2;
    }

    private void WaitForFullScreenLayout(object? sender, object args)
    {
        if (_closing || !_waitingWithGallery) { UnpinGallery(); return; }
        if (_presenterPending || (!FullScreenLayoutReady() && Environment.TickCount64 < _layoutDeadline)) return;
        CompositionTarget.Rendering -= WaitForFullScreenLayout;
        _layoutDeadline = 0;
        BeginViewerReveal();
    }

    private void CompleteGalleryHandoff()
    {
        _transitionFrameShown = true;
        _transition?.Release();
        if (!_waitingWithGallery || _layoutDeadline != 0) return;
        if (_displayMode == 2 && !_closing && !FullScreenLayoutReady())
        {
            _layoutDeadline = Environment.TickCount64 + 350;
            CompositionTarget.Rendering += WaitForFullScreenLayout;
            return;
        }
        BeginViewerReveal();
    }

    private void BeginViewerReveal()
    {
        _waitingWithGallery = false;
        if (_displayMode != 2 || !Viewer.HasImage || _closing)
        {
            FinishViewerReveal();
            return;
        }
        Rect card = PositionPinnedGallery();
        AnimateFullScreenPhoto(card, returning: false);
    }

    private void AnimateFullScreenPhoto(Rect card, bool returning)
    {
        double scale = .90, dx = 0, dy = 0;
        bool anchored = false;
        if (_galleryOrigin?.Path == _currentPath && card.Width > 0 && card.Height > 0 &&
            card.Right > 0 && card.Bottom > 0 && card.Left < ContentHost.ActualWidth &&
            card.Top < ContentHost.ActualHeight && !Viewer.ShowingAstroGrid && FullScreenLayoutReady() &&
            TryVisiblePhoto(out Rect photo))
        {
            // Use the same visible image bounds as the reverse transition.
            // The transform origin is the centre of the viewer, which need
            // not coincide with the centre of a zoomed or panned photo.
            scale = Math.Min(card.Width / photo.Width, card.Height / photo.Height);
            double cx = ContentHost.ActualWidth / 2, cy = ContentHost.ActualHeight / 2;
            dx = card.X + card.Width / 2 - cx - scale * (photo.X + photo.Width / 2 - cx);
            dy = card.Y + card.Height / 2 - cy - scale * (photo.Y + photo.Height / 2 - cy);
            anchored = true;
        }
        _revealingViewer = !returning;
        Canvas.SetZIndex(GalleryHost, -1);
        _transition!.RevealViewer(returning ? ReturnTransition : EnterTransition, progress =>
        {
            double remaining = returning ? progress : 1 - progress;
            _entryTransform.ScaleX = _entryTransform.ScaleY = 1 + (scale - 1) * remaining;
            _entryTransform.TranslateX = dx * remaining;
            _entryTransform.TranslateY = dy * remaining;
            Viewer.Opacity = anchored ? 1 : Math.Min(1, (1 - remaining) * 1.4);
            GalleryHost.Opacity = remaining;
        }, returning ? QueueGalleryRestore : FinishViewerReveal);
    }

    private void ResetPhotoTransform()
    {
        _entryTransform.ScaleX = _entryTransform.ScaleY = 1;
        _entryTransform.TranslateX = _entryTransform.TranslateY = 0;
        Canvas.SetZIndex(GalleryHost, 0);
        Viewer.Opacity = 1;
        GalleryHost.Opacity = 1;
        GalleryHost.IsHitTestVisible = true;
    }

    private void FinishViewerReveal()
    {
        _revealingViewer = false;
        ResetPhotoTransform();
        GalleryHost.Visibility = Visibility.Collapsed;
        UnpinGallery();
        ReleaseGalleryImages(_currentPath);
    }

    private void QueueGalleryRestore()
    {
        if (!_returningToGrid || _closing) return;
        // Give the final photo position a full render pass of its own.
        CompositionTarget.Rendering += PrepareGalleryWindow;
    }

    private void PrepareGalleryWindow(object? sender, object args)
    {
        CompositionTarget.Rendering -= PrepareGalleryWindow;
        if (!_returningToGrid || _closing) return;
        var area = DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest);
        if (area != null)
            WindowChrome.ChangeGalleryPresenter(WindowNative.GetWindowHandle(this), AppWindow, area.OuterBounds, false);
        // Submit the small window's local layout before restoring it.
        // Restoring first would crop the still full-sized image.
        Viewer.Visibility = Visibility.Collapsed;
        GalleryHost.RenderTransform = new TranslateTransform { Y = _galleryOrigin!.Top };
        CompositionTarget.Rendered += RestoreGalleryWindow;
    }

    private void RestoreGalleryWindow(object? sender, object args) => FinishGalleryReturn();

    private void FinishGalleryReturn()
    {
        if (!_returningToGrid) return;
        _returningToGrid = false;
        CompositionTarget.Rendering -= PrepareGalleryWindow;
        CompositionTarget.Rendered -= RestoreGalleryWindow;
        if (!_closing && _fullScreenGallery is { } target && AppWindow.Presenter is OverlappedPresenter)
        {
            _fullScreenGallery = null;
            WindowChrome.RestorePlacement(WindowNative.GetWindowHandle(this), target.Placement);
        }
        _transition?.Cancel();
        Viewer.Visibility = Visibility.Collapsed;
        ResetPhotoTransform();
        UnpinGallery();
        if (_closing) return;
        ExitViewing();
        Viewer.Clear();
        StatusBar.Visibility = Visibility.Collapsed;
        UpdateFloatingBackdropMode();
        _gallery?.Focus(FocusState.Programmatic);
    }

    private double _treeWidthAtDragStart;
    private double _pendingTreeWidth = -1;
    private bool _treeDragHooked;
    private bool _treeCollapseAnimHooked;
    private readonly Stopwatch _treeCollapseClock = new();
    private double _treeAnimFromWidth;
    private double _treeAnimToWidth;
    private readonly TranslateTransform _dockedTreeSlide = new();
    private int _galleryReloadGeneration;

    private bool AnyDialogOpen => _restoreInProgress || _settingsOpen || _deleteDialogOpen || _galleryDialogOpen || _confirmingClose || _closing;
    private bool IsWelcomeMode => !_viewerMode && !_galleryMode;
    private bool DockedTreeCollapsed => IsWelcomeMode
        ? _welcomeTreeCollapsed ?? true
        : AppConfig.Gallery.DockedTreeCollapsed;
    // The native list clears its directory if the scan returns Empty.
    private string? BrowseDirectory => _emptyGalleryDirectory ?? _list?.Directory;

    // ================================================================== setup

    private ThumbnailGalleryView EnsureGallery()
    {
        if (_gallery is not null)
        {
            return _gallery;
        }
        ConfigureThumbnailCache();
        _galleryThumbs = new GalleryThumbnailService(DispatcherQueue);
        _gallery = new ThumbnailGalleryView();
        _gallery.DragFailed += (_, message) => ShowHint(message);
        GallerySettings g = AppConfig.Gallery;
        _gallery.SetToolbarState(AppConfig.Browse.SortKey, AppConfig.Browse.SortDescending, g.GroupByFormat,
                                 g.CombineRawJpg, g.GalleryTileSize);
        _gallery.OpenRequested += (_, entry) => OpenFromGallery(entry);
        _gallery.ContextMenuRequested += (_, args) => ShowGalleryContextMenu(args);
        _gallery.ActionRequested += (_, action) => OnGalleryAction(action);
        _gallery.SortChanged += (_, order) => ApplySortOrder(order.Key, order.Descending);
        _gallery.GroupingChanged += (_sender, group) =>
        {
            AppConfig.Gallery.GroupByFormat = group;
            AppConfig.TrySave(out _);
            RebuildGallery(focusPath: null, resetScroll: true);
        };
        _gallery.CombineChanged += (_sender, combine) =>
        {
            AppConfig.Gallery.CombineRawJpg = combine;
            AppConfig.TrySave(out _);
            RebuildGallery(focusPath: null, resetScroll: false);
        };
        _gallery.TileSizeChanged += (_sender, size) =>
        {
            AppConfig.Gallery.GalleryTileSize = size;
            AppConfig.TrySave(out _);
        };
        _gallery.GroupCollapsedChanged += (_sender, change) =>
        {
            List<string> collapsed = AppConfig.Gallery.CollapsedGroups;
            collapsed.RemoveAll(k => string.Equals(k, change.Key, StringComparison.OrdinalIgnoreCase));
            if (change.Collapsed)
            {
                collapsed.Add(change.Key);
            }
            AppConfig.TrySave(out _);
        };
        _gallery.Visibility = Visibility.Collapsed;
        _gallery.SetLiveResizing(_treeCollapseAnimHooked || _treeWidthAtDragStart > 0);
        GalleryCanvas.Children.Add(_gallery);
        return _gallery;
    }

    private void InitializeDockedTreeLayout()
    {
        DockedTreeHost.RenderTransform = _dockedTreeSlide;
        TreeSplitter.DragDelta += (_, dx) =>
        {
            StopDockedTreeAnimation();
            if (_treeWidthAtDragStart <= 0)
            {
                _treeWidthAtDragStart = DockedTreeColumn.ActualWidth;
                _gallery?.SetLiveResizing(true);
            }
            _pendingTreeWidth = Math.Clamp(_treeWidthAtDragStart + dx, GallerySettings.MinTreeWidth, GallerySettings.MaxTreeWidth);
            if (!_treeDragHooked)
            {
                _treeDragHooked = true;
                CompositionTarget.Rendering += OnTreeDragRenderTick;
            }
        };
        TreeSplitter.DragCompleted += (_, _) =>
        {
            if (_treeDragHooked)
            {
                _treeDragHooked = false;
                CompositionTarget.Rendering -= OnTreeDragRenderTick;
            }
            if (_pendingTreeWidth > 0)
            {
                DockedTreeColumn.Width = new GridLength(Math.Round(_pendingTreeWidth));
                _pendingTreeWidth = -1;
            }
            _treeWidthAtDragStart = 0;
            _gallery?.SetLiveResizing(false);
            AppConfig.Gallery.DockedTreeWidth = DockedTreeColumn.Width.Value;
            AppConfig.TrySave(out _);
        };
        ApplyDockedTreeLayout();
    }

    private void OnTreeDragRenderTick(object? sender, object e)
    {
        if (_pendingTreeWidth > 0)
        {
            double w = Math.Round(_pendingTreeWidth);
            if (Math.Abs(DockedTreeColumn.Width.Value - w) >= 1.0)
            {
                DockedTreeColumn.Width = new GridLength(w);
            }
            _pendingTreeWidth = -1;
        }
        else if (_treeDragHooked)
        {
            _treeDragHooked = false;
            CompositionTarget.Rendering -= OnTreeDragRenderTick;
        }
    }

    private void ConfigureThumbnailCache()
    {
        ThumbnailCacheSettings t = AppConfig.ThumbnailCache;
        NativeGallery.ConfigureThumbnailCache(t.DiskCacheEnabled, t.CacheDirectory,
                                              (ulong)t.MaxSizeMB * 1024UL * 1024UL, (uint)t.MaxAgeDays);
        if (_galleryThumbs is not null && BrowseDirectory is string dir)
        {
            _galleryThumbs.UseDiskCache = t.DiskCacheEnabled && !NativeGallery.IsRemovableDrive(dir);
        }
    }

    private FolderTreePanel EnsureDockedTree()
    {
        if (_dockedTree is not null)
        {
            return _dockedTree;
        }
        _dockedTree = new FolderTreePanel(docked: true);
        HookTreeCommon(_dockedTree);
        _dockedTree.CloseRequested += (_, _) => SetDockedTreeCollapsed(true);
        DockedTreeHost.Children.Add(_dockedTree);
        _dockedTree.SetOpen(true);
        return _dockedTree;
    }

    /// <summary>Pinned folders + drop target, shared by the floating and the docked tree.</summary>
    private void HookTreeCommon(FolderTreePanel tree)
    {
        tree.SetPinnedFolders(AppConfig.Gallery.PinnedFolders);
        tree.PinRequested += (_, request) => SetPinned(request.Path, request.Pin);
        tree.FilesDropped += (_, drop) => StartTransfer(drop.Copy ? TransferKind.Copy : TransferKind.Move, drop.Groups,
                                                        drop.Folder, remember: false);
        if (tree.IsDocked)
        {
            tree.FolderInvoked += (_, folder) => _ = OpenPathAsync(folder, fromTree: true);
        }
    }

    private void SetPinned(string path, bool pin)
    {
        List<string> pinned = AppConfig.Gallery.PinnedFolders;
        pinned.RemoveAll(p => string.Equals(Path.TrimEndingDirectorySeparator(p), Path.TrimEndingDirectorySeparator(path),
                                            StringComparison.OrdinalIgnoreCase));
        if (pin)
        {
            pinned.Add(path);
        }
        AppConfig.TrySave(out _);
        _tree?.SetPinnedFolders(pinned);
        _dockedTree?.SetPinnedFolders(pinned);
        if (IsWelcomeMode)
        {
            RefreshWelcomeShortcuts();
        }
        ShowHint(pin ? $"已固定到顶部：{Path.GetFileName(Path.TrimEndingDirectorySeparator(path))}" : "已取消固定");
    }

    private void SetDockedTreeCollapsed(bool collapsed)
    {
        if (DockedTreeCollapsed == collapsed)
        {
            return;
        }
        if (IsWelcomeMode)
        {
            _welcomeTreeCollapsed = collapsed;
        }
        else
        {
            AppConfig.Gallery.DockedTreeCollapsed = collapsed;
            AppConfig.TrySave(out _);
        }
        if (!collapsed)
        {
            _ = EnsureDockedTree().RevealAsync(_book == null ? BrowseDirectory : Path.GetDirectoryName(_book.Original));
        }
        AnimateDockedTree(collapsed);
        if (_galleryMode)
        {
            _gallery?.Focus(FocusState.Programmatic);
        }
        else if (collapsed)
        {
            DockedTreeToggleButton.Focus(FocusState.Programmatic);
        }
    }

    private void AnimateDockedTree(bool collapsed)
    {
        _treeAnimFromWidth = DockedTreeHost.Visibility == Visibility.Visible ? DockedTreeColumn.Width.Value : 0.0;
        _treeAnimToWidth = collapsed ? 0.0 : AppConfig.Gallery.DockedTreeWidth;
        TreeSplitter.Visibility = Visibility.Collapsed;
        if (!collapsed)
        {
            DockedTreeHost.Visibility = Visibility.Visible;
        }
        _gallery?.SetLiveResizing(true);
        _treeCollapseClock.Restart();
        if (!_treeCollapseAnimHooked)
        {
            _treeCollapseAnimHooked = true;
            CompositionTarget.Rendering += OnDockedTreeAnimTick;
        }
    }

    private void OnDockedTreeAnimTick(object? sender, object e)
    {
        const double durationSec = 0.24;
        double t = Math.Clamp(_treeCollapseClock.Elapsed.TotalSeconds / durationSec, 0.0, 1.0);
        double eased = 1.0 - Math.Pow(1.0 - t, 3);
        double width = _treeAnimFromWidth + (_treeAnimToWidth - _treeAnimFromWidth) * eased;
        double fullWidth = Math.Max(1.0, AppConfig.Gallery.DockedTreeWidth);
        double openFraction = Math.Clamp(width / fullWidth, 0.0, 1.0);

        DockedTreeColumn.Width = new GridLength(Math.Max(0.0, Math.Round(width)));
        GalleryViewHost.CornerRadius = new CornerRadius(8.0 * openFraction, 0, 0, 0);
        GalleryViewHost.BorderThickness = new Thickness(openFraction, 1, 0, 0);
        DockedTreeHost.Opacity = openFraction;
        _dockedTreeSlide.X = (openFraction - 1.0) * 14.0;

        if (t >= 1.0)
        {
            ApplyDockedTreeLayout(_treeAnimToWidth == 0);
        }
    }

    private void StopDockedTreeAnimation()
    {
        if (_treeCollapseAnimHooked)
        {
            _treeCollapseAnimHooked = false;
            CompositionTarget.Rendering -= OnDockedTreeAnimTick;
        }
    }

    private void ApplyDockedTreeLayout() => ApplyDockedTreeLayout(DockedTreeCollapsed);

    private void ApplyDockedTreeLayout(bool collapsed)
    {
        StopDockedTreeAnimation();
        _gallery?.SetLiveResizing(false);
        DockedTreeColumn.Width = collapsed ? new GridLength(0) : new GridLength(AppConfig.Gallery.DockedTreeWidth);
        GalleryViewHost.CornerRadius = new CornerRadius(collapsed ? 0 : 8, 0, 0, 0);
        GalleryViewHost.BorderThickness = new Thickness(collapsed ? 0 : 1, 1, 0, 0);
        DockedTreeHost.Opacity = collapsed ? 0.0 : 1.0;
        _dockedTreeSlide.X = 0.0;
        DockedTreeHost.Visibility = collapsed ? Visibility.Collapsed : Visibility.Visible;
        TreeSplitter.Visibility = collapsed ? Visibility.Collapsed : Visibility.Visible;
    }

    private void DockedTreeToggleButton_Click(object sender, RoutedEventArgs e) => ToggleDockedTree();

    private void ToggleDockedTree()
    {
        if (!_viewerMode && !AnyDialogOpen)
        {
            SetDockedTreeCollapsed(!DockedTreeCollapsed);
        }
    }

    private void BackButton_Click(object sender, RoutedEventArgs e) => BackToGallery();

    // ================================================================== mode switches

    /// <summary>A folder was opened: show its grid (decision Q17).</summary>
    private void EnterGalleryForList(string? focusPath, GalleryBuildOptions? preparedOptions = null,
                                     GallerySnapshot? preparedModel = null)
    {
        if (_list is null)
        {
            return;
        }
        _galleryReturn = null;
        ThumbnailGalleryView gallery = EnsureGallery();
        if (_galleryThumbs is not null && BrowseDirectory is string dir)
        {
            _galleryThumbs.UseDiskCache = AppConfig.ThumbnailCache.DiskCacheEnabled && !NativeGallery.IsRemovableDrive(dir);
        }
        ShowGalleryVisuals();
        RebuildGallery(focusPath, resetScroll: focusPath is null, preparedOptions, preparedModel);
        if (focusPath is not null)
        {
            int index = gallery.IndexOfPath(focusPath);
            gallery.FocusEntry(index, select: true, center: true);
        }
        gallery.Focus(FocusState.Programmatic);
    }

    /// <summary>Leaves the viewer (if shown) and makes the grid + docked tree visible.</summary>
    private void ShowGalleryVisuals(GalleryOrigin? restore = null)
    {
        FinishGalleryReturn();
        if (_revealingViewer) _transition?.Cancel();
        UnpinGallery();
        if (restore != null)
        {
            _returningToGrid = true;
            _galleryOrigin = restore;
            SizePinnedGallery(restore);
            PositionPinnedGallery();
        }
        _waitingWithGallery = false;
        Viewer.Opacity = 1;
        GalleryHost.IsHitTestVisible = restore == null;
        bool wasWelcome = IsWelcomeMode;
        bool previousTreeCollapsed = DockedTreeCollapsed;
        LeaveViewerForGallery();
        _galleryMode = true;
        if (_welcomeTreeCollapsed is bool welcomeCollapsed)
        {
            _welcomeTreeCollapsed = null;
            if (AppConfig.Gallery.DockedTreeCollapsed != welcomeCollapsed)
            {
                AppConfig.Gallery.DockedTreeCollapsed = welcomeCollapsed;
                AppConfig.TrySave(out _);
            }
        }
        if (!wasWelcome || previousTreeCollapsed != DockedTreeCollapsed)
        {
            ApplyDockedTreeLayout();
        }
        SetDropFeedback(false);
        WelcomePanel.Visibility = Visibility.Collapsed;
        WelcomeError.Visibility = Visibility.Collapsed;
        _gallery!.Visibility = Visibility.Visible;
        GalleryHost.Opacity = restore == null ? 1.0 : 0;
        GalleryHost.Visibility = Visibility.Visible;
        TreeGlassButton.Visibility = Visibility.Collapsed;
        DockedTreeToggleButton.Visibility = Visibility.Visible;
        BackButton.Visibility = Visibility.Collapsed;
        string? directory = BrowseDirectory;
        if (!DockedTreeCollapsed)
        {
            _ = EnsureDockedTree().RevealAsync(_book == null ? directory : Path.GetDirectoryName(_book.Original));
        }
        UpdateTitle(directory is null ? null : Path.TrimEndingDirectorySeparator(directory));
        if (directory is not null && string.IsNullOrEmpty(Path.GetFileName(Path.TrimEndingDirectorySeparator(directory))))
        {
            TitleText.Text = directory;
        }
        UpdateGlassSuppression();
    }

    /// <summary>Stops everything the viewer does and hides it (the grid takes over).</summary>
    private void LeaveViewerForGallery()
    {
        if (!_viewerMode)
        {
            return;
        }
        CancelFolderStep();
        ReleaseHeldKey();
        CancelPendingDeleteDoubleTap();
        StopAnimationPlayback();
        HideFilmstrip();
        SetInfoOpen(false);
        SetTreeOpen(false);
        _loader.CancelFull();
        _dwellTimer.Stop();
        _awaitIndex = -1;
        _awaitFullIndex = -1;
        AdvanceViewSequence();
        _shownIndex = -1;
        if (!_returningToGrid) ExitViewing();
        _viewerMode = false;
        ToolTipService.SetToolTip(CacheSettingsButton, "设置 (Ctrl+,)");
        ResetDds(null);
        if (!_returningToGrid)
        {
            Viewer.Visibility = Visibility.Collapsed;
            Viewer.Clear();
        }
        StatusBar.Visibility = Visibility.Collapsed;
        EditButton.Visibility = Visibility.Collapsed;
        PrevGlassButton.Visibility = Visibility.Collapsed;
        NextGlassButton.Visibility = Visibility.Collapsed;
        InfoGlassButton.Visibility = Visibility.Collapsed;
        _cache?.ReleaseBurst();
        UpdateFloatingBackdropMode();
    }

    /// <summary>Hides the grid (a single picture was opened, or back to the welcome canvas).</summary>
    private void HideGalleryVisuals()
    {
        FinishGalleryReturn();
        if (_revealingViewer) _transition?.Cancel();
        UnpinGallery();
        _waitingWithGallery = false;
        Viewer.Opacity = 1;
        GalleryHost.IsHitTestVisible = true;
        _galleryReturn = null;
        _galleryMode = false;
        ReleaseGalleryImages();
        _gallery?.Clear();
        _galleryModel = null;
        _galleryModelList = null;
        GalleryHost.Visibility = Visibility.Collapsed;
    }

    private void ReleaseGalleryImages(string? keepPath = null)
    {
        _gallery?.SuspendImages();
        _galleryThumbs?.ClearMemory(keepPath);
    }

    private void InvalidateRescannedThumbnails()
    {
        CancelFolderStep();
        _galleryThumbs?.ClearMemory();
        _thumbnails?.ClearMemory();
        _shownMetadataPath = null;
        lock (_recentLuminance)
        {
            _recentLuminance.Clear();
        }
    }

    private void UpdateBackButton()
    {
        BackButton.Visibility = _viewerMode && !_editing && _list is not null && _list.Count > 0
            ? Visibility.Visible
            : Visibility.Collapsed;
    }

    /// <summary>Rebuilds the cards from the current list (sort / group / RAW+JPG settings).</summary>
    private void RebuildGallery(string? focusPath, bool resetScroll, GalleryBuildOptions? preparedOptions = null,
                                GallerySnapshot? preparedModel = null, bool allowReuse = false)
    {
        if (_gallery is null || _galleryThumbs is null)
        {
            return;
        }
        if (_list is null)
        {
            _gallery.SetData(GallerySnapshot.Empty, _galleryThumbs, resetScroll: true);
            _gallery.ResumeImages();
            return;
        }
        GallerySnapshot snapshot;
        GalleryBuildOptions options = GalleryBuildOptions.Capture(AppConfig.Gallery);
        var (key, descending) = _list.GetSort();
        var order = (_list.Count, key, descending);
        bool reused = allowReuse && ReferenceEquals(_galleryModelList, _list) &&
            order == _galleryModelOrder && options == _galleryModelOptions && _galleryModel is not null;
        try
        {
            snapshot = reused ? _galleryModel! :
                preparedOptions == options && preparedModel is not null ? preparedModel : options.Build(_list);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            ShowHint("当前 Yaiv.Native.dll 不支持缩略图网格，请重新编译原生模块");
            snapshot = GallerySnapshot.Empty;
        }
        if (!reused)
        {
            _gallery.SetData(snapshot, _galleryThumbs, focusPath, resetScroll);
        }
        _galleryModelList = _list;
        _galleryModelOrder = order;
        _galleryModelOptions = options;
        _galleryModel = snapshot;
        _gallery.ResumeImages();
    }

    // ================================================================== grid -> viewer

    // Keep one forward destination per visit, independent of selection, sorting and RAW+JPEG grouping.
    private sealed record GalleryReturn(string Path, bool Borderless);
    private GalleryReturn? _galleryReturn;
    private int? _backWhenIndexed;

    private void RequestGalleryBack()
    {
        if (AnyDialogOpen || _deleteInProgress || _editing || _editorStarting || !_viewerMode) return;
        if (CanReturnToGallery) BackToGallery();
        else if (_openingPreview != null) _backWhenIndexed = _openGeneration;
    }

    private bool NavigateSideButton(bool forward)
    {
        if (AnyDialogOpen || _deleteInProgress || _editing || _editorStarting ||
            AppConfig.Browse.Bindings.Mouse[forward ? 3 : 2] != ViewAction.None) return false;
        if (!forward && _viewerMode)
        {
            RequestGalleryBack();
            return true;
        }
        if (!forward || !_galleryMode || _galleryReturn is not { } last || _gallery is null ||
            _galleryModel is null || _list is null) return false;
        _ = ResumeGalleryImageAsync(last);
        return true;
    }

    private async Task ResumeGalleryImageAsync(GalleryReturn last)
    {
        // The file may have been moved externally. Never hold the UI thread on a disconnected share.
        int generation = _openGeneration;
        bool exists = await Task.Run(() => File.Exists(last.Path));
        if (!_galleryMode || !ReferenceEquals(last, _galleryReturn) || generation != _openGeneration ||
            AnyDialogOpen || _deleteInProgress || _gallery is null || _galleryModel is null || _list is null) return;
        int index = _gallery.IndexOfPath(last.Path);
        if (!exists || index < 0 || index >= _galleryModel.Entries.Count || !_galleryModel.Entries[index].Contains(last.Path))
        {
            ShowHint("上次查看的图片已移走或暂时无法访问");
            return;
        }
        OpenFromGallery(_galleryModel.Entries[index], last.Path);
    }

    private void OpenFromGallery(GalleryEntry entry, string? resumePath = null)
    {
        FinishGalleryReturn();
        if (_list is null || _gallery is null || _editing || AnyDialogOpen)
        {
            return;
        }
        string path = resumePath ?? entry.PrimaryPath;
        int listIndex = _list.IndexOf(path);
        if (listIndex < 0)
        {
            return;
        }
        GalleryTransitionOverlay transition = _transition ??= new GalleryTransitionOverlay(TransitionLayer, DispatcherQueue);
        transition.Cancel();
        int display = _galleryReturn?.Borderless == true ? 1 : AppConfig.Browse.WindowDisplay;
        _galleryReturn = null;
        Rect from = default;
        Microsoft.UI.Xaml.Media.Imaging.WriteableBitmap? bitmap = null;
        bool measured = display != 1 && _gallery.TryGetCardImageRect(entry.EntryIndex, ContentHost, out from, out bitmap);
        if (display == 2 && measured) PinGallery(path, from);
        uint sourceWidth = 0;
        uint sourceHeight = 0;
        bool sized = measured && _galleryThumbs?.TryGetSourceSize(entry.ThumbnailPath, out sourceWidth, out sourceHeight) == true;

        // Prepare the viewer underneath the gallery.
        _galleryMode = false;
        _galleryThumbs?.CancelAll();
        _list.Select(listIndex);
        if (!_cacheListBound)
        {
            EnsureCache()?.SetList(_list);
            _cacheListBound = true;
        }
        RefreshFilmstripSource();
        EnterViewerMode(display);
        RememberBrowseFolder(Path.GetDirectoryName(path));
        UpdateBackButton();
        _shownIndex = -1;
        _transitionFrameShown = false;
        if (display == 2)
        {
            _waitingWithGallery = true;
            Viewer.Opacity = 0;
            GalleryHost.IsHitTestVisible = false;
            ShowIndex(listIndex);
            return;
        }
        ShowIndex(listIndex);

        if (!measured || bitmap is null || !sized || (_astroGridEnabled && IsAstroGridPath(entry.PrimaryPath)))
        {
            GalleryHost.Visibility = Visibility.Collapsed;
            ReleaseGalleryImages();
            return;
        }
        ContentHost.UpdateLayout();
        Rect to = FitRect(sourceWidth, sourceHeight);
        Viewer.Opacity = 0.0;
        transition.Play(bitmap, from, to, EnterTransition, quintic: true,
            onProgress: p => GalleryHost.Opacity = 1.0 - p,
            onCompleted: () =>
            {
                GalleryHost.Visibility = Visibility.Collapsed;
                ReleaseGalleryImages();
                GalleryHost.Opacity = 1.0;
                Viewer.Opacity = 1.0;
                if (_transitionFrameShown)
                {
                    transition.Release();  // the frame was already on screen (prefetched)
                }
            },
            holdAtEnd: true);
    }

    /// <summary>Where the viewer's "fit" shows a picture (never enlarged), in ContentHost DIPs.</summary>
    private Rect FitRect(uint sourceWidth, uint sourceHeight)
    {
        double scale = RootGrid.XamlRoot?.RasterizationScale ?? 1.0;
        double viewW = Viewer.ActualWidth;
        double viewH = Viewer.ActualHeight;
        if (viewW <= 0 || viewH <= 0 || sourceWidth == 0 || sourceHeight == 0)
        {
            return default;
        }
        double fit = Math.Min(Math.Min(viewW * scale / sourceWidth, viewH * scale / sourceHeight), AppConfig.Browse.EnlargeSmall ? double.PositiveInfinity : 1.0);
        double w = sourceWidth * fit / scale;
        double h = sourceHeight * fit / scale;
        Point origin = new(0, 0);
        try
        {
            origin = Viewer.TransformToVisual(ContentHost).TransformPoint(new Point(0, 0));
        }
        catch (ArgumentException)
        {
        }
        return new Rect(origin.X + (viewW - w) / 2, origin.Y + (viewH - h) / 2, w, h);
    }

    // ================================================================== viewer -> grid

    private bool CanReturnToGallery => _viewerMode && !_editing && !_editorStarting && _list is not null && _list.Count > 0;

    private bool TryVisiblePhoto(out Rect photo)
    {
        photo = default;
        if (!Viewer.HasImage || Viewer.SourceWidth <= 0) return false;
        try
        {
            Point a = Viewer.ImageToView(0, 0);
            Point b = Viewer.ImageToView(Viewer.SourceWidth, Viewer.SourceHeight);
            Rect r = Viewer.TransformToVisual(ContentHost).TransformBounds(new Rect(a, b));
            double left = Math.Max(r.X, 0), top = Math.Max(r.Y, 0);
            double right = Math.Min(r.Right, ContentHost.ActualWidth);
            double bottom = Math.Min(r.Bottom, ContentHost.ActualHeight);
            if (right - left <= 4 || bottom - top <= 4) return false;
            photo = new(left, top, right - left, bottom - top);
            return true;
        }
        catch (ArgumentException) { return false; }
    }

    private void BackToGallery()
    {
        if (!CanReturnToGallery || _list is null)
        {
            return;
        }
        _transition?.Cancel();
        string? current = _currentPath;
        bool borderless = _displayMode == 1;
        bool fullScreen = _displayMode == 2;
        _galleryReturn = current is null ? null : new(current, borderless);
        bool galleryExisted = _gallery is not null;
        ThumbnailGalleryView gallery = EnsureGallery();
        GalleryTransitionOverlay transition = _transition ??= new GalleryTransitionOverlay(TransitionLayer, DispatcherQueue);

        // Capture the picture's on-screen rectangle before the viewer goes away.
        Rect from = default;
        bool haveFrom = !borderless && TryVisiblePhoto(out from);

        if (_galleryThumbs is not null && BrowseDirectory is string dir)
        {
            _galleryThumbs.UseDiskCache = AppConfig.ThumbnailCache.DiskCacheEnabled && !NativeGallery.IsRemovableDrive(dir);
        }
        // Restoring the regular window changes the coordinate space. Do not expose
        // a regular single-image frame or animate a stale borderless rectangle.
        if (borderless) Viewer.Visibility = Visibility.Collapsed;
        var restore = fullScreen && haveFrom && !_waitingWithGallery && FullScreenLayoutReady()
            ? _fullScreenGallery : null;
        ShowGalleryVisuals(restore);
        RebuildGallery(current, resetScroll: !galleryExisted, allowReuse: true);
        int index = current is null ? -1 : gallery.IndexOfPath(current);
        RootGrid.UpdateLayout();
        gallery.FocusEntry(index, select: true, center: restore == null);
        GalleryHost.UpdateLayout();
        gallery.Focus(FocusState.Programmatic);

        if (restore != null)
        {
            if (index >= 0 && current != null &&
                gallery.TryGetCardImageRect(index, GalleryHost, out var local, out _))
            {
                _galleryOrigin = restore with { Path = current, Card = local };
                AnimateFullScreenPhoto(PositionPinnedGallery(), returning: true);
            }
            else FinishGalleryReturn();
            return;
        }

        if (borderless) return;
        // The old viewer has been cleared. Never fade the only remaining
        // surface up from zero when there is no card to cover the gap.
        if (haveFrom && index >= 0 && gallery.TryGetCardImageRect(index, ContentHost, out Rect to, out var bitmap) &&
            bitmap is not null)
        {
            if (fullScreen)
            {
                double scale = Math.Min(ContentHost.ActualWidth / from.Width, ContentHost.ActualHeight / from.Height);
                from = new Rect((ContentHost.ActualWidth - from.Width * scale) / 2,
                    (ContentHost.ActualHeight - from.Height * scale) / 2, from.Width * scale, from.Height * scale);
            }
            transition.Play(bitmap, from, to, ReturnTransition, quintic: false,
                onProgress: fullScreen ? null : p => GalleryHost.Opacity = p,
                onCompleted: () => GalleryHost.Opacity = 1.0);
        }
    }

    // ================================================================== context menu & actions

    private void ShowGalleryContextMenu(GalleryContextMenuArgs args)
    {
        if (_gallery is null)
        {
            return;
        }
        var menu = new MenuFlyout();
        if (args.EntryIndex < 0)
        {
            if (_book != null) return;
            AddClipboardCommands(menu, selection: false);
            menu.ShowAt(args.Target, new FlyoutShowOptions { Position = args.Position });
            return;
        }
        IReadOnlyList<GalleryEntry> selected = _gallery.SelectedEntries;
        if (selected.Count == 0) return;
        var open = new MenuFlyoutItem { Text = "打开大图", Icon = new FontIcon { Glyph = "\uE8A7" } };
        GalleryEntry clicked = args.EntryIndex >= 0 && args.EntryIndex < _gallery.Snapshot.Entries.Count
            ? _gallery.Snapshot.Entries[args.EntryIndex]
            : selected[0];
        open.Click += (_, _) => OpenFromGallery(clicked);
        menu.Items.Add(open);
        if (_book != null) { menu.ShowAt(args.Target, new FlyoutShowOptions { Position = args.Position }); return; }
        menu.Items.Add(new MenuFlyoutSeparator());
        AddClipboardCommands(menu, selection: true);
        menu.Items.Add(new MenuFlyoutSeparator());
        menu.Items.Add(BuildTransferSubMenu(TransferKind.Copy));
        menu.Items.Add(BuildTransferSubMenu(TransferKind.Move));
        menu.Items.Add(new MenuFlyoutSeparator());

        var rename = new MenuFlyoutItem
        {
            Text = selected.Count > 1 ? "批量重命名…" : "重命名…",
            Icon = new FontIcon { Glyph = "\uE8AC" },
            KeyboardAcceleratorTextOverride = "F2",
        };
        rename.Click += (_, _) => OnGalleryAction(GalleryAction.Rename);
        menu.Items.Add(rename);
        var resize = new MenuFlyoutItem
        {
            Text = selected.Count > 1 ? "批量调整图像大小…" : "调整图像大小…",
            Icon = new FontIcon { Glyph = "\uE740" },
        };
        resize.Click += (_, _) => _ = ResizeGallerySelectionAsync();
        menu.Items.Add(resize);
        var delete = new MenuFlyoutItem
        {
            Text = "删除…",
            Icon = new FontIcon { Glyph = "\uE74D" },
            KeyboardAcceleratorTextOverride = "Delete",
        };
        delete.Click += (_, _) => OnGalleryAction(GalleryAction.Delete);
        menu.Items.Add(delete);
        menu.Items.Add(new MenuFlyoutSeparator());

        var reveal = new MenuFlyoutItem { Text = "在资源管理器中显示", Icon = new FontIcon { Glyph = "\uE838" } };
        reveal.Click += (_, _) => RevealInExplorer(clicked.PrimaryPath);
        menu.Items.Add(reveal);
        var copyPath = new MenuFlyoutItem { Text = "复制路径", Icon = new FontIcon { Glyph = "\uE8C8" } };
        copyPath.Click += (_, _) =>
        {
            var package = new DataPackage();
            package.SetText(string.Join(Environment.NewLine, selected.SelectMany(e => e.Files)));
            Clipboard.SetContent(package);
            ShowHint(selected.Count > 1 ? $"已复制 {selected.Count} 项的路径" : "已复制路径");
        };
        menu.Items.Add(copyPath);

        menu.ShowAt(args.Target, new FlyoutShowOptions { Position = args.Position });
    }

    private MenuFlyoutSubItem BuildTransferSubMenu(TransferKind kind, Action<TransferKind>? onPick = null,
                                                   Action<TransferKind, string>? onDirect = null)
    {
        var sub = new MenuFlyoutSubItem
        {
            Text = kind == TransferKind.Copy ? "复制到…" : "移动到…",
            Icon = new FontIcon { Glyph = kind == TransferKind.Copy ? "\uE8C8" : "\uE8DE" },
        };
        var pick = new MenuFlyoutItem { Text = "选择文件夹…", Icon = new FontIcon { Glyph = "\uE838" } };
        pick.Click += (_, _) => (onPick ?? PickAndTransfer)(kind);
        sub.Items.Add(pick);
        List<string> recent = AppConfig.Gallery.RecentTransferFolders;
        if (recent.Count > 0)
        {
            sub.Items.Add(new MenuFlyoutSeparator());
            foreach (string folder in recent)
            {
                string name = Path.GetFileName(Path.TrimEndingDirectorySeparator(folder));
                var item = new MenuFlyoutItem
                {
                    Text = string.IsNullOrEmpty(name) ? folder : name,
                    Icon = new FontIcon { Glyph = "\uE8B7" },
                };
                ToolTipService.SetToolTip(item, folder);
                string target = folder;
                item.Click += (_, _) => (onDirect ?? TransferSelection)(kind, target);
                sub.Items.Add(item);
            }
        }
        return sub;
    }

    // ================================================================== viewer context menu (Phase 6.2)

    private void ShowViewerContextMenu(Point position)
    {
        if (AnyDialogOpen || _currentPath is null || !IsShownFile(_currentPath, _sequence))
        {
            return;
        }
        string currentPath = _currentPath;
        var menu = new MenuFlyout();

        int sequence = _sequence;
        void PickForCurrent(TransferKind kind) => PickForDisplayedFile(kind, currentPath, sequence);
        void DirectForCurrent(TransferKind kind, string folder)
        {
            if (IsShownFile(currentPath, sequence) && _displayedFile is { } displayed)
            {
                StartTransfer(kind, new IReadOnlyList<string>[] { new[] { currentPath } }, folder, remember: true,
                              matchesShownFile: displayed.Matches);
            }
        }

        if (_book == null)
        {
            menu.Items.Add(BuildTransferSubMenu(TransferKind.Copy, PickForCurrent, DirectForCurrent));
            menu.Items.Add(BuildTransferSubMenu(TransferKind.Move, PickForCurrent, DirectForCurrent));
            menu.Items.Add(new MenuFlyoutSeparator());
        }
        var edit = new MenuFlyoutItem
        {
            Text = "编辑",
            Icon = new FontIcon { Glyph = "\uE70F" },
            KeyboardAcceleratorTextOverride = Viewer.Bindings.Label(Settings.ViewAction.Edit),
        };
        edit.Click += (_, _) => _ = EnterEditorAsync();
        menu.Items.Add(edit);
        AddViewCommands(menu);

        var saveAs = new MenuFlyoutItem
        {
            Text = CurrentTurns == 0 ? "另存为…" : "保存旋转结果为…",
            Icon = new FontIcon { Glyph = "\uE792" },
            KeyboardAcceleratorTextOverride = Viewer.Bindings.Label(Settings.ViewAction.SaveAs),
        };
        saveAs.Click += (_, _) => _ = SaveCurrentAsAsync();
        menu.Items.Add(saveAs);
        var print = new MenuFlyoutItem
        {
            Text = "打印…",
            Icon = new FontIcon { Glyph = "\uE749" },
            KeyboardAcceleratorTextOverride = Viewer.Bindings.Label(Settings.ViewAction.Print),
        };
        print.Click += (_, _) => _ = PrintCurrentAsync();
        menu.Items.Add(print);

        var resize = new MenuFlyoutItem
        {
            Text = "调整图像大小…",
            Icon = new FontIcon { Glyph = "\uE740" },
        };
        resize.Click += (_, _) => _ = ResizeCurrentImageAsync();
        menu.Items.Add(resize);
        menu.Items.Add(new MenuFlyoutSeparator());

        var delete = new MenuFlyoutItem
        {
            Text = "删除…",
            Icon = new FontIcon { Glyph = "\uE74D" },
            KeyboardAcceleratorTextOverride = "Delete",
        };
        delete.Click += (_, _) =>
        {
            if (IsShownFile(currentPath, sequence))
            {
                RequestDelete();
            }
        };
        if (_book == null) menu.Items.Add(delete);
        menu.Items.Add(new MenuFlyoutSeparator());

        var copyImage = new MenuFlyoutItem
        {
            Text = "复制图片",
            Icon = new FontIcon { Glyph = "\uE8C8" },
            KeyboardAcceleratorTextOverride = Viewer.Bindings.Label(Settings.ViewAction.CopyImage),
        };
        copyImage.Click += (_, _) => _ = CopyCurrentImageAsync(currentPath, sequence);
        menu.Items.Add(copyImage);

        var copyPath = new MenuFlyoutItem
        {
            Text = "复制路径",
            Icon = new FontIcon { Glyph = "\uE8C8" },
            KeyboardAcceleratorTextOverride = Viewer.Bindings.Label(Settings.ViewAction.CopyPath),
        };
        copyPath.Click += (_, _) => CopyCurrentPathToClipboard();
        menu.Items.Add(copyPath);

        menu.ShowAt(Viewer, new FlyoutShowOptions { Position = position });
    }

    private void PickForDisplayedFile(TransferKind kind, string path, int sequence)
    {
        if (AnyDialogOpen || !IsShownFile(path, sequence))
        {
            return;
        }
        string? initial = AppConfig.Gallery.LastTransferDirectory;
        if (string.IsNullOrEmpty(initial) || !Directory.Exists(initial))
        {
            initial = BrowseDirectory;
        }
        string? folder = NativeGallery.PickFolder(WindowNative.GetWindowHandle(this),
                                                  kind == TransferKind.Copy ? "复制到文件夹" : "移动到文件夹", initial);
        if (string.IsNullOrEmpty(folder) || !IsShownFile(path, sequence) || _displayedFile is not { } displayed)
        {
            return;
        }
        StartTransfer(kind, new IReadOnlyList<string>[] { new[] { path } }, folder, remember: true,
                      matchesShownFile: displayed.Matches);
    }

    private void CopyCurrentPathToClipboard()
    {
        if (string.IsNullOrEmpty(_currentPath) || !IsShownFile(_currentPath, _sequence))
        {
            return;
        }
        var package = new DataPackage();
        package.SetText(_book?.Original ?? _currentPath);
        Clipboard.SetContent(package);
        ShowHint("已复制路径");
    }

    private async Task<NativeImage?> DecodeCurrentFullForExportAsync(string path)
    {
        if (_ddsCurrent is not null && path == _currentPath)
        {
            return await GetDdsSourceAsync(path);
        }
        if (_animation is not null)
        {
            return _animation.RenderFrame();
        }
        NativeDecodeFlags flags = ImageIsAstronomical && _fitsLinear ? NativeDecodeFlags.FitsLinear : NativeDecodeFlags.None;
        (int status, NativeImage? image) = await Task.Run(() =>
        {
            int st = NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, 0, 0, null, out NativeImage? img,
                                        preferEmbeddedPreview: false, decodeFlags: flags);
            return (st, img);
        });
        if (status != NativeStatus.Ok || image is null)
        {
            image?.Dispose();
            ShowHint($"无法读取原图：{DescribeStatus(status)}");
            return null;
        }
        return image;
    }

    private string? PickExportDestination(string sourcePath, string suggestedStem, ExportFormat format) =>
        NativeEdit.PickSavePath(WindowNative.GetWindowHandle(this), ArchiveBook.ExportFolder(sourcePath), suggestedStem, format);

    private async Task SaveCurrentAsAsync()
    {
        int sequence = _sequence;
        if (AnyDialogOpen || _currentPath is null || !IsShownFile(_currentPath, sequence))
        {
            return;
        }
        XamlRoot? root = RootGrid.XamlRoot;
        if (root is null)
        {
            return;
        }
        string path = _currentPath;
        bool isHdr = Viewer.ImageIsHdr;
        bool isAnimated = _animation is not null;
        SaveDialogResult? choice;
        _galleryDialogOpen = true;
        try
        {
            choice = await SaveExportDialog.ShowAsync(root, RootGrid.ActualTheme, path, isHdr, isAnimated,
                                                      active => ModalScrim.Opacity = active ? 1.0 : 0.0,
                                                      allowOverwriteOption: false, title: "另存为");
        }
        finally
        {
            _galleryDialogOpen = false;
            ModalScrim.Opacity = 0.0;
        }
        if (choice is null)
        {
            return;
        }
        string stem = Path.GetFileNameWithoutExtension(path);
        string? dest = PickExportDestination(path, stem, choice.Format);
        if (string.IsNullOrEmpty(dest))
        {
            return;
        }
        if (!IsShownFile(path, sequence))
        {
            return;
        }
        using var operation = TrackFileOperation();
        ShowHint("正在保存…");
        using NativeImage? full = await DecodeCurrentFullForExportAsync(path);
        if (full is null)
        {
            return;
        }
        var request = new ExportRequest(choice.Format, choice.Hdr, choice.Quality, choice.KeepExif, AllowOverwrite: true);
        var state = EditState.Identity with { RotateQuarter = CurrentTurns };
        int status = await Task.Run(() => NativeEdit.Export(full, path, dest, state, request, null));
        if (status != NativeStatus.Ok)
        {
            ShowHint($"保存失败：{DescribeStatus(status)}");
            return;
        }
        ShowHint($"已另存为：{Path.GetFileName(dest)}");
        if (BrowseDirectory is string dir &&
            string.Equals(Path.TrimEndingDirectorySeparator(Path.GetDirectoryName(dest) ?? string.Empty),
                          Path.TrimEndingDirectorySeparator(dir), StringComparison.OrdinalIgnoreCase))
        {
            await ReloadFolderAsync(focusPath: _currentPath);
        }
    }

    private async Task ResizeCurrentImageAsync()
    {
        int sequence = _sequence;
        if (AnyDialogOpen || _currentPath is null || !IsShownFile(_currentPath, sequence))
        {
            return;
        }
        XamlRoot? root = RootGrid.XamlRoot;
        if (root is null)
        {
            return;
        }
        string path = _currentPath;
        uint srcW = (uint)Math.Max(1, Math.Round(Viewer.SourceWidth));
        uint srcH = (uint)Math.Max(1, Math.Round(Viewer.SourceHeight));
        bool isHdr = Viewer.ImageIsHdr;
        ResizeDialogResult? choice;
        _galleryDialogOpen = true;
        try
        {
            choice = await ResizeImageDialog.ShowAsync(root, RootGrid.ActualTheme, path, srcW, srcH, isHdr,
                                                       active => ModalScrim.Opacity = active ? 1.0 : 0.0);
        }
        finally
        {
            _galleryDialogOpen = false;
            ModalScrim.Opacity = 0.0;
        }
        if (choice is null)
        {
            return;
        }
        string stem = string.Create(CultureInfo.InvariantCulture,
            $"{Path.GetFileNameWithoutExtension(path)}_{choice.Width}x{choice.Height}");
        string? dest = PickExportDestination(path, stem, choice.Format);
        if (string.IsNullOrEmpty(dest))
        {
            return;
        }
        if (!IsShownFile(path, sequence))
        {
            return;
        }
        using var operation = TrackFileOperation();
        ShowHint("正在调整大小并保存…");
        using NativeImage? full = await DecodeCurrentFullForExportAsync(path);
        if (full is null)
        {
            return;
        }
        var request = new ExportRequest(choice.Format, choice.Hdr, choice.Quality, choice.KeepExif, AllowOverwrite: true);
        int status = await Task.Run(() => NativeEdit.ExportResized(full, path, dest, choice.Width, choice.Height, request, null));
        if (status != NativeStatus.Ok)
        {
            ShowHint($"保存失败：{DescribeStatus(status)}");
            return;
        }
        ShowHint(string.Create(CultureInfo.InvariantCulture, $"已保存（{choice.Width} × {choice.Height}）：{Path.GetFileName(dest)}"));
        if (BrowseDirectory is string dir &&
            string.Equals(Path.TrimEndingDirectorySeparator(Path.GetDirectoryName(dest) ?? string.Empty),
                          Path.TrimEndingDirectorySeparator(dir), StringComparison.OrdinalIgnoreCase))
        {
            await ReloadFolderAsync(focusPath: _currentPath);
        }
    }

    private async Task ResizeGallerySelectionAsync()
    {
        if (_gallery is null || AnyDialogOpen)
        {
            return;
        }
        using var operation = TrackFileOperation();
        IReadOnlyList<GalleryEntry> selected = _gallery.SelectedEntries;
        if (selected.Count == 0)
        {
            return;
        }
        XamlRoot? root = RootGrid.XamlRoot;
        if (root is null)
        {
            return;
        }

        if (selected.Count == 1)
        {
            string path = selected[0].PrimaryPath;
            ShowHint("正在读取图片信息…");
            (int decStatus, NativeImage? full) = await Task.Run(() =>
            {
                int st = NativeImage.Decode(path, NativePixelFormat.Bgra8Premultiplied, 0, 0, null, out NativeImage? img,
                                            preferEmbeddedPreview: false);
                return (st, img);
            });
            using NativeImage? owned = full;
            if (decStatus != NativeStatus.Ok || owned is null)
            {
                ShowHint($"无法读取原图：{DescribeStatus(decStatus)}");
                return;
            }
            ResizeDialogResult? choice;
            _galleryDialogOpen = true;
            try
            {
                choice = await ResizeImageDialog.ShowAsync(root, RootGrid.ActualTheme, path, owned.Info.Width, owned.Info.Height,
                                                           owned.IsHdr, active => ModalScrim.Opacity = active ? 1.0 : 0.0);
            }
            finally
            {
                _galleryDialogOpen = false;
                ModalScrim.Opacity = 0.0;
            }
            if (choice is null)
            {
                return;
            }
            string stem = string.Create(CultureInfo.InvariantCulture,
                $"{Path.GetFileNameWithoutExtension(path)}_{choice.Width}x{choice.Height}");
            string? dest = PickExportDestination(path, stem, choice.Format);
            if (string.IsNullOrEmpty(dest))
            {
                return;
            }
            ShowHint("正在调整大小并保存…");
            var request = new ExportRequest(choice.Format, choice.Hdr, choice.Quality, choice.KeepExif, AllowOverwrite: true);
            int status = await Task.Run(() => NativeEdit.ExportResized(owned, path, dest, choice.Width, choice.Height, request, null));
            if (status != NativeStatus.Ok)
            {
                ShowHint($"保存失败：{DescribeStatus(status)}");
                return;
            }
            ShowHint(string.Create(CultureInfo.InvariantCulture, $"已保存（{choice.Width} × {choice.Height}）：{Path.GetFileName(dest)}"));
            if (BrowseDirectory is string dir &&
                string.Equals(Path.TrimEndingDirectorySeparator(Path.GetDirectoryName(dest) ?? string.Empty),
                              Path.TrimEndingDirectorySeparator(dir), StringComparison.OrdinalIgnoreCase))
            {
                await ReloadFolderAsync(focusPath: dest);
            }
            return;
        }

        // Batch resize for multiple selected gallery items
        BatchResizeDialogResult? batchChoice;
        _galleryDialogOpen = true;
        try
        {
            batchChoice = await ResizeImageDialog.ShowBatchAsync(root, RootGrid.ActualTheme, selected.Count,
                                                                 active => ModalScrim.Opacity = active ? 1.0 : 0.0);
        }
        finally
        {
            _galleryDialogOpen = false;
            ModalScrim.Opacity = 0.0;
        }
        if (batchChoice is null)
        {
            return;
        }
        string? initialDir = AppConfig.Gallery.LastTransferDirectory;
        if (string.IsNullOrEmpty(initialDir) || !Directory.Exists(initialDir))
        {
            initialDir = BrowseDirectory;
        }
        string? targetDir = NativeGallery.PickFolder(WindowNative.GetWindowHandle(this), "选择导出文件夹", initialDir);
        if (string.IsNullOrEmpty(targetDir))
        {
            return;
        }
        AppConfig.Gallery.RememberTransferTarget(targetDir);
        AppConfig.TrySave(out _);

        string[] paths = selected.Select(e => e.PrimaryPath).ToArray();
        int total = paths.Length;
        int succeeded = 0;
        int failed = 0;

        ShowHint(string.Create(CultureInfo.InvariantCulture, $"正在批量调整大小：0 / {total}…"));
        await Task.Run(() =>
        {
            for (int i = 0; i < total; i++)
            {
                string srcPath = paths[i];
                int st = NativeImage.Decode(srcPath, NativePixelFormat.Bgra8Premultiplied, 0, 0, null, out NativeImage? full,
                                            preferEmbeddedPreview: false);
                if (st != NativeStatus.Ok || full is null)
                {
                    full?.Dispose();
                    failed++;
                    continue;
                }
                using (full)
                {
                    uint srcW = Math.Max(1u, full.Info.Width);
                    uint srcH = Math.Max(1u, full.Info.Height);
                    uint targetW;
                    uint targetH;
                    switch (batchChoice.Mode)
                    {
                        case BatchResizeMode.ByWidth:
                            (targetW, targetH) = ResizeImageDialog.FitAspect(batchChoice.Width,
                                (double)batchChoice.Width * srcH / srcW);
                            break;
                        case BatchResizeMode.ByHeight:
                            (targetW, targetH) = ResizeImageDialog.FitAspect(
                                (double)batchChoice.Height * srcW / srcH, batchChoice.Height);
                            break;
                        case BatchResizeMode.Percent:
                            (targetW, targetH) = ResizeImageDialog.FitAspect(srcW * batchChoice.Percent / 100.0,
                                srcH * batchChoice.Percent / 100.0);
                            break;
                        default:
                            targetW = batchChoice.Width;
                            targetH = batchChoice.Height;
                            break;
                    }
                    bool useHdr = batchChoice.KeepHdr && full.IsHdr && NativeEdit.IsFormatSupported(batchChoice.HdrFormat, true);
                    ExportFormat chosenFormat = useHdr ? batchChoice.HdrFormat : batchChoice.SdrFormat;
                    string ext = NativeEdit.Extension(chosenFormat);
                    string stem = Path.GetFileNameWithoutExtension(srcPath);
                    string destPath = UniqueResizeDestPath(targetDir, stem, ext);
                    var req = new ExportRequest(chosenFormat, useHdr, batchChoice.Quality, batchChoice.KeepExif, AllowOverwrite: false);
                    int expSt = NativeEdit.ExportResized(full, srcPath, destPath, targetW, targetH, req, null);
                    if (expSt == NativeStatus.Ok)
                    {
                        succeeded++;
                    }
                    else
                    {
                        failed++;
                    }
                }
                int done = i + 1;
                if (done < total)
                {
                    DispatcherQueue.TryEnqueue(() => ShowHint(string.Create(CultureInfo.InvariantCulture, $"正在批量调整大小：{done} / {total}…")));
                }
            }
        });

        ShowHint(failed == 0
            ? string.Create(CultureInfo.InvariantCulture, $"批量调整大小完成：共导出 {succeeded} 张")
            : string.Create(CultureInfo.InvariantCulture, $"批量调整大小完成：成功 {succeeded} 张，失败 {failed} 张"));
        if (BrowseDirectory is string curDir &&
            string.Equals(Path.TrimEndingDirectorySeparator(targetDir),
                          Path.TrimEndingDirectorySeparator(curDir), StringComparison.OrdinalIgnoreCase))
        {
            await ReloadFolderAsync(focusPath: null);
        }
    }

    private static string UniqueResizeDestPath(string folder, string stem, string ext)
    {
        string candidate = Path.Combine(folder, stem + ext);
        if (!File.Exists(candidate))
        {
            return candidate;
        }
        for (int n = 1; n < 100000; n++)
        {
            candidate = Path.Combine(folder, string.Create(CultureInfo.InvariantCulture, $"{stem}_{n}{ext}"));
            if (!File.Exists(candidate))
            {
                return candidate;
            }
        }
        return Path.Combine(folder, $"{stem}_{Guid.NewGuid():N}{ext}");
    }

    private void OnGalleryAction(GalleryAction action)
    {
        if (BlockBookChanges()) return;
        switch (action)
        {
            case GalleryAction.CopyTo:
                PickAndTransfer(TransferKind.Copy);
                break;
            case GalleryAction.MoveTo:
                PickAndTransfer(TransferKind.Move);
                break;
            case GalleryAction.Rename:
                _ = RenameSelectionAsync();
                break;
            case GalleryAction.Resize:
                _ = ResizeGallerySelectionAsync();
                break;
            case GalleryAction.Delete:
                _ = DeleteSelectionAsync();
                break;
        }
    }

    private static void RevealInExplorer(string path)
    {
        try
        {
            Process.Start(new ProcessStartInfo
            {
                FileName = "explorer.exe",
                Arguments = $"/select,\"{path}\"",
                UseShellExecute = false,
            });
        }
        catch (Exception ex) when (ex is System.ComponentModel.Win32Exception or InvalidOperationException)
        {
        }
    }

    // ================================================================== transfers (decision Q20)

    private void PickAndTransfer(TransferKind kind)
    {
        if (_gallery is null || _gallery.SelectedCount == 0 || AnyDialogOpen)
        {
            return;
        }
        string? initial = AppConfig.Gallery.LastTransferDirectory;
        if (string.IsNullOrEmpty(initial) || !Directory.Exists(initial))
        {
            initial = BrowseDirectory;
        }
        string? folder = NativeGallery.PickFolder(WindowNative.GetWindowHandle(this),
                                                  kind == TransferKind.Copy ? "复制到文件夹" : "移动到文件夹", initial);
        if (string.IsNullOrEmpty(folder))
        {
            return;
        }
        TransferSelection(kind, folder);
    }

    private void TransferSelection(TransferKind kind, string folder)
    {
        if (_gallery is null)
        {
            return;
        }
        IReadOnlyList<GalleryEntry> selected = _gallery.SelectedEntries;
        if (selected.Count == 0)
        {
            return;
        }
        var groups = selected.Select(e => (IReadOnlyList<string>)e.Files.ToArray()).ToArray();
        StartTransfer(kind, groups, folder, remember: true);
    }

    private void StartTransfer(TransferKind kind, IReadOnlyList<IReadOnlyList<string>> groups, string folder, bool remember,
                               Func<string, bool>? matchesShownFile = null, uint? cutSequence = null)
    {
        if (BlockBookChanges()) return;
        if (groups.Count == 0 || _confirmingClose || _closing || _restoreInProgress)
        {
            return;
        }
        if (!Directory.Exists(folder))
        {
            ShowHint($"找不到文件夹：{folder}");
            return;
        }
        if (remember)
        {
            AppConfig.Gallery.RememberTransferTarget(folder);
            AppConfig.TrySave(out _);
        }
        FileTransferManager transfers = EnsureTransfers();
        if (kind == TransferKind.Move && _galleryThumbs is not null)
        {
            foreach (string f in groups.SelectMany(g => g))
            {
                _galleryThumbs.Remove(f);  // stop any decode still reading the file
            }
        }
        var task = transfers.Start(kind, groups, folder, matchesShownFile);
        if (cutSequence.HasValue) task.CutSequence = _cutInProgress = cutSequence;
    }

    private FileTransferManager EnsureTransfers()
    {
        if (_transfers is not null)
        {
            return _transfers;
        }
        _transfers = new FileTransferManager(DispatcherQueue, ResolveConflictAsync);
        _transfers.TaskFinished += OnTransferFinished;
        _tray = new TransferProgressTray();
        _tray.Attach(_transfers);
        TransferTrayHost.Children.Add(_tray);
        return _transfers;
    }

    private void OnTransferFinished(TransferTask task)
    {
        if (_closing || _confirmingClose && !RootGrid.IsHitTestVisible)
        {
            return;
        }
        RecordTransfer(task);
        string? current = BrowseDirectory is string d ? Path.TrimEndingDirectorySeparator(d) : null;
        bool touchesCurrent = current is not null &&
            (string.Equals(Path.TrimEndingDirectorySeparator(task.Destination), current, StringComparison.OrdinalIgnoreCase) ||
             (task.Kind == TransferKind.Move && task.SourceFolders.Contains(current, StringComparer.OrdinalIgnoreCase)));
        if (touchesCurrent)
        {
            _ = ReloadFolderAsync(focusPath: null);
        }
        if (task.State == TransferState.Completed && task.FailedFiles == 0)
        {
            ShowHint(string.Create(CultureInfo.CurrentCulture,
                $"{(task.Kind == TransferKind.Copy ? "复制" : "移动")}完成：{task.DoneFiles} 个文件"));
        }
    }

    /// <summary>UI thread: one conflict question at a time (after any other dialog has closed).</summary>
    private async Task<ConflictAnswer> ResolveConflictAsync(ConflictRequest request)
    {
        while (AnyDialogOpen || _editor?.IsBusy == true)
        {
            await Task.Delay(200, request.CancellationToken);
        }
        request.CancellationToken.ThrowIfCancellationRequested();
        XamlRoot? root = RootGrid.XamlRoot;
        if (root is null)
        {
            return new ConflictAnswer(ConflictChoice.Skip, false);
        }
        _galleryDialogOpen = true;
        try
        {
            var choices = new RadioButtons();
            choices.Items.Add("自动重命名（追加 _1 等序号）");
            choices.Items.Add("跳过");
            choices.Items.Add("覆盖目标文件（被覆盖的文件无法撤回）");
            choices.SelectedIndex = 0;
            var applyAll = new CheckBox { Content = "对当前任务后续冲突全部应用" };
            var panel = new StackPanel { Spacing = 12, MinWidth = 380 };
            panel.Children.Add(new TextBlock
            {
                Text = $"本组有 {request.TargetPaths.Count} 个同名文件。选择覆盖将替换以下文件：\n" +
                    string.Join("\n", request.TargetPaths.Select(p => Path.GetFileName(p))),
                TextWrapping = TextWrapping.Wrap,
            });
            panel.Children.Add(choices);
            if (request.RemainingGroups > 0)
            {
                panel.Children.Add(applyAll);
            }
            var dialog = new ContentDialog
            {
                XamlRoot = root,
                RequestedTheme = RootGrid.ActualTheme,
                Title = request.Kind == TransferKind.Copy ? "复制：文件名冲突" : "移动：文件名冲突",
                Content = panel,
                PrimaryButtonText = "确定",
                CloseButtonText = "跳过",
                DefaultButton = ContentDialogButton.Primary,
            };
            SettingsDialog.AttachSmoothDim(dialog, active => ModalScrim.Opacity = active ? 1.0 : 0.0);
            using var registration = request.CancellationToken.Register(() => DispatcherQueue.TryEnqueue(dialog.Hide));
            ContentDialogResult result = await dialog.ShowAsync();
            request.CancellationToken.ThrowIfCancellationRequested();
            ConflictChoice choice = result != ContentDialogResult.Primary
                ? ConflictChoice.Skip
                : choices.SelectedIndex switch
                {
                    1 => ConflictChoice.Skip,
                    2 => ConflictChoice.Overwrite,
                    _ => ConflictChoice.AutoRename,
                };
            return new ConflictAnswer(choice, applyAll.IsChecked == true);
        }
        finally
        {
            _galleryDialogOpen = false;
            ModalScrim.Opacity = 0.0;
        }
    }

    // ================================================================== batch rename (decision Q21)

    private async Task RenameSelectionAsync()
    {
        if (BlockBookChanges()) return;
        XamlRoot? root = RootGrid.XamlRoot;
        if (_gallery is null || _galleryThumbs is null || root is null || AnyDialogOpen)
        {
            return;
        }
        IReadOnlyList<GalleryEntry> selected = _gallery.SelectedEntries;
        if (selected.Count == 0)
        {
            return;
        }
        var inputs = new List<RenameInput>(selected.Count);
        foreach (GalleryEntry e in selected)
        {
            _galleryThumbs.TryGetSourceSize(e.ThumbnailPath, out uint w, out uint h);
            DateTime? local = e.ModifiedUtc > DateTime.UnixEpoch ? e.ModifiedUtc.ToLocalTime() : null;
            inputs.Add(new RenameInput(e.PrimaryPath, e.CompanionPath, local, w, h));
        }
        _galleryDialogOpen = true;
        BatchRenameOutcome? outcome;
        try
        {
            outcome = await BatchRenameDialog.ShowAsync(root, RootGrid.ActualTheme, inputs,
                                                        AppConfig.Gallery.LastRenameTemplate,
                                                        active => ModalScrim.Opacity = active ? 1.0 : 0.0);
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            ShowHint("当前 Yaiv.Native.dll 不支持批量重命名，请重新编译原生模块");
            return;
        }
        finally
        {
            _galleryDialogOpen = false;
            ModalScrim.Opacity = 0.0;
            _gallery.Focus(FocusState.Programmatic);
        }
        if (outcome is null)
        {
            return;
        }
        AppConfig.Gallery.LastRenameTemplate = outcome.Template;
        AppConfig.TrySave(out _);
        foreach (GalleryEntry e in selected)
        {
            foreach (string f in e.Files)
            {
                _galleryThumbs.Remove(f);
            }
        }
        ShowHint(string.Create(CultureInfo.CurrentCulture, $"已重命名 {outcome.RenamedFiles} 个文件"));
        await ReloadFolderAsync(focusPath: null);
    }

    // ================================================================== delete (decision Q21)

    private async Task DeleteSelectionAsync()
    {
        if (BlockBookChanges()) return;
        XamlRoot? root = RootGrid.XamlRoot;
        if (_gallery is null || root is null || AnyDialogOpen)
        {
            return;
        }
        IReadOnlyList<GalleryEntry> selected = _gallery.SelectedEntries;
        if (selected.Count == 0)
        {
            return;
        }
        string[] files = selected.SelectMany(e => e.Files).ToArray();
        int pairs = selected.Count(e => e.IsPair);

        var panel = new StackPanel { Spacing = 8, MinWidth = 360 };
        panel.Children.Add(new TextBlock
        {
            Text = selected.Count == 1
                ? $"确定要将“{selected[0].Name}”移入回收站吗？"
                : string.Create(CultureInfo.CurrentCulture, $"确定要将这 {selected.Count} 张照片移入回收站吗？"),
            TextWrapping = TextWrapping.Wrap,
        });
        IEnumerable<string> sample = selected.Take(5).Select(e => e.IsPair ? $"{e.Name}（RAW+JPG）" : e.Name);
        string list = string.Join("\n", sample) + (selected.Count > 5
            ? string.Create(CultureInfo.CurrentCulture, $"\n… 等 {selected.Count} 项")
            : string.Empty);
        panel.Children.Add(new TextBlock { Text = list, Opacity = 0.75, TextWrapping = TextWrapping.Wrap });
        if (pairs > 0)
        {
            panel.Children.Add(new TextBlock
            {
                Text = string.Create(CultureInfo.CurrentCulture, $"其中 {pairs} 组 RAW+JPG 将成对移入回收站（共 {files.Length} 个文件）。"),
                TextWrapping = TextWrapping.Wrap,
                Opacity = 0.75,
            });
        }
        var dialog = new ContentDialog
        {
            XamlRoot = root,
            RequestedTheme = RootGrid.ActualTheme,
            Title = "删除",
            Content = panel,
            PrimaryButtonText = "移入回收站",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Close,
        };
        SettingsDialog.AttachSmoothDim(dialog, active => ModalScrim.Opacity = active ? 1.0 : 0.0);
        _galleryDialogOpen = true;
        ContentDialogResult result;
        try
        {
            result = await dialog.ShowAsync();
        }
        finally
        {
            _galleryDialogOpen = false;
            ModalScrim.Opacity = 0.0;
        }
        if (result != ContentDialogResult.Primary)
        {
            _gallery.Focus(FocusState.Programmatic);
            return;
        }

        using var operation = TrackFileOperation();
        var deleted = new List<DeletedRecord>();
        HideUndoToast();
        foreach (string f in files)
        {
            _galleryThumbs?.Remove(f);  // release any decode still reading the file
        }
        nint hwnd = WindowNative.GetWindowHandle(this);
        (int recycled, int missing, RecycleResult? failure) = await Task.Run(() =>
        {
            int done = 0;
            int absent = 0;
            foreach (string f in files)
            {
                FileTransferManager.SourceVersion version;
                try { version = FileTransferManager.ReadSource(f); }
                catch (FileNotFoundException) { absent++; continue; }
                catch (Exception ex) { return (done, absent, (RecycleResult?)new RecycleResult(RecycleOutcome.Failed, ex.Message)); }
                var record = new DeletedRecord(f, DateTime.UtcNow, Path.GetDirectoryName(f) ?? string.Empty, version);
                RecycleResult r = RecycleBin.MoveToRecycleBin(f, hwnd);
                if (r.Outcome == RecycleOutcome.Failed)
                {
                    Thread.Sleep(150);  // a decoder may have had the file open for a moment
                    try
                    {
                        if (FileTransferManager.Matches(f, version)) r = RecycleBin.MoveToRecycleBin(f, hwnd);
                    }
                    catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { }
                }
                if (r.Outcome == RecycleOutcome.NotFound)
                {
                    absent++;
                    continue;
                }
                if (r.Succeeded)
                {
                    deleted.Add(record);
                    done++;
                    continue;
                }
                return (done, absent, (RecycleResult?)r);
            }
            return (done, absent, (RecycleResult?)null);
        });
        if (deleted.Count > 0) RememberFiles(new("删除", deleted.ToArray(), []));
        string summary = $"已移至回收站 {recycled} 个文件" + (missing > 0 ? $"，{missing} 个已不存在" : "");
        if (failure is RecycleResult f2)
        {
            ShowHint(summary + "。" + (f2.Outcome switch
            {
                RecycleOutcome.Unsupported => "该位置不支持回收站，已停止删除（为安全不会永久删除）",
                RecycleOutcome.Cancelled => "已取消删除",
                _ => $"无法移至回收站：{f2.Message ?? "文件可能正被占用"}",
            }));
        }
        else
        {
            ShowHint(summary + (recycled > 0 ? "。按 Ctrl+Z 撤回" : ""));
        }
        await ReloadFolderAsync(focusPath: null);
    }

    // ================================================================== folder refresh

    /// <summary>
    /// Rescans the open folder after files changed (transfer / rename / delete): new image list,
    /// start a fresh cache generation (same names may now refer to new files), rebuild the grid.
    /// </summary>
    private async Task ReloadFolderAsync(string? focusPath)
    {
        string? directory = BrowseDirectory;
        if (directory is null)
        {
            return;
        }
        int generation = ++_galleryReloadGeneration;
        int openGeneration = _openGeneration;
        var list = new NativeImageList();
        list.SetSort(AppConfig.Browse.SortKey, AppConfig.Browse.SortDescending);
        GalleryBuildOptions? options = _galleryMode ? GalleryBuildOptions.Capture(AppConfig.Gallery) : null;
        var (status, prepared) = await Task.Run(() => OpenGalleryModel(list, directory, options));
        if (generation != _galleryReloadGeneration || openGeneration != _openGeneration || _list is null ||
            _editing || _editorStarting || _closing)
        {
            list.Dispose();
            return;
        }
        if (status != NativeStatus.Ok && status != NativeStatus.Empty)
        {
            list.Dispose();
            ShowHint($"{DescribeStatus(status)}：{directory}");
            return;
        }
        string? current = _currentPath;
        int index = _viewerMode && current is not null ? list.IndexOf(current) : -1;
        if (_viewerMode && list.Count > 0)
        {
            index = index >= 0 ? index : Math.Clamp(_currentIndex, 0, list.Count - 1);
            list.Select(index);
            _currentIndex = index;
        }
        _list.Dispose();
        _list = list;
        _emptyGalleryDirectory = status == NativeStatus.Empty ? directory : null;
        InvalidateRescannedThumbnails();
        if (_cacheListBound)
        {
            _cache?.SyncList(list);
        }
        RefreshFilmstripSource();
        if (_galleryMode)
        {
            RebuildGallery(focusPath, resetScroll: false, options, prepared);
            return;
        }
        if (_viewerMode)
        {
            if (list.Count == 0)
            {
                ReturnToWelcome();
                return;
            }
            ReleaseHeldKey();
            ShowIndex(index); // A rescan can replace the photo without changing its name.
        }
    }

    private static (int Status, GallerySnapshot? Model) OpenGalleryModel(
        NativeImageList list, string path, GalleryBuildOptions? options)
    {
        int status = list.Open(path);
        if (status != NativeStatus.Ok || options is null)
        {
            return (status, null);
        }
        try
        {
            return (status, options.Build(list));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            // The UI rebuild reports an unavailable gallery ABI.
            return (status, null);
        }
    }
}
