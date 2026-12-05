// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;

namespace Yaiv.App.Controls;

/// <summary>
/// Critically-damped spring magnetic hover effect with physical-pixel snapping:
/// <list type="bullet">
/// <item>Measures pointer coordinates strictly in the stationary capture area so
/// translating the button never causes feedback oscillation.</item>
/// <item>Uses a monotonic soft-clamped attraction curve (<c>tanh</c>) driven by a
/// damped spring rather than restarting XAML transitions on every pointer move,
/// so the button always follows the cursor smoothly and never "dodges" on reversal.</item>
/// <item>Snaps rendered translation to whole physical monitor pixels so glyphs
/// inside the button stay razor-sharp while moving.</item>
/// </list>
/// </summary>
internal sealed class MagneticEffect : IDisposable
{
    private readonly FrameworkElement _area;
    private readonly FrameworkElement _target;
    private readonly TranslateTransform _transform;

    private double _curX;
    private double _curY;
    private double _velX;
    private double _velY;
    private double _targetX;
    private double _targetY;

    private bool _running;
    private TimeSpan _lastFrameTime;
    private bool _disposed;

    public MagneticEffect(FrameworkElement area, FrameworkElement target)
    {
        _area = area;
        _target = target;

        if (_target.RenderTransform is TranslateTransform existing)
        {
            _transform = existing;
        }
        else
        {
            _transform = new TranslateTransform();
            _target.RenderTransform = _transform;
        }

        _area.AddHandler(UIElement.PointerMovedEvent, new PointerEventHandler(OnPointerMoved), handledEventsToo: true);
        _area.AddHandler(UIElement.PointerExitedEvent, new PointerEventHandler(OnPointerExited), handledEventsToo: true);
        _area.AddHandler(UIElement.PointerCanceledEvent, new PointerEventHandler(OnPointerExited), handledEventsToo: true);
        _area.Unloaded += OnUnloaded;
    }

    /// <summary>Responsiveness factor before soft saturation.</summary>
    public double Strength { get; set; } = 0.16;

    /// <summary>Soft asymptotic maximum horizontal displacement in DIPs.</summary>
    public double MaxOffsetX { get; set; } = 9.0;

    /// <summary>Soft asymptotic maximum vertical displacement in DIPs.</summary>
    public double MaxOffsetY { get; set; } = 7.0;

    /// <summary>Spring stiffness (Apple-like snappy spring: 280–360).</summary>
    public double Stiffness { get; set; } = 320.0;

    /// <summary>Spring damping (critically damped ~ 2 * sqrt(Stiffness)).</summary>
    public double Damping { get; set; } = 32.0;

    /// <summary>Optional external pointer update (for shared canvas-wide proximity tracking).</summary>
    public void SetPullTarget(double dx, double dy, bool active)
    {
        if (_disposed)
        {
            return;
        }
        if (!active || MaxOffsetX <= 0 || MaxOffsetY <= 0)
        {
            _targetX = 0;
            _targetY = 0;
        }
        else
        {
            // Monotonic soft clamp: always pulls strictly toward the cursor, never reverses.
            _targetX = MaxOffsetX * Math.Tanh(dx * Strength / MaxOffsetX);
            _targetY = MaxOffsetY * Math.Tanh(dy * Strength / MaxOffsetY);
        }
        EnsureRunning();
    }

    public void ResetImmediate()
    {
        StopLoop();
        _curX = _curY = _velX = _velY = _targetX = _targetY = 0;
        _transform.X = 0;
        _transform.Y = 0;
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        _disposed = true;
        StopLoop();
        _area.RemoveHandler(UIElement.PointerMovedEvent, new PointerEventHandler(OnPointerMoved));
        _area.RemoveHandler(UIElement.PointerExitedEvent, new PointerEventHandler(OnPointerExited));
        _area.RemoveHandler(UIElement.PointerCanceledEvent, new PointerEventHandler(OnPointerExited));
        _area.Unloaded -= OnUnloaded;
    }

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (_disposed || _area.ActualWidth <= 0 || _area.ActualHeight <= 0)
        {
            return;
        }
        var p = e.GetCurrentPoint(_area).Position;
        double dx = p.X - _area.ActualWidth * 0.5;
        double dy = p.Y - _area.ActualHeight * 0.5;
        SetPullTarget(dx, dy, active: true);
    }

    private void OnPointerExited(object sender, PointerRoutedEventArgs e)
    {
        SetPullTarget(0, 0, active: false);
    }

    private void OnUnloaded(object sender, RoutedEventArgs e)
    {
        StopLoop();
    }

    private void EnsureRunning()
    {
        if (_running || _disposed)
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

        // Two sub-steps keep the spring unconditionally stable even on 60 Hz frames.
        double halfDt = dt * 0.5;
        for (int i = 0; i < 2; i++)
        {
            double ax = Stiffness * (_targetX - _curX) - Damping * _velX;
            double ay = Stiffness * (_targetY - _curY) - Damping * _velY;
            _velX += ax * halfDt;
            _velY += ay * halfDt;
            _curX += _velX * halfDt;
            _curY += _velY * halfDt;
        }

        bool settled =
            Math.Abs(_targetX - _curX) < 0.04 &&
            Math.Abs(_targetY - _curY) < 0.04 &&
            Math.Abs(_velX) < 0.25 &&
            Math.Abs(_velY) < 0.25;

        if (settled)
        {
            _curX = _targetX;
            _curY = _targetY;
            _velX = 0;
            _velY = 0;
            StopLoop();
        }

        // Snap to exact physical monitor pixels so text/icons stay razor-sharp.
        double scale = _target.XamlRoot?.RasterizationScale ?? 1.0;
        if (scale <= 0)
        {
            scale = 1.0;
        }
        _transform.X = Math.Round(_curX * scale) / scale;
        _transform.Y = Math.Round(_curY * scale) / scale;
    }
}
