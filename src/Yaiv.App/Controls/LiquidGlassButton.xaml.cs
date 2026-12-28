// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Windows.UI;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

/// <summary>
/// Borderless Win11 circular frosted-glass floating action button with:
/// <list type="bullet">
/// <item>Clean borderless translucent Acrylic circle matching Win11 native style.</item>
/// <item>Continuous distance-based proximity opacity (farther = lower opacity, fading smoothly to 0).</item>
/// <item>1:1 strict pointer-center alignment inside <see cref="MagneticRadius"/> with smooth trailing delay,
/// and cubic ease-in-out non-linear glide on entering/exiting the capture zone.</item>
/// <item>Physical-pixel snapping so icons stay razor-sharp during motion.</item>
/// </list>
/// </summary>
public sealed partial class LiquidGlassButton : UserControl
{
    private readonly InputCursor _handCursor = InputSystemCursor.Create(InputSystemCursorShape.Hand);

    private MagneticMotionState _magnet = MagneticMotionState.CreateDefault();
    private double _targetOpacity;
    private double _currentOpacity;
    private double _targetScale = 1.0;
    private double _currentScale = 1.0;
    private double _scaleVelocity;
    private double _targetHover;
    private double _currentHover;

    private static readonly SolidColorBrush TransparentHitBrush = new(Colors.Transparent);
    private static readonly SolidColorBrush FallbackBackdropBrush = new(Color.FromArgb(0x80, 0x18, 0x1A, 0x20));

    private bool _pointerOver;
    private bool _pointerPressed;
    private bool _running;
    private bool _useGpuBackdrop;
    private double _fallbackOpacity = 0.50;
    private double _fallbackBrightness = 1.00;
    private bool _suppressed;
    private TimeSpan _lastFrameTime;

    public LiquidGlassButton()
    {
        InitializeComponent();

        GlassShell.PointerEntered += OnPointerEntered;
        GlassShell.PointerExited += OnPointerExited;
        GlassShell.PointerPressed += OnPointerPressed;
        GlassShell.PointerReleased += OnPointerReleased;
        GlassShell.PointerCaptureLost += OnPointerCaptureLost;
        GlassShell.DoubleTapped += (_, e) => e.Handled = true;
        Unloaded += (_, _) => StopLoop();
    }

    public event EventHandler? Click;

    /// <summary>Raised on every visual animation step so the D3D11 frosted-glass backdrop stays 1:1 synced.</summary>
    public event EventHandler? VisualChanged;
    internal bool IsRevealed => _targetOpacity > 0 || _currentOpacity > 0.002;

    /// <summary>
    /// When true, the D3D11 shader draws the blurred frosted-glass circle behind this button,
    /// so XAML hides its flat fallback circle while keeping the icon and hit target intact.
    /// </summary>
    public bool UseGpuBackdrop
    {
        get => _useGpuBackdrop;
        set
        {
            if (_useGpuBackdrop == value)
            {
                return;
            }
            _useGpuBackdrop = value;
            UpdateFallbackBrush();
            HoverOverlay.Visibility = value ? Visibility.Collapsed : Visibility.Visible;
            // The window synchronizes all four slots together after a mode change.
        }
    }

    public double FallbackOpacity
    {
        get => _fallbackOpacity;
        set
        {
            double clamped = Math.Clamp(double.IsFinite(value) ? value : 0.50, 0.0, 1.0);
            if (Math.Abs(_fallbackOpacity - clamped) > 0.001)
            {
                _fallbackOpacity = clamped;
                UpdateFallbackBrush();
            }
        }
    }

    public double FallbackBrightness
    {
        get => _fallbackBrightness;
        set
        {
            double clamped = Math.Clamp(double.IsFinite(value) ? value : 1.0, 0.0, 2.0);
            if (Math.Abs(_fallbackBrightness - clamped) > 0.001)
            {
                _fallbackBrightness = clamped;
                UpdateFallbackBrush();
            }
        }
    }

    private void UpdateFallbackBrush()
    {
        if (_useGpuBackdrop)
        {
            GlassShell.Background = TransparentHitBrush;
        }
        else
        {
            GlassShell.Background = new SolidColorBrush(
                PanelMorphController.AdjustedGlassColor(dark: true, _fallbackOpacity, _fallbackBrightness));
        }
    }

    /// <summary>
    /// Phase 4: hidden because a drawer, the folder tree, the filmstrip or a dialog covers its
    /// spot. Fades out smoothly (no hit testing meanwhile) and its GPU frosted circle follows
    /// the fade down to radius / opacity 0, so no blurred disc is left behind the panel.
    /// </summary>
    public bool Suppressed
    {
        get => _suppressed;
        set
        {
            if (_suppressed == value)
            {
                return;
            }
            _suppressed = value;
            if (value)
            {
                _pointerOver = false;
                _pointerPressed = false;
                _targetOpacity = 0.0;
                _targetHover = 0.0;
                _targetScale = 1.0;
                _magnet.SetTarget(0.0, 0.0, insideZone: false);
                RootHost.IsHitTestVisible = false;
            }
            EnsureRunning();
        }
    }

    /// <summary>Computes the button's live circle in swap-chain physical pixels relative to <paramref name="target"/>.</summary>
    internal bool TryGetCircleIn(UIElement target, float scaleX, float scaleY, out NativeFrostedCircle circle)
    {
        circle = default;
        if (Visibility != Visibility.Visible || _currentOpacity <= 0.002 || ActualWidth <= 0 || ActualHeight <= 0)
        {
            return false;
        }
        try
        {
            // The magnetic translation is in screen axes. Map the moving shell as a
            // whole into the (possibly rotated) swap chain before applying DPI.
            Point center = GlassShell.TransformToVisual(target).TransformPoint(
                new Point(GlassShell.ActualWidth * 0.5, GlassShell.ActualHeight * 0.5));
            double radius = ButtonSize * 0.5 * _currentScale * scaleX;
            circle = new NativeFrostedCircle
            {
                CenterX = (float)(center.X * scaleX),
                CenterY = (float)(center.Y * scaleY),
                Radius = (float)radius,
                Opacity = (float)_currentOpacity,
                Hover = (float)_currentHover,
            };
            return radius > 0.5;
        }
        catch (Exception)
        {
            return false;
        }
    }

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
            CornerRadius cr = new(value * 0.5);
            GlassShell.CornerRadius = cr;
            HoverOverlay.CornerRadius = cr;
        }
    }

    /// <summary>Distance (DIPs) beyond which the button is completely hidden.</summary>
    public double OuterRevealRadius { get; set; } = 240.0;

    /// <summary>Distance (DIPs) within which the button reaches full opacity.</summary>
    public double FullOpacityRadius { get; set; } = 72.0;

    /// <summary>Radius (DIPs) around resting center where 1:1 pointer capture engages.</summary>
    public double MagneticRadius { get; set; } = 64.0;

    /// <summary>
    /// Updates proximity opacity and 1:1 magnetic capture from a pointer position in the shared host.
    /// </summary>
    public void UpdateProximity(Point pointerInHost, FrameworkElement host, bool pointerInsideHost, bool allowMagnet = true)
    {
        if (Visibility != Visibility.Visible || host.ActualWidth <= 0 || host.ActualHeight <= 0 || ActualWidth <= 0)
        {
            return;
        }
        if (_suppressed)
        {
            return;  // stays faded out until the covering panel goes away
        }

        if (!pointerInsideHost && !_pointerPressed)
        {
            _targetOpacity = 0.0;
            _magnet.SetTarget(0.0, 0.0, insideZone: false);
            EnsureRunning();
            return;
        }

        Point origin = TransformToVisual(host).TransformPoint(new Point(ActualWidth * 0.5, ActualHeight * 0.5));
        double dx = pointerInHost.X - origin.X;
        double dy = pointerInHost.Y - origin.Y;
        double dist = Math.Sqrt(dx * dx + dy * dy);

        bool insideMagnet = _pointerPressed || (allowMagnet && dist <= MagneticRadius);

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

        if (insideMagnet)
        {
            // Never let the button drift upward out of the content host onto the title bar buttons.
            double minDy = -(origin.Y - ActualHeight * 0.5 - 4.0);
            if (dy < minDy)
            {
                dy = minDy;
            }
            _magnet.SetTarget(dx, dy, insideZone: true);
        }
        else
        {
            _magnet.SetTarget(0.0, 0.0, insideZone: false);
        }
        EnsureRunning();
    }

    public void HideImmediate()
    {
        StopLoop();
        _pointerOver = false;
        _pointerPressed = false;
        _magnet.Reset();
        _targetOpacity = _currentOpacity = 0.0;
        _targetHover = _currentHover = 0.0;
        _targetScale = _currentScale = 1.0;
        _scaleVelocity = 0.0;
        RootHost.Opacity = 0.0;
        RootHost.IsHitTestVisible = false;
        HoverOverlay.Opacity = 0.0;
        ShellTransform.TranslateX = 0.0;
        ShellTransform.TranslateY = 0.0;
        ShellTransform.ScaleX = 1.0;
        ShellTransform.ScaleY = 1.0;
        VisualChanged?.Invoke(this, EventArgs.Empty);
    }

    // ------------------------------------------------------------------ pointer interaction

    private void OnPointerEntered(object sender, PointerRoutedEventArgs e)
    {
        _pointerOver = true;
        ProtectedCursor = _handCursor;
        _targetOpacity = 1.0;
        _targetHover = 1.0;
        _targetScale = _pointerPressed ? 0.94 : 1.02;
        EnsureRunning();
    }

    private void OnPointerExited(object sender, PointerRoutedEventArgs e)
    {
        _pointerOver = false;
        if (!_pointerPressed)
        {
            _targetHover = 0.0;
            _targetScale = 1.0;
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
        _targetHover = 1.0;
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
        _targetScale = inside ? 1.02 : 1.0;
        _targetHover = inside ? 1.0 : 0.0;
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
        _targetScale = _pointerOver ? 1.02 : 1.0;
        _targetHover = _pointerOver ? 1.0 : 0.0;
        EnsureRunning();
    }

    // ------------------------------------------------------------------ physics loop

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

        _currentOpacity += (_targetOpacity - _currentOpacity) * (1.0 - Math.Exp(-dt / 0.08));
        _currentHover += (_targetHover - _currentHover) * (1.0 - Math.Exp(-dt / 0.08));

        bool magnetMoving = _magnet.Step(dt);

        double halfDt = dt * 0.5;
        const double scaleK = 360.0;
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
            Math.Abs(_targetHover - _currentHover) < 0.005 &&
            Math.Abs(_targetScale - _currentScale) < 0.002 &&
            Math.Abs(_scaleVelocity) < 0.05;

        if (settled)
        {
            _currentOpacity = _targetOpacity;
            _currentHover = _targetHover;
            _currentScale = _targetScale;
            _scaleVelocity = 0.0;
            StopLoop();
        }

        RootHost.Opacity = _currentOpacity;
        RootHost.IsHitTestVisible = !_suppressed && _currentOpacity > 0.08;
        HoverOverlay.Opacity = _currentHover;

        double r = XamlRoot?.RasterizationScale ?? 1.0;
        if (r <= 0)
        {
            r = 1.0;
        }
        ShellTransform.TranslateX = Math.Round(_magnet.CurrentX * r) / r;
        ShellTransform.TranslateY = Math.Round(_magnet.CurrentY * r) / r;
        ShellTransform.ScaleX = _currentScale;
        ShellTransform.ScaleY = _currentScale;
        VisualChanged?.Invoke(this, EventArgs.Empty);
    }
}
