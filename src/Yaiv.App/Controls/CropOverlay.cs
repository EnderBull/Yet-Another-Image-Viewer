// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q13): crop interaction layer of the editor. Drawn over the
// ImageViewer (same bounds), it shows the crop rectangle of the straightened
// canvas with a darkened outside, rule-of-thirds grid and 8 drag handles;
// dragging edits the rectangle (optionally aspect locked). The mouse wheel and
// middle-button drag are forwarded to the viewer (zoom / pan).
using Microsoft.UI;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;
using Windows.Foundation;
using Yaiv.App.Editing;

namespace Yaiv.App.Controls;

public sealed class CropOverlay : Canvas
{
    private const double HandleSize = 12.0;
    private const double HitRadius = 14.0;
    private const double MinCropPixels = 16.0;

    private readonly Microsoft.UI.Xaml.Shapes.Path _shade;
    private readonly RectangleGeometry _outer = new();
    private readonly RectangleGeometry _inner = new();
    private readonly Rectangle _border;
    private readonly Line[] _grid = new Line[4];
    private readonly Rectangle[] _handles = new Rectangle[8];

    private ImageViewer? _viewer;
    private NormRect _crop = NormRect.Full;
    private int _dragHandle = -1;   // 0..7 handles (clockwise from top-left), 8 = move
    private bool _panning;
    private Point _panLast;
    private NormRect _dragStart;
    private Point _dragOrigin;       // image pixels
    private InputSystemCursorShape _cursorShape = InputSystemCursorShape.Arrow;

    public CropOverlay()
    {
        Background = new SolidColorBrush(Colors.Transparent);
        IsTabStop = false;
        var group = new GeometryGroup { FillRule = FillRule.EvenOdd };
        group.Children.Add(_outer);
        group.Children.Add(_inner);
        _shade = new Microsoft.UI.Xaml.Shapes.Path
        {
            Data = group,
            Fill = new SolidColorBrush(Windows.UI.Color.FromArgb(0x99, 0, 0, 0)),
            IsHitTestVisible = false,
        };
        Children.Add(_shade);
        var gridBrush = new SolidColorBrush(Windows.UI.Color.FromArgb(0x8C, 0xFF, 0xFF, 0xFF));
        for (int i = 0; i < _grid.Length; ++i)
        {
            _grid[i] = new Line { Stroke = gridBrush, StrokeThickness = 1.0, IsHitTestVisible = false };
            Children.Add(_grid[i]);
        }
        _border = new Rectangle
        {
            Stroke = new SolidColorBrush(Colors.White),
            StrokeThickness = 1.5,
            IsHitTestVisible = false,
        };
        Children.Add(_border);
        for (int i = 0; i < _handles.Length; ++i)
        {
            _handles[i] = new Rectangle
            {
                Width = HandleSize,
                Height = HandleSize,
                RadiusX = 3,
                RadiusY = 3,
                Fill = new SolidColorBrush(Colors.White),
                Stroke = new SolidColorBrush(Windows.UI.Color.FromArgb(0x66, 0, 0, 0)),
                StrokeThickness = 1.0,
                IsHitTestVisible = false,
            };
            Children.Add(_handles[i]);
        }
        PointerPressed += OnPointerPressed;
        PointerMoved += OnPointerMoved;
        PointerReleased += OnPointerReleased;
        PointerCaptureLost += (_, _) => EndDrag(commit: true);
        PointerWheelChanged += OnPointerWheelChanged;
        SizeChanged += (_, _) => UpdateVisuals();
    }

    /// <summary>Live rectangle while dragging (canvas space).</summary>
    internal event Action<NormRect>? CropChanging;

    /// <summary>Drag finished: the rectangle to record in the history.</summary>
    internal event Action<NormRect>? CropCommitted;

    /// <summary>Displayed canvas size in image pixels (the viewer's logical image size).</summary>
    internal double ImageWidth { get; private set; }

    internal double ImageHeight { get; private set; }

    /// <summary>Locked pixel aspect (w / h), 0 = free.</summary>
    internal double AspectRatio { get; set; }

    internal bool IsDragging => _dragHandle >= 0;

    internal int HitTestPoint(Point p) => HitTest(p);

    internal InputSystemCursorShape CursorForHit(int hit) => hit switch
    {
        0 or 4 => InputSystemCursorShape.SizeNorthwestSoutheast,
        2 or 6 => InputSystemCursorShape.SizeNortheastSouthwest,
        1 or 5 => InputSystemCursorShape.SizeNorthSouth,
        3 or 7 => InputSystemCursorShape.SizeWestEast,
        8 => InputSystemCursorShape.SizeAll,
        _ => InputSystemCursorShape.Arrow,
    };

    /// <summary>Allows the unified top interaction layer to delegate crop drags seamlessly.</summary>
    internal bool BeginExternalDrag(Point viewPos)
    {
        if (_viewer is null)
        {
            return false;
        }
        int handle = HitTest(viewPos);
        if (handle < 0)
        {
            return false;
        }
        _dragHandle = handle;
        _dragStart = _crop;
        _dragOrigin = _viewer.ViewToImage(viewPos);
        return true;
    }

    internal void UpdateExternalDrag(Point viewPos)
    {
        if (_viewer is null || _dragHandle < 0)
        {
            return;
        }
        Point img = _viewer.ViewToImage(viewPos);
        _crop = DragTo(img.X - _dragOrigin.X, img.Y - _dragOrigin.Y);
        UpdateVisuals();
        CropChanging?.Invoke(_crop);
    }

    internal void EndExternalDrag(bool commit) => EndDrag(commit);

    internal void Attach(ImageViewer viewer)
    {
        if (_viewer is not null)
        {
            _viewer.ViewChanged -= OnViewChanged;
        }
        _viewer = viewer;
        _viewer.ViewChanged += OnViewChanged;
    }

    internal void Detach()
    {
        if (_viewer is not null)
        {
            _viewer.ViewChanged -= OnViewChanged;
            _viewer = null;
        }
        EndDrag(commit: false);
    }

    internal void SetImageSize(double width, double height)
    {
        ImageWidth = width;
        ImageHeight = height;
        UpdateVisuals();
    }

    internal NormRect Crop
    {
        get => _crop;
        set
        {
            _crop = value;
            UpdateVisuals();
        }
    }

    private void OnViewChanged(object? sender, EventArgs e) => UpdateVisuals();

    private Point ToView(double u, double v) =>
        _viewer is null ? default : _viewer.ImageToView(u * ImageWidth, v * ImageHeight);

    internal void UpdateVisuals()
    {
        if (_viewer is null || ImageWidth <= 0 || ImageHeight <= 0)
        {
            return;
        }
        Point a = ToView(_crop.X, _crop.Y);
        Point b = ToView(_crop.X + _crop.W, _crop.Y + _crop.H);
        double left = Math.Min(a.X, b.X);
        double top = Math.Min(a.Y, b.Y);
        double w = Math.Max(1.0, Math.Abs(b.X - a.X));
        double h = Math.Max(1.0, Math.Abs(b.Y - a.Y));
        _outer.Rect = new Rect(0, 0, Math.Max(1.0, ActualWidth), Math.Max(1.0, ActualHeight));
        _inner.Rect = new Rect(left, top, w, h);
        _border.Width = w;
        _border.Height = h;
        SetLeft(_border, left);
        SetTop(_border, top);
        for (int i = 0; i < 2; ++i)
        {
            double fx = left + w * (i + 1) / 3.0;
            double fy = top + h * (i + 1) / 3.0;
            _grid[i].X1 = fx;
            _grid[i].X2 = fx;
            _grid[i].Y1 = top;
            _grid[i].Y2 = top + h;
            _grid[i + 2].X1 = left;
            _grid[i + 2].X2 = left + w;
            _grid[i + 2].Y1 = fy;
            _grid[i + 2].Y2 = fy;
        }
        Point[] pts = HandlePoints(left, top, w, h);
        for (int i = 0; i < 8; ++i)
        {
            SetLeft(_handles[i], pts[i].X - HandleSize / 2);
            SetTop(_handles[i], pts[i].Y - HandleSize / 2);
        }
    }

    private static Point[] HandlePoints(double l, double t, double w, double h) => new[]
    {
        new Point(l, t), new Point(l + w / 2, t), new Point(l + w, t), new Point(l + w, t + h / 2),
        new Point(l + w, t + h), new Point(l + w / 2, t + h), new Point(l, t + h), new Point(l, t + h / 2),
    };

    private int HitTest(Point p)
    {
        if (_viewer is null)
        {
            return -1;
        }
        Point a = ToView(_crop.X, _crop.Y);
        Point b = ToView(_crop.X + _crop.W, _crop.Y + _crop.H);
        double l = Math.Min(a.X, b.X), t = Math.Min(a.Y, b.Y), w = Math.Abs(b.X - a.X), h = Math.Abs(b.Y - a.Y);
        Point[] pts = HandlePoints(l, t, w, h);
        int best = -1;
        double bestD = HitRadius;
        for (int i = 0; i < 8; ++i)
        {
            double d = Math.Max(Math.Abs(p.X - pts[i].X), Math.Abs(p.Y - pts[i].Y));
            // Corners win over edge midpoints at equal distance.
            if (d < bestD || (d <= bestD && i % 2 == 0 && best % 2 == 1))
            {
                bestD = d;
                best = i;
            }
        }
        if (best >= 0)
        {
            return best;
        }
        // Edges anywhere along their length.
        bool insideX = p.X > l && p.X < l + w;
        bool insideY = p.Y > t && p.Y < t + h;
        if (insideX && Math.Abs(p.Y - t) < HitRadius / 2) return 1;
        if (insideY && Math.Abs(p.X - (l + w)) < HitRadius / 2) return 3;
        if (insideX && Math.Abs(p.Y - (t + h)) < HitRadius / 2) return 5;
        if (insideY && Math.Abs(p.X - l) < HitRadius / 2) return 7;
        return insideX && insideY ? 8 : -1;
    }

    private void OnPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        if (_viewer is null)
        {
            return;
        }
        PointerPoint point = e.GetCurrentPoint(this);
        if (point.Properties.IsMiddleButtonPressed || point.Properties.IsRightButtonPressed)
        {
            _panning = CapturePointer(e.Pointer);
            _panLast = point.Position;
            e.Handled = true;
            return;
        }
        if (!point.Properties.IsLeftButtonPressed)
        {
            return;
        }
        int handle = HitTest(point.Position);
        if (handle < 0)
        {
            e.Handled = true;
            return;
        }
        _dragHandle = handle;
        _dragStart = _crop;
        _dragOrigin = _viewer.ViewToImage(point.Position);
        CapturePointer(e.Pointer);
        e.Handled = true;
    }

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (_viewer is null)
        {
            return;
        }
        Point pos = e.GetCurrentPoint(this).Position;
        if (_panning)
        {
            _viewer.PanByDips(pos.X - _panLast.X, pos.Y - _panLast.Y);
            _panLast = pos;
            return;
        }
        if (_dragHandle < 0)
        {
            InputSystemCursorShape shape = HitTest(pos) switch
            {
                0 or 4 => InputSystemCursorShape.SizeNorthwestSoutheast,
                2 or 6 => InputSystemCursorShape.SizeNortheastSouthwest,
                1 or 5 => InputSystemCursorShape.SizeNorthSouth,
                3 or 7 => InputSystemCursorShape.SizeWestEast,
                8 => InputSystemCursorShape.SizeAll,
                _ => InputSystemCursorShape.Arrow,
            };
            if (shape != _cursorShape)
            {
                _cursorShape = shape;
                ProtectedCursor = InputSystemCursor.Create(shape);
            }
            return;
        }
        Point img = _viewer.ViewToImage(pos);
        _crop = DragTo(img.X - _dragOrigin.X, img.Y - _dragOrigin.Y);
        UpdateVisuals();
        CropChanging?.Invoke(_crop);
    }

    private void OnPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (_panning)
        {
            _panning = false;
            ReleasePointerCapture(e.Pointer);
            return;
        }
        if (_dragHandle >= 0)
        {
            ReleasePointerCapture(e.Pointer);
            EndDrag(commit: true);
        }
    }

    private void EndDrag(bool commit)
    {
        _panning = false;
        if (_dragHandle < 0)
        {
            return;
        }
        _dragHandle = -1;
        if (commit)
        {
            CropCommitted?.Invoke(_crop);
        }
    }

    private void OnPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        PointerPoint p = e.GetCurrentPoint(this);
        if (_viewer is not null && !p.Properties.IsHorizontalMouseWheel)
        {
            _viewer.ZoomByWheel(p.Properties.MouseWheelDelta, p.Position);
            e.Handled = true;
        }
    }

    /// <summary>New rectangle for a drag of (dx, dy) image pixels from the drag start.</summary>
    private NormRect DragTo(double dx, double dy)
    {
        double W = ImageWidth, H = ImageHeight;
        double l = _dragStart.X * W, t = _dragStart.Y * H;
        double r = (_dragStart.X + _dragStart.W) * W, b = (_dragStart.Y + _dragStart.H) * H;
        double min = Math.Min(MinCropPixels, Math.Min(W, H) / 4.0);
        if (_dragHandle == 8)
        {
            double w0 = r - l, h0 = b - t;
            double nl = Clamp(l + dx, 0.0, W - w0);
            double nt = Clamp(t + dy, 0.0, H - h0);
            return Normalize(nl, nt, nl + w0, nt + h0);
        }
        bool moveL = _dragHandle is 0 or 6 or 7;
        bool moveR = _dragHandle is 2 or 3 or 4;
        bool moveT = _dragHandle is 0 or 1 or 2;
        bool moveB = _dragHandle is 4 or 5 or 6;
        if (moveL) l = Clamp(l + dx, 0.0, r - min);
        if (moveR) r = Clamp(r + dx, l + min, W);
        if (moveT) t = Clamp(t + dy, 0.0, b - min);
        if (moveB) b = Clamp(b + dy, t + min, H);
        double a = AspectRatio;
        if (a > 0)
        {
            double w = r - l, h = b - t;
            bool corner = _dragHandle % 2 == 0;
            if (corner)
            {
                // Follow the larger relative change, anchored at the opposite corner.
                if (w / a > h) h = w / a; else w = h * a;
                double ax = moveL ? r : l, ay = moveT ? b : t;
                double maxW = moveL ? ax : W - ax;
                double maxH = moveT ? ay : H - ay;
                double s = Math.Min(1.0, Math.Min(maxW / w, maxH / h));
                w *= s;
                h *= s;
                l = moveL ? ax - w : ax;
                r = l + w;
                t = moveT ? ay - h : ay;
                b = t + h;
            }
            else if (moveL || moveR)
            {
                // Horizontal edge drag: height follows, centred vertically.
                double cy = (t + b) / 2;
                h = w / a;
                double s = Math.Min(1.0, Math.Min(H / h, 2.0 * Math.Min(cy, H - cy) / h));
                h *= s;
                w = h * a;
                if (moveL) l = r - w; else r = l + w;
                t = cy - h / 2;
                b = cy + h / 2;
            }
            else
            {
                double cx = (l + r) / 2;
                w = h * a;
                double s = Math.Min(1.0, Math.Min(W / w, 2.0 * Math.Min(cx, W - cx) / w));
                w *= s;
                h = w / a;
                if (moveT) t = b - h; else b = t + h;
                l = cx - w / 2;
                r = cx + w / 2;
            }
        }
        return Normalize(l, t, r, b);
    }

    /// <summary>Clamp that never throws: an empty range yields its lower bound.</summary>
    private static double Clamp(double v, double lo, double hi) => hi < lo ? lo : Math.Min(Math.Max(v, lo), hi);

    private NormRect Normalize(double l, double t, double r, double b)
    {
        double W = Math.Max(1.0, ImageWidth), H = Math.Max(1.0, ImageHeight);
        l = Clamp(l, 0.0, W - 1.0);
        r = Clamp(r, l + 1.0, W);
        t = Clamp(t, 0.0, H - 1.0);
        b = Clamp(b, t + 1.0, H);
        return new NormRect((float)(l / W), (float)(t / H), (float)((r - l) / W), (float)((b - t) / H));
    }
}
