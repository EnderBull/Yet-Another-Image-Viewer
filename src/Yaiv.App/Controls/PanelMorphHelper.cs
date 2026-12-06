// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

/// <summary>
/// Drives a silky, nonlinear 60/120 fps morph between a 42×42 circular floating icon button
/// and a full side drawer panel (left folder tree or right info drawer), keeping the XAML
/// clip / content bloom and the D3D11 GPU frosted rounded-rectangle 1:1 frame-locked.
/// </summary>
internal sealed class PanelMorphController
{
    private const double ButtonSize = 42.0;
    private const double ButtonMarginX = 16.0;
    private const double ButtonMarginY = 12.0;
    private const double PanelCornerRadius = 10.0;
    private const double OpenDurationSec = 0.30;
    private const double CloseDurationSec = 0.24;

    private readonly FrameworkElement _host;
    private readonly Border _backdrop;
    private readonly UIElement _content;
    private readonly bool _anchorRight;
    private readonly Action _onVisualChanged;
    private readonly RectangleGeometry _clip = new();
    private readonly ScaleTransform _contentScale = new();

    private bool _targetOpen;
    private double _rawT;          // linear 0..1 clock
    private double _easedT;        // nonlinear eased 0..1
    private bool _loopHooked;
    private TimeSpan _lastTick;
    private bool _useGpuBackdrop;
    private double _fallbackOpacity = 0.58;

    // Live morph geometry in _host local DIPs (used by TryGetFrostedPanelIn).
    private double _curLeft;
    private double _curTop;
    private double _curRight;
    private double _curBottom;
    private double _curRadius = ButtonSize * 0.5;
    private double _curAlpha;

    public PanelMorphController(FrameworkElement host, Border backdrop, UIElement content, bool anchorRight,
                                Action onVisualChanged)
    {
        _host = host;
        _backdrop = backdrop;
        _content = content;
        _anchorRight = anchorRight;
        _onVisualChanged = onVisualChanged;

        _content.Clip = _clip;
        _content.RenderTransform = _contentScale;
        _content.Opacity = 0;

        _host.SizeChanged += (_, _) => ApplyGeometry();
        _host.ActualThemeChanged += (_, _) => UpdateBackdropBrush();
        _host.Unloaded += (_, _) => UnhookLoop();

        UpdateBackdropBrush();
        ApplyGeometry();
    }

    public bool IsOpen => _targetOpen;

    /// <summary>True while open or mid-collapse (panel surface is still visibly animating).</summary>
    public bool IsVisuallyActive => _targetOpen || _curAlpha > 0.002;

    public bool UseGpuBackdrop
    {
        get => _useGpuBackdrop;
        set
        {
            if (_useGpuBackdrop != value)
            {
                _useGpuBackdrop = value;
                UpdateBackdropBrush();
            }
        }
    }

    public double FallbackOpacity
    {
        get => _fallbackOpacity;
        set
        {
            double clamped = Math.Clamp(double.IsFinite(value) ? value : 0.58, 0.0, 1.0);
            if (Math.Abs(_fallbackOpacity - clamped) > 0.001)
            {
                _fallbackOpacity = clamped;
                UpdateBackdropBrush();
            }
        }
    }

    public void SetOpen(bool open)
    {
        if (_targetOpen == open && !_loopHooked)
        {
            return;
        }
        _targetOpen = open;
        _host.IsHitTestVisible = open;
        UpdateBackdropBrush();
        HookLoop();
    }

    public bool TryGetFrostedPanelIn(UIElement target, float scaleX, float scaleY, out NativeFrostedPanel panel)
    {
        panel = default;
        if (_curAlpha <= 0.002 || _curRight - _curLeft <= 1.0 || _curBottom - _curTop <= 1.0 ||
            _host.ActualWidth <= 0 || _host.ActualHeight <= 0)
        {
            return false;
        }
        try
        {
            GeneralTransform xf = _host.TransformToVisual(target);
            Point tl = xf.TransformPoint(new Point(_curLeft, _curTop));
            Point br = xf.TransformPoint(new Point(_curRight, _curBottom));
            panel = new NativeFrostedPanel
            {
                Left = (float)(tl.X * scaleX),
                Top = (float)(tl.Y * scaleY),
                Right = (float)(br.X * scaleX),
                Bottom = (float)(br.Y * scaleY),
                CornerRadius = (float)(_curRadius * scaleX),
                Opacity = (float)_curAlpha,
            };
            return true;
        }
        catch (Exception ex) when (ex is ArgumentException or System.Runtime.InteropServices.COMException)
        {
            return false;
        }
    }

    private void HookLoop()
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

        if (_targetOpen)
        {
            _rawT = Math.Min(1.0, _rawT + dt / OpenDurationSec);
            // Quintic ease-out: snappy expansion out of the circle, silky deceleration at rest.
            double inv = 1.0 - _rawT;
            _easedT = 1.0 - inv * inv * inv * inv * inv;
        }
        else
        {
            _rawT = Math.Max(0.0, _rawT - dt / CloseDurationSec);
            // Cubic ease-in-out: smooth pull back into the exact circular icon.
            double u = _rawT;
            _easedT = u < 0.5 ? 4.0 * u * u * u : 1.0 - Math.Pow(-2.0 * u + 2.0, 3.0) / 2.0;
        }

        ApplyGeometry();
        _onVisualChanged();

        bool done = (_targetOpen && _rawT >= 1.0) || (!_targetOpen && _rawT <= 0.0);
        if (done)
        {
            UnhookLoop();
        }
    }

    private void ApplyGeometry()
    {
        double hostW = _host.ActualWidth;
        double hostH = _host.ActualHeight;
        if (hostW <= 0 || hostH <= 0)
        {
            _curAlpha = 0;
            _backdrop.Opacity = 0;
            _content.Opacity = 0;
            return;
        }

        double t = _easedT;
        double btnLeft = _anchorRight ? Math.Max(0, hostW - ButtonMarginX - ButtonSize) : ButtonMarginX;
        double btnTop = ButtonMarginY;
        double btnRight = btnLeft + ButtonSize;
        double btnBottom = btnTop + ButtonSize;

        _curLeft = Lerp(btnLeft, 0.0, t);
        _curTop = Lerp(btnTop, 0.0, t);
        _curRight = Lerp(btnRight, hostW, t);
        _curBottom = Lerp(btnBottom, hostH, t);
        _curRadius = Lerp(ButtonSize * 0.5, PanelCornerRadius, t);
        _curAlpha = SmoothStep(0.0, 0.14, _rawT);

        double curW = Math.Max(1.0, _curRight - _curLeft);
        double curH = Math.Max(1.0, _curBottom - _curTop);

        _backdrop.Width = curW;
        _backdrop.Height = curH;
        _backdrop.Margin = new Thickness(_curLeft, _curTop, 0, 0);
        _backdrop.CornerRadius = new CornerRadius(_curRadius);
        _backdrop.Opacity = _curAlpha;

        _clip.Rect = new Rect(_curLeft, _curTop, curW, curH);

        // Bloom content in once the circle opens; fade it out cleanly first while collapsing.
        double contentAlpha = _targetOpen
            ? SmoothStep(0.18, 0.72, t)
            : SmoothStep(0.35, 0.88, t);
        _content.Opacity = contentAlpha;

        double scale = 0.92 + 0.08 * t;
        _contentScale.CenterX = (btnLeft + btnRight) * 0.5;
        _contentScale.CenterY = (btnTop + btnBottom) * 0.5;
        _contentScale.ScaleX = scale;
        _contentScale.ScaleY = scale;
    }

    private void UpdateBackdropBrush()
    {
        if (_useGpuBackdrop)
        {
            _backdrop.Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent);
            _backdrop.BorderBrush = new SolidColorBrush(Microsoft.UI.Colors.Transparent);
            _backdrop.BorderThickness = new Thickness(0);
        }
        else
        {
            byte a = (byte)Math.Round(_fallbackOpacity * 255.0);
            bool dark = _host.ActualTheme == ElementTheme.Dark;
            Windows.UI.Color tint = dark
                ? Windows.UI.Color.FromArgb(a, 0x18, 0x1A, 0x20)
                : Windows.UI.Color.FromArgb(a, 0xF4, 0xF5, 0xF8);
            _backdrop.Background = new SolidColorBrush(tint);
            _backdrop.BorderBrush = ThemeBrushes.Get(_host, "YaivDrawerBorderBrush");
            _backdrop.BorderThickness = new Thickness(1);
        }
    }

    private static double Lerp(double a, double b, double t) => a + (b - a) * t;

    private static double SmoothStep(double edge0, double edge1, double x)
    {
        double t = Math.Clamp((x - edge0) / Math.Max(edge1 - edge0, 1e-6), 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    }
}
