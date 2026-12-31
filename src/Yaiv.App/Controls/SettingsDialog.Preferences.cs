// SPDX-License-Identifier: GPL-3.0-or-later
using System.Text.Json.Nodes;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Input;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using VirtualKey = Windows.System.VirtualKey;
using Windows.UI.Core;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    private sealed partial class Preferences : IDisposable
    {
        private static readonly string[] Titles = ["我的常用", "常规与窗口", "浏览与缩放", "实况照片", "鼠标与滚轮",
            "键盘快捷键", "外观与毛玻璃", "文件与安全", "缓存与性能", "配置与历史", "关于与更新"];
        private const string Icons = "\uE734\uE8A7\uE8B9\uE768\uE962\uE765\uE790\uE8B7\uE7F8\uE81C\uE946";
        private static Style Subtle => (Style)Application.Current.Resources["SubtleButtonStyle"];
        private readonly SettingsWindow _window;
        private readonly PreferenceLibrary _library;
        private readonly Action<bool,double> _preview;
        private readonly NativeFrameCache? _native;
        private readonly DispatcherQueue _queue;
        private readonly MainWindow _owner;
        private readonly JsonObject _baseline;
        private JsonObject _snapshot;
        private AppSettings _draft;
        private BrowseSettings B => _draft.Browse;
        private readonly ListView _rail = new() { SelectionMode = ListViewSelectionMode.Single };
        private readonly TextBox _search = new() { PlaceholderText = "搜索设置或快捷键    Ctrl + F", MaxLength = 100 };
        private readonly StackPanel _list = new() { Padding = new Thickness(4,0,14,20) };
        private readonly ScrollViewer _scroll = new() { HorizontalScrollMode = ScrollMode.Disabled,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled, VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
        private readonly TextBlock _title = new() { FontSize = 22, FontWeight = FontWeights.SemiBold, VerticalAlignment = VerticalAlignment.Center };
        private readonly TextBlock _feedback = Hint("");
        private readonly double[] _offsets = new double[Titles.Length];
        private readonly List<Entry> _entries = [];
        private readonly List<Action> _sync = [];
        private CacheSettingsSection? _memory;
        private ThumbnailCacheSection? _disk;
        private readonly CancellationTokenSource _lifetime = new();
        private bool _review, _busy, _disposed;
        private int _page, _generation;
        private readonly DispatcherQueueTimer _debounce;
        internal Grid Layout { get; } = new();
        private sealed record Entry(int Page, string Group, string Name, string Id, Func<UIElement> Build,
            string Tags, string Note, Func<string>? Reason, bool Wide)
        {
            public string[] Fields { get; } = Id.Split(',');
            public Grid? Row;
            public Button? Undo;
            public Action? Sync;
        }

        internal Preferences(SettingsWindow window, PreferenceLibrary library, AppSettings current,
            Action<bool,double> preview, NativeFrameCache? native, DispatcherQueue queue, MainWindow owner)
        {
            _window = window;
            _library = library;
            _preview = preview;
            _native = native;
            _queue = queue;
            _owner = owner;
            _draft = new AppSettings { Browse = current.Browse.Clone(), Cache = current.Cache.Clone(),
                ThumbnailCache = current.ThumbnailCache.Clone() };
            _draft.Viewer.TransparencyBackground = current.Viewer.TransparencyBackground;
            _draft.Browse.Normalize();
            if (B.LivePhotoEffect == 4) { B.DetectLivePhotos = false; B.LivePhotoEffect = 0; }
            _baseline = _snapshot = PreferenceLibrary.Snapshot(_draft);
            _debounce = queue.CreateTimer();
            _debounce.Interval = TimeSpan.FromMilliseconds(110);
            _debounce.IsRepeating = false;
            _debounce.Tick += (_,_) => { if (!_disposed) Draw(); };
            Register();
            AutomationProperties.SetName(_rail, "设置分类");
            ScrollViewer.SetHorizontalScrollMode(_rail, ScrollMode.Disabled);
            // Keep stable page IDs for saved navigation. Group by purpose using whitespace.
            int[] order = [0,1,2,3,6,4,5,7,8,9,10];
            foreach (int i in order)
            {
                var line = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 11 };
                line.Children.Add(new FontIcon { Glyph = Icons[i].ToString(), FontSize = 16 });
                line.Children.Add(new TextBlock { Text = Titles[i] });
                var item = new CategoryItem { Content = line, MinHeight = 37, Padding = new Thickness(12,2,2,2) };
                if (i is 1 or 4 or 7 or 9) item.Margin = new Thickness(0,14,0,0);
                AutomationProperties.SetName(item, Titles[i]);
                _rail.Items.Add(item);
            }
            Layout.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            Layout.RowDefinitions.Add(new RowDefinition());
            var top = new Grid { ColumnSpacing = 12 };
            top.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            top.ColumnDefinitions.Add(new ColumnDefinition());
            top.Children.Add(_title);
            _search.MaxWidth = 420;
            _search.HorizontalAlignment = HorizontalAlignment.Right;
            top.SizeChanged += (_,e) => _search.Width = Math.Clamp(e.NewSize.Width - 158, 130, 420);
            AutomationProperties.SetName(_search, "搜索设置或快捷键");
            Grid.SetColumn(_search,1);
            top.Children.Add(_search);
            window.SetNavigation(_rail,top);
            Layout.Children.Add(_feedback);
            Grid.SetRow(_scroll,1);
            _scroll.Content = _list;
            Layout.Children.Add(_scroll);
            _page = library.LayoutNumber("page", 1, 0, Titles.Length-1);
            _rail.SelectedIndex = Array.IndexOf(order, _page);
            _rail.Loaded += (_,_) => _rail.ScrollIntoView(_rail.SelectedItem);
            _rail.SelectionChanged += (_,_) => { if (_rail.SelectedIndex >= 0) Navigate(order[_rail.SelectedIndex]); };
            _rail.IsItemClickEnabled = true;
            _rail.ItemClick += (_,e) =>
            {
                if ((_review || Searching) && e.ClickedItem == _rail.SelectedItem) Navigate(_page);
            };
            _search.TextChanged += (_,_) =>
            {
                if (_busy) return;
                _review = false;
                _debounce.Stop();
                _debounce.Start();
            };
            _scroll.ViewChanged += (_,_) =>
            {
                if (!_busy && !Searching && !_review) _offsets[_page] = _scroll.VerticalOffset;
            };
            window.ReviewButton.Click += (_,_) => Navigate(_page, !_review);
            // Esc clears a filter before it can close the dialog, even when the text box consumes the key.
            _search.PreviewKeyDown += (_,e) =>
            {
                if (e.Key == VirtualKey.Escape && Searching) { e.Handled = true; Navigate(_page); }
            };
            window.HandleKey = HandleKey;
            window.HasChanges = () => { Changed(); return Changes().Any() || library.Edited; };
            Draw();
        }

        private bool Searching => !string.IsNullOrWhiteSpace(_search.Text);
        private bool HandleKey(KeyRoutedEventArgs e)
        {
            if (e.Key == VirtualKey.F && InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Control).HasFlag(CoreVirtualKeyStates.Down))
            {
                _search.Focus(FocusState.Programmatic);
                _search.SelectAll();
            }
            else if (e.Key == VirtualKey.Escape && (Searching || _review)) Navigate(_page);
            else return false;
            return e.Handled = true;
        }
        private void Navigate(int page, bool review = false)
        {
            _debounce.Stop();
            _busy = true;
            _search.Text = "";
            _page = page;
            _review = review;
            _library.Layout["page"] = page;
            _busy = false;
            Draw();
        }
        private static TextBlock Hint(string text)
        {
            var hint = WrappedText(text);
            hint.FontSize = 12;
            hint.Opacity = .72;
            return hint;
        }
        private static Button IconButton(string glyph, string name)
        {
            var b = new Button { Style = Subtle, Content = new FontIcon { Glyph = glyph, FontSize = 14 },
                Width = 28, Height = 30, Padding = new Thickness(0) };
            ToolTipService.SetToolTip(b,name);
            AutomationProperties.SetName(b,name);
            return b;
        }
        private bool Dirty(Entry entry) => entry.Fields.Any(k => !JsonNode.DeepEquals(_baseline[k],_snapshot[k]));
        private IEnumerable<Entry> Changes() => _entries.DistinctBy(x => x.Id).Where(Dirty);
        private void ReadSections()
        {
            if (_memory != null) _draft.Cache = _memory.Commit();
            if (_disk != null) _draft.ThumbnailCache = _disk.Commit();
        }
        private void Changed()
        {
            if (_disposed || _busy) return;
            ReadSections();
            _snapshot = PreferenceLibrary.Snapshot(_draft);
            foreach (var sync in _sync) sync();
            foreach (var entry in _entries)
            {
                if (entry.Undo != null) entry.Undo.Visibility = Dirty(entry) ? Visibility.Visible : Visibility.Collapsed;
                entry.Sync?.Invoke();
            }
            int n = Changes().Count();
            _window.ReviewButton.Content = _review ? "返回设置" : (n == 0 ? "没有待保存的更改" : $"查看更改  ·  {n} 项");
            if (_library.Edited && !_review) _window.ReviewButton.Content = $"查看更改  ·  {n} 项及配置库";
            _window.ReviewButton.IsEnabled = _review || n > 0 || _library.Edited;
        }
        private void Apply(AppSettings draft)
        {
            _memory?.Stop();
            _memory = null;
            _disk = null;
            _sync.Clear();
            _entries.Clear();
            _draft = draft;
            Register();
            _preview(B.ShowZoomMap, B.ZoomMapOpacity);
            Draw();
        }
        private void Undo(Entry entry)
        {
            Changed();
            var copy = _snapshot.DeepClone().AsObject();
            foreach (var key in entry.Fields) copy[key] = _baseline[key]?.DeepClone();
            if (entry.Id == "QuickSmbDelete" && copy["QuickSmbDelete"]!.GetValue<bool>())
                copy["AllowSmbDelete"] = true;
            if (entry.Id == "AllowSmbDelete" && !copy["AllowSmbDelete"]!.GetValue<bool>()) copy["QuickSmbDelete"] = false;
            var restored = PreferenceLibrary.Restore(_draft, copy);
            if (!JsonNode.DeepEquals(copy, PreferenceLibrary.Snapshot(restored)))
            {
                _feedback.Text = "此项与其他更改冲突，请先撤销关联设置。";
                _feedback.Visibility = Visibility.Visible;
                return;
            }
            if (_review && JsonNode.DeepEquals(copy, _baseline)) _review = false;
            Apply(restored);
        }
        private Grid BuildRow(Entry entry)
        {
            var grid = new Grid { MinHeight = 42, ColumnSpacing = 5, Padding = new Thickness(0,3,2,3) };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.ColumnDefinitions.Add(new ColumnDefinition());
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var star = IconButton("\uE734", "收藏或取消收藏 " + entry.Name);
            var clear = new Microsoft.UI.Xaml.Media.SolidColorBrush(Microsoft.UI.Colors.Transparent);
            grid.Background = clear;
            grid.CornerRadius = new CornerRadius(4);
            bool over = false;
            void Star()
            {
                bool on = _library.Favorites.Contains(entry.Id);
                ((FontIcon)star.Content).Glyph = on ? "\uE735" : "\uE734";
                star.Opacity = on || over || star.FocusState != FocusState.Unfocused ? 1 : .25;
            }
            Star();
            _sync.Add(Star);
            grid.PointerEntered += (_,_) =>
            {
                grid.Background = (Microsoft.UI.Xaml.Media.Brush)Application.Current.Resources["SubtleFillColorSecondaryBrush"];
                over = true;
                Star();
            };
            grid.PointerExited += (_,_) => { grid.Background = clear; over = false; Star(); };
            star.GotFocus += (_,_) => Star();
            star.LostFocus += (_,_) => Star();
            star.IsEnabled = _library.Warning == null;
            star.Click += (_,_) =>
            {
                if (!_library.Favorites.Add(entry.Id)) _library.Favorites.Remove(entry.Id);
                _library.Edited = true;
                Star();
                if (_page == 0 && !Searching && !_review) Draw();
                else Changed();
            };
            grid.Children.Add(star);
            var undo = entry.Undo = IconButton("\uE7A7", "撤销本次修改 " + entry.Name);
            undo.Foreground = (Microsoft.UI.Xaml.Media.Brush)Application.Current.Resources["AccentTextFillColorPrimaryBrush"];
            undo.Click += (_,_) => Undo(entry);
            Grid.SetColumn(undo,2);
            grid.Children.Add(undo);
            var editor = entry.Build();
            if (editor is Control control) AutomationProperties.SetName(control, entry.Name);
            var content = new Grid { ColumnSpacing = 12 };
            content.ColumnDefinitions.Add(new ColumnDefinition());
            if (!entry.Wide)
            {
                if (editor is ComboBox or ToggleSwitch)
                {
                    // Keep the editor aligned even when Undo appears or the window is maximized.
                    grid.ColumnDefinitions[1].MaxWidth = 544;
                    grid.ColumnDefinitions[2].Width = new GridLength(28);
                    content.ColumnDefinitions.Add(new ColumnDefinition
                    {
                        Width = new GridLength(0.8, GridUnitType.Star), MinWidth = 166, MaxWidth = 236
                    });
                }
                else
                {
                    content.ColumnDefinitions.Add(new ColumnDefinition
                    {
                        Width = new GridLength(entry.Page == 5 ? 1.6 : 1, GridUnitType.Star)
                    });
                }
                var labels = new StackPanel { VerticalAlignment = VerticalAlignment.Center };
                labels.Children.Add(WrappedText(entry.Name));
                var note = Hint(entry.Note);
                labels.Children.Add(note);
                content.Children.Add(labels);
                Grid.SetColumn((FrameworkElement)editor,1);
                entry.Sync = () =>
                {
                    string reason = entry.Reason?.Invoke() ?? "";
                    if (editor is Control c) c.IsEnabled = reason.Length == 0;
                    note.Text = reason.Length > 0 ? reason : entry.Note;
                    note.Visibility = note.Text.Length == 0 ? Visibility.Collapsed : Visibility.Visible;
                };
            }
            content.Children.Add(editor);
            Grid.SetColumn(content,1);
            grid.Children.Add(content);
            return grid;
        }

        private void Draw()
        {
            if (_disposed) return;
            Changed();
            int generation = ++_generation;
            _busy = true;
            _memory?.Stop();
            var offset = Searching || _review ? 0 : _offsets[_page];
            _list.Children.Clear();
            _feedback.Text = _library.Warning ?? "";
            _feedback.Visibility = _library.Warning == null ? Visibility.Collapsed : Visibility.Visible;
            _title.Text = Searching ? "搜索结果" : _review ? "待保存" : Titles[_page];
            bool cacheShown = false;
            bool findProfiles = Searching && new[] { "配置", "方案", "导入", "导出", "历史", "最近修改" }
                .Any(word => _search.Text.Contains(word));
            if (!_review && (_page == 9 && !Searching || findProfiles)) ShowLibrary();
            else
            {
                string? last = null;
                var words = _search.Text.Split(' ',StringSplitOptions.RemoveEmptyEntries);
                var seen = new HashSet<string>();
                foreach (var entry in _entries)
                {
                    if (Searching)
                    {
                        string haystack = $"{Titles[entry.Page]} {entry.Group} {entry.Name} {entry.Tags} {entry.Note}";
                        if (entry.Id.StartsWith("Keys", StringComparison.Ordinal))
                        {
                            int index = int.Parse(entry.Fields[0][4..]);
                            haystack += " " + ViewerBindings.Format(B.Bindings.Keys[index]) + " " + ViewerBindings.Format(B.Bindings.AlternateKeys[index]);
                        }
                        string compact = haystack.Replace(" ", "");
                        if (!words.All(w => compact.Contains(w,StringComparison.OrdinalIgnoreCase))) continue;
                    }
                    else if (_review ? !Dirty(entry) : _page == 0 ? !_library.Favorites.Contains(entry.Id) : entry.Page != _page) continue;
                    if (!seen.Add(entry.Id)) continue;
                    string group = Searching || _review || _page == 0 ? Titles[entry.Page] + "  ›  " + entry.Group : entry.Group;
                    if (last != group)
                    {
                        Heading(group);
                        last = group;
                    }
                    if (entry.Id == "Cache") cacheShown = true;
                    _list.Children.Add(entry.Row ??= BuildRow(entry));
                }
                if (last == null) _list.Children.Add(WrappedText(Searching ? "没有找到匹配项，试试“小地图”“实况”或“NAS”。"
                    : _review ? "没有待保存的参数更改。" : "点击设置项左侧的星形按钮，即可把它添加到这里。"));
                if (_review && _library.Edited) _list.Children.Add(Hint("收藏或配置方案有修改，将随设置一起保存。"));
                if (_review && Changes().Any())
                {
                    var reset = new Button { Content = "撤销全部参数更改" };
                    reset.Click += (_,_) => { _review = false; Apply(PreferenceLibrary.Restore(_draft, _baseline)); };
                    _list.Children.Add(reset);
                }
            }
            if (cacheShown) _memory?.Start(_queue);
            _busy = false;
            Changed();
            _queue.TryEnqueue(() => { if (!_disposed && generation == _generation) _scroll.ChangeView(null, offset, null, true); });
        }

        private void Heading(string title)
        {
            var block = WrappedText(title);
            block.FontWeight = FontWeights.SemiBold;
            block.FontSize = 15;
            block.Margin = new Thickness(2, _list.Children.Count == 0 ? 10 : 18, 0, 5);
            _list.Children.Add(block);
        }

        internal SettingsResult Result()
        {
            Changed();
            B.Normalize();
            return new(_draft.Cache,B,_draft.Viewer.TransparencyBackground,_draft.ThumbnailCache,() =>
            {
                _snapshot = PreferenceLibrary.Snapshot(_draft);
                return _library.Commit(Changes().Select(e => e.Name).ToArray());
            });
        }
        public void Dispose()
        {
            _disposed = true;
            _debounce.Stop();
            _memory?.Stop();
            _lifetime.Cancel();
            _lifetime.Dispose();
            _window.HasChanges = null;
            _window.HandleKey = null;
        }
    }
}
