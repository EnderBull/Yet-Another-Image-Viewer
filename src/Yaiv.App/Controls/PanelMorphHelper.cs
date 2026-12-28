// SPDX-License-Identifier: GPL-3.0-or-later
using System.Numerics;
using Microsoft.UI.Composition;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Yaiv.App.Interop;

namespace Yaiv.App.Controls;

/// <summary>
/// Drives a silky, nonlinear 60/120 fps morph between a 42×42 circular floating icon button
/// and a full side drawer panel (left folder tree or right info drawer), keeping the GPU
/// Composition rounded-rect clip / content bloom and the D3D11 GPU frosted rounded-rectangle
/// 1:1 frame-locked with zero per-frame XAML layout passes.
/// </summary>
internal sealed class PanelMorphController
{
    private const double ButtonSize = 42.0;
    private const double ButtonMarginX = 16.0;
    private const double ButtonMarginY = 12.0;
    private const double PanelCornerRadius = 10.0;
    private const double OpenDurationSec = 0.28;
    private const double CloseDurationSec = 0.22;

    private readonly FrameworkElement _host;
    private readonly Border _backdrop;
    private readonly UIElement _content;
    private readonly bool _anchorRight;
    private readonly Action _onVisualChanged;

    private readonly Visual _hostVisual;
    private readonly Visual _contentVisual;
    private readonly CompositionRoundedRectangleGeometry _clipGeometry;

    private bool _targetOpen;
    private double _rawT;          // linear 0..1 clock
    private double _easedT;        // nonlinear eased 0..1
    private bool _loopHooked;
    private TimeSpan _lastTick;
    private bool _useGpuBackdrop;
    private double _fallbackOpacity = 0.58;
    private double _fallbackBrightness = 1.0;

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

        _hostVisual = ElementCompositionPreview.GetElementVisual(_host);
        _contentVisual = ElementCompositionPreview.GetElementVisual(_content);
        Compositor compositor = _hostVisual.Compositor;
        _clipGeometry = compositor.CreateRoundedRectangleGeometry();
        _hostVisual.Clip = compositor.CreateGeometricClip(_clipGeometry);
        _hostVisual.Opacity = 0f;
        _contentVisual.Opacity = 0f;

        // Stretch backdrop once so fallback mode never mutates Width/Height/Margin per frame.
        _backdrop.HorizontalAlignment = HorizontalAlignment.Stretch;
        _backdrop.VerticalAlignment = VerticalAlignment.Stretch;
        _backdrop.Width = double.NaN;
        _backdrop.Height = double.NaN;
        _backdrop.Margin = new Thickness(0);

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

    public double FallbackBrightness
    {
        get => _fallbackBrightness;
        set
        {
            double clamped = Math.Clamp(double.IsFinite(value) ? value : 1.0, 0.0, 2.0);
            if (Math.Abs(_fallbackBrightness - clamped) > 0.001)
            {
                _fallbackBrightness = clamped;
                UpdateBackdropBrush();
            }
        }
    }

    /// <summary>Matches the D3D11 shader's perceptual sRGB glass tint brightness for non-GPU fallback surfaces.</summary>
    public static Windows.UI.Color AdjustedGlassColor(bool dark, double opacity, double brightness)
    {
        double a = Math.Clamp(double.IsFinite(opacity) ? opacity : 0.58, 0.0, 1.0);
        double b = Math.Clamp(double.IsFinite(brightness) ? brightness : 1.0, 0.0, 2.0);
        double r = dark ? 0x18 / 255.0 : 0xF4 / 255.0;
        double g = dark ? 0x1A / 255.0 : 0xF5 / 255.0;
        double bl = dark ? 0x20 / 255.0 : 0xF8 / 255.0;
        if (b < 1.0)
        {
            r *= b;
            g *= b;
            bl *= b;
        }
        else if (b > 1.0)
        {
            double lift = (b - 1.0) * 0.88;
            r = Lerp(r, 0.97, lift);
            g = Lerp(g, 0.98, lift);
            bl = Lerp(bl, 0.995, lift);
        }
        return Windows.UI.Color.FromArgb(
            (byte)Math.Round(a * 255.0),
            (byte)Math.Round(Math.Clamp(r, 0.0, 1.0) * 255.0),
            (byte)Math.Round(Math.Clamp(g, 0.0, 1.0) * 255.0),
            (byte)Math.Round(Math.Clamp(bl, 0.0, 1.0) * 255.0));
    }

    // When two drawers cannot coexist, don't animate one through the other.
    public void FinishClosing()
    {
        if (_targetOpen || !_loopHooked) return;
        UnhookLoop();
        _rawT = _easedT = 0;
        ApplyGeometry();
        _onVisualChanged();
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
            Rect bounds = xf.TransformBounds(new Rect(_curLeft, _curTop, _curRight - _curLeft, _curBottom - _curTop));
            panel = new NativeFrostedPanel
            {
                Left = (float)(bounds.Left * scaleX),
                Top = (float)(bounds.Top * scaleY),
                Right = (float)(bounds.Right * scaleX),
                Bottom = (float)(bounds.Bottom * scaleY),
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
        // Wait for initial layout before consuming animation time (prevents first-open jump).
        if (_host.ActualWidth <= 0 || _host.ActualHeight <= 0)
        {
            _lastTick = TimeSpan.Zero;
            return;
        }

        TimeSpan now = e is RenderingEventArgs args ? args.RenderingTime : TimeSpan.Zero;
        double dt = _lastTick == TimeSpan.Zero ? 1.0 / 120.0 : (now - _lastTick).TotalSeconds;
        _lastTick = now;
        dt = Math.Clamp(dt, 0.001, 0.034);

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
            _hostVisual.Opacity = 0f;
            _contentVisual.Opacity = 0f;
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

        float curW = (float)Math.Max(1.0, _curRight - _curLeft);
        float curH = (float)Math.Max(1.0, _curBottom - _curTop);
        float radius = (float)_curRadius;

        // Pure GPU Composition clip & opacity: zero XAML Measure/Arrange invalidation!
        _clipGeometry.Offset = new Vector2((float)_curLeft, (float)_curTop);
        _clipGeometry.Size = new Vector2(curW, curH);
        _clipGeometry.CornerRadius = new Vector2(radius, radius);
        _hostVisual.Opacity = (float)_curAlpha;

        // Bloom content in once the circle opens; fade it out cleanly first while collapsing.
        double contentAlpha = _targetOpen
            ? SmoothStep(0.16, 0.68, t)
            : SmoothStep(0.32, 0.86, t);
        _contentVisual.Opacity = (float)contentAlpha;

        float scale = (float)(0.93 + 0.07 * t);
        _contentVisual.CenterPoint = new Vector3((float)((btnLeft + btnRight) * 0.5),
                                                 (float)((btnTop + btnBottom) * 0.5), 0f);
        _contentVisual.Scale = new Vector3(scale, scale, 1f);
    }

    private void UpdateBackdropBrush()
    {
        if (_useGpuBackdrop)
        {
            // Completely collapsed when D3D11 GPU frosted glass draws behind: zero XAML overdraw/layout.
            _backdrop.Visibility = Visibility.Collapsed;
        }
        else
        {
            _backdrop.Visibility = Visibility.Visible;
            bool dark = _host.ActualTheme == ElementTheme.Dark;
            Windows.UI.Color tint = AdjustedGlassColor(dark, _fallbackOpacity, _fallbackBrightness);
            _backdrop.Background = new SolidColorBrush(tint);
            _backdrop.BorderBrush = ThemeBrushes.Get(_host, "YaivDrawerBorderBrush");
            _backdrop.BorderThickness = new Thickness(1);
            _backdrop.CornerRadius = new CornerRadius(PanelCornerRadius);
        }
    }

    private static double Lerp(double a, double b, double t) => a + (b - a) * t;

    private static double SmoothStep(double edge0, double edge1, double x)
    {
        double t = Math.Clamp((x - edge0) / Math.Max(edge1 - edge0, 1e-6), 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    }
}
