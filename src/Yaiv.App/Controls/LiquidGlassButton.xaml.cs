// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Windows.UI;

namespace Yaiv.App.Controls;

/// <summary>
/// Floating Apple Liquid Glass button with:
/// <list type="bullet">
/// <item>Live real-time Lip-profile Snell refraction + chromatic dispersion + 34° specular rim + color spill.</item>
/// <item>Continuous distance-based proximity opacity (farther = lower opacity, smoothly fading to 0).</item>
/// <item>1:1 strict pointer-center alignment inside <see cref="MagneticRadius"/> with subtle follow lag,
/// and cubic ease-in-out non-linear glide on entering/exiting the capture zone.</item>
/// <item>Physical-pixel snapping so foreground glyphs stay razor-sharp during motion.</item>
/// </list>
/// </summary>
public sealed partial class LiquidGlassButton : UserControl
{
    private static readonly SolidColorBrush LightGlyphBrush = new(Color.FromArgb(0xF6, 0xFF, 0xFF, 0xFF));
    private static readonly SolidColorBrush DarkGlyphBrush = new(Color.FromArgb(0xE8, 0x11, 0x18, 0x27));

    private readonly InputCursor _handCursor = InputSystemCursor.Create(InputSystemCursorShape.Hand);

    private LiquidGlassLens? _lens;
    private Func<GlassBackdropSnapshot>? _backdropProvider;
    private FrameworkElement? _host;

    private MagneticMotionState _magnet = MagneticMotionState.CreateDefault();
    private double _targetOpacity;
    private double _currentOpacity;
    private double _targetScale = 1.0;
    private double _currentScale = 1.0;
    private double _scaleVelocity;
    private double _targetHoverGlow;
    private double _currentHoverGlow;
    private double _targetPressGlow;
    private double _currentPressGlow;
    private float _touchLocalDipX;
    private float _touchLocalDipY;

    private double _lastRenderedCenterX = double.NaN;
    private double _lastRenderedCenterY = double.NaN;
    private bool _lensDirty = true;

    private bool _pointerOver;
    private bool _pointerPressed;
    private bool _running;
    private TimeSpan _lastFrameTime;

    public LiquidGlassButton()
    {
        InitializeComponent();

        GlassShell.PointerEntered += OnPointerEntered;
        GlassShell.PointerMoved += OnPointerMoved;
        GlassShell.PointerExited += OnPointerExited;
        GlassShell.PointerPressed += OnPointerPressed;
        GlassShell.PointerReleased += OnPointerReleased;
        GlassShell.PointerCaptureLost += OnPointerCaptureLost;
        GlassShell.DoubleTapped += (_, e) => e.Handled = true;
        Unloaded += (_, _) => StopLoop();
    }

    public event EventHandler? Click;

    public string Glyph
    {
        get => IconGlyph.Glyph;
        set => IconGlyph.Glyph = value;
    }

    public double GlyphFontSize
    {
        get => IconGlyph.FontSize;
        set => IconGlyph.FontSize = value;
    }

    public double ButtonSize
    {
        get => RootHost.Width;
        set
        {
            RootHost.Width = value;
            RootHost.Height = value;
            GlassShell.Width = value;
            GlassShell.Height = value;
            _lens = null;
            _lensDirty = true;
        }
    }

    /// <summary>Distance (DIPs) beyond which the button is completely hidden.</summary>
    public double OuterRevealRadius { get; set; } = 240.0;

    /// <summary>Distance (DIPs) within which the button reaches full opacity.</summary>
    public double FullOpacityRadius { get; set; } = 72.0;

    /// <summary>Radius (DIPs) around resting center where 1:1 pointer capture engages.</summary>
    public double MagneticRadius { get; set; } = 64.0;

    internal void BindBackdrop(FrameworkElement host, Func<GlassBackdropSnapshot> provider)
    {
        _host = host;
        _backdropProvider = provider;
        _lensDirty = true;
    }

    /// <summary>Called when the underlying photo, zoom, pan, or theme changes.</summary>
    public void NotifyBackdropChanged()
    {
        _lensDirty = true;
        if (_currentOpacity > 0.004 && Visibility == Visibility.Visible)
        {
            EnsureRunning();
        }
    }

    /// <summary>
    /// Updates proximity opacity and 1:1 magnetic capture from a pointer position in the shared host.
    /// </summary>
    public void UpdateProximity(Point pointerInHost, FrameworkElement host, bool pointerInsideHost)
    {
        if (Visibility != Visibility.Visible || host.ActualWidth <= 0 || host.ActualHeight <= 0 || ActualWidth <= 0)
        {
            return;
        }
        _host = host;

        if (!pointerInsideHost && !_pointerPressed)
        {
            _targetOpacity = 0.0;
            _magnet.SetTarget(0.0, 0.0, insideZone: false);
            EnsureRunning();
            return;
        }

        // Resting center of this button inside host (GlassShell carries the magnetic transform, not this control).
        Point origin = TransformToVisual(host).TransformPoint(new Point(ActualWidth * 0.5, ActualHeight * 0.5));
        double dx = pointerInHost.X - origin.X;
        double dy = pointerInHost.Y - origin.Y;
        double dist = Math.Sqrt(dx * dx + dy * dy);

        bool insideMagnet = _pointerPressed || dist <= MagneticRadius;

        if (_pointerOver || _pointerPressed || insideMagnet)
        {
            _targetOpacity = 1.0;
        }
        else if (dist >= OuterRevealRadius)
        {
            _targetOpacity = 0.0;
        }
        else if (dist <= FullOpacityRadius)
        {
            _targetOpacity = 1.0;
        }
        else
        {
            double t = (OuterRevealRadius - dist) / (OuterRevealRadius - FullOpacityRadius);
            _targetOpacity = t * t * (3.0 - 2.0 * t);
        }

        _magnet.SetTarget(dx, dy, insideZone: insideMagnet);
        EnsureRunning();
    }

    public void HideImmediate()
    {
        StopLoop();
        _pointerOver = false;
        _pointerPressed = false;
        _magnet.Reset();
        _targetOpacity = _currentOpacity = 0.0;
        _targetHoverGlow = _currentHoverGlow = 0.0;
        _targetPressGlow = _currentPressGlow = 0.0;
        _targetScale = _currentScale = 1.0;
        _scaleVelocity = 0.0;
        RootHost.Opacity = 0.0;
        RootHost.IsHitTestVisible = false;
        ShellTransform.TranslateX = 0.0;
        ShellTransform.TranslateY = 0.0;
        ShellTransform.ScaleX = 1.0;
        ShellTransform.ScaleY = 1.0;
    }

    // ------------------------------------------------------------------ pointer interaction

    private void OnPointerEntered(object sender, PointerRoutedEventArgs e)
    {
        _pointerOver = true;
        ProtectedCursor = _handCursor;
        _targetOpacity = 1.0;
        _targetHoverGlow = 1.0;
        _targetScale = _pointerPressed ? 0.94 : 1.03;
        UpdateTouchLocal(e);
        _lensDirty = true;
        EnsureRunning();
    }

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (_pointerOver)
        {
            UpdateTouchLocal(e);
            _lensDirty = true;
            EnsureRunning();
        }
    }

    private void OnPointerExited(object sender, PointerRoutedEventArgs e)
    {
        _pointerOver = false;
        if (!_pointerPressed)
        {
            _targetHoverGlow = 0.0;
            _targetScale = 1.0;
            _lensDirty = true;
        }
        EnsureRunning();
    }

    private void OnPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        if (!e.GetCurrentPoint(GlassShell).Properties.IsLeftButtonPressed)
        {
            return;
        }
        _pointerPressed = true;
        GlassShell.CapturePointer(e.Pointer);
        _targetScale = 0.93;
        _targetHoverGlow = 1.0;
        _targetPressGlow = 1.0;
        UpdateTouchLocal(e);
        _lensDirty = true;
        EnsureRunning();
        e.Handled = true;
    }

    private void OnPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (!_pointerPressed)
        {
            return;
        }
        _pointerPressed = false;
        GlassShell.ReleasePointerCapture(e.Pointer);
        Point pos = e.GetCurrentPoint(GlassShell).Position;
        bool inside = pos.X >= -10 && pos.Y >= -10 && pos.X <= GlassShell.ActualWidth + 10 && pos.Y <= GlassShell.ActualHeight + 10;
        _targetScale = inside ? 1.03 : 1.0;
        _targetHoverGlow = inside ? 1.0 : 0.0;
        _targetPressGlow = 0.0;
        _lensDirty = true;
        EnsureRunning();
        e.Handled = true;

        if (inside)
        {
            Click?.Invoke(this, EventArgs.Empty);
        }
    }

    private void OnPointerCaptureLost(object sender, PointerRoutedEventArgs e)
    {
        _pointerPressed = false;
        _targetScale = _pointerOver ? 1.03 : 1.0;
        _targetHoverGlow = _pointerOver ? 1.0 : 0.0;
        _targetPressGlow = 0.0;
        _lensDirty = true;
        EnsureRunning();
    }

    private void UpdateTouchLocal(PointerRoutedEventArgs e)
    {
        if (GlassShell.ActualWidth <= 0 || GlassShell.ActualHeight <= 0)
        {
            return;
        }
        Point p = e.GetCurrentPoint(GlassShell).Position;
        _touchLocalDipX = (float)(p.X - GlassShell.ActualWidth * 0.5);
        _touchLocalDipY = (float)(p.Y - GlassShell.ActualHeight * 0.5);
    }

    // ------------------------------------------------------------------ physics & optical render loop

    private void EnsureRunning()
    {
        if (_running)
        {
            return;
        }
        _running = true;
        _lastFrameTime = TimeSpan.Zero;
        CompositionTarget.Rendering += OnRendering;
    }

    private void StopLoop()
    {
        if (!_running)
        {
            return;
        }
        _running = false;
        CompositionTarget.Rendering -= OnRendering;
    }

    private void OnRendering(object? sender, object e)
    {
        TimeSpan now = e is RenderingEventArgs args ? args.RenderingTime : TimeSpan.Zero;
        double dt = _lastFrameTime == TimeSpan.Zero ? 1.0 / 60.0 : (now - _lastFrameTime).TotalSeconds;
        _lastFrameTime = now;
        dt = Math.Clamp(dt, 0.001, 0.04);

        double prevOp = _currentOpacity;
        double prevHover = _currentHoverGlow;
        double prevPress = _currentPressGlow;

        _currentOpacity += (_targetOpacity - _currentOpacity) * (1.0 - Math.Exp(-dt / 0.08));
        _currentHoverGlow += (_targetHoverGlow - _currentHoverGlow) * (1.0 - Math.Exp(-dt / 0.07));
        _currentPressGlow += (_targetPressGlow - _currentPressGlow) * (1.0 - Math.Exp(-dt / 0.05));

        bool magnetMoving = _magnet.Step(dt);

        // Gel press micro-scale spring
        double halfDt = dt * 0.5;
        const double scaleK = 380.0;
        const double scaleC = 28.0;
        for (int i = 0; i < 2; i++)
        {
            double aScale = scaleK * (_targetScale - _currentScale) - scaleC * _scaleVelocity;
            _scaleVelocity += aScale * halfDt;
            _currentScale += _scaleVelocity * halfDt;
        }

        bool settled =
            !magnetMoving &&
            Math.Abs(_targetOpacity - _currentOpacity) < 0.004 &&
            Math.Abs(_targetHoverGlow - _currentHoverGlow) < 0.005 &&
            Math.Abs(_targetPressGlow - _currentPressGlow) < 0.005 &&
            Math.Abs(_targetScale - _currentScale) < 0.002 &&
            Math.Abs(_scaleVelocity) < 0.05;

        if (settled)
        {
            _currentOpacity = _targetOpacity;
            _currentHoverGlow = _targetHoverGlow;
            _currentPressGlow = _targetPressGlow;
            _currentScale = _targetScale;
            _scaleVelocity = 0.0;
        }

        RootHost.Opacity = _currentOpacity;
        RootHost.IsHitTestVisible = _currentOpacity > 0.08;

        double r = XamlRoot?.RasterizationScale ?? 1.0;
        if (r <= 0)
        {
            r = 1.0;
        }
        double tx = Math.Round(_magnet.CurrentX * r) / r;
        double ty = Math.Round(_magnet.CurrentY * r) / r;
        ShellTransform.TranslateX = tx;
        ShellTransform.TranslateY = ty;
        ShellTransform.ScaleX = _currentScale;
        ShellTransform.ScaleY = _currentScale;

        // Render live Snell refraction over the real photo whenever visible and moved/changed
        if (_currentOpacity > 0.004 && _host is not null && _backdropProvider is not null && ActualWidth > 0)
        {
            Point resting = TransformToVisual(_host).TransformPoint(new Point(ActualWidth * 0.5, ActualHeight * 0.5));
            double liveCx = resting.X + tx;
            double liveCy = resting.Y + ty;

            bool moved = double.IsNaN(_lastRenderedCenterX) ||
                         Math.Abs(liveCx - _lastRenderedCenterX) > 0.25 ||
                         Math.Abs(liveCy - _lastRenderedCenterY) > 0.25;
            bool glowChanged = Math.Abs(_currentHoverGlow - prevHover) > 0.004 ||
                               Math.Abs(_currentPressGlow - prevPress) > 0.004;
            bool becameVisible = prevOp <= 0.004;

            if (_lensDirty || moved || glowChanged || becameVisible || _lens is null)
            {
                EnsureLens(r);
                GlassBackdropSnapshot snap = _backdropProvider();
                float avgLuma = _lens!.Render(snap, liveCx, liveCy, _touchLocalDipX, _touchLocalDipY,
                    (float)_currentHoverGlow, (float)_currentPressGlow);
                IconGlyph.Foreground = avgLuma > 0.64f ? DarkGlyphBrush : LightGlyphBrush;
                _lastRenderedCenterX = liveCx;
                _lastRenderedCenterY = liveCy;
                _lensDirty = false;
            }
        }

        if (settled && !_lensDirty)
        {
            StopLoop();
        }
    }

    private void EnsureLens(double rasterScale)
    {
        double targetDpr = Math.Clamp(rasterScale, 1.0, 2.0);
        if (_lens is not null &&
            Math.Abs(_lens.ButtonSizeDip - ButtonSize) < 0.1 &&
            Math.Abs(_lens.PixelsPerDip - targetDpr) < 0.05)
        {
            return;
        }
        _lens = new LiquidGlassLens(ButtonSize, targetDpr);
        LensImage.Source = _lens.Bitmap;
    }
}
