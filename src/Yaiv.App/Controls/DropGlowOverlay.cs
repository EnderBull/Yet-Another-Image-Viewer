// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Windows.UI;
using Windows.UI.ViewManagement;
using ShapePath = Microsoft.UI.Xaml.Shapes.Path;

namespace Yaiv.App.Controls;

/// <summary>
/// Phase 7C welcome polish: window-wide drag &amp; drop hint. While files or folders from outside
/// the app are dragged over the window, a soft cyan → royal blue → violet inner glow lines the
/// four inner edges of the whole window (welcome page, thumbnail gallery and single-picture viewer
/// alike).
/// <para>
/// The glow is built from several stacked <see cref="ShapePath"/> rings. Every ring is the window
/// rectangle minus an inner rounded contour (even-odd fill); the rings get deeper and fainter from
/// the edge inwards, so together they read as a feathered light band instead of a hard border.
/// Each inner contour is displaced by a few slow, seamless sine waves (whole number of periods
/// around the perimeter) and a gentle breathing term, then smoothed with Catmull-Rom → cubic
/// Bézier segments, which gives the band its slightly irregular, organic rise and fall.
/// </para>
/// <para>
/// Cost: the ring geometry is rebuilt at about 30 Hz and the opacity eased per frame only while
/// the glow is visible (fade in ≈200 ms, fade out ≈220 ms). Once the fade-out completes the
/// <see cref="CompositionTarget.Rendering"/> handler is removed, the geometries are released and
/// the control is collapsed: zero idle cost. Never hit-testable. It derives from
/// <see cref="Canvas"/> so its full-window ring geometry never feeds back into the measure of
/// the root grid's Auto rows (a Canvas always desires 0 × 0 but is arranged to the full cell).
/// </para>
/// Windows-only UI: statically written, to be verified on Windows 11.
/// </summary>
public sealed partial class DropGlowOverlay : Canvas
{
    private const double FadeInSeconds = 0.20;
    private const double FadeOutSeconds = 0.22;
    private const double GeometryIntervalSeconds = 1.0 / 30.0;
    private const double SampleSpacing = 44.0;  // DIPs between contour samples
    private const int MinSamples = 48;
    private const int MaxSamples = 200;

    // 14 finely stepped rings with restrained, smooth exponential falloff: eliminates visible
    // contour stair-steps while keeping the inner edge glow subtle and refined.
    private static readonly double[] LayerDepth =
    [
        1.00, 0.90, 0.80, 0.71, 0.62, 0.54, 0.46, 0.38, 0.31, 0.24, 0.18, 0.125, 0.08, 0.04,
    ];
    private static readonly double[] LayerAlpha =
    [
        0.014, 0.017, 0.021, 0.025, 0.030, 0.036, 0.042, 0.050, 0.058, 0.068, 0.080, 0.095, 0.115, 0.145,
    ];

    private static readonly Color Cyan = Color.FromArgb(0xFF, 0x14, 0xBA, 0xFA);
    private static readonly Color Royal = Color.FromArgb(0xFF, 0x2B, 0x6B, 0xFF);
    private static readonly Color Violet = Color.FromArgb(0xFF, 0x8B, 0x46, 0xFF);

    private readonly ShapePath[] _layers = new ShapePath[LayerDepth.Length];
    private readonly LinearGradientBrush _brush;
    private readonly GradientStop _middleStop;
    private readonly Stopwatch _clock = new();

    private Point[] _samples = [];
    private bool _hooked;
    private bool _active;
    private double _intensity;
    private double _fadeFrom;
    private double _fadeStart;
    private double _lastGeometryTime = double.NegativeInfinity;
    private double _builtWidth;
    private double _builtHeight;
    private bool _geometryDirty = true;
    private bool _animate = true;
    private double _themeGain = 1.0;

    public DropGlowOverlay()
    {
        IsHitTestVisible = false;
        Visibility = Visibility.Collapsed;
        Opacity = 0;
        HorizontalAlignment = HorizontalAlignment.Stretch;
        VerticalAlignment = VerticalAlignment.Stretch;

        _middleStop = new GradientStop { Color = Royal, Offset = 0.5 };
        _brush = new LinearGradientBrush
        {
            MappingMode = BrushMappingMode.RelativeToBoundingBox,
            StartPoint = new Point(0, 0),
            EndPoint = new Point(1, 1),
        };
        _brush.GradientStops.Add(new GradientStop { Color = Cyan, Offset = 0.0 });
        _brush.GradientStops.Add(_middleStop);
        _brush.GradientStops.Add(new GradientStop { Color = Violet, Offset = 1.0 });

        for (int i = 0; i < _layers.Length; i++)
        {
            _layers[i] = new ShapePath
            {
                Fill = _brush,
                Opacity = LayerAlpha[i],
                IsHitTestVisible = false,
            };
            Children.Add(_layers[i]);
        }

        SizeChanged += (_, _) => _geometryDirty = true;
        ActualThemeChanged += (_, _) => UpdateThemeGain();
        Unloaded += (_, _) => Stop();
    }

    /// <summary>True while the glow is on screen (fading in, shown or fading out).</summary>
    public bool IsShowing => _hooked;

    /// <summary>Starts (or keeps) the glow. Cheap to call on every DragOver.</summary>
    public void Show()
    {
        if (_active)
        {
            return;
        }
        _animate = ReadAnimationsEnabled();
        UpdateThemeGain();
        BeginFade(active: true);
        Visibility = Visibility.Visible;
        _geometryDirty = true;
        Hook();
    }

    /// <summary>
    /// Fades the glow out. A <see cref="Show"/> right after (DragLeave bubbling up from a child
    /// immediately followed by DragOver on the next one) reverses the fade from where it is, and
    /// the ease-in curve keeps such a brief dip invisible.
    /// </summary>
    public void Hide()
    {
        if (!_active)
        {
            return;
        }
        BeginFade(active: false);
    }

    /// <summary>Stops at once without a fade (window closing).</summary>
    public void Stop()
    {
        Unhook();
        _active = false;
        _intensity = 0;
        Opacity = 0;
        Visibility = Visibility.Collapsed;
        foreach (ShapePath layer in _layers)
        {
            layer.Data = null;  // release the ring geometries while idle
        }
        _geometryDirty = true;
        _clock.Reset();
    }

    private void BeginFade(bool active)
    {
        _active = active;
        _fadeFrom = _intensity;
        if (!_clock.IsRunning)
        {
            _clock.Start();
        }
        _fadeStart = _clock.Elapsed.TotalSeconds;
    }

    private void Hook()
    {
        if (!_hooked)
        {
            _hooked = true;
            CompositionTarget.Rendering += OnRendering;
        }
    }

    private void Unhook()
    {
        if (_hooked)
        {
            _hooked = false;
            CompositionTarget.Rendering -= OnRendering;
        }
    }

    private void UpdateThemeGain()
    {
        // Light theme: keep the colours clear and luminous on the bright Mica, just a touch
        // less intense so the rim never looks heavy.
        _themeGain = ActualTheme == ElementTheme.Light ? 0.82 : 1.0;
    }

    private static bool ReadAnimationsEnabled()
    {
        try
        {
            return new UISettings().AnimationsEnabled;
        }
        catch (Exception)
        {
            return true;
        }
    }

    private void OnRendering(object? sender, object e)
    {
        double now = _clock.Elapsed.TotalSeconds;
        double duration = _active ? FadeInSeconds : FadeOutSeconds;
        double progress = Math.Clamp((now - _fadeStart) / duration, 0.0, 1.0);
        double eased = _active ? EaseOutCubic(progress) : EaseInOutCubic(progress);
        double target = _active ? 1.0 : 0.0;
        _intensity = _fadeFrom + (target - _fadeFrom) * eased;
        Opacity = _intensity * _themeGain;

        if (!_active && progress >= 1.0)
        {
            Stop();
            return;
        }

        (double width, double height) = ReadHostSize();
        if (width != _builtWidth || height != _builtHeight)
        {
            _geometryDirty = true;
        }
        if (_geometryDirty || (_animate && now - _lastGeometryTime >= GeometryIntervalSeconds))
        {
            Rebuild(width, height, _animate ? now : 0.0);
            _lastGeometryTime = now;
        }
    }

    private (double Width, double Height) ReadHostSize()
    {
        // Right after leaving Collapsed this control may not have been laid out yet; the parent
        // (the window's root grid) always has, so the very first frame already fits the window.
        double width = ActualWidth;
        double height = ActualHeight;
        if ((width <= 0 || height <= 0) && Parent is FrameworkElement parent)
        {
            width = parent.ActualWidth;
            height = parent.ActualHeight;
        }
        return (width, height);
    }

    private void Rebuild(double width, double height, double t)
    {
        _builtWidth = width;
        _builtHeight = height;
        _geometryDirty = false;
        if (width < 32 || height < 32)
        {
            foreach (ShapePath layer in _layers)
            {
                layer.Data = null;
            }
            return;
        }

        // Slow colour drift: the diagonal gradient sways a few degrees and the royal-blue
        // centre slides along it.
        double angle = Math.PI / 4.0 + 0.17 * Math.Sin(0.35 * t);
        double dx = 0.5 * Math.Cos(angle) * Math.Sqrt(2.0);
        double dy = 0.5 * Math.Sin(angle) * Math.Sqrt(2.0);
        _brush.StartPoint = new Point(0.5 - dx, 0.5 - dy);
        _brush.EndPoint = new Point(0.5 + dx, 0.5 + dy);
        _middleStop.Offset = 0.5 + 0.08 * Math.Sin(0.6 * t + 0.8);

        double thickness = Math.Clamp(Math.Min(width, height) * 0.022, 14.0, 24.0);
        double windowPerimeter = 2.0 * (width + height);
        int samples = Math.Clamp((int)Math.Round(windowPerimeter / SampleSpacing), MinSamples, MaxSamples);
        if (_samples.Length != samples)
        {
            _samples = new Point[samples];
        }

        // Whole numbers of periods around the perimeter keep the closed contour seamless; each
        // wave keeps at least 5–6 samples per period so it never aliases on huge windows.
        int k1 = Math.Max(2, (int)Math.Round(windowPerimeter / 620.0));
        int k2 = Math.Clamp((int)Math.Round(windowPerimeter / 280.0), 3, samples / 6);
        int k3 = Math.Clamp((int)Math.Round(windowPerimeter / 140.0), 5, samples / 5);
        double breath = 1.0 + 0.045 * Math.Sin(1.0 * t);

        for (int i = 0; i < _layers.Length; i++)
        {
            double depth = thickness * LayerDepth[i] * breath;
            double phase = i * 0.22;
            _layers[i].Data = BuildRing(width, height, depth, phase, t, k1, k2, k3);
        }
    }

    private PathGeometry BuildRing(double width, double height, double depth, double phase, double t,
                                   int k1, int k2, int k3)
    {
        // Inner rounded rectangle inset by the ring depth. Its corner radius is always larger
        // than the wave displacement, so the displaced contour can never fold over itself.
        double x0 = depth, y0 = depth, x1 = width - depth, y1 = height - depth;
        double innerW = Math.Max(2.0, x1 - x0);
        double innerH = Math.Max(2.0, y1 - y0);
        double radius = Math.Min(depth * 1.2 + 12.0, Math.Min(innerW, innerH) / 2.0);
        double straightW = innerW - 2.0 * radius;
        double straightH = innerH - 2.0 * radius;
        double arc = Math.PI * radius / 2.0;
        double perimeter = 2.0 * straightW + 2.0 * straightH + 4.0 * arc;

        int n = _samples.Length;
        for (int j = 0; j < n; j++)
        {
            double s = (double)j / n;
            (Point p, double nx, double ny) = PointOnRoundedRect(s * perimeter, x0, y0, straightW, straightH, radius, arc);
            double angle = 2.0 * Math.PI * s;
            double wave = 0.55 * Math.Sin(k1 * angle + 0.40 * t + phase)
                        + 0.30 * Math.Sin(k2 * angle - 0.65 * t + 1.5 * phase + 1.1)
                        + 0.15 * Math.Sin(k3 * angle + 1.00 * t + 2.1 * phase + 2.3);
            double offset = depth * 0.20 * wave;  // gentle organic ripple without exaggeration
            _samples[j] = new Point(p.X + nx * offset, p.Y + ny * offset);
        }

        var geometry = new PathGeometry { FillRule = FillRule.EvenOdd };

        // Outer figure: the window rectangle itself.
        var outer = new PathFigure { StartPoint = new Point(0, 0), IsClosed = true, IsFilled = true };
        var outerEdges = new PolyLineSegment();
        outerEdges.Points.Add(new Point(width, 0));
        outerEdges.Points.Add(new Point(width, height));
        outerEdges.Points.Add(new Point(0, height));
        outer.Segments.Add(outerEdges);
        geometry.Figures.Add(outer);

        // Inner figure: closed Catmull-Rom spline through the displaced samples.
        var inner = new PathFigure { StartPoint = _samples[0], IsClosed = true, IsFilled = true };
        var curve = new PolyBezierSegment();
        PointCollection points = curve.Points;
        for (int j = 0; j < n; j++)
        {
            Point p0 = _samples[(j - 1 + n) % n];
            Point p1 = _samples[j];
            Point p2 = _samples[(j + 1) % n];
            Point p3 = _samples[(j + 2) % n];
            points.Add(new Point(p1.X + (p2.X - p0.X) / 6.0, p1.Y + (p2.Y - p0.Y) / 6.0));
            points.Add(new Point(p2.X - (p3.X - p1.X) / 6.0, p2.Y - (p3.Y - p1.Y) / 6.0));
            points.Add(p2);
        }
        inner.Segments.Add(curve);
        geometry.Figures.Add(inner);
        return geometry;
    }

    /// <summary>
    /// Point at arc length <paramref name="u"/> along a rounded rectangle (clockwise from the
    /// start of the top edge) and the unit normal pointing into the rectangle.
    /// </summary>
    private static (Point Point, double Nx, double Ny) PointOnRoundedRect(
        double u, double x0, double y0, double straightW, double straightH, double r, double arc)
    {
        double left = x0, top = y0;
        double right = x0 + straightW + 2.0 * r, bottom = y0 + straightH + 2.0 * r;

        if (u < straightW)  // top edge →
        {
            return (new Point(left + r + u, top), 0, 1);
        }
        u -= straightW;
        if (u < arc)  // top-right corner
        {
            double a = -Math.PI / 2.0 + u / Math.Max(r, 1e-6);
            return Corner(right - r, top + r, a, r);
        }
        u -= arc;
        if (u < straightH)  // right edge ↓
        {
            return (new Point(right, top + r + u), -1, 0);
        }
        u -= straightH;
        if (u < arc)  // bottom-right corner
        {
            double a = u / Math.Max(r, 1e-6);
            return Corner(right - r, bottom - r, a, r);
        }
        u -= arc;
        if (u < straightW)  // bottom edge ←
        {
            return (new Point(right - r - u, bottom), 0, -1);
        }
        u -= straightW;
        if (u < arc)  // bottom-left corner
        {
            double a = Math.PI / 2.0 + u / Math.Max(r, 1e-6);
            return Corner(left + r, bottom - r, a, r);
        }
        u -= arc;
        if (u < straightH)  // left edge ↑
        {
            return (new Point(left, bottom - r - u), 1, 0);
        }
        u -= straightH;
        double last = Math.PI + Math.Min(u, arc) / Math.Max(r, 1e-6);  // top-left corner
        return Corner(left + r, top + r, last, r);

        static (Point, double, double) Corner(double cx, double cy, double a, double radius)
        {
            double c = Math.Cos(a), s = Math.Sin(a);
            return (new Point(cx + c * radius, cy + s * radius), -c, -s);
        }
    }

    private static double EaseOutCubic(double x) => 1.0 - Math.Pow(1.0 - x, 3.0);

    private static double EaseInOutCubic(double x)
        => x < 0.5 ? 4.0 * x * x * x : 1.0 - Math.Pow(-2.0 * x + 2.0, 3.0) / 2.0;
}
