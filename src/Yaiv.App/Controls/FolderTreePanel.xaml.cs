// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Numerics;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Windows.System;
using Yaiv.App.Interop;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;
using DispatcherQueuePriority = Microsoft.UI.Dispatching.DispatcherQueuePriority;

namespace Yaiv.App.Controls;

/// <summary>One row of the flattened folder tree (drive or folder).</summary>
public sealed partial class FolderRow : INotifyPropertyChanged
{
    private bool _expanded;
    private bool _canExpand = true;

    internal FolderRow(string path, string name, int depth, bool isDrive)
    {
        Path = path;
        Name = name;
        Depth = depth;
        IsDrive = isDrive;
    }

    public event PropertyChangedEventHandler? PropertyChanged;

    public string Path { get; }

    public string Name { get; }

    public int Depth { get; }

    public bool IsDrive { get; }

    public Thickness IndentMargin => new(Depth * 14, 0, 0, 0);

    public string IconGlyph => IsDrive ? "\uEDA2" : "\uE8B7";

    internal bool ChildrenLoaded { get; set; }

    internal bool Loading { get; set; }

    internal bool AnimateReveal { get; set; }

    public bool IsExpanded
    {
        get => _expanded;
        internal set
        {
            if (_expanded != value)
            {
                _expanded = value;
                Raise(nameof(ChevronRotation));
            }
        }
    }

    /// <summary>Unknown until listed: a chevron is shown, and hidden once a folder turns out empty.</summary>
    public bool CanExpand
    {
        get => _canExpand;
        internal set
        {
            if (_canExpand != value)
            {
                _canExpand = value;
                Raise();
                Raise(nameof(ChevronOpacity));
            }
        }
    }

    /// <summary>Smoothly rotates 0 deg (collapsed) -> 90 deg (expanded) via RotationTransition.</summary>
    public float ChevronRotation => _expanded ? 90f : 0f;

    public double ChevronOpacity => _canExpand ? 0.85 : 0.0;

    private void Raise([CallerMemberName] string? name = null) =>
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}

/// <summary>
/// Phase 4 (decision Q11): left folder-only tree panel.
/// Features: circular-icon morph animation with GPU frosted glass, 3-second auto-collapse
/// after pointer leaves, deterministic expand/collapse transitions, and browser-style
/// middle-mouse autoscroll (both click-toggle and hold-and-drag modes).
/// </summary>
public sealed partial class FolderTreePanel : UserControl
{
    private static readonly TimeSpan AutoCollapseDelay = TimeSpan.FromSeconds(3);
    private const double AutoScrollDeadzone = 10.0;
    private const double AutoScrollDragThreshold = 6.0;
    private const double AutoScrollHoldMs = 260.0;
    private const int VkLButton = 0x01;
    private const int VkRButton = 0x02;
    private const int VkMButton = 0x04;
    private const int VkXButton1 = 0x05;
    private const int VkXButton2 = 0x06;

    [StructLayout(LayoutKind.Sequential)]
    private struct NativePoint
    {
        public int X;
        public int Y;
    }

    [DllImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetCursorPos(out NativePoint lpPoint);

    [DllImport("user32.dll")]
    private static extern short GetAsyncKeyState(int vKey);

    private static bool IsMouseButtonDown(int vk) => (GetAsyncKeyState(vk) & 0x8000) != 0;

    private readonly ObservableCollection<FolderRow> _rows = new();
    private readonly PanelMorphController _morph;
    private readonly DispatcherQueueTimer _autoHideTimer;
    private bool _drivesLoaded;
    private Task? _drivesTask;
    private bool _updatingSortMenu;
    private bool _pointerInside;
    private bool _sortFlyoutOpen;

    // Browser-style middle-mouse autoscroll state (supports both click-toggle and hold-drag).
    private ScrollViewer? _scrollViewer;
    private bool _autoScrollActive;
    private bool _autoScrollMiddleHeld;
    private bool _autoScrollDragged;
    private DateTime _autoScrollStartedUtc;
    private NativePoint _autoScrollAnchorScreen;
    private double _autoScrollRasterScale = 1.0;
    private double _autoScrollTargetOffset;
    private bool _autoScrollLoopHooked;
    private TimeSpan _autoScrollLastTick;

    public FolderTreePanel()
    {
        InitializeComponent();
        FolderList.ItemsSource = _rows;
        FolderList.ContainerContentChanging += OnContainerContentChanging;

        _morph = new PanelMorphController(PanelRoot, MorphBackdrop, ContentSurface, anchorRight: false,
                                          () => VisualChanged?.Invoke(this, EventArgs.Empty));

        _autoHideTimer = DispatcherQueue.CreateTimer();
        _autoHideTimer.Interval = AutoCollapseDelay;
        _autoHideTimer.IsRepeating = false;
        _autoHideTimer.Tick += (_, _) =>
        {
            if (IsOpen && !_pointerInside && !_sortFlyoutOpen && !_autoScrollActive)
            {
                CloseRequested?.Invoke(this, EventArgs.Empty);
            }
        };

        PanelRoot.PointerEntered += (_, _) =>
        {
            _pointerInside = true;
            _autoHideTimer.Stop();
        };
        PanelRoot.PointerExited += (_, _) =>
        {
            _pointerInside = false;
            if (IsOpen && !_sortFlyoutOpen && !_autoScrollActive)
            {
                RestartAutoHideTimer();
            }
        };

        SortFlyout.Opened += (_, _) =>
        {
            _sortFlyoutOpen = true;
            _autoHideTimer.Stop();
        };
        SortFlyout.Closed += (_, _) =>
        {
            _sortFlyoutOpen = false;
            if (IsOpen && !_pointerInside && !_autoScrollActive)
            {
                RestartAutoHideTimer();
            }
        };

        // Middle-mouse autoscroll: intercept middle press even over ListViewItems.
        // Do NOT stop on PointerCaptureLost: WinUI fires PointerCaptureLost automatically when
        // the middle button is released, which would otherwise cancel click-toggle mode.
        FolderList.AddHandler(PointerPressedEvent, new PointerEventHandler(OnListPointerPressed), handledEventsToo: true);
        AutoScrollLayer.PointerPressed += OnAutoScrollOverlayPressed;
        AutoScrollLayer.PointerReleased += OnAutoScrollOverlayReleased;
        AutoScrollLayer.PointerWheelChanged += (_, e) =>
        {
            if (_autoScrollActive && !_autoScrollMiddleHeld)
            {
                StopAutoScroll();
                e.Handled = true;
            }
        };
        PreviewKeyDown += OnPanelPreviewKeyDown;

        Unloaded += (_, _) =>
        {
            _autoHideTimer.Stop();
            StopAutoScroll();
        };
        PanelRoot.IsHitTestVisible = false;
    }

    /// <summary>A folder was clicked: open it.</summary>
    internal event EventHandler<string>? FolderInvoked;

    internal event EventHandler? CloseRequested;

    internal event EventHandler<(SortKey Key, bool Descending)>? SortChanged;

    internal event EventHandler? VisualChanged;

    internal bool IsOpen => _morph.IsOpen;

    internal bool IsVisuallyActive => _morph.IsVisuallyActive;

    internal bool IsAutoScrolling => _autoScrollActive;

    internal bool IsAutoScrollLatched => _autoScrollActive && !_autoScrollMiddleHeld;

    internal bool UseGpuBackdrop
    {
        get => _morph.UseGpuBackdrop;
        set => _morph.UseGpuBackdrop = value;
    }

    internal double FallbackOpacity
    {
        get => _morph.FallbackOpacity;
        set => _morph.FallbackOpacity = value;
    }

    internal double FallbackBrightness
    {
        get => _morph.FallbackBrightness;
        set => _morph.FallbackBrightness = value;
    }

    internal bool TryGetFrostedPanelIn(UIElement target, float scaleX, float scaleY, out NativeFrostedPanel panel) =>
        _morph.TryGetFrostedPanelIn(target, scaleX, scaleY, out panel);

    internal void SetOpen(bool open)
    {
        if (!open)
        {
            StopAutoScroll();
            _autoHideTimer.Stop();
            _pointerInside = false;
        }
        _morph.SetOpen(open);
        if (open)
        {
            _ = EnsureDrivesAsync();
            if (!_pointerInside && !_sortFlyoutOpen)
            {
                RestartAutoHideTimer();
            }
        }
    }

    internal void SetSortState(SortKey key, bool descending)
    {
        _updatingSortMenu = true;
        SortByName.IsChecked = key == SortKey.NaturalName;
        SortByTime.IsChecked = key == SortKey.ModifiedTime;
        SortBySize.IsChecked = key == SortKey.FileSize;
        SortAscending.IsChecked = !descending;
        SortDescending.IsChecked = descending;
        _updatingSortMenu = false;
    }

    /// <summary>Expands the drive / folder chain down to <paramref name="directory"/>, selects it and scrolls to it.</summary>
    internal async Task RevealAsync(string? directory)
    {
        if (string.IsNullOrEmpty(directory))
        {
            await EnsureDrivesAsync();
            return;
        }
        string full;
        try
        {
            full = Path.TrimEndingDirectorySeparator(Path.GetFullPath(directory));
        }
        catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return;
        }
        await EnsureDrivesAsync();
        string? root = Path.GetPathRoot(full);
        if (string.IsNullOrEmpty(root))
        {
            return;
        }
        FolderRow? row = FindRow(root, depth: 0);
        if (row is null)
        {
            row = new FolderRow(root, root.TrimEnd('\\'), 0, isDrive: true);
            _rows.Add(row);
        }
        string relative = full.Length > root.Length ? full[root.Length..] : string.Empty;
        foreach (string part in relative.Split(Path.DirectorySeparatorChar, StringSplitOptions.RemoveEmptyEntries))
        {
            await ExpandAsync(row, expand: true, animate: false);
            FolderRow? child = FindChild(row, part);
            if (child is null)
            {
                break;
            }
            row = child;
        }
        FolderList.SelectedItem = row;
        FolderList.ScrollIntoView(row, ScrollIntoViewAlignment.Default);
    }

    private void RestartAutoHideTimer()
    {
        _autoHideTimer.Stop();
        _autoHideTimer.Start();
    }

    // ------------------------------------------------------------------ deterministic expand reveal

    private void OnContainerContentChanging(ListViewBase sender, ContainerContentChangingEventArgs args)
    {
        if (args.InRecycleQueue || args.Item is not FolderRow row || args.ItemContainer is not FrameworkElement el)
        {
            return;
        }
        if (!row.AnimateReveal)
        {
            el.Opacity = 1.0;
            el.Translation = Vector3.Zero;
            return;
        }
        row.AnimateReveal = false;
        // Deterministic, smooth 160ms fade-in + 6px vertical glide for newly expanded child rows.
        el.OpacityTransition = null;
        el.TranslationTransition = null;
        el.Opacity = 0.0;
        el.Translation = new Vector3(0, -6f, 0);
        DispatcherQueue.TryEnqueue(DispatcherQueuePriority.Normal, () =>
        {
            el.OpacityTransition = new ScalarTransition { Duration = TimeSpan.FromMilliseconds(160) };
            el.TranslationTransition = new Vector3Transition { Duration = TimeSpan.FromMilliseconds(180) };
            el.Opacity = 1.0;
            el.Translation = Vector3.Zero;
        });
    }

    // ------------------------------------------------------------------ middle-mouse browser autoscroll

    private void OnPanelPreviewKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (_autoScrollActive && e.Key == VirtualKey.Escape)
        {
            StopAutoScroll();
            e.Handled = true;
        }
    }

    private void OnListPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        PointerPoint pt = e.GetCurrentPoint(ContentSurface);
        if (_autoScrollActive)
        {
            StopAutoScroll();
            e.Handled = true;
            return;
        }
        if (!pt.Properties.IsMiddleButtonPressed)
        {
            return;
        }
        _scrollViewer ??= FindScrollViewer(FolderList);
        if (_scrollViewer is null || _scrollViewer.ScrollableHeight <= 1.0)
        {
            return;
        }
        StartAutoScroll(pt.Position, e.Pointer);
        e.Handled = true;
    }

    private void StartAutoScroll(Point anchor, Pointer pointer)
    {
        _autoScrollActive = true;
        _autoScrollMiddleHeld = true;
        _autoScrollDragged = false;
        _autoScrollStartedUtc = DateTime.UtcNow;
        _autoScrollRasterScale = Math.Max(0.5, XamlRoot?.RasterizationScale ?? 1.0);
        if (!GetCursorPos(out _autoScrollAnchorScreen))
        {
            _autoScrollAnchorScreen = new NativePoint
            {
                X = (int)Math.Round(anchor.X * _autoScrollRasterScale),
                Y = (int)Math.Round(anchor.Y * _autoScrollRasterScale),
            };
        }
        _autoScrollTargetOffset = _scrollViewer?.VerticalOffset ?? 0.0;
        _autoHideTimer.Stop();

        Canvas.SetLeft(AutoScrollBadge, Math.Clamp(anchor.X - 14.0, 4.0, Math.Max(4.0, ContentSurface.ActualWidth - 32.0)));
        Canvas.SetTop(AutoScrollBadge, Math.Clamp(anchor.Y - 14.0, 4.0, Math.Max(4.0, ContentSurface.ActualHeight - 32.0)));
        AutoScrollLayer.Visibility = Visibility.Visible;
        AutoScrollLayer.CapturePointer(pointer);

        if (!_autoScrollLoopHooked)
        {
            _autoScrollLoopHooked = true;
            _autoScrollLastTick = TimeSpan.Zero;
            CompositionTarget.Rendering += OnAutoScrollRendering;
        }
    }

    internal void StopAutoScroll()
    {
        if (!_autoScrollActive && !_autoScrollLoopHooked)
        {
            return;
        }
        _autoScrollActive = false;
        _autoScrollMiddleHeld = false;
        _autoScrollDragged = false;
        AutoScrollLayer.ReleasePointerCaptures();
        AutoScrollLayer.Visibility = Visibility.Collapsed;
        if (_autoScrollLoopHooked)
        {
            _autoScrollLoopHooked = false;
            CompositionTarget.Rendering -= OnAutoScrollRendering;
        }
        if (IsOpen && !_pointerInside && !_sortFlyoutOpen)
        {
            RestartAutoHideTimer();
        }
    }

    private void HandleMiddleButtonReleased()
    {
        if (!_autoScrollActive || !_autoScrollMiddleHeld)
        {
            return;
        }
        _autoScrollMiddleHeld = false;
        AutoScrollLayer.ReleasePointerCaptures();
        double heldMs = (DateTime.UtcNow - _autoScrollStartedUtc).TotalMilliseconds;
        // Hold-and-drag mode: stop on release. Quick middle-click: stay latched until next click / Esc.
        if (_autoScrollDragged || heldMs >= AutoScrollHoldMs)
        {
            StopAutoScroll();
        }
    }

    private void OnAutoScrollOverlayPressed(object sender, PointerRoutedEventArgs e)
    {
        // In click-toggle mode, any mouse click cleanly exits autoscroll.
        if (_autoScrollActive && !_autoScrollMiddleHeld)
        {
            StopAutoScroll();
            e.Handled = true;
        }
    }

    private void OnAutoScrollOverlayReleased(object sender, PointerRoutedEventArgs e)
    {
        if (!_autoScrollActive || !_autoScrollMiddleHeld)
        {
            return;
        }
        PointerPointProperties props = e.GetCurrentPoint(ContentSurface).Properties;
        if (props.PointerUpdateKind == PointerUpdateKind.MiddleButtonReleased || !props.IsMiddleButtonPressed)
        {
            HandleMiddleButtonReleased();
            e.Handled = true;
        }
    }

    private void OnAutoScrollRendering(object? sender, object e)
    {
        if (!_autoScrollActive || _scrollViewer is null)
        {
            StopAutoScroll();
            return;
        }

        TimeSpan now = e is RenderingEventArgs args ? args.RenderingTime : TimeSpan.Zero;
        double dt = _autoScrollLastTick == TimeSpan.Zero ? 1.0 / 60.0 : (now - _autoScrollLastTick).TotalSeconds;
        _autoScrollLastTick = now;
        dt = Math.Clamp(dt, 0.001, 0.05);

        if (!GetCursorPos(out NativePoint cursor))
        {
            return;
        }
        double dy = (cursor.Y - _autoScrollAnchorScreen.Y) / _autoScrollRasterScale;

        if (_autoScrollMiddleHeld)
        {
            if (Math.Abs(dy) > AutoScrollDragThreshold)
            {
                _autoScrollDragged = true;
            }
            // Fallback in case middle button was released outside the window without delivering PointerReleased.
            if (!IsMouseButtonDown(VkMButton))
            {
                HandleMiddleButtonReleased();
                if (!_autoScrollActive)
                {
                    return;
                }
            }
        }
        else
        {
            // Click-toggle (latched) mode: pressing any mouse button anywhere immediately exits autoscroll.
            if (IsMouseButtonDown(VkLButton) || IsMouseButtonDown(VkRButton) || IsMouseButtonDown(VkMButton) ||
                IsMouseButtonDown(VkXButton1) || IsMouseButtonDown(VkXButton2))
            {
                StopAutoScroll();
                return;
            }
        }

        double absDy = Math.Abs(dy);
        if (absDy <= AutoScrollDeadzone)
        {
            return;
        }
        double effective = absDy - AutoScrollDeadzone;
        // Responsive browser-like quadratic curve: fine control near anchor, flies through huge trees far away.
        double speedPxPerSec = Math.Min(28000.0, effective * 7.5 + effective * effective * 0.085);
        double delta = Math.Sign(dy) * speedPxPerSec * dt;
        double maxOffset = _scrollViewer.ScrollableHeight;
        double next = Math.Clamp(_autoScrollTargetOffset + delta, 0.0, maxOffset);
        if (Math.Abs(next - _autoScrollTargetOffset) > 0.01)
        {
            _autoScrollTargetOffset = next;
            _scrollViewer.ChangeView(null, _autoScrollTargetOffset, null, disableAnimation: true);
        }
    }

    private static ScrollViewer? FindScrollViewer(DependencyObject root)
    {
        int count = VisualTreeHelper.GetChildrenCount(root);
        for (int i = 0; i < count; i++)
        {
            DependencyObject child = VisualTreeHelper.GetChild(root, i);
            if (child is ScrollViewer sv)
            {
                return sv;
            }
            ScrollViewer? nested = FindScrollViewer(child);
            if (nested is not null)
            {
                return nested;
            }
        }
        return null;
    }

    // ------------------------------------------------------------------ events

    private void CloseButton_Click(object sender, RoutedEventArgs e) => CloseRequested?.Invoke(this, EventArgs.Empty);

    private void FolderList_ItemClick(object sender, ItemClickEventArgs e)
    {
        if (_autoScrollActive || e.ClickedItem is not FolderRow row)
        {
            return;
        }
        FolderInvoked?.Invoke(this, row.Path);
        if (!row.IsExpanded)
        {
            _ = ExpandAsync(row, expand: true, animate: true);
        }
    }

    private void Chevron_Click(object sender, RoutedEventArgs e)
    {
        if (_autoScrollActive)
        {
            return;
        }
        if (sender is FrameworkElement { DataContext: FolderRow row })
        {
            _ = ExpandAsync(row, expand: !row.IsExpanded, animate: true);
        }
    }

    private void SortItem_Click(object sender, RoutedEventArgs e)
    {
        if (_updatingSortMenu)
        {
            return;
        }
        SortKey key = SortByTime.IsChecked ? SortKey.ModifiedTime
            : SortBySize.IsChecked ? SortKey.FileSize
            : SortKey.NaturalName;
        SortChanged?.Invoke(this, (key, SortDescending.IsChecked));
    }

    // ------------------------------------------------------------------ data

    private Task EnsureDrivesAsync()
    {
        if (_drivesLoaded)
        {
            return Task.CompletedTask;
        }
        return _drivesTask ??= LoadDrivesAsync();
    }

    private async Task LoadDrivesAsync()
    {
        List<(string Root, string Label)> drives = await Task.Run(() =>
        {
            var list = new List<(string, string)>();
            foreach (DriveInfo drive in DriveInfo.GetDrives())
            {
                try
                {
                    if (!drive.IsReady)
                    {
                        continue;
                    }
                    string letter = drive.Name.TrimEnd('\\');
                    string label = drive.VolumeLabel;
                    if (string.IsNullOrWhiteSpace(label))
                    {
                        label = drive.DriveType switch
                        {
                            DriveType.Removable => "可移动磁盘",
                            DriveType.Network => "网络驱动器",
                            DriveType.CDRom => "光驱",
                            _ => "本地磁盘",
                        };
                    }
                    list.Add((drive.Name, $"{label} ({letter})"));
                }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                {
                }
            }
            return list;
        });
        foreach ((string root, string label) in drives)
        {
            if (FindRow(root, depth: 0) is null)
            {
                _rows.Add(new FolderRow(root, label, 0, isDrive: true));
            }
        }
        _drivesLoaded = true;
    }

    private async Task ExpandAsync(FolderRow row, bool expand, bool animate)
    {
        int at = _rows.IndexOf(row);
        if (at < 0)
        {
            return;
        }
        if (!expand)
        {
            if (!row.IsExpanded)
            {
                return;
            }
            row.IsExpanded = false;
            int end = at + 1;
            while (end < _rows.Count && _rows[end].Depth > row.Depth)
            {
                end++;
            }
            for (int i = end - 1; i > at; i--)
            {
                _rows.RemoveAt(i);
            }
            return;
        }
        if (row.IsExpanded || row.Loading)
        {
            return;
        }
        row.Loading = true;
        List<(string Path, string Name)> children = await Task.Run(() => ListSubfolders(row.Path));
        row.Loading = false;
        at = _rows.IndexOf(row);
        if (at < 0 || row.IsExpanded)
        {
            return;
        }
        row.ChildrenLoaded = true;
        row.CanExpand = children.Count > 0;
        row.IsExpanded = children.Count > 0;
        for (int i = 0; i < children.Count; i++)
        {
            var child = new FolderRow(children[i].Path, children[i].Name, row.Depth + 1, isDrive: false)
            {
                AnimateReveal = animate && i < 40,
            };
            _rows.Insert(at + 1 + i, child);
        }
    }

    private static List<(string Path, string Name)> ListSubfolders(string directory)
    {
        var result = new List<(string Path, string Name)>();
        try
        {
            var options = new EnumerationOptions
            {
                IgnoreInaccessible = true,
                RecurseSubdirectories = false,
                AttributesToSkip = FileAttributes.Hidden | FileAttributes.System,
                ReturnSpecialDirectories = false,
            };
            foreach (string sub in Directory.EnumerateDirectories(directory, "*", options))
            {
                result.Add((sub, Path.GetFileName(sub)));
                if (result.Count >= 20000)
                {
                    break;
                }
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or
                                       System.Security.SecurityException)
        {
            return result;
        }
        try
        {
            result.Sort((a, b) => NativeMethods.NaturalCompare(a.Name, b.Name));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            result.Sort((a, b) => string.Compare(a.Name, b.Name, StringComparison.CurrentCultureIgnoreCase));
        }
        return result;
    }

    private FolderRow? FindRow(string path, int depth)
    {
        foreach (FolderRow r in _rows)
        {
            if (r.Depth == depth && string.Equals(Path.TrimEndingDirectorySeparator(r.Path),
                                                  Path.TrimEndingDirectorySeparator(path),
                                                  StringComparison.OrdinalIgnoreCase))
            {
                return r;
            }
        }
        return null;
    }

    private FolderRow? FindChild(FolderRow parent, string name)
    {
        int at = _rows.IndexOf(parent);
        for (int i = at + 1; i < _rows.Count && _rows[i].Depth > parent.Depth; i++)
        {
            if (_rows[i].Depth == parent.Depth + 1 && string.Equals(_rows[i].Name, name, StringComparison.OrdinalIgnoreCase))
            {
                return _rows[i];
            }
        }
        return null;
    }
}
