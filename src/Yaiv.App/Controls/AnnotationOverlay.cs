// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 / 5.1 (decision Q13): unified canvas interaction layer for the editor.
//
// Sits above CropOverlay over the full straightened canvas:
//   - In Select/Crop mode (IsSelectMode = true):
//       1. Dragging any of the 8 resize handles or body of the selected annotation resizes / moves it;
//       2. Double-clicking a selected text annotation reopens an inline TextBox in place;
//       3. Clicking any existing annotation selects it (newest/topmost wins) and shows its 8 handles;
//       4. Clicking a crop handle / crop frame deselects any annotation and delegates smoothly to CropOverlay.
//   - In Draw mode (IsSelectMode = false):
//       1. Dragging a selected annotation's 8 handles still works immediately;
//       2. Left-drag draws a new brush / arrow / rectangle / ellipse / mosaic / blur annotation;
//       3. Left-click with the Text tool opens an inline TextBox.
//   - Mouse wheel and middle / right drag always zoom / pan the underlying ImageViewer.
using System.Collections.Immutable;
using Microsoft.UI;
using Microsoft.UI.Input;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;
using Windows.Foundation;
using Windows.System;
using Yaiv.App.Editing;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

public sealed class AnnotationOverlay : Canvas
{
    private const double MinDragDips = 3.0;
    private const double PointSpacingDips = 1.5;
    private const double HandleSize = 10.0;
    private const double HitRadius = 12.0;
    private const double MinBoxPixels = 14.0;

    private readonly List<Point> _points = new();     // view DIPs of the shape being drawn
    private readonly List<UIElement> _pending = new();
    private readonly Rectangle _selBorder;
    private readonly Rectangle[] _selHandles = new Rectangle[8];
    private readonly Dictionary<(string Text, int Px, bool Bg, int OutlineMilli), (float L, float T, float W, float H)> _textMeasureCache = new();

    private ImageViewer? _viewer;
    private CropOverlay? _cropLayer;
    private ImmutableList<EditAnnotation> _annotations = ImmutableList<EditAnnotation>.Empty;
    private int _selectedIndex = -1;

    private Shape? _live;
    private Polygon? _liveHead;
    private bool _drawing;
    private bool _panning;
    private bool _delegatingCrop;
    private Point _panLast;

    // Selection move / 8-handle resize state
    private int _selDragHandle = -1;   // 0..7 handles (clockwise from TL), 8 = move
    private EditAnnotation? _selDragOriginal;
    private NormRect _selDragStartBox;
    private Point _selDragOriginImg;
    private bool _selDragMoved;
    private EditAnnotation? _selDragLatest;
    private long _lastClickTicks;
    private int _lastClickedIndex = -1;

    private TextBox? _textBox;
    private NormPoint _textAnchor;
    private int _editingTextIndex = -1;
    private InputSystemCursorShape _cursorShape = InputSystemCursorShape.Arrow;

    public AnnotationOverlay()
    {
        Background = new SolidColorBrush(Colors.Transparent);
        IsTabStop = false;

        var accentStroke = new SolidColorBrush(Windows.UI.Color.FromArgb(0xFF, 0x26, 0xA8, 0xFF));
        _selBorder = new Rectangle
        {
            Stroke = accentStroke,
            StrokeThickness = 1.5,
            StrokeDashArray = new DoubleCollection { 4, 3 },
            IsHitTestVisible = false,
            Visibility = Visibility.Collapsed,
        };
        Children.Add(_selBorder);

        for (int i = 0; i < 8; ++i)
        {
            _selHandles[i] = new Rectangle
            {
                Width = HandleSize,
                Height = HandleSize,
                RadiusX = 5,
                RadiusY = 5,
                Fill = new SolidColorBrush(Colors.White),
                Stroke = accentStroke,
                StrokeThickness = 1.6,
                IsHitTestVisible = false,
                Visibility = Visibility.Collapsed,
            };
            Children.Add(_selHandles[i]);
        }

        PointerPressed += OnPointerPressed;
        PointerMoved += OnPointerMoved;
        PointerReleased += OnPointerReleased;
        PointerCaptureLost += OnPointerCaptureLost;
        PointerWheelChanged += OnPointerWheelChanged;
        SizeChanged += (_, _) => UpdateSelectionVisuals();
    }

    internal event Action<EditAnnotation>? AnnotationCreated;

    internal event Action<int>? SelectionChanged;

    internal event Action<int, EditAnnotation>? AnnotationChanging;

    internal event Action<int, EditAnnotation>? AnnotationCommitted;

    internal bool IsSelectMode { get; set; } = true;

    internal AnnotationKind Tool { get; set; } = AnnotationKind.Brush;

    internal Rgba8 Color { get; set; } = new(255, 59, 48, 255);

    /// <summary>Stroke width, fraction of the long edge of the oriented picture.</summary>
    internal float StrokeSize { get; set; } = 0.006f;

    /// <summary>Mosaic block / blur radius, fraction of the long edge.</summary>
    internal float Strength { get; set; } = 0.02f;

    /// <summary>Mosaic / blur painted as a brush stroke instead of a rectangle.</summary>
    internal bool RegionStroke { get; set; }

    internal bool Filled { get; set; }

    internal float FontSizeFraction { get; set; } = 0.04f;

    internal bool TextOutline { get; set; }

    internal float TextOutlineWidth { get; set; } = 0.06f;

    internal Rgba8 OutlineColor { get; set; } = new(0, 0, 0, 230);

    internal bool TextBackground { get; set; }

    internal Rgba8 BackgroundColor { get; set; } = new(0, 0, 0, 160);

    /// <summary>Output-normalised -> canvas-normalised coordinates (identity in unified mode).</summary>
    internal Func<NormPoint, NormPoint> OutputToCanvas { get; set; } = p => p;

    /// <summary>Long edge of the oriented picture in full-resolution pixels.</summary>
    internal double LongEdgePixels { get; set; } = 1000.0;

    /// <summary>Displayed output size in logical image pixels.</summary>
    internal double ImageWidth { get; set; }

    internal double ImageHeight { get; set; }

    internal bool IsBusy => _drawing || _selDragHandle >= 0 || _delegatingCrop || _textBox is not null;

    internal int SelectedIndex
    {
        get => _selectedIndex;
        set
        {
            int clamped = value >= 0 && value < _annotations.Count ? value : -1;
            if (clamped != _selectedIndex)
            {
                _selectedIndex = clamped;
                UpdateSelectionVisuals();
            }
        }
    }

    internal void SetCropDelegate(CropOverlay? crop) => _cropLayer = crop;

    internal void SetAnnotations(ImmutableList<EditAnnotation> annotations, int selectedIndex)
    {
        _annotations = annotations;
        _selectedIndex = selectedIndex >= 0 && selectedIndex < _annotations.Count ? selectedIndex : -1;
        UpdateSelectionVisuals();
    }

    internal void Attach(ImageViewer viewer)
    {
        Detach();
        _viewer = viewer;
        _viewer.ViewChanged += OnViewChanged;
    }

    internal void Detach()
    {
        CancelInteraction();
        ClearPending();
        _annotations = ImmutableList<EditAnnotation>.Empty;
        _selectedIndex = -1;
        HideSelectionVisuals();
        if (_viewer is not null)
        {
            _viewer.ViewChanged -= OnViewChanged;
            _viewer = null;
        }
    }

    /// <summary>Removes the live shapes of annotations that are now rendered natively.</summary>
    internal void ClearPending()
    {
        foreach (UIElement e in _pending)
        {
            Children.Remove(e);
        }
        _pending.Clear();
    }

    /// <summary>Drops any in-progress draw / drag / text box without committing.</summary>
    internal void CancelInteraction()
    {
        _panning = false;
        if (_delegatingCrop)
        {
            _delegatingCrop = false;
            _cropLayer?.EndExternalDrag(commit: false);
        }
        if (_selDragHandle >= 0)
        {
            EndSelectionDrag(commit: false);
        }
        if (_drawing)
        {
            FinishShape(commit: false);
        }
        CloseTextBox(commit: false);
    }

    /// <summary>Commits an open text box (before saving / switching tools).</summary>
    internal void CommitText() => CloseTextBox(commit: true);

    private void OnViewChanged(object? sender, EventArgs e)
    {
        if (_pending.Count > 0)
        {
            ClearPending();
        }
        UpdateSelectionVisuals();
    }

    private double ViewScale => _viewer?.ViewScaleDips ?? 1.0;

    private double StrokeDips => Math.Max(1.0, StrokeSize * LongEdgePixels * ViewScale);

    private Brush ColorBrush => new SolidColorBrush(Color.ToColor());

    private NormPoint ToCanvas(Point view)
    {
        if (_viewer is null || ImageWidth <= 0 || ImageHeight <= 0)
        {
            return default;
        }
        Point img = _viewer.ViewToImage(view);
        return OutputToCanvas(new NormPoint((float)(img.X / ImageWidth), (float)(img.Y / ImageHeight)));
    }

    private Point CanvasToView(float u, float v) =>
        _viewer is null ? default : _viewer.ImageToView(u * ImageWidth, v * ImageHeight);

    // ------------------------------------------------------------------ selection bounds & hit testing

    private NormRect ComputeBounds(EditAnnotation a)
    {
        double W = Math.Max(1.0, ImageWidth);
        double H = Math.Max(1.0, ImageHeight);
        if (a.Kind == AnnotationKind.Text && a.Points.Length >= 1)
        {
            NormPoint anchor = a.Points[0];
            double scale = Math.Max(0.05, ViewScale);
            double fontPx = Math.Max(4.0, a.FontSize * LongEdgePixels);
            string txt = string.IsNullOrEmpty(a.Text) ? "请输入…" : a.Text;
            float outlineFrac = a.TextOutline ? (a.TextOutlineWidth > 0f ? a.TextOutlineWidth : 0.06f) : 0f;

            // Measure via the exact same native DirectWrite rasteriser that draws the pixels,
            // capped to [16..256] px and scaled linearly so even 100 MP images measure in <0.5 ms.
            float samplePx = (float)Math.Clamp(fontPx, 16.0, 256.0);
            int keyPx = (int)Math.Round(samplePx);
            int keyOutline = (int)Math.Round(outlineFrac * 1000f);
            var key = (txt, keyPx, a.TextBackground, keyOutline);
            if (!_textMeasureCache.TryGetValue(key, out var measured))
            {
                if (NativeEdit.TryMeasureText(txt, samplePx, a.TextBackground, outlineFrac,
                                              out float ml, out float mt, out float mw, out float mh))
                {
                    measured = (ml, mt, mw, mh);
                }
                else
                {
                    measured = (0f, 0f, samplePx * Math.Max(1, txt.Length) * 0.8f, samplePx * 1.2f);
                }
                if (_textMeasureCache.Count >= 64)
                {
                    _textMeasureCache.Clear();
                }
                _textMeasureCache[key] = measured;
            }

            double k = fontPx / samplePx;
            double padImg = 2.5 / scale;  // tiny visual breathing margin around the tight ink
            double xPx = anchor.X * W + measured.L * k - padImg;
            double yPx = anchor.Y * H + measured.T * k - padImg;
            double textW = Math.Max(measured.W * k + padImg * 2.0, 18.0 / scale);
            double textH = Math.Max(measured.H * k + padImg * 2.0, 14.0 / scale);
            return new NormRect((float)(xPx / W), (float)(yPx / H), (float)(textW / W), (float)(textH / H));
        }

        if (a.Points.Length == 0)
        {
            return new NormRect(0f, 0f, 0.05f, 0.05f);
        }
        float minX = a.Points[0].X, maxX = minX;
        float minY = a.Points[0].Y, maxY = minY;
        for (int i = 1; i < a.Points.Length; ++i)
        {
            NormPoint pt = a.Points[i];
            if (pt.X < minX) minX = pt.X;
            if (pt.X > maxX) maxX = pt.X;
            if (pt.Y < minY) minY = pt.Y;
            if (pt.Y > maxY) maxY = pt.Y;
        }
        double padPx = a.Kind is AnnotationKind.Brush or AnnotationKind.Arrow || a.StrokeRegion
            ? Math.Max(a.Size * LongEdgePixels * 0.5, 6.0 / Math.Max(0.1, ViewScale))
            : 0.0;
        double minSpanPx = Math.Max(MinBoxPixels, 16.0 / Math.Max(0.1, ViewScale));
        double wPx = (maxX - minX) * W + padPx * 2.0;
        double hPx = (maxY - minY) * H + padPx * 2.0;
        double cx = (minX + maxX) * 0.5 * W;
        double cy = (minY + maxY) * 0.5 * H;
        wPx = Math.Max(wPx, minSpanPx);
        hPx = Math.Max(hPx, minSpanPx);
        return new NormRect((float)((cx - wPx * 0.5) / W), (float)((cy - hPx * 0.5) / H),
                            (float)(wPx / W), (float)(hPx / H));
    }

    private Rect GetViewRect(NormRect nr)
    {
        Point a = CanvasToView(nr.X, nr.Y);
        Point b = CanvasToView(nr.X + nr.W, nr.Y + nr.H);
        double l = Math.Min(a.X, b.X);
        double t = Math.Min(a.Y, b.Y);
        double w = Math.Max(10.0, Math.Abs(b.X - a.X));
        double h = Math.Max(10.0, Math.Abs(b.Y - a.Y));
        return new Rect(l, t, w, h);
    }

    private static Point[] HandlePoints(Rect r) => new[]
    {
        new Point(r.X, r.Y),
        new Point(r.X + r.Width / 2, r.Y),
        new Point(r.X + r.Width, r.Y),
        new Point(r.X + r.Width, r.Y + r.Height / 2),
        new Point(r.X + r.Width, r.Y + r.Height),
        new Point(r.X + r.Width / 2, r.Y + r.Height),
        new Point(r.X, r.Y + r.Height),
        new Point(r.X, r.Y + r.Height / 2),
    };

    internal void UpdateSelectionVisuals()
    {
        if (_viewer is null || ImageWidth <= 0 || ImageHeight <= 0 ||
            _selectedIndex < 0 || _selectedIndex >= _annotations.Count)
        {
            HideSelectionVisuals();
            return;
        }
        EditAnnotation target = _selDragHandle >= 0 && _selDragLatest is not null
            ? _selDragLatest
            : _annotations[_selectedIndex];
        Rect r = GetViewRect(ComputeBounds(target));
        _selBorder.Width = r.Width;
        _selBorder.Height = r.Height;
        SetLeft(_selBorder, r.X);
        SetTop(_selBorder, r.Y);
        _selBorder.Visibility = Visibility.Visible;

        Point[] pts = HandlePoints(r);
        for (int i = 0; i < 8; ++i)
        {
            SetLeft(_selHandles[i], pts[i].X - HandleSize / 2);
            SetTop(_selHandles[i], pts[i].Y - HandleSize / 2);
            _selHandles[i].Visibility = Visibility.Visible;
        }
    }

    private void HideSelectionVisuals()
    {
        _selBorder.Visibility = Visibility.Collapsed;
        for (int i = 0; i < 8; ++i)
        {
            _selHandles[i].Visibility = Visibility.Collapsed;
        }
    }

    private int HitTestSelectedHandles(Point viewPos)
    {
        if (_viewer is null || _selectedIndex < 0 || _selectedIndex >= _annotations.Count)
        {
            return -1;
        }
        Rect r = GetViewRect(ComputeBounds(_annotations[_selectedIndex]));
        Point[] pts = HandlePoints(r);
        int best = -1;
        double bestD = HitRadius;
        for (int i = 0; i < 8; ++i)
        {
            double d = Math.Max(Math.Abs(viewPos.X - pts[i].X), Math.Abs(viewPos.Y - pts[i].Y));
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
        bool inX = viewPos.X >= r.X - 4 && viewPos.X <= r.X + r.Width + 4;
        bool inY = viewPos.Y >= r.Y - 4 && viewPos.Y <= r.Y + r.Height + 4;
        return inX && inY ? 8 : -1;
    }

    private int HitTestAnnotation(Point viewPos)
    {
        if (_viewer is null || ImageWidth <= 0 || ImageHeight <= 0 || _annotations.Count == 0)
        {
            return -1;
        }
        double scale = Math.Max(0.1, ViewScale);
        for (int i = _annotations.Count - 1; i >= 0; --i)
        {
            EditAnnotation a = _annotations[i];
            if (a.Kind == AnnotationKind.Brush || a.StrokeRegion)
            {
                double tol = Math.Max(a.Size * LongEdgePixels * scale * 0.5 + 8.0, 10.0);
                if (HitTestPolyline(a.Points, viewPos, tol))
                {
                    return i;
                }
            }
            else if (a.Kind == AnnotationKind.Arrow && a.Points.Length >= 2)
            {
                double tol = Math.Max(a.Size * LongEdgePixels * scale * 0.5 + 10.0, 12.0);
                Point p0 = CanvasToView(a.Points[0].X, a.Points[0].Y);
                Point p1 = CanvasToView(a.Points[1].X, a.Points[1].Y);
                if (DistanceToSegment(viewPos, p0, p1) <= tol)
                {
                    return i;
                }
            }
            else
            {
                Rect r = GetViewRect(ComputeBounds(a));
                if (viewPos.X >= r.X - 6 && viewPos.X <= r.X + r.Width + 6 &&
                    viewPos.Y >= r.Y - 6 && viewPos.Y <= r.Y + r.Height + 6)
                {
                    return i;
                }
            }
        }
        return -1;
    }

    private bool HitTestPolyline(ImmutableArray<NormPoint> pts, Point viewPos, double tol)
    {
        if (pts.Length == 0)
        {
            return false;
        }
        if (pts.Length == 1)
        {
            Point p = CanvasToView(pts[0].X, pts[0].Y);
            return Math.Sqrt((viewPos.X - p.X) * (viewPos.X - p.X) + (viewPos.Y - p.Y) * (viewPos.Y - p.Y)) <= tol;
        }
        Point prev = CanvasToView(pts[0].X, pts[0].Y);
        for (int i = 1; i < pts.Length; ++i)
        {
            Point cur = CanvasToView(pts[i].X, pts[i].Y);
            if (DistanceToSegment(viewPos, prev, cur) <= tol)
            {
                return true;
            }
            prev = cur;
        }
        return false;
    }

    private static double DistanceToSegment(Point p, Point a, Point b)
    {
        double dx = b.X - a.X;
        double dy = b.Y - a.Y;
        double len2 = dx * dx + dy * dy;
        if (len2 < 1e-6)
        {
            double ux = p.X - a.X, uy = p.Y - a.Y;
            return Math.Sqrt(ux * ux + uy * uy);
        }
        double t = Math.Clamp(((p.X - a.X) * dx + (p.Y - a.Y) * dy) / len2, 0.0, 1.0);
        double rx = p.X - (a.X + t * dx), ry = p.Y - (a.Y + t * dy);
        return Math.Sqrt(rx * rx + ry * ry);
    }

    private void SetCursor(InputSystemCursorShape shape)
    {
        if (shape != _cursorShape)
        {
            _cursorShape = shape;
            ProtectedCursor = InputSystemCursor.Create(shape);
        }
    }

    private static InputSystemCursorShape CursorForHandle(int handle) => handle switch
    {
        0 or 4 => InputSystemCursorShape.SizeNorthwestSoutheast,
        2 or 6 => InputSystemCursorShape.SizeNortheastSouthwest,
        1 or 5 => InputSystemCursorShape.SizeNorthSouth,
        3 or 7 => InputSystemCursorShape.SizeWestEast,
        8 => InputSystemCursorShape.SizeAll,
        _ => InputSystemCursorShape.Arrow,
    };

    // ------------------------------------------------------------------ pointer events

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
        e.Handled = true;
        if (_textBox is not null)
        {
            CloseTextBox(commit: true);
            return;
        }

        // Priority 1: handles of the currently selected annotation (always interactive!)
        int selHit = HitTestSelectedHandles(point.Position);
        if (selHit >= 0 && (IsSelectMode || selHit < 8))
        {
            long now = Environment.TickCount64;
            if (selHit == 8 && _selectedIndex == _lastClickedIndex && now - _lastClickTicks <= 420 &&
                _selectedIndex >= 0 && _selectedIndex < _annotations.Count &&
                _annotations[_selectedIndex].Kind == AnnotationKind.Text)
            {
                _lastClickTicks = 0;
                OpenTextBoxForEdit(_selectedIndex, _annotations[_selectedIndex]);
                return;
            }
            _lastClickTicks = now;
            _lastClickedIndex = _selectedIndex;
            BeginSelectionDrag(selHit, point.Position, e.Pointer);
            return;
        }

        if (IsSelectMode)
        {
            // Priority 2: click any existing annotation to select & drag it
            int hitIdx = HitTestAnnotation(point.Position);
            if (hitIdx >= 0)
            {
                _selectedIndex = hitIdx;
                _lastClickTicks = Environment.TickCount64;
                _lastClickedIndex = hitIdx;
                UpdateSelectionVisuals();
                SelectionChanged?.Invoke(hitIdx);
                BeginSelectionDrag(8, point.Position, e.Pointer);
                return;
            }

            // Priority 3: deselect any annotation and delegate to CropOverlay
            if (_selectedIndex >= 0)
            {
                _selectedIndex = -1;
                HideSelectionVisuals();
                SelectionChanged?.Invoke(-1);
            }
            if (_cropLayer is not null && _cropLayer.BeginExternalDrag(point.Position))
            {
                _delegatingCrop = true;
                CapturePointer(e.Pointer);
            }
            return;
        }

        // Drawing mode: deselect current item and start drawing a new annotation
        if (_selectedIndex >= 0)
        {
            _selectedIndex = -1;
            HideSelectionVisuals();
            SelectionChanged?.Invoke(-1);
        }
        if (Tool == AnnotationKind.Text)
        {
            OpenTextBox(point.Position);
            return;
        }
        _points.Clear();
        _points.Add(point.Position);
        _drawing = CapturePointer(e.Pointer);
        CreateLiveShape();
        UpdateLiveShape();
    }

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        Point pos = e.GetCurrentPoint(this).Position;
        if (_panning && _viewer is not null)
        {
            _viewer.PanByDips(pos.X - _panLast.X, pos.Y - _panLast.Y);
            _panLast = pos;
            return;
        }
        if (_delegatingCrop)
        {
            _cropLayer?.UpdateExternalDrag(pos);
            return;
        }
        if (_selDragHandle >= 0)
        {
            UpdateSelectionDrag(pos);
            return;
        }
        if (_drawing)
        {
            bool freehand = Tool == AnnotationKind.Brush || (IsRegionTool && RegionStroke);
            if (freehand)
            {
                Point last = _points[^1];
                if (Math.Abs(pos.X - last.X) + Math.Abs(pos.Y - last.Y) < PointSpacingDips)
                {
                    return;
                }
                _points.Add(pos);
            }
            else if (_points.Count == 1)
            {
                _points.Add(pos);
            }
            else
            {
                _points[^1] = pos;
            }
            UpdateLiveShape();
            return;
        }

        // Hover cursor feedback
        int selHit = HitTestSelectedHandles(pos);
        if (selHit >= 0 && (IsSelectMode || selHit < 8))
        {
            SetCursor(CursorForHandle(selHit));
            return;
        }
        if (IsSelectMode)
        {
            if (HitTestAnnotation(pos) >= 0)
            {
                SetCursor(InputSystemCursorShape.SizeAll);
                return;
            }
            if (_cropLayer is not null)
            {
                int cropHit = _cropLayer.HitTestPoint(pos);
                SetCursor(_cropLayer.CursorForHit(cropHit));
                return;
            }
            SetCursor(InputSystemCursorShape.Arrow);
        }
        else
        {
            SetCursor(Tool == AnnotationKind.Text ? InputSystemCursorShape.IBeam : InputSystemCursorShape.Cross);
        }
    }

    private void OnPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (_panning)
        {
            _panning = false;
            ReleasePointerCapture(e.Pointer);
            return;
        }
        if (_delegatingCrop)
        {
            _delegatingCrop = false;
            ReleasePointerCapture(e.Pointer);
            _cropLayer?.EndExternalDrag(commit: true);
            return;
        }
        if (_selDragHandle >= 0)
        {
            ReleasePointerCapture(e.Pointer);
            EndSelectionDrag(commit: true);
            return;
        }
        if (_drawing)
        {
            ReleasePointerCapture(e.Pointer);
            FinishShape(commit: true);
        }
    }

    private void OnPointerCaptureLost(object sender, PointerRoutedEventArgs e)
    {
        if (_delegatingCrop)
        {
            _delegatingCrop = false;
            _cropLayer?.EndExternalDrag(commit: true);
        }
        if (_selDragHandle >= 0)
        {
            EndSelectionDrag(commit: true);
        }
        if (_drawing)
        {
            FinishShape(commit: true);
        }
        _panning = false;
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

    // ------------------------------------------------------------------ selection move & 8-handle resize

    private void BeginSelectionDrag(int handle, Point viewPos, Pointer pointer)
    {
        if (_viewer is null || _selectedIndex < 0 || _selectedIndex >= _annotations.Count)
        {
            return;
        }
        _selDragHandle = handle;
        _selDragOriginal = _annotations[_selectedIndex];
        _selDragStartBox = ComputeBounds(_selDragOriginal);
        _selDragOriginImg = _viewer.ViewToImage(viewPos);
        _selDragMoved = false;
        _selDragLatest = _selDragOriginal;
        CapturePointer(pointer);
    }

    private void UpdateSelectionDrag(Point viewPos)
    {
        if (_viewer is null || _selDragOriginal is null || ImageWidth <= 0 || ImageHeight <= 0)
        {
            return;
        }
        Point curImg = _viewer.ViewToImage(viewPos);
        double dxPx = curImg.X - _selDragOriginImg.X;
        double dyPx = curImg.Y - _selDragOriginImg.Y;
        if (!_selDragMoved && Math.Abs(dxPx) < 1.5 && Math.Abs(dyPx) < 1.5)
        {
            return;
        }
        _selDragMoved = true;

        double W = ImageWidth;
        double H = ImageHeight;
        EditAnnotation orig = _selDragOriginal;
        EditAnnotation updated;

        if (_selDragHandle == 8)
        {
            float du = (float)(dxPx / W);
            float dv = (float)(dyPx / H);
            // Keep at least part of the annotation inside canvas bounds.
            du = Math.Clamp(du, -_selDragStartBox.X, 1.0f - (_selDragStartBox.X + _selDragStartBox.W));
            dv = Math.Clamp(dv, -_selDragStartBox.Y, 1.0f - (_selDragStartBox.Y + _selDragStartBox.H));
            updated = orig.MapPoints(p => new NormPoint(Math.Clamp(p.X + du, 0f, 1f), Math.Clamp(p.Y + dv, 0f, 1f)));
        }
        else
        {
            double l0 = _selDragStartBox.X * W;
            double t0 = _selDragStartBox.Y * H;
            double r0 = (_selDragStartBox.X + _selDragStartBox.W) * W;
            double b0 = (_selDragStartBox.Y + _selDragStartBox.H) * H;
            double minPx = Math.Min(MinBoxPixels, Math.Min(W, H) * 0.25);

            bool moveL = _selDragHandle is 0 or 6 or 7;
            bool moveR = _selDragHandle is 2 or 3 or 4;
            bool moveT = _selDragHandle is 0 or 1 or 2;
            bool moveB = _selDragHandle is 4 or 5 or 6;

            double l1 = moveL ? Math.Clamp(l0 + dxPx, 0.0, r0 - minPx) : l0;
            double r1 = moveR ? Math.Clamp(r0 + dxPx, l0 + minPx, W) : r0;
            double t1 = moveT ? Math.Clamp(t0 + dyPx, 0.0, b0 - minPx) : t0;
            double b1 = moveB ? Math.Clamp(b0 + dyPx, t0 + minPx, H) : b0;

            float nl = (float)(l1 / W), nr = (float)(r1 / W);
            float nt = (float)(t1 / H), nb = (float)(b1 / H);

            if (orig.Kind == AnnotationKind.Text && orig.Points.Length >= 1)
            {
                double oldW = Math.Max(1.0, r0 - l0);
                double oldH = Math.Max(1.0, b0 - t0);
                double ratio = (moveT || moveB) ? (b1 - t1) / oldH : (r1 - l1) / oldW;
                float newFont = (float)Math.Clamp(orig.FontSize * ratio, 0.008, 0.25);
                float ax = Math.Clamp(orig.Points[0].X + (nl - _selDragStartBox.X), 0f, 1f);
                float ay = Math.Clamp(orig.Points[0].Y + (nt - _selDragStartBox.Y), 0f, 1f);
                updated = orig with
                {
                    Points = ImmutableArray.Create(new NormPoint(ax, ay)),
                    FontSize = newFont,
                };
            }
            else if (orig.Points.Length == 2 &&
                     (orig.Kind is AnnotationKind.Rectangle or AnnotationKind.Ellipse ||
                      (orig.Kind is AnnotationKind.Mosaic or AnnotationKind.Blur && !orig.StrokeRegion)))
            {
                updated = orig with
                {
                    Points = ImmutableArray.Create(new NormPoint(nl, nt), new NormPoint(nr, nb)),
                };
            }
            else
            {
                // Remap every polyline / arrow point linearly from original point bounds to resized box.
                float pl0 = orig.Points[0].X, pr0 = pl0, pt0 = orig.Points[0].Y, pb0 = pt0;
                for (int i = 1; i < orig.Points.Length; ++i)
                {
                    NormPoint pt = orig.Points[i];
                    if (pt.X < pl0) pl0 = pt.X;
                    if (pt.X > pr0) pr0 = pt.X;
                    if (pt.Y < pt0) pt0 = pt.Y;
                    if (pt.Y > pb0) pb0 = pt.Y;
                }
                float spanX = pr0 - pl0;
                float spanY = pb0 - pt0;
                updated = orig.MapPoints(pt =>
                {
                    float nx = spanX > 1e-5f ? nl + (pt.X - pl0) / spanX * (nr - nl) : (nl + nr) * 0.5f;
                    float ny = spanY > 1e-5f ? nt + (pt.Y - pt0) / spanY * (nb - nt) : (nt + nb) * 0.5f;
                    return new NormPoint(Math.Clamp(nx, 0f, 1f), Math.Clamp(ny, 0f, 1f));
                });
            }
        }

        _selDragLatest = updated;
        UpdateSelectionVisuals();
        AnnotationChanging?.Invoke(_selectedIndex, updated);
    }

    private void EndSelectionDrag(bool commit)
    {
        int idx = _selectedIndex;
        bool moved = _selDragMoved;
        EditAnnotation? latest = _selDragLatest;
        _selDragHandle = -1;
        _selDragOriginal = null;
        _selDragLatest = null;
        _selDragMoved = false;
        if (commit && moved && idx >= 0 && latest is not null)
        {
            AnnotationCommitted?.Invoke(idx, latest);
        }
        else
        {
            UpdateSelectionVisuals();
        }
    }

    // ------------------------------------------------------------------ live drawing

    private bool IsRegionTool => Tool is AnnotationKind.Mosaic or AnnotationKind.Blur;

    private void CreateLiveShape()
    {
        var regionStroke = new SolidColorBrush(Windows.UI.Color.FromArgb(0xE6, 0xFF, 0xFF, 0xFF));
        var regionFill = new SolidColorBrush(Windows.UI.Color.FromArgb(0x33, 0xFF, 0xFF, 0xFF));
        _liveHead = null;
        Shape shape;
        switch (Tool)
        {
            case AnnotationKind.Brush:
                shape = new Polyline
                {
                    Stroke = ColorBrush,
                    StrokeThickness = StrokeDips,
                    StrokeLineJoin = PenLineJoin.Round,
                    StrokeStartLineCap = PenLineCap.Round,
                    StrokeEndLineCap = PenLineCap.Round,
                };
                break;
            case AnnotationKind.Arrow:
                shape = new Line
                {
                    Stroke = ColorBrush,
                    StrokeThickness = StrokeDips,
                    StrokeStartLineCap = PenLineCap.Round,
                    StrokeEndLineCap = PenLineCap.Flat,
                };
                _liveHead = new Polygon { Fill = ColorBrush, IsHitTestVisible = false };
                Children.Add(_liveHead);
                break;
            case AnnotationKind.Rectangle:
                shape = new Rectangle { Stroke = ColorBrush, StrokeThickness = StrokeDips, Fill = Filled ? ColorBrush : null };
                break;
            case AnnotationKind.Ellipse:
                shape = new Ellipse { Stroke = ColorBrush, StrokeThickness = StrokeDips, Fill = Filled ? ColorBrush : null };
                break;
            default:  // mosaic / blur
                shape = RegionStroke
                    ? new Polyline
                    {
                        Stroke = regionFill,
                        StrokeThickness = StrokeDips,
                        StrokeLineJoin = PenLineJoin.Round,
                        StrokeStartLineCap = PenLineCap.Round,
                        StrokeEndLineCap = PenLineCap.Round,
                    }
                    : new Rectangle
                    {
                        Stroke = regionStroke,
                        StrokeThickness = 1.5,
                        StrokeDashArray = new DoubleCollection { 4, 3 },
                        Fill = regionFill,
                    };
                break;
        }
        shape.IsHitTestVisible = false;
        _live = shape;
        Children.Add(shape);
    }

    private void UpdateLiveShape()
    {
        if (_live is null || _points.Count == 0)
        {
            return;
        }
        Point a = _points[0];
        Point b = _points[^1];
        switch (_live)
        {
            case Polyline poly:
                var collection = new PointCollection();
                foreach (Point p in _points)
                {
                    collection.Add(p);
                }
                poly.Points = collection;
                break;
            case Line line:
                double len = Math.Sqrt((b.X - a.X) * (b.X - a.X) + (b.Y - a.Y) * (b.Y - a.Y));
                double head = Math.Min(Math.Max(StrokeDips * 4.5, 6.0), Math.Max(len, 1.0));
                double ux = len > 0 ? (b.X - a.X) / len : 1.0;
                double uy = len > 0 ? (b.Y - a.Y) / len : 0.0;
                line.X1 = a.X;
                line.Y1 = a.Y;
                line.X2 = b.X - ux * head * 0.6;
                line.Y2 = b.Y - uy * head * 0.6;
                if (_liveHead is not null)
                {
                    double bx = b.X - ux * head, by = b.Y - uy * head, half = head * 0.55;
                    _liveHead.Points = new PointCollection
                    {
                        b,
                        new Point(bx - uy * half, by + ux * half),
                        new Point(bx + uy * half, by - ux * half),
                    };
                }
                break;
            default:
                double left = Math.Min(a.X, b.X), top = Math.Min(a.Y, b.Y);
                _live.Width = Math.Abs(b.X - a.X);
                _live.Height = Math.Abs(b.Y - a.Y);
                SetLeft(_live, left);
                SetTop(_live, top);
                break;
        }
    }

    private void FinishShape(bool commit)
    {
        if (!_drawing)
        {
            return;
        }
        _drawing = false;
        Shape? live = _live;
        Polygon? head = _liveHead;
        _live = null;
        _liveHead = null;
        EditAnnotation? created = commit ? BuildAnnotation() : null;
        if (created is null)
        {
            if (live is not null)
            {
                Children.Remove(live);
            }
            if (head is not null)
            {
                Children.Remove(head);
            }
            _points.Clear();
            return;
        }
        if (live is not null)
        {
            _pending.Add(live);
        }
        if (head is not null)
        {
            _pending.Add(head);
        }
        _points.Clear();
        AnnotationCreated?.Invoke(created);
    }

    private EditAnnotation? BuildAnnotation()
    {
        if (_points.Count == 0 || _viewer is null)
        {
            return null;
        }
        Point a = _points[0];
        Point b = _points[^1];
        bool freehand = Tool == AnnotationKind.Brush || (IsRegionTool && RegionStroke);
        bool dragged = Math.Abs(b.X - a.X) >= MinDragDips || Math.Abs(b.Y - a.Y) >= MinDragDips;
        if (!freehand && !dragged)
        {
            return null;
        }
        ImmutableArray<NormPoint>.Builder pts = ImmutableArray.CreateBuilder<NormPoint>();
        if (freehand)
        {
            foreach (Point p in _points)
            {
                pts.Add(ToCanvas(p));
            }
        }
        else
        {
            pts.Add(ToCanvas(a));
            pts.Add(ToCanvas(b));
        }
        return new EditAnnotation
        {
            Kind = Tool,
            Points = pts.ToImmutable(),
            Color = Color,
            Size = StrokeSize,
            Strength = Strength,
            Filled = Filled && (Tool is AnnotationKind.Rectangle or AnnotationKind.Ellipse),
            StrokeRegion = IsRegionTool && RegionStroke,
        };
    }

    // ---- text (create & in-place re-edit) --------------------------------------------

    private void OpenTextBox(Point at)
    {
        _editingTextIndex = -1;
        _textAnchor = ToCanvas(at);
        OpenTextBoxCore(at, string.Empty, FontSizeFraction, Color, TextBackground, BackgroundColor);
    }

    private void OpenTextBoxForEdit(int index, EditAnnotation existing)
    {
        if (existing.Points.Length == 0)
        {
            return;
        }
        _editingTextIndex = index;
        _textAnchor = existing.Points[0];
        Point at = CanvasToView(_textAnchor.X, _textAnchor.Y);
        OpenTextBoxCore(at, existing.Text, existing.FontSize, existing.Color, existing.TextBackground, existing.BackgroundColor);
    }

    internal void UpdateLiveTextBoxStyle()
    {
        if (_textBox is null)
        {
            return;
        }
        double fontDips = Math.Clamp(FontSizeFraction * LongEdgePixels * ViewScale, 8.0, 240.0);
        _textBox.FontSize = fontDips;
        _textBox.Foreground = new SolidColorBrush(Color.ToColor());
        _textBox.Background = TextBackground
            ? new SolidColorBrush(BackgroundColor.ToColor())
            : new SolidColorBrush(Windows.UI.Color.FromArgb(0x38, 0, 0, 0));
    }

    private void OpenTextBoxCore(Point at, string initialText, float fontSizeFraction, Rgba8 color,
                                 bool hasBackground, Rgba8 bgColor)
    {
        double fontDips = Math.Clamp(fontSizeFraction * LongEdgePixels * ViewScale, 8.0, 240.0);
        var box = new TextBox
        {
            Text = initialText,
            AcceptsReturn = true,
            TextWrapping = TextWrapping.NoWrap,
            MinWidth = 0,
            MinHeight = 0,
            Padding = new Thickness(2, 0, 2, 0),
            FontSize = fontDips,
            FontFamily = new FontFamily("Microsoft YaHei UI"),
            FontWeight = FontWeights.SemiBold,
            Foreground = new SolidColorBrush(color.ToColor()),
            Background = hasBackground
                ? new SolidColorBrush(bgColor.ToColor())
                : new SolidColorBrush(Windows.UI.Color.FromArgb(0x38, 0, 0, 0)),
            BorderThickness = new Thickness(1),
            PlaceholderText = "请输入…",
        };
        box.Resources["TextControlThemePadding"] = new Thickness(2, 0, 2, 0);
        box.Resources["TextControlThemeMinHeight"] = 0.0;
        box.Resources["TextControlThemeMinWidth"] = 0.0;
        box.KeyDown += OnTextKeyDown;
        box.LostFocus += (_, _) =>
        {
            if (ReferenceEquals(box, _textBox))
            {
                CloseTextBox(commit: true);
            }
        };
        SetLeft(box, Math.Max(2, at.X - 3));
        SetTop(box, Math.Max(2, at.Y - 1));
        Children.Add(box);
        _textBox = box;
        DispatcherQueue.TryEnqueue(() =>
        {
            box.Focus(FocusState.Programmatic);
            if (initialText.Length > 0)
            {
                box.SelectAll();
            }
        });
    }

    private void OnTextKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key == VirtualKey.Escape)
        {
            CloseTextBox(commit: false);
            e.Handled = true;
        }
        else if (e.Key == VirtualKey.Enter)
        {
            bool shift = InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Shift)
                .HasFlag(Windows.UI.Core.CoreVirtualKeyStates.Down);
            if (!shift)
            {
                CloseTextBox(commit: true);
                e.Handled = true;
            }
        }
    }

    private void CloseTextBox(bool commit)
    {
        TextBox? box = _textBox;
        if (box is null)
        {
            return;
        }
        int editIdx = _editingTextIndex;
        _textBox = null;
        _editingTextIndex = -1;
        string text = box.Text.Replace("\r\n", "\n").Replace('\r', '\n').TrimEnd();
        Children.Remove(box);
        if (!commit || text.Length == 0)
        {
            return;
        }
        if (editIdx >= 0 && editIdx < _annotations.Count)
        {
            EditAnnotation updated = _annotations[editIdx] with { Text = text };
            AnnotationCommitted?.Invoke(editIdx, updated);
            return;
        }
        AnnotationCreated?.Invoke(new EditAnnotation
        {
            Kind = AnnotationKind.Text,
            Points = ImmutableArray.Create(_textAnchor),
            Color = Color,
            Text = text,
            FontSize = FontSizeFraction,
            TextOutline = TextOutline,
            TextOutlineWidth = TextOutlineWidth,
            OutlineColor = OutlineColor,
            TextBackground = TextBackground,
            BackgroundColor = BackgroundColor,
        });
    }
}
