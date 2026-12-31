// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.Foundation;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

/// <summary>
/// Phase 4 (decision Q4 / Q11): virtualised filmstrip with macOS Dock style pointer-following
/// magnification.
/// <list type="bullet">
/// <item>Only the items around the viewport are realised (recycled visuals); thumbnails are
/// requested for the visible window ± <see cref="ThumbnailBuffer"/> items through
/// <see cref="ThumbnailCache"/>, which cancels whatever scrolled away.</item>
/// <item>Magnification / push-apart layout comes from <c>yaiv_dock_layout</c> (unit tested
/// Yaiv.Core math); every item is a fixed-size visual moved and scaled by a render transform
/// anchored at its bottom centre, so a frame never triggers a layout pass.</item>
/// <item>Engagement, pointer and scroll offset are critically damped per frame
/// (CompositionTarget.Rendering only while something moves).</item>
/// </list>
/// Windows-only UI: statically written, to be compiled and verified on Windows 11.
/// </summary>
public sealed partial class FilmstripBar : UserControl
{
    public const double ItemSize = 56.0;
    public const double Gap = 6.0;
    public const double ContentPadding = 10.0;
    public const double CardPadding = 8.0;
    public const double CardHeight = ItemSize + 2 * CardPadding;
    public const double MaxSupportedScale = 2.4;
    public const double LiftPx = 10.0;
    /// <summary>Room above the card for the tallest magnified item (2.4x + lift).</summary>
    public const double OverflowHeight = ItemSize * (MaxSupportedScale - 1.0) + LiftPx + 8.0;
    public const double TotalHeight = CardHeight + OverflowHeight;
    private const int ThumbnailBuffer = 12;
    private const double Pitch = ItemSize + Gap;
    private const double RadiusInItems = 2.6;
    private const double ClickSlop = 6.0;

    private readonly Dictionary<int, ItemVisual> _realized = new();
    private readonly Stack<ItemVisual> _pool = new();
    private NativeDockItem[] _layout = new NativeDockItem[64];

    private ThumbnailCache? _thumbnails;
    private Func<int, string?>? _pathOf;
    private int _count;
    private int _current = -1;
    private int _hoverIndex = -1;
    private double _scroll;
    private double _scrollTarget;
    private double _pointerX;          // canvas coordinates, raw
    private double _smoothPointerX;    // canvas coordinates, damped
    private double _engagement;
    private double _engageTarget;
    private bool _pointerInside;
    private bool _loopHooked;
    private bool _shown;
    private double _reveal;            // 0 = hidden .. 1 = shown (smoothly damped per frame)
    private double _revealTarget;
    private readonly TranslateTransform _revealTransform = new();
    private int _suppressNextCenterIndex = -1;
    private bool _useGpuBackdrop;
    private double _fallbackOpacity = 0.58;
    private double _fallbackBrightness = 1.0;
    private TimeSpan _lastTick;
    private (int First, int Last) _wantedRange = (-1, -1);
    private int _pressedIndex = -1;
    private Point _pressedAt;
    private bool _nativeAvailable = true;

    private sealed class ItemVisual
    {
        public required Border Root { get; init; }
        public required CompositeTransform Transform { get; init; }
        public required FontIcon FailedIcon { get; init; }
        public Border? Badge { get; set; }
        public int Index { get; set; } = -1;
        public string? Path { get; set; }
        public bool HasImage { get; set; }
    }

    public FilmstripBar()
    {
        InitializeComponent();
        Height = TotalHeight;
        VerticalAlignment = VerticalAlignment.Bottom;
        IsHitTestVisible = false;
        Opacity = 0;
        RenderTransform = _revealTransform;
        _revealTransform.Y = RevealDistance;

        RootPanel.PointerMoved += OnPointerMoved;
        RootPanel.PointerEntered += OnPointerMoved;
        RootPanel.PointerExited += OnPointerExited;
        RootPanel.PointerCanceled += OnPointerExited;
        RootPanel.PointerWheelChanged += OnPointerWheelChanged;
        SizeChanged += (_, _) => RequestFrame();
        ActualThemeChanged += (_, _) =>
        {
            UpdateCardBackdrop();
            RefreshItemBrushes();
        };
        Unloaded += (_, _) => UnhookLoop();
    }

    internal bool UseGpuBackdrop
    {
        get => _useGpuBackdrop;
        set
        {
            if (_useGpuBackdrop != value)
            {
                _useGpuBackdrop = value;
                UpdateCardBackdrop();
            }
        }
    }

    internal double FallbackOpacity
    {
        get => _fallbackOpacity;
        set
        {
            double clamped = Math.Clamp(double.IsFinite(value) ? value : 0.58, 0.0, 1.0);
            if (Math.Abs(_fallbackOpacity - clamped) > 0.001)
            {
                _fallbackOpacity = clamped;
                UpdateCardBackdrop();
            }
        }
    }

    internal double FallbackBrightness
    {
        get => _fallbackBrightness;
        set
        {
            double clamped = Math.Clamp(double.IsFinite(value) ? value : 1.0, 0.0, 2.0);
            if (Math.Abs(_fallbackBrightness - clamped) > 0.001)
            {
                _fallbackBrightness = clamped;
                UpdateCardBackdrop();
            }
        }
    }

    internal bool TryGetFrostedPanelIn(UIElement target, float scaleX, float scaleY, out NativeFrostedPanel panel)
    {
        panel = default;
        if (_reveal <= 0.002 || Card.Visibility != Visibility.Visible || Card.ActualWidth <= 1 || Card.ActualHeight <= 1)
        {
            return false;
        }
        try
        {
            GeneralTransform xf = Card.TransformToVisual(target);
            Rect bounds = xf.TransformBounds(new Rect(0, 0, Card.ActualWidth, Card.ActualHeight));
            panel = new NativeFrostedPanel
            {
                Left = (float)(bounds.Left * scaleX),
                Top = (float)(bounds.Top * scaleY),
                Right = (float)(bounds.Right * scaleX),
                Bottom = (float)(bounds.Bottom * scaleY),
                CornerRadius = 12.0f * scaleX,
                Opacity = (float)_reveal,
            };
            return true;
        }
        catch (Exception ex) when (ex is ArgumentException or System.Runtime.InteropServices.COMException)
        {
            return false;
        }
    }

    private void UpdateCardBackdrop()
    {
        if (_useGpuBackdrop)
        {
            Card.Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent);
            Card.BorderBrush = new SolidColorBrush(Microsoft.UI.Colors.Transparent);
        }
        else
        {
            bool dark = ActualTheme == ElementTheme.Dark;
            Windows.UI.Color tint = PanelMorphController.AdjustedGlassColor(dark, _fallbackOpacity, _fallbackBrightness);
            Card.Background = new SolidColorBrush(tint);
            Card.BorderBrush = ThemeBrushes.Get(this, "YaivFilmstripBorderBrush");
        }
    }

    /// <summary>A thumbnail was clicked (list index).</summary>
    internal event EventHandler<int>? ItemInvoked;

    /// <summary>Wheel / hover activity on the strip (the host keeps it visible).</summary>
    internal event EventHandler? UserActivity;

    /// <summary>Raised after every applied frame (the host re-checks overlaps, toasts, …).</summary>
    internal event EventHandler? FrameApplied;

    internal bool IsShown => _shown;

    /// <summary>True while the pointer is over the card, an item or the magnified hull.</summary>
    internal bool IsPointerInside => _pointerInside;

    // A short slide keeps the full-screen card clear of the status bar even
    // during the first and last frames of the reveal.
    internal double RevealDistance
    {
        get => _revealDistance;
        set
        {
            _revealDistance = value;
            _revealTransform.Y = (1.0 - _reveal) * value;
        }
    }
    private double _revealDistance = 18;

    internal bool MagnifyEnabled { get; set; } = true;

    private double _maxScale = 1.6;

    internal double MaxScale
    {
        get => _maxScale;
        set => _maxScale = Math.Clamp(double.IsFinite(value) ? value : 1.6, 1.0, MaxSupportedScale);
    }

    internal void Attach(ThumbnailCache thumbnails)
    {
        if (_thumbnails is not null)
        {
            _thumbnails.ThumbnailReady -= OnThumbnailReady;
        }
        _thumbnails = thumbnails;
        _thumbnails.ThumbnailReady += OnThumbnailReady;
    }

    /// <summary>New folder / order / deletion: <paramref name="count"/> items, paths resolved lazily.</summary>
    internal void SetSource(int count, Func<int, string?> pathOf, int current)
    {
        _count = Math.Max(0, count);
        _pathOf = pathOf;
        _current = current;
        foreach (ItemVisual v in _realized.Values)
        {
            Recycle(v);
        }
        _realized.Clear();
        _wantedRange = (-1, -1);
        _scrollTarget = _scroll = ClampScroll(CenteredScroll(current));
        RequestFrame();
    }

    /// <summary>
    /// The picture on screen changed: highlight it and (unless triggered by clicking inside
    /// the filmstrip itself) glide it to the centre.
    /// </summary>
    internal void SetCurrent(int index, bool animate, bool center = true)
    {
        bool fromClick = index == _suppressNextCenterIndex;
        if (fromClick)
        {
            _suppressNextCenterIndex = -1;
            center = false;
        }
        if (index == _current && animate && !fromClick)
        {
            return;
        }
        _current = index;
        if (center)
        {
            _scrollTarget = ClampScroll(CenteredScroll(index));
            if (!animate || !_shown)
            {
                _scroll = _scrollTarget;
            }
        }
        foreach (ItemVisual v in _realized.Values)
        {
            ApplyItemBrush(v);
        }
        RequestFrame();
    }

    internal void Show()
    {
        if (_shown)
        {
            return;
        }
        _shown = true;
        _revealTarget = 1.0;
        IsHitTestVisible = true;
        _wantedRange = (-1, -1);
        _scroll = _scrollTarget;
        UpdateCardBackdrop();
        RequestFrame();
    }

    internal void Hide()
    {
        if (!_shown && _revealTarget <= 0.0)
        {
            return;
        }
        _shown = false;
        _revealTarget = 0.0;
        IsHitTestVisible = false;
        _pointerInside = false;
        _engageTarget = 0.0;
        _hoverIndex = -1;
        _wantedRange = (-1, -1);
        RequestFrame();
    }

    // ------------------------------------------------------------------ input

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (!_shown)
        {
            return;
        }
        Point p = e.GetCurrentPoint(ItemsCanvas).Position;
        if (!_pointerInside)
        {
            _smoothPointerX = p.X;  // no glide from a stale position on re-entry
        }
        _pointerX = p.X;
        _pointerInside = true;
        _engageTarget = 1.0;
        UserActivity?.Invoke(this, EventArgs.Empty);
        RequestFrame();
    }

    private void OnPointerExited(object sender, PointerRoutedEventArgs e)
    {
        _pointerInside = false;
        _engageTarget = 0.0;
        _pressedIndex = -1;
        RequestFrame();
    }

    private void OnPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        var props = e.GetCurrentPoint(ItemsCanvas).Properties;
        int delta = props.MouseWheelDelta;
        if (delta != 0)
        {
            // Wheel down / right moves forward through the folder.
            _scrollTarget = ClampScroll(_scrollTarget + (props.IsHorizontalMouseWheel ? delta : -delta) * 0.75);
            UserActivity?.Invoke(this, EventArgs.Empty);
            RequestFrame();
        }
        e.Handled = true;  // never zoom the canvas underneath
    }

    private void OnItemPressed(object sender, PointerRoutedEventArgs e)
    {
        if (sender is Border { Tag: ItemVisual v } && e.GetCurrentPoint(ItemsCanvas).Properties.IsLeftButtonPressed)
        {
            _pressedIndex = v.Index;
            _pressedAt = e.GetCurrentPoint(ItemsCanvas).Position;
            e.Handled = true;
        }
    }

    private void OnItemReleased(object sender, PointerRoutedEventArgs e)
    {
        if (sender is not Border { Tag: ItemVisual v } || _pressedIndex < 0)
        {
            return;
        }
        Point at = e.GetCurrentPoint(ItemsCanvas).Position;
        bool click = v.Index == _pressedIndex &&
                     Math.Abs(at.X - _pressedAt.X) <= ClickSlop && Math.Abs(at.Y - _pressedAt.Y) <= ClickSlop;
        _pressedIndex = -1;
        e.Handled = true;
        if (click && v.Index >= 0 && v.Index < _count)
        {
            // Keep the clicked thumbnail right under the pointer instead of yanking the strip.
            _suppressNextCenterIndex = v.Index;
            ItemInvoked?.Invoke(this, v.Index);
        }
    }

    private void OnItemEntered(object sender, PointerRoutedEventArgs e)
    {
        if (sender is Border { Tag: ItemVisual v })
        {
            _hoverIndex = v.Index;
            ApplyItemBrush(v);
        }
    }

    private void OnItemExited(object sender, PointerRoutedEventArgs e)
    {
        if (sender is Border { Tag: ItemVisual v } && _hoverIndex == v.Index)
        {
            _hoverIndex = -1;
            ApplyItemBrush(v);
        }
    }

    // ------------------------------------------------------------------ frame loop

    private void RequestFrame()
    {
        if (_loopHooked)
        {
            return;
        }
        _loopHooked = true;
        _lastTick = TimeSpan.Zero;
        CompositionTarget.Rendering += OnRendering;
    }

    private void UnhookLoop()
    {
        if (_loopHooked)
        {
            _loopHooked = false;
            CompositionTarget.Rendering -= OnRendering;
        }
    }

    private void OnRendering(object? sender, object e)
    {
        TimeSpan now = e is RenderingEventArgs args ? args.RenderingTime : TimeSpan.Zero;
        double dt = _lastTick == TimeSpan.Zero ? 1.0 / 60.0 : (now - _lastTick).TotalSeconds;
        _lastTick = now;
        dt = Math.Clamp(dt, 0.001, 0.05);

        double revealTau = _revealTarget > _reveal ? 0.055 : 0.070;
        _reveal += (_revealTarget - _reveal) * (1.0 - Math.Exp(-dt / revealTau));
        double engageTau = _engageTarget > _engagement ? 0.09 : 0.14;
        _engagement += (_engageTarget - _engagement) * (1.0 - Math.Exp(-dt / engageTau));
        _smoothPointerX += (_pointerX - _smoothPointerX) * (1.0 - Math.Exp(-dt / 0.045));
        _scroll += (_scrollTarget - _scroll) * (1.0 - Math.Exp(-dt / 0.12));

        bool settled = Math.Abs(_revealTarget - _reveal) < 0.002 &&
                       Math.Abs(_engageTarget - _engagement) < 0.002 &&
                       Math.Abs(_pointerX - _smoothPointerX) < 0.25 &&
                       Math.Abs(_scrollTarget - _scroll) < 0.25;
        if (settled)
        {
            _reveal = _revealTarget;
            _engagement = _engageTarget;
            _smoothPointerX = _pointerX;
            _scroll = _scrollTarget;
        }
        // Smooth nonlinear opacity & vertical lift (zero XAML transition hitch).
        Opacity = _reveal;
        _revealTransform.Y = (1.0 - _reveal) * RevealDistance;
        if (_reveal <= 0.002 && !_shown)
        {
            _thumbnails?.SetWanted([]);
            FrameApplied?.Invoke(this, EventArgs.Empty);
            UnhookLoop();
            return;
        }
        ApplyFrame();
        if (settled)
        {
            UnhookLoop();
        }
    }

    private double RestWidth => _count <= 0 ? 0 : 2 * ContentPadding + _count * ItemSize + (_count - 1) * Gap;

    private double CenteredScroll(int index)
    {
        double width = ActualWidth;
        if (index < 0 || width <= 0)
        {
            return _scroll;
        }
        double center = ContentPadding + index * Pitch + ItemSize * 0.5;
        return center - width * 0.5;
    }

    private double ClampScroll(double value)
    {
        double max = Math.Max(0, RestWidth - ActualWidth);
        return double.IsFinite(value) ? Math.Clamp(value, 0, max) : 0;
    }

    private unsafe void ApplyFrame()
    {
        double width = ActualWidth;
        if (width <= 0 || _count <= 0 || _pathOf is null)
        {
            Card.Visibility = Visibility.Collapsed;
            foreach (ItemVisual v in _realized.Values)
            {
                Recycle(v);
            }
            _realized.Clear();
            HoverHull.IsHitTestVisible = false;
            return;
        }
        Card.Visibility = Visibility.Visible;

        double rest = RestWidth;
        bool fits = rest <= width;
        double stripLeft = fits ? (width - rest) * 0.5 : 0.0;
        _scroll = ClampScroll(_scroll);
        _scrollTarget = ClampScroll(_scrollTarget);
        double cardLeft = fits ? stripLeft : 0.0;
        double cardWidth = fits ? rest : width;
        if (Math.Abs(Card.Width - cardWidth) > 0.25 || double.IsNaN(Card.Width))
        {
            Card.Width = cardWidth;
        }
        if (Math.Abs(Card.Margin.Left - cardLeft) > 0.25)
        {
            Card.Margin = new Thickness(cardLeft, 0, 0, 0);
        }

        // Realised window in rest content coordinates (+ room for the push-apart shift).
        double margin = 3 * Pitch + (MaxScale - 1.0) * ItemSize * 3.0;
        int first = Math.Max(0, (int)Math.Floor((_scroll - margin - ContentPadding) / Pitch));
        int last = Math.Min(_count - 1, (int)Math.Ceiling((_scroll + width + margin - ContentPadding) / Pitch));
        int n = Math.Max(0, last - first + 1);
        if (_layout.Length < n)
        {
            _layout = new NativeDockItem[Math.Max(n, _layout.Length * 2)];
        }

        double engagement = MagnifyEnabled && MaxScale > 1.0 ? _engagement : 0.0;
        var parameters = new NativeDockParams
        {
            StructSize = (uint)sizeof(NativeDockParams),
            Count = _count,
            ItemSize = ItemSize,
            Gap = Gap,
            Padding = ContentPadding,
            PointerX = _smoothPointerX - stripLeft + _scroll,
            Engagement = engagement,
            MaxScale = MaxScale,
            Radius = RadiusInItems * Pitch,
            BoundsMin = -stripLeft + 4.0,
            BoundsMax = width - stripLeft - 4.0,
            Falloff = DockFalloff.Cosine,
            ClampToBounds = fits ? 1 : 0,
        };
        var result = new NativeDockResult { StructSize = (uint)sizeof(NativeDockResult) };
        bool laidOut = false;
        if (_nativeAvailable && n > 0)
        {
            try
            {
                fixed (NativeDockItem* items = _layout)
                {
                    laidOut = NativeMethods.DockLayout(in parameters, first, items, n, ref result) == NativeStatus.Ok;
                }
            }
            catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
            {
                _nativeAvailable = false;  // stale Yaiv.Native.dll: plain strip without magnification
            }
        }
        if (!laidOut)
        {
            for (int j = 0; j < n; j++)
            {
                double left = ContentPadding + (first + j) * Pitch;
                _layout[j] = new NativeDockItem { Left = left, Width = ItemSize, Center = left + ItemSize * 0.5, Scale = 1.0 };
            }
            result.Left = ContentPadding;
            result.Right = rest - ContentPadding;
        }

        // Recycle visuals that left the window.
        List<int>? gone = null;
        foreach (int index in _realized.Keys)
        {
            if (index < first || index > last)
            {
                (gone ??= new List<int>()).Add(index);
            }
        }
        if (gone is not null)
        {
            foreach (int index in gone)
            {
                Recycle(_realized[index]);
                _realized.Remove(index);
            }
        }

        double baseTop = TotalHeight - CardPadding - ItemSize;
        double scaleSpan = Math.Max(MaxScale - 1.0, 1e-6);
        double maxScaleNow = 1.0;
        for (int j = 0; j < n; j++)
        {
            int index = first + j;
            NativeDockItem item = _layout[j];
            ItemVisual v = Realize(index, baseTop);
            double s = Math.Max(1.0, item.Scale);
            maxScaleNow = Math.Max(maxScaleNow, s);
            double left = stripLeft + item.Left - _scroll;
            v.Transform.ScaleX = s;
            v.Transform.ScaleY = s;
            v.Transform.TranslateX = left - ItemSize * (1.0 - s) * 0.5;
            v.Transform.TranslateY = engagement > 0 ? -(s - 1.0) / scaleSpan * LiftPx * engagement : 0.0;
        }

        // Transparent hull over the magnified row keeps the hover alive between tall items.
        if (engagement > 0.01 && maxScaleNow > 1.001)
        {
            double hullTop = baseTop - ItemSize * (maxScaleNow - 1.0) - LiftPx - 4.0;
            double hullLeft = stripLeft + result.Left - _scroll - Gap;
            double hullWidth = Math.Max(0, result.Right - result.Left + 2 * Gap);
            Canvas.SetLeft(HoverHull, hullLeft);
            Canvas.SetTop(HoverHull, hullTop);
            HoverHull.Width = hullWidth;
            HoverHull.Height = Math.Max(0, TotalHeight - CardHeight - hullTop + 2.0);
            HoverHull.IsHitTestVisible = true;
        }
        else
        {
            HoverHull.IsHitTestVisible = false;
            HoverHull.Width = 0;
        }

        UpdateWantedThumbnails(width);
        FrameApplied?.Invoke(this, EventArgs.Empty);
    }

    // ------------------------------------------------------------------ items

    private ItemVisual Realize(int index, double baseTop)
    {
        if (_realized.TryGetValue(index, out ItemVisual? existing))
        {
            return existing;
        }
        ItemVisual v = _pool.Count > 0 ? _pool.Pop() : CreateVisual();
        v.Index = index;
        v.Path = _pathOf?.Invoke(index);
        if (ProjectBadge.For(v.Path) is { } project)
        {
            if (v.Badge == null)
            {
                v.Badge = ProjectBadge.CreateCompact();
                v.Root.Child = null;
                v.Root.Child = new Grid { Children = { v.FailedIcon, v.Badge } };
            }
            project.Apply(v.Badge);
            v.Badge.Visibility = Visibility.Visible;
        }
        else if (v.Badge != null)
        {
            v.Badge.Visibility = Visibility.Collapsed;
        }
        v.HasImage = false;
        Canvas.SetLeft(v.Root, 0);
        Canvas.SetTop(v.Root, baseTop);
        v.Root.Visibility = Visibility.Visible;
        ApplyThumbnail(v);
        ApplyItemBrush(v);
        _realized[index] = v;
        return v;
    }

    private ItemVisual CreateVisual()
    {
        var transform = new CompositeTransform { CenterX = ItemSize * 0.5, CenterY = ItemSize };
        var failed = new FontIcon { Glyph = "", FontSize = 16, Opacity = 0.6, Visibility = Visibility.Collapsed };
        var root = new Border
        {
            Width = ItemSize,
            Height = ItemSize,
            CornerRadius = new CornerRadius(7),
            BorderThickness = new Thickness(2),
            RenderTransform = transform,
            Child = failed,
        };
        var v = new ItemVisual { Root = root, Transform = transform, FailedIcon = failed };
        root.Tag = v;
        root.PointerPressed += OnItemPressed;
        root.PointerReleased += OnItemReleased;
        root.PointerEntered += OnItemEntered;
        root.PointerExited += OnItemExited;
        ItemsCanvas.Children.Add(root);
        return v;
    }

    private void Recycle(ItemVisual v)
    {
        v.Index = -1;
        v.Path = null;
        v.HasImage = false;
        v.Root.Visibility = Visibility.Collapsed;
        v.Root.Background = null;
        _pool.Push(v);
    }

    private void ApplyThumbnail(ItemVisual v)
    {
        WriteableBitmap? bitmap = v.Path is null ? null : _thumbnails?.TryGet(v.Path);
        if (bitmap is not null)
        {
            v.Root.Background = new ImageBrush { ImageSource = bitmap, Stretch = Stretch.UniformToFill };
            v.HasImage = true;
            v.FailedIcon.Visibility = Visibility.Collapsed;
        }
        else
        {
            v.Root.Background = ThemeBrushes.Get(this, "YaivThumbPlaceholderBrush");
            v.HasImage = false;
            v.FailedIcon.Visibility = v.Path is not null && _thumbnails?.HasFailed(v.Path) == true
                ? Visibility.Visible
                : Visibility.Collapsed;
        }
    }

    private void ApplyItemBrush(ItemVisual v)
    {
        if (v.Index == _current && _current >= 0)
        {
            v.Root.BorderBrush = Application.Current.Resources.TryGetValue("AccentFillColorDefaultBrush", out object? accent)
                ? accent as Brush
                : null;
        }
        else if (v.Index == _hoverIndex && v.Index >= 0)
        {
            v.Root.BorderBrush = ThemeBrushes.Get(this, "YaivThumbHoverBrush");  // flat hover feedback (magnification off)
        }
        else
        {
            v.Root.BorderBrush = null;
        }
    }

    private void RefreshItemBrushes()
    {
        foreach (ItemVisual v in _realized.Values)
        {
            if (!v.HasImage)
            {
                ApplyThumbnail(v);
            }
            ApplyItemBrush(v);
        }
    }

    private void OnThumbnailReady(string path)
    {
        foreach (ItemVisual v in _realized.Values)
        {
            if (v.Path is not null && string.Equals(v.Path, path, StringComparison.OrdinalIgnoreCase))
            {
                ApplyThumbnail(v);
            }
        }
    }

    /// <summary>Asks for the visible window ± <see cref="ThumbnailBuffer"/> items, nearest to the centre first.</summary>
    private void UpdateWantedThumbnails(double width)
    {
        if (_thumbnails is null || _pathOf is null || !_shown)
        {
            return;
        }
        int firstVisible = Math.Max(0, (int)Math.Floor((_scroll - ContentPadding) / Pitch));
        int lastVisible = Math.Min(_count - 1, (int)Math.Ceiling((_scroll + width - ContentPadding) / Pitch));
        int first = Math.Max(0, firstVisible - ThumbnailBuffer);
        int last = Math.Min(_count - 1, lastVisible + ThumbnailBuffer);
        if ((first, last) == _wantedRange)
        {
            return;
        }
        _wantedRange = (first, last);
        double center = (firstVisible + lastVisible) * 0.5;
        var wanted = new List<(string, int)>(last - first + 1);
        for (int i = first; i <= last; i++)
        {
            string? path = _pathOf(i);
            if (path is not null)
            {
                bool visible = i >= firstVisible && i <= lastVisible;
                int priority = (int)Math.Abs(i - center) + (visible ? 0 : 1000);
                wanted.Add((path, priority));
            }
        }
        _thumbnails.SetWanted(wanted);
    }
}
