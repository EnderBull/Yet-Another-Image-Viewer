// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q13): annotation drawing layer of the editor. Drawn over
// the ImageViewer (same bounds) while the "批注打码" tab is active: the left
// button draws brush strokes, arrows, rectangles, ellipses and mosaic / blur
// regions with live XAML feedback; a click with the text tool opens an inline
// TextBox. Finished shapes are converted to canvas-space EditAnnotations (the
// native pipeline renders them for real); their live shapes stay until the
// editor presents the preview containing them (no flicker). The wheel and
// middle / right button drags zoom / pan the viewer.
using System.Collections.Immutable;
using Microsoft.UI;
using Microsoft.UI.Input;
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

    private readonly List<Point> _points = new();     // view DIPs of the shape being drawn
    private readonly List<UIElement> _pending = new();
    private ImageViewer? _viewer;
    private Shape? _live;
    private Polygon? _liveHead;
    private bool _drawing;
    private bool _panning;
    private Point _panLast;
    private TextBox? _textBox;
    private NormPoint _textAnchor;

    public AnnotationOverlay()
    {
        Background = new SolidColorBrush(Colors.Transparent);
        IsTabStop = false;
        PointerPressed += OnPointerPressed;
        PointerMoved += OnPointerMoved;
        PointerReleased += OnPointerReleased;
        PointerCaptureLost += (_, _) => FinishShape(commit: _drawing);
        PointerWheelChanged += OnPointerWheelChanged;
        PointerEntered += (_, _) => ProtectedCursor = InputSystemCursor.Create(
            Tool == AnnotationKind.Text ? InputSystemCursorShape.IBeam : InputSystemCursorShape.Cross);
    }

    internal event Action<EditAnnotation>? AnnotationCreated;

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

    internal bool TextBackground { get; set; }

    /// <summary>Output-normalised -> canvas-normalised coordinates (undoes the crop).</summary>
    internal Func<NormPoint, NormPoint> OutputToCanvas { get; set; } = p => p;

    /// <summary>Long edge of the oriented picture in full-resolution pixels.</summary>
    internal double LongEdgePixels { get; set; } = 1000.0;

    /// <summary>Displayed output size in logical image pixels.</summary>
    internal double ImageWidth { get; set; }

    internal double ImageHeight { get; set; }

    internal bool IsBusy => _drawing || _textBox is not null;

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

    /// <summary>Drops the shape being drawn / the open text box without creating anything.</summary>
    internal void CancelInteraction()
    {
        _panning = false;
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
            ClearPending();  // their view positions are stale now
        }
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
            CloseTextBox(commit: true);  // a click outside the box confirms it
            return;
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
        if (!_drawing)
        {
            return;
        }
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
    }

    private void OnPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (_panning)
        {
            _panning = false;
            ReleasePointerCapture(e.Pointer);
            return;
        }
        if (_drawing)
        {
            ReleasePointerCapture(e.Pointer);  // raises PointerCaptureLost -> FinishShape(commit)
            FinishShape(commit: true);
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
            return null;  // a click is not a shape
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

    // ---- text ------------------------------------------------------------------------

    private void OpenTextBox(Point at)
    {
        _textAnchor = ToCanvas(at);
        double fontDips = Math.Clamp(FontSizeFraction * LongEdgePixels * ViewScale, 10.0, 160.0);
        var box = new TextBox
        {
            AcceptsReturn = true,
            TextWrapping = TextWrapping.NoWrap,
            MinWidth = 96,
            Padding = new Thickness(0),
            FontSize = fontDips,
            FontFamily = new FontFamily("Microsoft YaHei UI"),
            Foreground = ColorBrush,
            Background = new SolidColorBrush(Windows.UI.Color.FromArgb(0x40, 0, 0, 0)),
            BorderThickness = new Thickness(1),
            PlaceholderText = "输入文字，Enter 确认，Shift+Enter 换行",
        };
        box.KeyDown += OnTextKeyDown;
        box.LostFocus += (_, _) =>
        {
            if (ReferenceEquals(box, _textBox))
            {
                CloseTextBox(commit: true);
            }
        };
        SetLeft(box, at.X);
        SetTop(box, at.Y);
        Children.Add(box);
        _textBox = box;
        DispatcherQueue.TryEnqueue(() => box.Focus(FocusState.Programmatic));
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
        _textBox = null;
        string text = box.Text.Replace("\r\n", "\n").Replace('\r', '\n').TrimEnd();
        Children.Remove(box);
        if (commit && text.Length > 0)
        {
            AnnotationCreated?.Invoke(new EditAnnotation
            {
                Kind = AnnotationKind.Text,
                Points = ImmutableArray.Create(_textAnchor),
                Color = Color,
                Text = text,
                FontSize = FontSizeFraction,
                TextOutline = TextOutline,
                TextBackground = TextBackground,
            });
        }
    }
}
