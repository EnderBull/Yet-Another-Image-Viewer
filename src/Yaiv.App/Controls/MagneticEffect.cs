// SPDX-License-Identifier: GPL-3.0-or-later
using System.Numerics;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Input;

namespace Yaiv.App.Controls;

/// <summary>
/// "Magnetic" hover effect: inside a slightly larger capture area the target
/// element follows the pointer by a small, clamped amount; its content follows a
/// bit further for a subtle parallax. Smoothness comes from UIElement.Translation
/// + Vector3Transition (composition-driven, no per-frame code).
/// </summary>
internal sealed class MagneticEffect
{
    private readonly FrameworkElement _area;
    private readonly FrameworkElement _target;
    private readonly UIElement? _content;

    public MagneticEffect(FrameworkElement area, FrameworkElement target, UIElement? content = null)
    {
        _area = area;
        _target = target;
        _content = content;
        _area.PointerMoved += OnPointerMoved;
        _area.PointerExited += OnPointerExited;
        _area.PointerCanceled += OnPointerExited;
    }

    /// <summary>Fraction of the pointer offset the element follows.</summary>
    public float Strength { get; set; } = 0.22f;

    /// <summary>Maximum displacement in DIPs.</summary>
    public float MaxOffset { get; set; } = 10f;

    /// <summary>Extra factor applied to the inner content (parallax).</summary>
    public float ContentFactor { get; set; } = 0.35f;

    private void OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        // Measure against the stationary capture area so translating _target does not cause feedback jitter.
        var p = e.GetCurrentPoint(_area).Position;
        float dx = (float)(p.X - _area.ActualWidth / 2);
        float dy = (float)(p.Y - _area.ActualHeight / 2);
        float tx = Math.Clamp(dx * Strength, -MaxOffset, MaxOffset);
        float ty = Math.Clamp(dy * Strength, -MaxOffset * 0.8f, MaxOffset * 0.8f);
        _target.Translation = new Vector3(tx, ty, 0);
        if (_content is not null)
        {
            _content.Translation = new Vector3(tx * ContentFactor, ty * ContentFactor, 0);
        }
    }

    private void OnPointerExited(object sender, PointerRoutedEventArgs e)
    {
        _target.Translation = Vector3.Zero;
        if (_content is not null)
        {
            _content.Translation = Vector3.Zero;
        }
    }
}
