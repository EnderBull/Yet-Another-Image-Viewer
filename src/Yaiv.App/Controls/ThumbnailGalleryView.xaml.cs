// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Globalization;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.ApplicationModel.DataTransfer;
using Windows.Foundation;
using Windows.Storage;
using Windows.System;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;
using Yaiv.App.Settings;
using SortKey = Yaiv.App.Interop.SortKey;

namespace Yaiv.App.Controls;

/// <summary>Toolbar / keyboard actions forwarded to the main window.</summary>
internal enum GalleryAction
{
    CopyTo,
    MoveTo,
    Rename,
    Resize,
    Delete,
}

internal sealed record GalleryContextMenuArgs(UIElement Target, Point Position, int EntryIndex);

/// <summary>
/// Photos dragged out of the grid or the single-image viewer. Drop targets inside the app (the folder tree)
/// recognise the drag by <see cref="FormatId"/> and read the paths from here; the same drag
/// also offers real StorageItems, so dropping onto Explorer works too.
/// </summary>
internal static class GalleryDragContext
{
    public const string FormatId = "Yaiv.GalleryDrag";

    private static IReadOnlyList<string> _paths = Array.Empty<string>();

    public static bool IsActive { get; private set; }

    public static IReadOnlyList<string> Paths => _paths;

    /// <summary>Card groups (pair files together) for transfers that keep pairs together.</summary>
    public static IReadOnlyList<IReadOnlyList<string>> Groups { get; private set; } = Array.Empty<IReadOnlyList<string>>();

    // A single displayed file is copy-only and carries the same version check as "Copy to".
    public static Func<string, bool>? DisplayedFileCheck { get; private set; }

    public static void Begin(IReadOnlyList<IReadOnlyList<string>> groups, Func<string, bool>? displayedFileCheck = null)
    {
        DisplayedFileCheck = displayedFileCheck;
        Groups = groups;
        _paths = groups.SelectMany(g => g).ToArray();
        IsActive = true;
    }

    public static void End()
    {
        IsActive = false;
        DisplayedFileCheck = null;
    }

    public static bool Matches(DataPackageView view) => IsActive && view.Contains(FormatId);
}

/// <summary>
/// Phase 6 (decisions Q19 / Q21 / Q22): virtualised thumbnail grid of one folder.
/// <list type="bullet">
/// <item>Self-virtualised square grid on a Canvas: only the cards of the visible rows + one
/// screen above and below exist; they are recycled while scrolling, so thousands of photos
/// scroll smoothly. Pointer input is resolved mathematically from the layout (cards are not
/// hit-testable), which also powers rubber-band selection.</item>
/// <item>Pictures keep their aspect ratio (Stretch=Uniform, never cropped), every card shows
/// its format badge and file name; format groups have a rotating chevron, a count and a
/// "select group" link and collapse / expand independently.</item>
/// <item>Selection: click, Ctrl+click, Shift+click, Ctrl+A, Esc, arrows (Shift extends),
/// rubber band with edge auto-scroll, hover check boxes that add / remove without clearing.</item>
/// <item>Ctrl + wheel and the status-bar slider resize the cards (100 - 320 px).</item>
/// </list>
/// Windows-only UI: statically written, to be compiled and verified on Windows 11.
/// </summary>
public sealed partial class ThumbnailGalleryView : UserControl
{
    private const double CardPad = 6.0;
    private const double NameHeight = 24.0;
    private const double Gap = 8.0;
    private const double SideMargin = 12.0;
    private const double TopMargin = 6.0;
    private const double BottomMargin = 16.0;
    private const double HeaderHeight = 36.0;
    private const double GroupGap = 10.0;
    private const double SelectGroupWidth = 96.0;
    private const double DragThreshold = 6.0;
    private const double CheckBoxSize = 26.0;
    private const double AutoScrollEdge = 28.0;

    private readonly Dictionary<int, GalleryCard> _cards = new();
    private readonly Stack<GalleryCard> _cardPool = new();
    private readonly Dictionary<int, GroupHeaderView> _headers = new();
    private readonly Stack<GroupHeaderView> _headerPool = new();
    private readonly HashSet<int> _selected = new();
    private readonly List<LayoutRow> _rows = new();
    private readonly Dictionary<string, int> _thumbIndex = new(StringComparer.Ordinal);
    private readonly List<int> _visibleOrder = new();

    private GallerySnapshot _snapshot = GallerySnapshot.Empty;
    private GalleryThumbnailService? _thumbs;
    private int[] _entryRow = Array.Empty<int>();
    private int[] _entryCol = Array.Empty<int>();
    private int[] _visiblePos = Array.Empty<int>();
    private int _columns = 1;
    private double _cellWidth;
    private double _tile = GallerySettings.DefaultTileSize;
    private double _layoutWidth;
    private int _anchor = -1;
    private int _focus = -1;
    private int _hover = -1;
    private bool _suppressToolbar;
    private SortKey _sortKey;
    private bool _groupByFormat;
    private bool _personal;

    // pointer gesture state
    private enum PressKind { None, Card, CheckBox, Empty }
    private PressKind _press;
    private Point _pressPoint;
    private int _pressIndex = -1;
    private bool _pressCtrl;
    private bool _pressShift;
    private bool _dragStarted;
    private bool _rubberActive;
    private HashSet<int>? _rubberBase;
    private Point _lastViewportPoint;
    private bool _autoScrollHooked;
    private TimeSpan _autoScrollLastTick;

    // Phase 6.1: smooth group collapse/expand animation + low-overhead live resize state
    private sealed class GroupAnimState
    {
        public double From { get; set; }
        public double To { get; set; }
        public double Progress { get; set; }
        public double StartSec { get; set; }
    }
    private const double GroupAnimDurationSec = 0.22;
    private readonly Dictionary<int, GroupAnimState> _groupAnims = new();
    private readonly Stopwatch _groupAnimClock = Stopwatch.StartNew();
    private bool _groupAnimHooked;
    private bool _isLiveResizing;
    private double _lastViewportHeight;

    private readonly record struct LayoutRow(double Top, double Height, bool IsHeader, int GroupIndex, int FirstEntry, int Count,
                                             double GroupClipBottom = double.PositiveInfinity, double GroupOpacity = 1.0);

    public ThumbnailGalleryView()
    {
        InitializeComponent();
        _suppressToolbar = true;
        SizeSlider.Value = _tile;
        _suppressToolbar = false;

        Scroller.ViewChanged += (_, _) => UpdateRealized();
        Scroller.SizeChanged += (_, _) => Relayout(keepAnchor: true, allowFastPath: true);

        ItemsCanvas.PointerPressed += OnCanvasPointerPressed;
        ItemsCanvas.PointerMoved += OnCanvasPointerMoved;
        ItemsCanvas.PointerReleased += OnCanvasPointerReleased;
        ItemsCanvas.PointerCaptureLost += (_, _) => EndGesture();
        ItemsCanvas.PointerExited += (_, _) =>
        {
            if (_press == PressKind.None)
            {
                SetHover(-1);
            }
        };
        ItemsCanvas.DoubleTapped += OnCanvasDoubleTapped;
        Scroller.RightTapped += OnCanvasRightTapped;
        ItemsCanvas.DragStarting += OnCanvasDragStarting;
        ItemsCanvas.DropCompleted += (_, _) => GalleryDragContext.End();
        // Ctrl + wheel resizes the cards instead of scrolling (handled before the ScrollViewer).
        ItemsCanvas.PointerWheelChanged += OnCanvasPointerWheelChanged;
        Unloaded += (_, _) =>
        {
            UnhookAutoScroll();
            StopGroupAnimations();
        };
    }

    // ------------------------------------------------------------------ events

    internal event EventHandler<GalleryEntry>? OpenRequested;

    internal event EventHandler<GalleryContextMenuArgs>? ContextMenuRequested;

    internal event EventHandler<GalleryAction>? ActionRequested;

    internal event EventHandler<string>? DragFailed;

    internal event EventHandler<(SortKey Key, bool Descending)>? SortChanged;

    internal event EventHandler<bool>? GroupingChanged;

    internal event EventHandler<bool>? CombineChanged;

    internal event EventHandler<double>? TileSizeChanged;

    internal event EventHandler<(string Key, bool Collapsed)>? GroupCollapsedChanged;

    internal event EventHandler? SelectionChanged;

    // ------------------------------------------------------------------ public surface

    internal GallerySnapshot Snapshot => _snapshot;

    internal event EventHandler? PersonalGalleryRequested;
    private void PersonalGallery_Click(object sender, RoutedEventArgs e) => PersonalGalleryRequested?.Invoke(this, EventArgs.Empty);
    internal event EventHandler? WelcomeRequested;
    internal event EventHandler? CancelImportRequested;
    private void Welcome_Click(object sender, RoutedEventArgs e) => WelcomeRequested?.Invoke(this, EventArgs.Empty);
    private void CancelImport_Click(object sender, RoutedEventArgs e) => CancelImportRequested?.Invoke(this, EventArgs.Empty);

    internal void SetImportStatus(string? status, bool cancellable = true)
    {
        AddPhotos.Visibility = AddFolder.Visibility = status == null ? Visibility.Visible : Visibility.Collapsed;
        ImportStatus.Text = status ?? "";
        ImportStatus.Visibility = status == null ? Visibility.Collapsed : Visibility.Visible;
        CancelImport.Visibility = status != null && cancellable ? Visibility.Visible : Visibility.Collapsed;
    }

    internal event EventHandler? AddPhotosRequested;
    internal event EventHandler? AddFolderRequested;

    private void AddPhotos_Click(object sender, RoutedEventArgs e) => AddPhotosRequested?.Invoke(this, EventArgs.Empty);
    private void AddFolder_Click(object sender, RoutedEventArgs e) => AddFolderRequested?.Invoke(this, EventArgs.Empty);

    internal void SetPersonalMode(bool personal)
    {
        _personal = personal;
        PersonalActions.Visibility = RemoveFromGalleryButton.Visibility = AddRow.Visibility =
            personal ? Visibility.Visible : Visibility.Collapsed;
        ToolbarOptions.Visibility = CopyToButton.Visibility = MoveToButton.Visibility = RenameButton.Visibility =
            ResizeButton.Visibility = DeleteButton.Visibility = personal ? Visibility.Collapsed : Visibility.Visible;
        EmptyText.Visibility = !personal && _snapshot.Entries.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    internal int DropRowIndex(DragEventArgs e)
    {
        Point viewport = e.GetPosition(Scroller);
        if (viewport.X < 0 || viewport.X >= Scroller.ActualWidth || viewport.Y < 0 || viewport.Y >= Scroller.ActualHeight)
        {
            return -1;
        }
        double y = e.GetPosition(ItemsCanvas).Y;
        int row = FirstRowAtOrBelow(y);
        return row < _rows.Count && y >= _rows[row].Top ? _rows[row].GroupIndex : -1;
    }

    internal int SelectedCount => _selected.Count;

    internal int FocusedIndex => _focus;

    /// <summary>Selected cards in display order.</summary>
    internal IReadOnlyList<GalleryEntry> SelectedEntries =>
        _selected.OrderBy(i => i).Where(i => i < _snapshot.Entries.Count).Select(i => _snapshot.Entries[i]).ToList();

    internal void SetToolbarState(SortKey key, bool descending, bool groupByFormat, bool combine, double tileSize)
    {
        _suppressToolbar = true;
        SetSortKey(key);
        SetSortDirection(descending);
        SetGroupMode(groupByFormat);
        CombineToggle.IsChecked = combine;
        _tile = Math.Clamp(tileSize, GallerySettings.MinTileSize, GallerySettings.MaxTileSize);
        SizeSlider.Value = _tile;
        _suppressToolbar = false;
    }

    private bool _sortDescending;

    /// <summary>
    /// Shows a new card model. The selection is carried over by file path (re-sort, regroup,
    /// rename, files moved away); <paramref name="focusPath"/> (optional) gets the focus.
    /// </summary>
    internal void SetData(GallerySnapshot snapshot, GalleryThumbnailService thumbs, string? focusPath = null,
                          bool resetScroll = false)
    {
        StopGroupAnimations();
        HashSet<string>? keep = null;
        if (_selected.Count > 0)
        {
            keep = new HashSet<string>(StringComparer.Ordinal);
            foreach (int i in _selected)
            {
                if (i < _snapshot.Entries.Count)
                {
                    keep.Add(_snapshot.Entries[i].PrimaryPath);
                }
            }
        }
        string? oldFocus = _focus >= 0 && _focus < _snapshot.Entries.Count ? _snapshot.Entries[_focus].PrimaryPath : null;

        if (!ReferenceEquals(_thumbs, thumbs))
        {
            if (_thumbs is not null)
            {
                _thumbs.ThumbnailReady -= OnThumbnailReady;
            }
            _thumbs = thumbs;
            _thumbs.ThumbnailReady += OnThumbnailReady;
        }
        _snapshot = snapshot;
        _selected.Clear();
        _thumbIndex.Clear();
        _anchor = _focus = _hover = -1;
        for (int i = 0; i < snapshot.Entries.Count; i++)
        {
            GalleryEntry e = snapshot.Entries[i];
            _thumbIndex[e.ThumbnailPath] = i;
            if (keep is not null && keep.Contains(e.PrimaryPath))
            {
                _selected.Add(i);
            }
        }
        string? wantedFocus = focusPath ?? oldFocus;
        if (wantedFocus is not null)
        {
            _focus = IndexOfPath(wantedFocus);
            _anchor = _focus;
        }
        RecycleAll();
        EmptyText.Visibility = !_personal && snapshot.Entries.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        AddRowText.Text = snapshot.Entries.Count == 0 ? "拖入照片或文件夹" : "拖入照片或文件夹，新开一行";
        if (resetScroll)
        {
            Scroller.ChangeView(null, 0, null, disableAnimation: true);
        }
        Relayout(keepAnchor: false);
        UpdateStatusTexts();
        SelectionChanged?.Invoke(this, EventArgs.Empty);
    }

    /// <summary>Card index of a file (the primary or the companion of a pair), -1 if absent.</summary>
    internal int IndexOfPath(string path)
    {
        IReadOnlyList<GalleryEntry> entries = _snapshot.Entries;
        int fallback = -1;
        for (int i = 0; i < entries.Count; i++)
        {
            GalleryEntry entry = entries[i];
            if (entry.PrimaryPath == path || entry.CompanionPath == path)
            {
                return i;
            }
            if (fallback < 0 && entry.Contains(path))
            {
                fallback = i;
            }
        }
        return fallback;
    }

    /// <summary>Focuses (and optionally selects only) a card, expanding its group and scrolling it into view.</summary>
    internal void FocusEntry(int index, bool select, bool center)
    {
        if (index < 0 || index >= _snapshot.Entries.Count)
        {
            return;
        }
        EnsureGroupExpanded(index);
        if (_rows.Count == 0 || _layoutWidth <= 0)
        {
            Relayout(keepAnchor: false);  // just made visible: lay out before scrolling
        }
        _focus = index;
        _anchor = index;
        if (select)
        {
            _selected.Clear();
            _selected.Add(index);
            OnSelectionMutated();
        }
        ScrollIntoView(index, center);
        RefreshCardStates();
    }

    internal void ScrollIntoView(int index, bool center)
    {
        if (index < 0 || index >= _entryRow.Length || _entryRow[index] < 0)
        {
            return;
        }
        LayoutRow row = _rows[_entryRow[index]];
        double viewport = Scroller.ViewportHeight;
        double offset = Scroller.VerticalOffset;
        double target = offset;
        if (center)
        {
            target = row.Top + row.Height / 2 - viewport / 2;
        }
        else if (row.Top < offset)
        {
            target = row.Top - Gap;
        }
        else if (row.Top + row.Height > offset + viewport)
        {
            target = row.Top + row.Height - viewport + Gap;
        }
        target = Math.Clamp(target, 0, Math.Max(0, ItemsCanvas.Height - viewport));
        if (Math.Abs(target - offset) > 0.5)
        {
            Scroller.ChangeView(null, target, null, disableAnimation: true);
        }
        UpdateRealized();
    }

    /// <summary>Main window forwards keys here while the grid is shown. True when handled.</summary>
    internal bool HandleKeyDown(VirtualKey key, bool ctrl, bool shift)
    {
        int count = _snapshot.Entries.Count;
        switch (key)
        {
            case VirtualKey.A when ctrl:
                SelectAllVisible();
                return true;
            case VirtualKey.Escape:
                if (_selected.Count == 0)
                {
                    return false;
                }
                _selected.Clear();
                OnSelectionMutated();
                return true;
            case VirtualKey.Enter:
                if (_focus >= 0 && _focus < count)
                {
                    OpenRequested?.Invoke(this, _snapshot.Entries[_focus]);
                }
                else if (_selected.Count > 0)
                {
                    OpenRequested?.Invoke(this, _snapshot.Entries[_selected.Min()]);
                }
                return true;
            case VirtualKey.Delete:
                if (_selected.Count > 0)
                {
                    ActionRequested?.Invoke(this, GalleryAction.Delete);
                }
                return true;
            case VirtualKey.F2:
                if (_selected.Count > 0)
                {
                    ActionRequested?.Invoke(this, GalleryAction.Rename);
                }
                return true;
            case VirtualKey.Space:
                if (_focus >= 0)
                {
                    Toggle(_focus);
                    _anchor = _focus;
                }
                return true;
            case VirtualKey.Left:
                MoveFocus(VisibleStep(-1), ctrl, shift);
                return true;
            case VirtualKey.Right:
                MoveFocus(VisibleStep(+1), ctrl, shift);
                return true;
            case VirtualKey.Up:
                MoveFocus(VerticalStep(-1, 1), ctrl, shift);
                return true;
            case VirtualKey.Down:
                MoveFocus(VerticalStep(+1, 1), ctrl, shift);
                return true;
            case VirtualKey.PageUp:
                MoveFocus(VerticalStep(-1, RowsPerPage()), ctrl, shift);
                return true;
            case VirtualKey.PageDown:
                MoveFocus(VerticalStep(+1, RowsPerPage()), ctrl, shift);
                return true;
            case VirtualKey.Home:
                MoveFocus(_visibleOrder.Count > 0 ? _visibleOrder[0] : -1, ctrl, shift);
                return true;
            case VirtualKey.End:
                MoveFocus(_visibleOrder.Count > 0 ? _visibleOrder[^1] : -1, ctrl, shift);
                return true;
        }
        return false;
    }

    /// <summary>Forgets the cards (gallery hidden / folder closed): releases the bitmaps of the recycled cards.</summary>
    internal void Clear()
    {
        if (_thumbs is null)
        {
            return;
        }
        _thumbs.CancelAll();
        SetData(GallerySnapshot.Empty, _thumbs, resetScroll: true);
    }

    // ------------------------------------------------------------------ toolbar

    private void Toolbar_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        // Compact actions fit beside the options until the tree takes most of the window width.
        Visibility labelVisibility = e.NewSize.Width < 800 ? Visibility.Collapsed : Visibility.Visible;
        SelectionActionsText.Visibility = labelVisibility;
        CopyToLabel.Visibility = labelVisibility;
        MoveToLabel.Visibility = labelVisibility;
        RenameLabel.Visibility = labelVisibility;
        ResizeLabel.Visibility = labelVisibility;
        DeleteLabel.Visibility = labelVisibility;

        bool wrapActions = e.NewSize.Width < 590;
        Grid.SetColumnSpan(ToolbarOptions, wrapActions ? 2 : 1);
        Grid.SetColumnSpan(PersonalActions, wrapActions ? 2 : 1);
        Grid.SetRow(SelectionActions, wrapActions ? 1 : 0);
        SelectionActions.Margin = wrapActions ? new Thickness(0, 4, 0, 0) : new Thickness(0);
    }

    private void SetSortKey(SortKey key)
    {
        _sortKey = key;
        RadioMenuFlyoutItem selected = key switch
        {
            SortKey.ModifiedTime => SortByModifiedItem,
            SortKey.FileSize => SortBySizeItem,
            SortKey.Format => SortByFormatItem,
            _ => SortByNameItem,
        };
        SortByNameItem.IsChecked = selected == SortByNameItem;
        SortByModifiedItem.IsChecked = selected == SortByModifiedItem;
        SortBySizeItem.IsChecked = selected == SortBySizeItem;
        SortByFormatItem.IsChecked = selected == SortByFormatItem;
        SortButtonLabel.Text = selected.Text;
    }

    private void SortItem_Click(object sender, RoutedEventArgs e)
    {
        SortKey key = (RadioMenuFlyoutItem)sender switch
        {
            var item when item == SortByModifiedItem => SortKey.ModifiedTime,
            var item when item == SortBySizeItem => SortKey.FileSize,
            var item when item == SortByFormatItem => SortKey.Format,
            _ => SortKey.NaturalName,
        };
        if (key != _sortKey)
        {
            SetSortKey(key);
            SortChanged?.Invoke(this, (key, _sortDescending));
        }
    }

    private void SortDirectionButton_Click(object sender, RoutedEventArgs e)
    {
        SetSortDirection(!_sortDescending);
        SortChanged?.Invoke(this, (_sortKey, _sortDescending));
    }

    private void SetSortDirection(bool descending)
    {
        _sortDescending = descending;
        SortDirectionIcon.Glyph = descending ? "\uE74B" : "\uE74A";
        ToolTipService.SetToolTip(SortDirectionButton, descending ? "降序（点击切换为升序）" : "升序（点击切换为降序）");
    }

    private void SetGroupMode(bool groupByFormat)
    {
        _groupByFormat = groupByFormat;
        GroupByNoneItem.IsChecked = !groupByFormat;
        GroupByFormatItem.IsChecked = groupByFormat;
        GroupButtonLabel.Text = groupByFormat ? GroupByFormatItem.Text : GroupByNoneItem.Text;
    }

    private void GroupItem_Click(object sender, RoutedEventArgs e)
    {
        bool groupByFormat = (RadioMenuFlyoutItem)sender == GroupByFormatItem;
        if (groupByFormat != _groupByFormat)
        {
            SetGroupMode(groupByFormat);
            GroupingChanged?.Invoke(this, groupByFormat);
        }
    }

    private void CombineToggle_Click(object sender, RoutedEventArgs e) =>
        CombineChanged?.Invoke(this, CombineToggle.IsChecked == true);

    private void CopyToButton_Click(object sender, RoutedEventArgs e) => ActionRequested?.Invoke(this, GalleryAction.CopyTo);

    private void MoveToButton_Click(object sender, RoutedEventArgs e) => ActionRequested?.Invoke(this, GalleryAction.MoveTo);

    private void RenameButton_Click(object sender, RoutedEventArgs e) => ActionRequested?.Invoke(this, GalleryAction.Rename);

    private void ResizeButton_Click(object sender, RoutedEventArgs e) => ActionRequested?.Invoke(this, GalleryAction.Resize);

    private void DeleteButton_Click(object sender, RoutedEventArgs e) => ActionRequested?.Invoke(this, GalleryAction.Delete);

    private void SizeSlider_ValueChanged(object sender, Microsoft.UI.Xaml.Controls.Primitives.RangeBaseValueChangedEventArgs e)
    {
        if (_suppressToolbar)
        {
            return;
        }
        ApplyTileSize(e.NewValue, raise: true);
    }

    private void ApplyTileSize(double size, bool raise)
    {
        size = Math.Round(Math.Clamp(size, GallerySettings.MinTileSize, GallerySettings.MaxTileSize));
        if (Math.Abs(size - _tile) < 0.5)
        {
            return;
        }
        _tile = size;
        if (Math.Abs(SizeSlider.Value - size) > 0.5)
        {
            _suppressToolbar = true;
            SizeSlider.Value = size;
            _suppressToolbar = false;
        }
        foreach (GalleryCard card in _cards.Values)
        {
            card.ApplySize(_tile, CardPad, NameHeight);
        }
        Relayout(keepAnchor: true);
        if (raise)
        {
            TileSizeChanged?.Invoke(this, _tile);
        }
    }

    // ------------------------------------------------------------------ layout

    private double CardWidth => _tile + CardPad * 2;

    private double CardHeight => _tile + CardPad * 2 + NameHeight;

    /// <summary>Phase 6.1: suppresses redundant thumbnail-queue churn during splitter drag / sidebar animation.</summary>
    internal void SetLiveResizing(bool resizing)
    {
        if (_isLiveResizing == resizing)
        {
            return;
        }
        _isLiveResizing = resizing;
        if (!resizing)
        {
            UpdateRealized();
        }
    }

    private void Relayout(bool keepAnchor, bool allowFastPath = false)
    {
        double width = Scroller.ViewportWidth > 0 ? Scroller.ViewportWidth : Scroller.ActualWidth;
        double viewportH = Scroller.ViewportHeight > 0 ? Scroller.ViewportHeight : Scroller.ActualHeight;
        if (width <= 0)
        {
            return;
        }

        double available = Math.Max(1, width - SideMargin * 2);
        int newColumns = Math.Max(1, (int)Math.Floor((available + Gap) / (CardWidth + Gap)));
        double newCellWidth = (available - (newColumns - 1) * Gap) / newColumns;

        // Ultra-fast path during horizontal resize / splitter drag when the column count did not
        // change and no group animation is active: only reposition realized cards & header widths
        // (zero row rebuild, zero header recycling, zero ScrollViewer.ChangeView, zero lock contention).
        if (allowFastPath && !_personal && newColumns == _columns && _rows.Count > 0 && _groupAnims.Count == 0)
        {
            bool heightGrew = Math.Abs(viewportH - _lastViewportHeight) > 0.5;
            _layoutWidth = width;
            _cellWidth = newCellWidth;
            _lastViewportHeight = viewportH;
            ItemsCanvas.Width = width;
            if (heightGrew)
            {
                double contentBottom = _rows[^1].Top + _rows[^1].Height + BottomMargin;
                ItemsCanvas.Height = Math.Max(contentBottom, Math.Max(viewportH, 1));
            }
            foreach ((int index, GalleryCard card) in _cards)
            {
                if (index < _entryRow.Length && _entryRow[index] >= 0)
                {
                    PositionCard(card, index);
                }
            }
            double headerWidth = Math.Max(1, width - SideMargin * 2);
            foreach (GroupHeaderView header in _headers.Values)
            {
                header.Root.Width = headerWidth;
            }
            if (heightGrew && !_isLiveResizing)
            {
                UpdateRealized();
            }
            return;
        }

        // Keep the first visible card at the same place across resizes / zooms.
        int anchorEntry = -1;
        double anchorDelta = 0;
        if (keepAnchor && _rows.Count > 0)
        {
            double top = Scroller.VerticalOffset;
            int r = FirstRowAtOrBelow(top);
            for (; r >= 0 && r < _rows.Count; r++)
            {
                if (!_rows[r].IsHeader && _rows[r].Count > 0)
                {
                    anchorEntry = _rows[r].FirstEntry;
                    anchorDelta = _rows[r].Top - top;
                    break;
                }
            }
        }

        _layoutWidth = width;
        _lastViewportHeight = viewportH;
        _columns = newColumns;
        _cellWidth = newCellWidth;

        int count = _snapshot.Entries.Count;
        if (_entryRow.Length != count)
        {
            _entryRow = new int[count];
            _entryCol = new int[count];
            _visiblePos = new int[count];
        }
        Array.Fill(_entryRow, -1);
        Array.Fill(_visiblePos, -1);
        _rows.Clear();
        _visibleOrder.Clear();

        double y = TopMargin;
        if (_personal)
        {
            foreach (GalleryGroup group in _snapshot.Groups)
            {
                y = AddEntryRows(y, group.FirstEntry, group.Count, group.GroupIndex, 1.0, double.PositiveInfinity);
            }
            Canvas.SetTop(AddRow, y);
            Canvas.SetLeft(AddRow, SideMargin);
            AddRow.Width = available;
            y += AddRow.Height;
        }
        else if (_snapshot.Groups.Count == 0)
        {
            y = AddEntryRows(y, 0, count, -1, 1.0, double.PositiveInfinity);
        }
        else
        {
            foreach (GalleryGroup group in _snapshot.Groups)
            {
                _rows.Add(new LayoutRow(y, HeaderHeight, true, group.GroupIndex, group.FirstEntry, group.Count));
                y += HeaderHeight + 4;
                double progress = GetGroupOpenProgress(group);
                if (progress > 0.001)
                {
                    double startY = y;
                    double fullEndY = MeasureGroupRowsEnd(startY, group.Count);
                    double fullH = Math.Max(0, fullEndY - startY);
                    double visibleH = fullH * progress;
                    double clipBottom = progress >= 0.999 ? double.PositiveInfinity : startY + visibleH;
                    double opacity = progress >= 0.999 ? 1.0 : Math.Clamp(progress * 1.18, 0.0, 1.0);
                    AddEntryRows(startY, group.FirstEntry, group.Count, group.GroupIndex, opacity, clipBottom,
                                 visible: !group.Collapsed);
                    y = startY + visibleH;
                }
                y += GroupGap;
            }
        }
        ItemsCanvas.Width = width;
        ItemsCanvas.Height = Math.Max(y + BottomMargin, Math.Max(viewportH, 1));

        foreach ((int index, GalleryCard card) in _cards)
        {
            if (_entryRow[index] >= 0)
            {
                PositionCard(card, index);
            }
        }

        if (anchorEntry >= 0 && anchorEntry < count && _entryRow[anchorEntry] >= 0)
        {
            double target = Math.Max(0, _rows[_entryRow[anchorEntry]].Top - anchorDelta);
            if (Math.Abs(target - Scroller.VerticalOffset) > 1.0)
            {
                Scroller.ChangeView(null, target, null, disableAnimation: true);
            }
        }
        UpdateRealized();
    }

    private double GetGroupOpenProgress(GalleryGroup group) =>
        _groupAnims.TryGetValue(group.GroupIndex, out GroupAnimState? st)
            ? st.Progress
            : (group.Collapsed ? 0.0 : 1.0);

    private double MeasureGroupRowsEnd(double startY, int count)
    {
        if (count <= 0)
        {
            return startY;
        }
        int rowCount = (count + _columns - 1) / _columns;
        return startY + rowCount * (CardHeight + Gap);
    }

    private double AddEntryRows(double y, int first, int count, int groupIndex, double groupOpacity, double clipBottom,
                                bool visible = true)
    {
        double startY = y;
        for (int k = 0; k < count; k += _columns)
        {
            int inRow = Math.Min(_columns, count - k);
            // When collapsing/expanding, skip rows completely below the animated clip edge.
            if (y < clipBottom)
            {
                int rowIndex = _rows.Count;
                _rows.Add(new LayoutRow(y, CardHeight, false, groupIndex, first + k, inRow, clipBottom, groupOpacity));
                for (int c = 0; c < inRow; c++)
                {
                    int entry = first + k + c;
                    if (entry < _entryRow.Length)
                    {
                        _entryRow[entry] = rowIndex;
                        _entryCol[entry] = c;
                        if (visible)
                        {
                            _visiblePos[entry] = _visibleOrder.Count;
                            _visibleOrder.Add(entry);
                        }
                    }
                }
            }
            y += CardHeight + Gap;
        }
        return startY + (count > 0 ? ((count + _columns - 1) / _columns) * (CardHeight + Gap) : 0);
    }

    private Rect CardRect(int index)
    {
        LayoutRow row = _rows[_entryRow[index]];
        double left = SideMargin + _entryCol[index] * (_cellWidth + Gap) + (_cellWidth - CardWidth) / 2;
        return new Rect(left, row.Top, CardWidth, CardHeight);
    }

    private int FirstRowAtOrBelow(double y)
    {
        int lo = 0;
        int hi = _rows.Count - 1;
        int found = _rows.Count;
        while (lo <= hi)
        {
            int mid = (lo + hi) / 2;
            if (_rows[mid].Top + _rows[mid].Height >= y)
            {
                found = mid;
                hi = mid - 1;
            }
            else
            {
                lo = mid + 1;
            }
        }
        return found;
    }

    private bool _imagesSuspended;

    internal void SuspendImages()
    {
        _imagesSuspended = true;
        RecycleAll();
    }

    internal void ResumeImages()
    {
        if (_imagesSuspended)
        {
            _imagesSuspended = false;
            UpdateRealized();
        }
    }

    private void UpdateRealized()
    {
        if (_imagesSuspended)
        {
            return;
        }
        if (_rows.Count == 0)
        {
            RecycleAll();
            _thumbs?.SetWanted(Array.Empty<(string, int)>());
            return;
        }
        double top = Scroller.VerticalOffset;
        double viewport = Math.Max(Scroller.ViewportHeight, 1);
        _thumbs?.UpdateCardSize(_tile * (XamlRoot?.RasterizationScale ?? 1));
        double from = top - viewport;
        double to = top + viewport * 2;
        // Decode a full buffer screen, but only materialize card elements near the viewport.
        double overscan = CardHeight + Gap;
        double realizeFrom = top - overscan;
        double realizeTo = top + viewport + overscan;
        double visibleCenter = top + viewport / 2;

        var neededCards = new HashSet<int>();
        var neededHeaders = new HashSet<int>();
        var wanted = new List<(string Path, int Priority)>();
        for (int r = FirstRowAtOrBelow(Math.Max(0, from)); r < _rows.Count && _rows[r].Top < to; r++)
        {
            LayoutRow row = _rows[r];
            bool realize = row.Top + row.Height >= realizeFrom && row.Top < realizeTo;
            if (row.IsHeader)
            {
                if (realize)
                {
                    neededHeaders.Add(r);
                }
                continue;
            }
            bool visible = row.Top + row.Height >= top && row.Top <= top + viewport;
            int distance = (int)Math.Min(100000, Math.Abs(row.Top + row.Height / 2 - visibleCenter));
            for (int c = 0; c < row.Count; c++)
            {
                int entry = row.FirstEntry + c;
                if (realize)
                {
                    neededCards.Add(entry);
                }
                // Visible rows first (by distance to the centre), then the buffer screens.
                wanted.Add((_snapshot.Entries[entry].ThumbnailPath, (visible ? 0 : 1_000_000) + distance * 16 + c));
            }
        }

        foreach (int entry in _cards.Keys.Where(k => !neededCards.Contains(k)).ToList())
        {
            GalleryCard card = _cards[entry];
            _cards.Remove(entry);
            card.Recycle();
            _cardPool.Push(card);
        }
        foreach (int rowIndex in _headers.Keys.Where(k => !neededHeaders.Contains(k)).ToList())
        {
            GroupHeaderView header = _headers[rowIndex];
            _headers.Remove(rowIndex);
            header.Recycle();
            _headerPool.Push(header);
        }
        bool anySelected = _selected.Count > 0;
        foreach (int entry in neededCards)
        {
            if (!_cards.TryGetValue(entry, out GalleryCard? card))
            {
                card = _cardPool.Count > 0 ? _cardPool.Pop() : CreateCard();
                _cards[entry] = card;
                GalleryEntry e = _snapshot.Entries[entry];
                card.Bind(e, _thumbs?.TryGet(e.ThumbnailPath), _thumbs?.HasFailed(e.ThumbnailPath) == true);
                card.SetCut(_cutPaths?.Contains(e.PrimaryPath) == true);
                card.ApplySize(_tile, CardPad, NameHeight);
                PositionCard(card, entry);
            }
            card.SetState(_selected.Contains(entry), entry == _hover, anySelected || entry == _hover, entry == _focus && FocusState != FocusState.Unfocused);
            ApplyCardGroupAnim(card, _rows[_entryRow[entry]]);
        }
        foreach (int rowIndex in neededHeaders)
        {
            if (!_headers.TryGetValue(rowIndex, out GroupHeaderView? header))
            {
                header = _headerPool.Count > 0 ? _headerPool.Pop() : CreateHeader();
                _headers[rowIndex] = header;
            }
            LayoutRow row = _rows[rowIndex];
            GalleryGroup group = _snapshot.Groups[GroupPosition(row.GroupIndex)];
            header.Bind(group);
            header.Root.Width = Math.Max(1, _layoutWidth - SideMargin * 2);
            header.Root.Height = HeaderHeight;
            Canvas.SetLeft(header.Root, SideMargin);
            Canvas.SetTop(header.Root, row.Top);
        }
        if (!_isLiveResizing && _groupAnims.Count == 0)
        {
            _thumbs?.SetWanted(wanted);
        }
    }

    private static void ApplyCardGroupAnim(GalleryCard card, LayoutRow row)
    {
        if (double.IsPositiveInfinity(row.GroupClipBottom))
        {
            if (card.Root.Opacity != 1.0)
            {
                card.Root.Opacity = 1.0;
            }
            if (card.Root.Clip is not null)
            {
                card.Root.Clip = null;
            }
            return;
        }
        card.Root.Opacity = row.GroupOpacity;
        double visibleH = Math.Max(0, row.GroupClipBottom - row.Top);
        if (visibleH < row.Height)
        {
            card.Root.Clip = new RectangleGeometry
            {
                Rect = new Rect(0, 0, card.Root.Width > 0 ? card.Root.Width : 1000, visibleH),
            };
        }
        else if (card.Root.Clip is not null)
        {
            card.Root.Clip = null;
        }
    }

    private int GroupPosition(int groupIndex)
    {
        IReadOnlyList<GalleryGroup> groups = _snapshot.Groups;
        for (int i = 0; i < groups.Count; i++)
        {
            if (groups[i].GroupIndex == groupIndex)
            {
                return i;
            }
        }
        return 0;
    }

    private void PositionCard(GalleryCard card, int index)
    {
        Rect r = CardRect(index);
        Canvas.SetLeft(card.Root, r.X);
        Canvas.SetTop(card.Root, r.Y);
    }

    private GalleryCard CreateCard()
    {
        var template = (DataTemplate)Resources["CardTemplate"];
        var card = new GalleryCard((Grid)template.LoadContent());
        ItemsCanvas.Children.Add(card.Root);
        return card;
    }

    private GroupHeaderView CreateHeader()
    {
        var template = (DataTemplate)Resources["HeaderTemplate"];
        var header = new GroupHeaderView((Grid)template.LoadContent());
        ItemsCanvas.Children.Add(header.Root);
        return header;
    }

    private void RecycleAll()
    {
        foreach (GalleryCard card in _cards.Values)
        {
            card.Recycle();
            _cardPool.Push(card);
        }
        _cards.Clear();
        foreach (GroupHeaderView header in _headers.Values)
        {
            header.Recycle();
            _headerPool.Push(header);
        }
        _headers.Clear();
    }

    private void OnThumbnailReady(string path)
    {
        if (!_thumbIndex.TryGetValue(path, out int index) || !_cards.TryGetValue(index, out GalleryCard? card))
        {
            return;
        }
        card.SetBitmap(_thumbs?.TryGet(path), _thumbs?.HasFailed(path) == true);
    }

    private HashSet<string>? _cutPaths;

    internal void ShowCutFiles(HashSet<string>? paths)
    {
        _cutPaths = paths;
        foreach (var (index, card) in _cards)
            card.SetCut(paths?.Contains(_snapshot.Entries[index].PrimaryPath) == true);
    }

    private void RefreshCardStates()
    {
        bool anySelected = _selected.Count > 0;
        bool focused = FocusState != FocusState.Unfocused;
        foreach ((int index, GalleryCard card) in _cards)
        {
            card.SetState(_selected.Contains(index), index == _hover, anySelected || index == _hover, index == _focus && focused);
        }
    }

    // ------------------------------------------------------------------ hit testing

    /// <summary>Card under a canvas point; <paramref name="onCheckBox"/> when on its top-left check box.</summary>
    private int HitCard(Point p, out bool onCheckBox)
    {
        onCheckBox = false;
        if (_rows.Count == 0)
        {
            return -1;
        }
        int r = FirstRowAtOrBelow(p.Y);
        if (r >= _rows.Count)
        {
            return -1;
        }
        LayoutRow row = _rows[r];
        if (row.IsHeader || p.Y < row.Top || p.Y > row.Top + row.Height)
        {
            return -1;
        }
        double x = p.X - SideMargin;
        if (x < 0)
        {
            return -1;
        }
        int col = (int)(x / (_cellWidth + Gap));
        if (col >= row.Count)
        {
            return -1;
        }
        int index = row.FirstEntry + col;
        Rect card = CardRect(index);
        if (p.X < card.X || p.X > card.X + card.Width || p.Y < card.Y || p.Y > card.Y + card.Height)
        {
            return -1;
        }
        onCheckBox = p.X - card.X <= CheckBoxSize + CardPad && p.Y - card.Y <= CheckBoxSize + CardPad;
        return index;
    }

    private int HitHeader(Point p, out bool onSelectGroup)
    {
        onSelectGroup = false;
        int r = FirstRowAtOrBelow(p.Y);
        if (r >= _rows.Count || !_rows[r].IsHeader || p.Y < _rows[r].Top)
        {
            return -1;
        }
        if (p.X < SideMargin || p.X > _layoutWidth - SideMargin)
        {
            return -1;
        }
        onSelectGroup = p.X > _layoutWidth - SideMargin - SelectGroupWidth;
        return r;
    }

    // ------------------------------------------------------------------ pointer input

    private void OnCanvasPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        PointerPoint pt = e.GetCurrentPoint(ItemsCanvas);
        Focus(FocusState.Pointer);
        if (!pt.Properties.IsLeftButtonPressed)
        {
            return;
        }
        bool ctrl = (e.KeyModifiers & VirtualKeyModifiers.Control) != 0;
        bool shift = (e.KeyModifiers & VirtualKeyModifiers.Shift) != 0;
        Point p = pt.Position;

        int header = HitHeader(p, out bool onSelectGroup);
        if (header >= 0)
        {
            GalleryGroup group = _snapshot.Groups[GroupPosition(_rows[header].GroupIndex)];
            if (onSelectGroup)
            {
                SelectGroup(group, additive: ctrl);
            }
            else
            {
                SetGroupCollapsed(group, !group.Collapsed);
            }
            e.Handled = true;
            return;
        }

        _pressPoint = p;
        _pressCtrl = ctrl;
        _pressShift = shift;
        _dragStarted = false;
        int index = HitCard(p, out bool onCheck);
        if (index >= 0)
        {
            _press = onCheck ? PressKind.CheckBox : PressKind.Card;
            _pressIndex = index;
            if (!onCheck)
            {
                if (shift)
                {
                    SelectRange(_anchor >= 0 ? _anchor : index, index, additive: ctrl);
                    _focus = index;
                    RefreshCardStates();
                }
                else if (!ctrl && !_selected.Contains(index))
                {
                    SelectOnly(index);
                }
            }
        }
        else
        {
            _press = PressKind.Empty;
            _pressIndex = -1;
            _rubberBase = ctrl ? new HashSet<int>(_selected) : new HashSet<int>();
        }
        ItemsCanvas.CapturePointer(e.Pointer);
        e.Handled = true;
    }

    private void OnCanvasPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        PointerPoint pt = e.GetCurrentPoint(ItemsCanvas);
        Point p = pt.Position;
        if (_press == PressKind.None)
        {
            SetHover(HitCard(p, out _));
            return;
        }
        if (!pt.Properties.IsLeftButtonPressed)
        {
            return;
        }
        double dx = p.X - _pressPoint.X;
        double dy = p.Y - _pressPoint.Y;
        double distance = Math.Sqrt(dx * dx + dy * dy);
        if (_press is PressKind.Card or PressKind.CheckBox)
        {
            if (!_dragStarted && distance > DragThreshold)
            {
                _dragStarted = true;
                if (!_selected.Contains(_pressIndex))
                {
                    SelectOnly(_pressIndex);
                }
                ItemsCanvas.ReleasePointerCapture(e.Pointer);
                _press = PressKind.None;
                _ = StartDragSafeAsync(pt);
            }
            return;
        }
        // Rubber band.
        _lastViewportPoint = e.GetCurrentPoint(Scroller).Position;
        if (!_rubberActive && distance > 3)
        {
            _rubberActive = true;
            RubberBand.Visibility = Visibility.Visible;
            HookAutoScroll();
        }
        if (_rubberActive)
        {
            UpdateRubberBand(p);
        }
    }

    private void OnCanvasPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (_press == PressKind.Card && !_dragStarted)
        {
            if (_pressCtrl && !_pressShift)
            {
                Toggle(_pressIndex);
                _anchor = _focus = _pressIndex;
            }
            else if (!_pressShift)
            {
                SelectOnly(_pressIndex);
            }
        }
        else if (_press == PressKind.CheckBox && !_dragStarted)
        {
            Toggle(_pressIndex);  // never clears the other picks
            _anchor = _focus = _pressIndex;
            RefreshCardStates();
        }
        else if (_press == PressKind.Empty && !_rubberActive && !_pressCtrl && _selected.Count > 0)
        {
            _selected.Clear();
            OnSelectionMutated();
        }
        ItemsCanvas.ReleasePointerCapture(e.Pointer);
        EndGesture();
    }

    private void EndGesture()
    {
        _press = PressKind.None;
        if (_rubberActive)
        {
            _rubberActive = false;
            RubberBand.Visibility = Visibility.Collapsed;
        }
        _rubberBase = null;
        UnhookAutoScroll();
    }

    private void OnCanvasDoubleTapped(object sender, DoubleTappedRoutedEventArgs e)
    {
        int index = HitCard(e.GetPosition(ItemsCanvas), out bool onCheck);
        if (index >= 0 && !onCheck)
        {
            _focus = _anchor = index;
            OpenRequested?.Invoke(this, _snapshot.Entries[index]);
            e.Handled = true;
        }
    }

    private void OnCanvasRightTapped(object sender, RightTappedRoutedEventArgs e)
    {
        Point p = e.GetPosition(ItemsCanvas);
        int index = HitCard(p, out _);
        if (index < 0)
        {
            ContextMenuRequested?.Invoke(this, new GalleryContextMenuArgs(Scroller, e.GetPosition(Scroller), -1));
            e.Handled = true;
            return;
        }
        if (!_selected.Contains(index))
        {
            SelectOnly(index);
        }
        _focus = index;
        ContextMenuRequested?.Invoke(this, new GalleryContextMenuArgs(ItemsCanvas, p, index));
        e.Handled = true;
    }

    private void OnCanvasPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        if ((e.KeyModifiers & VirtualKeyModifiers.Control) == 0)
        {
            return;
        }
        int delta = e.GetCurrentPoint(ItemsCanvas).Properties.MouseWheelDelta;
        ApplyTileSize(_tile + Math.Sign(delta) * 20, raise: true);
        e.Handled = true;
    }

    private void SetHover(int index)
    {
        if (index == _hover)
        {
            return;
        }
        _hover = index;
        RefreshCardStates();
    }

    // ------------------------------------------------------------------ rubber band + edge auto-scroll

    private void UpdateRubberBand(Point current)
    {
        double x1 = Math.Clamp(Math.Min(_pressPoint.X, current.X), 0, ItemsCanvas.Width);
        double y1 = Math.Clamp(Math.Min(_pressPoint.Y, current.Y), 0, ItemsCanvas.Height);
        double x2 = Math.Clamp(Math.Max(_pressPoint.X, current.X), 0, ItemsCanvas.Width);
        double y2 = Math.Clamp(Math.Max(_pressPoint.Y, current.Y), 0, ItemsCanvas.Height);
        Canvas.SetLeft(RubberBand, x1);
        Canvas.SetTop(RubberBand, y1);
        RubberBand.Width = x2 - x1;
        RubberBand.Height = y2 - y1;

        var next = _rubberBase is null ? new HashSet<int>() : new HashSet<int>(_rubberBase);
        for (int r = FirstRowAtOrBelow(y1); r < _rows.Count && _rows[r].Top <= y2; r++)
        {
            LayoutRow row = _rows[r];
            if (row.IsHeader)
            {
                continue;
            }
            for (int c = 0; c < row.Count; c++)
            {
                int entry = row.FirstEntry + c;
                Rect card = CardRect(entry);
                bool overlaps = card.X < x2 && card.X + card.Width > x1 && card.Y < y2 && card.Y + card.Height > y1;
                if (overlaps)
                {
                    next.Add(entry);
                }
            }
        }
        if (!next.SetEquals(_selected))
        {
            _selected.Clear();
            _selected.UnionWith(next);
            OnSelectionMutated();
        }
    }

    private void HookAutoScroll()
    {
        if (_autoScrollHooked)
        {
            return;
        }
        _autoScrollHooked = true;
        _autoScrollLastTick = TimeSpan.Zero;
        CompositionTarget.Rendering += OnAutoScrollRendering;
    }

    private void UnhookAutoScroll()
    {
        if (!_autoScrollHooked)
        {
            return;
        }
        _autoScrollHooked = false;
        CompositionTarget.Rendering -= OnAutoScrollRendering;
    }

    private void OnAutoScrollRendering(object? sender, object e)
    {
        if (!_rubberActive)
        {
            UnhookAutoScroll();
            return;
        }
        TimeSpan now = e is RenderingEventArgs r ? r.RenderingTime : TimeSpan.Zero;
        double dt = _autoScrollLastTick == TimeSpan.Zero ? 1.0 / 60 : Math.Clamp((now - _autoScrollLastTick).TotalSeconds, 0, 0.1);
        _autoScrollLastTick = now;
        double y = _lastViewportPoint.Y;
        double viewport = Scroller.ViewportHeight;
        double speed = 0;  // DIPs per second, smooth ramp with the depth past the edge
        if (y < AutoScrollEdge)
        {
            speed = -Math.Pow(Math.Min(AutoScrollEdge * 3, AutoScrollEdge - y) / AutoScrollEdge, 1.6) * 900;
        }
        else if (y > viewport - AutoScrollEdge)
        {
            speed = Math.Pow(Math.Min(AutoScrollEdge * 3, y - (viewport - AutoScrollEdge)) / AutoScrollEdge, 1.6) * 900;
        }
        if (speed == 0)
        {
            return;
        }
        double offset = Scroller.VerticalOffset;
        double target = Math.Clamp(offset + speed * dt, 0, Math.Max(0, ItemsCanvas.Height - viewport));
        if (Math.Abs(target - offset) < 0.1)
        {
            return;
        }
        Scroller.ChangeView(null, target, null, disableAnimation: true);
        UpdateRubberBand(new Point(_lastViewportPoint.X, _lastViewportPoint.Y + target));
    }

    // ------------------------------------------------------------------ drag out (to the folder tree / Explorer)

    private async Task StartDragSafeAsync(PointerPoint point)
    {
        try
        {
            await ItemsCanvas.StartDragAsync(point);
        }
        catch (Exception ex) when (ex is ArgumentException or InvalidOperationException or System.Runtime.InteropServices.COMException)
        {
            GalleryDragContext.End();
        }
    }

    private void OnCanvasDragStarting(UIElement sender, DragStartingEventArgs args)
    {
        if (SelectedEntries.Count > 0 && Imaging.ArchiveBook.For(SelectedEntries[0].PrimaryPath) != null) { args.Cancel = true; return; }
        IReadOnlyList<GalleryEntry> entries = SelectedEntries;
        if (entries.Count == 0)
        {
            args.Cancel = true;
            return;
        }
        var groups = entries.Select(e => (IReadOnlyList<string>)e.Files.ToArray()).ToArray();
        GalleryDragContext.Begin(groups);
        var operations = _personal ? DataPackageOperation.Copy : DataPackageOperation.Copy | DataPackageOperation.Move;
        args.AllowedOperations = operations;
        args.Data.RequestedOperation = operations;
        args.Data.SetData(GalleryDragContext.FormatId, "1");
        args.DragUI.SetContentFromDataPackage();
        IReadOnlyList<string> files = GalleryDragContext.Paths;
        var dispatcher = DispatcherQueue;
        // Real files for Explorer & co., produced only when a target asks for them.
        args.Data.SetDataProvider(StandardDataFormats.StorageItems, async request =>
        {
            DataProviderDeferral deferral = request.GetDeferral();
            try
            {
                // Publish the complete selection once. Missing items must never silently
                // truncate a drag or separate a RAW file from its JPEG companion.
                var items = new List<IStorageItem>(files.Count);
                foreach (string[] batch in files.Chunk(16))
                {
                    StorageFile[] resolved = await Task.WhenAll(batch.Select(
                        path => StorageFile.GetFileFromPathAsync(path).AsTask()));
                    items.AddRange(resolved);
                }
                request.SetData(items);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or
                                       InvalidOperationException or OperationCanceledException or System.Runtime.InteropServices.COMException)
            {
                dispatcher.TryEnqueue(() => DragFailed?.Invoke(this,
                    $"无法拖出全部 {files.Count} 个文件，请检查原文件或使用“复制到…”重试。"));
            }
            finally
            {
                deferral.Complete();
            }
        });
    }

    // ------------------------------------------------------------------ selection

    private void SelectOnly(int index)
    {
        _selected.Clear();
        if (index >= 0)
        {
            _selected.Add(index);
        }
        _anchor = _focus = index;
        OnSelectionMutated();
    }

    private void Toggle(int index)
    {
        if (index < 0)
        {
            return;
        }
        if (!_selected.Remove(index))
        {
            _selected.Add(index);
        }
        OnSelectionMutated();
    }

    private void SelectRange(int from, int to, bool additive)
    {
        if (!additive)
        {
            _selected.Clear();
        }
        int a = from >= 0 && from < _visiblePos.Length ? _visiblePos[from] : -1;
        int b = to >= 0 && to < _visiblePos.Length ? _visiblePos[to] : -1;
        if (a < 0 || b < 0)
        {
            if (to >= 0)
            {
                _selected.Add(to);
            }
        }
        else
        {
            for (int i = Math.Min(a, b); i <= Math.Max(a, b); i++)
            {
                _selected.Add(_visibleOrder[i]);
            }
        }
        OnSelectionMutated();
    }

    private void SelectAllVisible()
    {
        _selected.Clear();
        _selected.UnionWith(_visibleOrder);
        OnSelectionMutated();
    }

    private void SelectGroup(GalleryGroup group, bool additive)
    {
        if (!additive)
        {
            _selected.Clear();
        }
        for (int i = 0; i < group.Count; i++)
        {
            _selected.Add(group.FirstEntry + i);
        }
        OnSelectionMutated();
    }

    private void OnSelectionMutated()
    {
        RefreshCardStates();
        UpdateStatusTexts();
        SelectionChanged?.Invoke(this, EventArgs.Empty);
    }

    private void MoveFocus(int target, bool ctrl, bool shift)
    {
        if (target < 0)
        {
            return;
        }
        _focus = target;
        if (shift)
        {
            SelectRange(_anchor >= 0 ? _anchor : target, target, additive: ctrl);
        }
        else if (!ctrl)
        {
            SelectOnly(target);
        }
        ScrollIntoView(target, center: false);
        RefreshCardStates();
    }

    private int VisibleStep(int delta)
    {
        if (_visibleOrder.Count == 0)
        {
            return -1;
        }
        int pos = _focus >= 0 && _focus < _visiblePos.Length ? _visiblePos[_focus] : -1;
        if (pos < 0)
        {
            return _visibleOrder[0];
        }
        return _visibleOrder[Math.Clamp(pos + delta, 0, _visibleOrder.Count - 1)];
    }

    private int VerticalStep(int direction, int rows)
    {
        if (_visibleOrder.Count == 0)
        {
            return -1;
        }
        if (_focus < 0 || _focus >= _entryRow.Length || _entryRow[_focus] < 0)
        {
            return _visibleOrder[0];
        }
        int row = _entryRow[_focus];
        int col = _entryCol[_focus];
        int target = row;
        int moved = 0;
        for (int r = row + direction; r >= 0 && r < _rows.Count && moved < rows; r += direction)
        {
            if (!_rows[r].IsHeader && _rows[r].Count > 0)
            {
                target = r;
                moved++;
            }
        }
        if (target == row)
        {
            return direction < 0 ? _visibleOrder[0] : _visibleOrder[^1];
        }
        LayoutRow t = _rows[target];
        return t.FirstEntry + Math.Min(col, t.Count - 1);
    }

    private int RowsPerPage() => Math.Max(1, (int)(Scroller.ViewportHeight / (CardHeight + Gap)));

    // ------------------------------------------------------------------ groups

    private void SetGroupCollapsed(GalleryGroup group, bool collapsed)
    {
        if (group.Collapsed == collapsed)
        {
            return;
        }
        double current = GetGroupOpenProgress(group);
        group.Collapsed = collapsed;
        if (collapsed)
        {
            // Hidden cards leave the selection (Ctrl+A / ranges only act on what is visible).
            int before = _selected.Count;
            _selected.RemoveWhere(i => i >= group.FirstEntry && i < group.FirstEntry + group.Count);
            if (_focus >= group.FirstEntry && _focus < group.FirstEntry + group.Count)
            {
                _focus = -1;
            }
            if (before != _selected.Count)
            {
                OnSelectionMutated();
            }
        }
        _groupAnims[group.GroupIndex] = new GroupAnimState
        {
            From = current,
            To = collapsed ? 0.0 : 1.0,
            Progress = current,
            StartSec = _groupAnimClock.Elapsed.TotalSeconds,
        };
        HookGroupAnimation();
        Relayout(keepAnchor: false);
        GroupCollapsedChanged?.Invoke(this, (group.Key, collapsed));
    }

    private void HookGroupAnimation()
    {
        if (_groupAnimHooked)
        {
            return;
        }
        _groupAnimHooked = true;
        CompositionTarget.Rendering += OnGroupAnimTick;
    }

    private void StopGroupAnimations()
    {
        _groupAnims.Clear();
        if (_groupAnimHooked)
        {
            _groupAnimHooked = false;
            CompositionTarget.Rendering -= OnGroupAnimTick;
        }
    }

    private void OnGroupAnimTick(object? sender, object e)
    {
        if (_groupAnims.Count == 0)
        {
            StopGroupAnimations();
            return;
        }
        double now = _groupAnimClock.Elapsed.TotalSeconds;
        List<int>? done = null;
        foreach ((int groupIdx, GroupAnimState st) in _groupAnims)
        {
            double t = Math.Clamp((now - st.StartSec) / GroupAnimDurationSec, 0.0, 1.0);
            double eased = 1.0 - Math.Pow(1.0 - t, 3);
            st.Progress = st.From + (st.To - st.From) * eased;
            if (t >= 1.0)
            {
                st.Progress = st.To;
                (done ??= new List<int>()).Add(groupIdx);
            }
        }
        if (done is not null)
        {
            foreach (int g in done)
            {
                _groupAnims.Remove(g);
            }
        }
        Relayout(keepAnchor: false);
        if (_groupAnims.Count == 0)
        {
            StopGroupAnimations();
        }
    }

    private void EnsureGroupExpanded(int index)
    {
        if (index < 0 || index >= _snapshot.Entries.Count || _snapshot.Groups.Count == 0)
        {
            return;
        }
        int g = _snapshot.Entries[index].GroupIndex;
        if (g < 0)
        {
            return;
        }
        GalleryGroup group = _snapshot.Groups[GroupPosition(g)];
        if (group.Collapsed)
        {
            SetGroupCollapsed(group, false);
        }
    }

    // ------------------------------------------------------------------ status texts

    private void UpdateStatusTexts()
    {
        IReadOnlyList<GalleryEntry> entries = _snapshot.Entries;
        int files = _personal ? entries.Count : entries.Sum(e => e.IsPair ? 2 : 1);
        CountText.Text = files != entries.Count
            ? string.Create(CultureInfo.InvariantCulture, $"共 {entries.Count} 张（{files} 个文件）")
            : string.Create(CultureInfo.InvariantCulture, $"共 {entries.Count} 张");
        if (_selected.Count == 0)
        {
            SelectionText.Text = string.Empty;
            SelectionActions.Visibility = Visibility.Collapsed;
            return;
        }
        ulong bytes = 0;
        foreach (int i in _selected)
        {
            if (i < entries.Count)
            {
                bytes += entries[i].TotalSize;
            }
        }
        string text = _personal ? $"已选 {_selected.Count} 项" :
            string.Create(CultureInfo.InvariantCulture, $"已选 {_selected.Count} 项 ({FormatBytes(bytes)})");
        SelectionText.Text = text;
        SelectionActionsText.Text = string.Create(CultureInfo.InvariantCulture, $"已选 {_selected.Count} 项");
        SelectionActions.Visibility = Visibility.Visible;
    }

    internal static string FormatBytes(ulong bytes)
    {
        string[] units = { "B", "KB", "MB", "GB", "TB" };
        double value = bytes;
        int unit = 0;
        while (value >= 1024 && unit < units.Length - 1)
        {
            value /= 1024;
            unit++;
        }
        return unit == 0
            ? string.Create(CultureInfo.InvariantCulture, $"{bytes} B")
            : string.Create(CultureInfo.InvariantCulture, $"{value:0.##} {units[unit]}");
    }

    protected override void OnGotFocus(RoutedEventArgs e)
    {
        base.OnGotFocus(e);
        RefreshCardStates();
    }

    protected override void OnLostFocus(RoutedEventArgs e)
    {
        base.OnLostFocus(e);
        RefreshCardStates();
    }

    // ------------------------------------------------------------------ card / header visuals

    /// <summary>Recyclable card built from CardTemplate (see the XAML for the child order).</summary>
    private sealed class GalleryCard
    {
        private readonly Border _hover;
        private readonly FrameworkElement _selection;
        private readonly Grid _tile;
        private readonly FontIcon _placeholder;
        private readonly Image _picture;
        private readonly Border _badge;
        private readonly Brush _normalFill;
        private readonly Brush _normalInk;
        private readonly TextBlock _badgeText;
        private readonly Border _check;
        private readonly Border _checkFill;
        private readonly TextBlock _name;

        public GalleryCard(Grid root)
        {
            Root = root;
            root.IsHitTestVisible = false;  // input is resolved from the layout
            _hover = (Border)root.Children[0];
            _selection = (FrameworkElement)root.Children[1];
            _tile = (Grid)root.Children[2];
            _placeholder = (FontIcon)_tile.Children[0];
            _picture = (Image)_tile.Children[1];
            _badge = (Border)_tile.Children[2];
            _badgeText = (TextBlock)_badge.Child;
            _normalFill = _badge.Background;
            _normalInk = _badgeText.Foreground;
            _check = (Border)_tile.Children[3];
            _checkFill = (Border)_check.Child;
            _name = (TextBlock)root.Children[3];
        }

        public Grid Root { get; }

        public void ApplySize(double tile, double pad, double nameHeight)
        {
            Root.Width = tile + pad * 2;
            Root.Height = tile + pad * 2 + nameHeight;
            _tile.Margin = new Thickness(pad);
            _tile.Width = tile;
            _tile.Height = tile;
            _picture.MaxWidth = tile;
            _picture.MaxHeight = tile;
            _name.MaxWidth = tile + pad;
        }

        public void Bind(GalleryEntry entry, WriteableBitmap? bitmap, bool failed)
        {
            Root.Visibility = Visibility.Visible;
            if (ProjectBadge.For(entry.PrimaryPath) is { } badge)
            {
                badge.Apply(_badge);
            }
            else
            {
                if (_badge.Tag is ProjectBadge)
                {
                    _badge.Tag = null;
                    _badge.Background = _normalFill;
                    _badgeText.Foreground = _normalInk;
                }
                _badgeText.Text = entry.Badge;
            }
            _name.Text = entry.Name;
            ToolTipService.SetToolTip(Root, null);
            SetBitmap(bitmap, failed);
        }

        public void SetCut(bool cut) => _picture.Opacity = cut ? 0.45 : 1;

        public void SetBitmap(WriteableBitmap? bitmap, bool failed)
        {
            _picture.Source = bitmap;
            _placeholder.Visibility = bitmap is null ? Visibility.Visible : Visibility.Collapsed;
            _placeholder.Glyph = failed ? "\uE783" : "\uEB9F";
        }

        public void SetState(bool selected, bool hover, bool showCheck, bool focused)
        {
            _selection.Opacity = selected ? 1.0 : 0.0;
            _hover.Opacity = !selected && (hover || focused) ? 1.0 : 0.0;
            _check.Opacity = showCheck || selected ? 1.0 : 0.0;
            _checkFill.Opacity = selected ? 1.0 : 0.0;
        }

        public void Recycle()
        {
            _picture.Source = null;  // lets the LRU free the bitmap
            Root.Opacity = 1.0;
            Root.Clip = null;
            Root.Visibility = Visibility.Collapsed;
        }
    }

    /// <summary>Recyclable group header built from HeaderTemplate.</summary>
    private sealed class GroupHeaderView
    {
        private readonly FontIcon _chevron;
        private readonly TextBlock _title;

        public GroupHeaderView(Grid root)
        {
            Root = root;
            root.IsHitTestVisible = false;
            var row = (Grid)root.Children[1];
            _chevron = (FontIcon)row.Children[0];
            _title = (TextBlock)row.Children[1];
        }

        public Grid Root { get; }

        public void Bind(GalleryGroup group)
        {
            Root.Visibility = Visibility.Visible;
            _chevron.Rotation = group.Collapsed ? 0f : 90f;
            _title.Text = string.Create(CultureInfo.InvariantCulture, $"{group.Key} ({group.Count})");
        }

        public void Recycle() => Root.Visibility = Visibility.Collapsed;
    }
}
