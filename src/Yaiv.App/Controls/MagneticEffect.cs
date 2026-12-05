// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;

namespace Yaiv.App.Controls;

/// <summary>
/// Shared 3-state magnetic motion kernel:
/// <list type="bullet">
/// <item><b>Entering</b>: cubic ease-in-out non-linear glide from resting origin to the live pointer center.</item>
/// <item><b>Captured</b>: button center aligns strictly 1:1 with the mouse pointer with a subtle silky follow delay.</item>
/// <item><b>Exiting</b>: cubic ease-in-out non-linear glide from last captured position back to resting origin (0, 0).</item>
/// </list>
/// </summary>
internal struct MagneticMotionState
{
    private enum Phase { Resting, Entering, Captured, Exiting }

    private Phase _phase;
    private double _curX;
    private double _curY;
    private double _targetX;
    private double _targetY;
    private double _transStartX;
    private double _transStartY;
    private double _transElapsed;

    /// <summary>Duration of ease-in-out entry glide into magnetic lock (seconds).</summary>
    public double EntryDuration { get; set; }

    /// <summary>Duration of ease-in-out return glide to resting origin (seconds).</summary>
    public double ExitDuration { get; set; }

    /// <summary>Subtle follow-lag time constant while captured 1:1 (seconds).</summary>
    public double FollowTimeConstant { get; set; }

    public double CurrentX => _curX;
    public double CurrentY => _curY;
    public bool IsCaptured => _phase is Phase.Entering or Phase.Captured;

    public static MagneticMotionState CreateDefault() => new()
    {
        EntryDuration = 0.28,
        ExitDuration = 0.30,
        FollowTimeConstant = 0.135,
    };

    /// <returns>True if the motion loop should keep running.</returns>
    public bool SetTarget(double dx, double dy, bool insideZone)
    {
        if (insideZone)
        {
            _targetX = dx;
            _targetY = dy;
            if (_phase is Phase.Resting or Phase.Exiting)
            {
                _phase = Phase.Entering;
                _transStartX = _curX;
                _transStartY = _curY;
                _transElapsed = 0.0;
            }
            return true;
        }
        else
        {
            if (_phase is Phase.Entering or Phase.Captured)
            {
                _phase = Phase.Exiting;
                _transStartX = _curX;
                _transStartY = _curY;
                _targetX = 0.0;
                _targetY = 0.0;
                _transElapsed = 0.0;
                return true;
            }
            return _phase == Phase.Exiting;
        }
    }

    /// <summary>Advances the motion by <paramref name="dt"/> seconds. Returns true while still animating.</summary>
    public bool Step(double dt)
    {
        switch (_phase)
        {
            case Phase.Resting:
                _curX = 0.0;
                _curY = 0.0;
                return false;

            case Phase.Entering:
            {
                _transElapsed += dt;
                double dur = Math.Max(EntryDuration, 0.01);
                double u = Math.Clamp(_transElapsed / dur, 0.0, 1.0);
                double ease = EaseInOutCubic(u);
                _curX = _transStartX + (_targetX - _transStartX) * ease;
                _curY = _transStartY + (_targetY - _transStartY) * ease;
                if (u >= 1.0)
                {
                    _phase = Phase.Captured;
                }
                return true;
            }

            case Phase.Captured:
            {
                double tau = Math.Max(FollowTimeConstant, 0.005);
                double alpha = 1.0 - Math.Exp(-dt / tau);
                _curX += (_targetX - _curX) * alpha;
                _curY += (_targetY - _curY) * alpha;
                if (Math.Abs(_targetX - _curX) < 0.05 && Math.Abs(_targetY - _curY) < 0.05)
                {
                    _curX = _targetX;
                    _curY = _targetY;
                    return false;
                }
                return true;
            }

            case Phase.Exiting:
            {
                _transElapsed += dt;
                double dur = Math.Max(ExitDuration, 0.01);
                double u = Math.Clamp(_transElapsed / dur, 0.0, 1.0);
                double ease = EaseInOutCubic(u);
                _curX = _transStartX * (1.0 - ease);
                _curY = _transStartY * (1.0 - ease);
                if (u >= 1.0)
                {
                    _curX = 0.0;
                    _curY = 0.0;
                    _phase = Phase.Resting;
                    return false;
                }
                return true;
            }

            default:
                return false;
        }
    }

    public void Reset()
    {
        _phase = Phase.Resting;
        _curX = _curY = _targetX = _targetY = _transStartX = _transStartY = _transElapsed = 0.0;
    }

    private static double EaseInOutCubic(double u) =>
        u < 0.5
            ? 4.0 * u * u * u
            : 1.0 - Math.Pow(-2.0 * u + 2.0, 3.0) * 0.5;
}

/// <summary>
/// Attaches 1:1 pointer-center magnetic capture with ease-in-out entry/exit and
/// physical-pixel snapping (zero text blur) to a button inside a stationary capture area.
/// </summary>
internal sealed class MagneticEffect : IDisposable
{
    private readonly FrameworkElement _area;
    private readonly FrameworkElement _target;
    private readonly TranslateTransform _transform;
    private readonly PointerEventHandler _movedHandler;
    private readonly PointerEventHandler _exitedHandler;

    private MagneticMotionState _motion = MagneticMotionState.CreateDefault();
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

        _movedHandler = new PointerEventHandler(OnPointerMoved);
        _exitedHandler = new PointerEventHandler(OnPointerExited);

        _area.AddHandler(UIElement.PointerMovedEvent, _movedHandler, handledEventsToo: true);
        _area.AddHandler(UIElement.PointerExitedEvent, _exitedHandler, handledEventsToo: true);
        _area.AddHandler(UIElement.PointerCanceledEvent, _exitedHandler, handledEventsToo: true);
        _area.Unloaded += OnUnloaded;
    }

    /// <summary>Extra capture margin around the resting button bounds (DIPs).</summary>
    public double CapturePaddingX { get; set; } = 44.0;

    /// <summary>Extra vertical capture margin around the resting button bounds (DIPs).</summary>
    public double CapturePaddingY { get; set; } = 32.0;

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }
        _disposed = true;
        StopLoop();
        _area.RemoveHandler(UIElement.PointerMovedEvent, _movedHandler);
        _area.RemoveHandler(UIElement.PointerExitedEvent, _exitedHandler);
        _area.RemoveHandler(UIElement.PointerCanceledEvent, _exitedHandler);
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

        double halfW = Math.Max(_target.ActualWidth * 0.5, 40.0) + CapturePaddingX;
        double halfH = Math.Max(_target.ActualHeight * 0.5, 20.0) + CapturePaddingY;
        bool inside = Math.Abs(dx) <= halfW && Math.Abs(dy) <= halfH;

        if (_motion.SetTarget(dx, dy, inside))
        {
            EnsureRunning();
        }
    }

    private void OnPointerExited(object sender, PointerRoutedEventArgs e)
    {
        if (_motion.SetTarget(0, 0, insideZone: false))
        {
            EnsureRunning();
        }
    }

    private void OnUnloaded(object sender, RoutedEventArgs e) => StopLoop();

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

        if (!_motion.Step(dt))
        {
            StopLoop();
        }

        double scale = _target.XamlRoot?.RasterizationScale ?? 1.0;
        if (scale <= 0)
        {
            scale = 1.0;
        }
        _transform.X = Math.Round(_motion.CurrentX * scale) / scale;
        _transform.Y = Math.Round(_motion.CurrentY * scale) / scale;
    }
}
