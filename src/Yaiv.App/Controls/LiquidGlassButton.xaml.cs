// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;

namespace Yaiv.App.Controls;

/// <summary>
/// Apple Liquid Glass floating action button with:
/// <list type="bullet">
/// <item>Continuous distance-based proximity opacity (closer = more opaque, farther = fades smoothly to 0).</item>
/// <item>Critically-damped spring magnetic attraction when the pointer comes within <see cref="MagneticRadius"/>,
/// snapped strictly to physical pixels so glyphs stay razor-sharp.</item>
/// <item>Apple gel press/hover micro-scale + pointer-tracking internal specular glow.</item>
/// </list>
/// </summary>
public sealed partial class LiquidGlassButton : UserControl
{
    private readonly InputCursor _handCursor = InputSystemCursor.Create(InputSystemCursorShape.Hand);

    private double _targetOpacity;
    private double _currentOpacity;
    private double _targetScale = 1.0;
    private double _currentScale = 1.0;
    private double _scaleVelocity;
    private double _targetGlow;
    private double _currentGlow;

    private double _magCurX;
    private double _magCurY;
    private double _magVelX;
    private double _magVelY;
    private double _magTargetX;
    private double _magTargetY;

    private bool _pointerOver;
    private bool _pointerPressed;
    private bool _running;
    private TimeSpan _lastFrameTime;

    public LiquidGlassButton()
    {
        InitializeComponent();

        RootHost.PointerEntered += OnPointerEntered;
        RootHost.PointerMoved += OnPointerMoved;
        RootHost.PointerExited += OnPointerExited;
        RootHost.PointerPressed += OnPointerPressed;
        RootHost.PointerReleased += OnPointerReleased;
        RootHost.PointerCaptureLost += OnPointerCaptureLost;
        RootHost.DoubleTapped += (_, e) => e.Handled = true;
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
            double radius = value * 0.5;
            CornerRadius cr = new(radius);
            GlassShell.CornerRadius = cr;
            BackdropLayer.CornerRadius = cr;
            HoverGlow.CornerRadius = cr;
            SpecularRim.CornerRadius = cr;
            if (GlassShell.Child is Grid g)
            {
                g.CornerRadius = cr;
                foreach (UIElement child in g.Children)
                {
                    if (child is Border b)
                    {
                        b.CornerRadius = cr;
                    }
                }
            }
        }
    }

    /// <summary>Distance (DIPs) beyond which the button is completely hidden.</summary>
    public double OuterRevealRadius { get; set; } = 240.0;

    /// <summary>Distance (DIPs) within which the button reaches full opacity.</summary>
    public double FullOpacityRadius { get; set; } = 68.0;

    /// <summary>Distance (DIPs) within which magnetic spring attraction engages.</summary>
    public double MagneticRadius { get; set; } = 96.0;

    /// <summary>Soft maximum magnetic displacement (DIPs).</summary>
    public double MaxMagneticOffset { get; set; } = 7.0;

    /// <summary>
    /// Updates proximity fade and magnetic pull from a pointer position in a shared host coordinate space.
    /// </summary>
    public void UpdateProximity(Point pointerInHost, FrameworkElement host, bool pointerInsideHost)
    {
        if (Visibility != Visibility.Visible || host.ActualWidth <= 0 || host.ActualHeight <= 0 || ActualWidth <= 0)
        {
            return;
        }

        if (!pointerInsideHost && !_pointerOver && !_pointerPressed)
        {
            _targetOpacity = 0.0;
            _magTargetX = 0.0;
            _magTargetY = 0.0;
            EnsureRunning();
            return;
        }

        // Resting center of this button inside host (excluding current magnetic transform on GlassShell).
        Point origin = TransformToVisual(host).TransformPoint(new Point(ActualWidth * 0.5, ActualHeight * 0.5));
        double dx = pointerInHost.X - origin.X;
        double dy = pointerInHost.Y - origin.Y;
        double dist = Math.Sqrt(dx * dx + dy * dy);

        if (_pointerOver || _pointerPressed)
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
            // Smoothstep distance falloff: farther = lower opacity, smoothly approaching 0.
            double t = (OuterRevealRadius - dist) / (OuterRevealRadius - FullOpacityRadius);
            _targetOpacity = t * t * (3.0 - 2.0 * t);
        }

        if ((_pointerOver || _pointerPressed || dist <= MagneticRadius) && MaxMagneticOffset > 0)
        {
            // Smooth radial weight at magnetic boundary so entry/exit has no sudden jump,
            // while remaining strictly monotonic toward the cursor inside.
            double pullStrength = 0.16;
            double edgeFade = dist <= MagneticRadius * 0.65
                ? 1.0
                : Math.Clamp((MagneticRadius - dist) / (MagneticRadius * 0.35), 0.0, 1.0);
            double weight = (_pointerOver || _pointerPressed) ? 1.0 : edgeFade;
            _magTargetX = MaxMagneticOffset * Math.Tanh(dx * pullStrength / MaxMagneticOffset) * weight;
            _magTargetY = MaxMagneticOffset * Math.Tanh(dy * pullStrength / MaxMagneticOffset) * weight;
        }
        else
        {
            _magTargetX = 0.0;
            _magTargetY = 0.0;
        }

        EnsureRunning();
    }

    public void HideImmediate()
    {
        StopLoop();
        _pointerOver = false;
        _pointerPressed = false;
        _targetOpacity = _currentOpacity = 0.0;
        _targetGlow = _currentGlow = 0.0;
        _targetScale = _currentScale = 1.0;
        _scaleVelocity = 0.0;
        _magCurX = _magCurY = _magVelX = _magVelY = _magTargetX = _magTargetY = 0.0;
        RootHost.Opacity = 0.0;
        RootHost.IsHitTestVisible = false;
        HoverGlow.Opacity = 0.0;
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
        _targetGlow = 1.0;
        _targetScale = _pointerPressed ? 0.94 : 1.03;
        UpdateHoverGlowPosition(e);
        EnsureRunning();
    }

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (_pointerOver)
        {
            UpdateHoverGlowPosition(e);
        }
    }

    private void OnPointerExited(object sender, PointerRoutedEventArgs e)
    {
        _pointerOver = false;
        if (!_pointerPressed)
        {
            _targetGlow = 0.0;
            _targetScale = 1.0;
        }
        EnsureRunning();
    }

    private void OnPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        if (!e.GetCurrentPoint(RootHost).Properties.IsLeftButtonPressed)
        {
            return;
        }
        _pointerPressed = true;
        RootHost.CapturePointer(e.Pointer);
        _targetScale = 0.93;
        _targetGlow = 1.0;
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
        RootHost.ReleasePointerCapture(e.Pointer);
        Point pos = e.GetCurrentPoint(RootHost).Position;
        bool inside = pos.X >= -6 && pos.Y >= -6 && pos.X <= RootHost.ActualWidth + 6 && pos.Y <= RootHost.ActualHeight + 6;
        _targetScale = inside ? 1.03 : 1.0;
        _targetGlow = inside ? 1.0 : 0.0;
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
        _targetGlow = _pointerOver ? 1.0 : 0.0;
        EnsureRunning();
    }

    private void UpdateHoverGlowPosition(PointerRoutedEventArgs e)
    {
        if (RootHost.ActualWidth <= 0 || RootHost.ActualHeight <= 0)
        {
            return;
        }
        Point p = e.GetCurrentPoint(RootHost).Position;
        double nx = Math.Clamp(p.X / RootHost.ActualWidth, 0.0, 1.0);
        double ny = Math.Clamp(p.Y / RootHost.ActualHeight, 0.0, 1.0);
        HoverGlowBrush.Center = new Point(nx, ny);
        HoverGlowBrush.GradientOrigin = new Point(nx, ny);
    }

    // ------------------------------------------------------------------ spring physics loop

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

        // Smooth exponential tracking for proximity opacity & internal specular glow.
        double opacityAlpha = 1.0 - Math.Exp(-dt / 0.085);
        _currentOpacity += (_targetOpacity - _currentOpacity) * opacityAlpha;
        _currentGlow += (_targetGlow - _currentGlow) * (1.0 - Math.Exp(-dt / 0.07));

        // Apple damped springs (stiffness 340, damping 30) for magnetic offset & gel press scale.
        double halfDt = dt * 0.5;
        const double magK = 340.0;
        const double magC = 32.0;
        const double scaleK = 380.0;
        const double scaleC = 28.0;

        for (int i = 0; i < 2; i++)
        {
            double ax = magK * (_magTargetX - _magCurX) - magC * _magVelX;
            double ay = magK * (_magTargetY - _magCurY) - magC * _magVelY;
            _magVelX += ax * halfDt;
            _magVelY += ay * halfDt;
            _magCurX += _magVelX * halfDt;
            _magCurY += _magVelY * halfDt;

            double aScale = scaleK * (_targetScale - _currentScale) - scaleC * _scaleVelocity;
            _scaleVelocity += aScale * halfDt;
            _currentScale += _scaleVelocity * halfDt;
        }

        bool settled =
            Math.Abs(_targetOpacity - _currentOpacity) < 0.004 &&
            Math.Abs(_targetGlow - _currentGlow) < 0.005 &&
            Math.Abs(_magTargetX - _magCurX) < 0.04 &&
            Math.Abs(_magTargetY - _magCurY) < 0.04 &&
            Math.Abs(_magVelX) < 0.25 &&
            Math.Abs(_magVelY) < 0.25 &&
            Math.Abs(_targetScale - _currentScale) < 0.002 &&
            Math.Abs(_scaleVelocity) < 0.05;

        if (settled)
        {
            _currentOpacity = _targetOpacity;
            _currentGlow = _targetGlow;
            _magCurX = _magTargetX;
            _magCurY = _magTargetY;
            _magVelX = _magVelY = 0.0;
            _currentScale = _targetScale;
            _scaleVelocity = 0.0;
            StopLoop();
        }

        RootHost.Opacity = _currentOpacity;
        RootHost.IsHitTestVisible = _currentOpacity > 0.08;
        HoverGlow.Opacity = _currentGlow;

        double r = XamlRoot?.RasterizationScale ?? 1.0;
        if (r <= 0)
        {
            r = 1.0;
        }
        ShellTransform.TranslateX = Math.Round(_magCurX * r) / r;
        ShellTransform.TranslateY = Math.Round(_magCurY * r) / r;
        ShellTransform.ScaleX = _currentScale;
        ShellTransform.ScaleY = _currentScale;
    }
}
