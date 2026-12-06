// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Runtime.CompilerServices;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Interop;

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

    public string IconGlyph => IsDrive ? "" : "";

    internal bool ChildrenLoaded { get; set; }

    internal bool Loading { get; set; }

    public bool IsExpanded
    {
        get => _expanded;
        internal set
        {
            if (_expanded != value)
            {
                _expanded = value;
                Raise(nameof(ChevronGlyph));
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

    public string ChevronGlyph => _expanded ? "" : "";

    public double ChevronOpacity => _canExpand ? 0.8 : 0.0;

    private void Raise([CallerMemberName] string? name = null) =>
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}

/// <summary>
/// Phase 4 (decision Q11): left folder-only tree panel.
/// <list type="bullet">
/// <item>Created on first use only; nothing touches the disk before the user opens it.</item>
/// <item>Drives and sub-folders are enumerated on the thread pool (hidden / system folders and
/// folders without access are skipped) and sorted with the native natural order.</item>
/// <item><see cref="RevealAsync"/> expands the chain down to the current picture's folder
/// and scrolls it into view.</item>
/// <item>Clicking a folder raises <see cref="FolderInvoked"/>; the sort menu raises
/// <see cref="SortChanged"/> (name / time / size, ascending / descending).</item>
/// </list>
/// Windows-only UI: statically written, to be compiled and verified on Windows 11.
/// </summary>
public sealed partial class FolderTreePanel : UserControl
{
    private readonly ObservableCollection<FolderRow> _rows = new();
    private bool _drivesLoaded;
    private Task? _drivesTask;
    private bool _updatingSortMenu;

    public FolderTreePanel()
    {
        InitializeComponent();
        FolderList.ItemsSource = _rows;
        Translation = new System.Numerics.Vector3(-280, 0, 0);
        TranslationTransition = new Vector3Transition { Duration = TimeSpan.FromMilliseconds(220) };
        Opacity = 0;
        OpacityTransition = new ScalarTransition { Duration = TimeSpan.FromMilliseconds(160) };
        IsHitTestVisible = false;
    }

    /// <summary>A folder was clicked: open it.</summary>
    internal event EventHandler<string>? FolderInvoked;

    internal event EventHandler? CloseRequested;

    internal event EventHandler<(SortKey Key, bool Descending)>? SortChanged;

    internal bool IsOpen { get; private set; }

    internal void SetOpen(bool open)
    {
        IsOpen = open;
        IsHitTestVisible = open;
        Opacity = open ? 1 : 0;
        Translation = open ? System.Numerics.Vector3.Zero : new System.Numerics.Vector3(-280, 0, 0);
        if (open)
        {
            _ = EnsureDrivesAsync();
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
            // UNC share or a drive that was not ready at start: add it as a root.
            row = new FolderRow(root, root.TrimEnd('\\'), 0, isDrive: true);
            _rows.Add(row);
        }
        string relative = full.Length > root.Length ? full[root.Length..] : string.Empty;
        foreach (string part in relative.Split(Path.DirectorySeparatorChar, StringSplitOptions.RemoveEmptyEntries))
        {
            await ExpandAsync(row, expand: true);
            FolderRow? child = FindChild(row, part);
            if (child is null)
            {
                break;  // hidden / inaccessible segment: stop at the deepest visible folder
            }
            row = child;
        }
        FolderList.SelectedItem = row;
        FolderList.ScrollIntoView(row, ScrollIntoViewAlignment.Default);
    }

    // ------------------------------------------------------------------ events

    private void CloseButton_Click(object sender, RoutedEventArgs e) => CloseRequested?.Invoke(this, EventArgs.Empty);

    private void FolderList_ItemClick(object sender, ItemClickEventArgs e)
    {
        if (e.ClickedItem is not FolderRow row)
        {
            return;
        }
        FolderInvoked?.Invoke(this, row.Path);
        if (!row.IsExpanded)
        {
            _ = ExpandAsync(row, expand: true);
        }
    }

    private void Chevron_Click(object sender, RoutedEventArgs e)
    {
        if (sender is FrameworkElement { DataContext: FolderRow row })
        {
            _ = ExpandAsync(row, expand: !row.IsExpanded);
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
                        continue;  // empty card reader / optical drive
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
                    // skip drives that vanish / deny access while listing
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

    private async Task ExpandAsync(FolderRow row, bool expand)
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
        at = _rows.IndexOf(row);  // the list may have changed while listing
        if (at < 0 || row.IsExpanded)
        {
            return;
        }
        row.ChildrenLoaded = true;
        row.CanExpand = children.Count > 0;
        row.IsExpanded = children.Count > 0;
        for (int i = 0; i < children.Count; i++)
        {
            _rows.Insert(at + 1 + i, new FolderRow(children[i].Path, children[i].Name, row.Depth + 1, isDrive: false));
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
                    break;  // pathological folders: keep the UI responsive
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
