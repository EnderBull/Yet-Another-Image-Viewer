// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Numerics;
using System.Runtime.InteropServices;
using Microsoft.UI.Composition;
using Microsoft.UI.Composition.Interactions;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Hosting;

namespace Yaiv.App.Controls;

/// <summary>Routes Precision Touchpad gestures to the existing image viewport.</summary>
internal sealed class TouchpadGestureInput : IInteractionTrackerOwner, IDisposable
{
    private readonly DispatcherQueue _dispatcher;
    private readonly Action<double, double, double> _applyDelta;
    private InteractionTracker? _tracker;
    private VisualInteractionSource? _source;
    private Vector3 _position;
    private double _scale = 1;

    private TouchpadGestureInput(DispatcherQueue dispatcher, Action<double, double, double> applyDelta)
    {
        _dispatcher = dispatcher;
        _applyDelta = applyDelta;
    }

    public static TouchpadGestureInput? TryCreate(FrameworkElement canvas, Action<double, double, double> applyDelta)
    {
        var input = new TouchpadGestureInput(canvas.DispatcherQueue, applyDelta);
        try
        {
            input.Attach(ElementCompositionPreview.GetElementVisual(canvas));
            return input;
        }
        catch (Exception ex) when (ex is COMException or ArgumentException or NotSupportedException)
        {
            Debug.WriteLine($"[ImageViewer] precision touchpad setup failed: {ex.Message}");
            input.Dispose();
            return null;
        }
    }

    private void Attach(Visual visual)
    {
        Compositor compositor = visual.Compositor;
        _tracker = InteractionTracker.CreateWithOwner(compositor, this);
        // The tracker measures gestures in DIPs. Yaiv.Core owns the actual viewport limits.
        _tracker.MinPosition = new Vector3(-1_000_000f, -1_000_000f, 0);
        _tracker.MaxPosition = new Vector3(1_000_000f, 1_000_000f, 0);
        _tracker.MinScale = 0.001f;
        _tracker.MaxScale = 1000f;

        var source = VisualInteractionSource.Create(visual);
        _source = source;
        source.ManipulationRedirectionMode = VisualInteractionSourceRedirectionMode.CapableTouchpadOnly;
        source.PositionXSourceMode = InteractionSourceMode.EnabledWithoutInertia;
        source.PositionYSourceMode = InteractionSourceMode.EnabledWithoutInertia;
        source.ScaleSourceMode = InteractionSourceMode.EnabledWithoutInertia;
        source.IsPositionXRailsEnabled = false;
        source.IsPositionYRailsEnabled = false;
        source.PositionXChainingMode = InteractionChainingMode.Never;
        source.PositionYChainingMode = InteractionChainingMode.Never;
        source.ScaleChainingMode = InteractionChainingMode.Never;
        var wheel = source.PointerWheelConfig;
        wheel.PositionXSourceMode = InteractionSourceRedirectionMode.Disabled;
        wheel.PositionYSourceMode = InteractionSourceRedirectionMode.Disabled;
        wheel.ScaleSourceMode = InteractionSourceRedirectionMode.Disabled;

        // Let the viewport choose the cursor anchor. Track scale around the
        // origin so we can remove its contribution to the accumulated Position.
        var origin = CompositionConditionalValue.Create(compositor);
        origin.Condition = compositor.CreateExpressionAnimation("true");
        origin.Value = compositor.CreateExpressionAnimation("0.0");
        source.ConfigureCenterPointXModifiers([origin]);
        source.ConfigureCenterPointYModifiers([origin]);
        _tracker.InteractionSources.Add(source);
    }

    public void ValuesChanged(InteractionTracker sender, InteractionTrackerValuesChangedArgs args)
    {
        Vector3 position = args.Position;
        float scale = args.Scale;
        int requestId = args.RequestId;
        Dispatch(() =>
        {
            if (_tracker is null)
            {
                return;
            }
            double factor = scale / _scale;
            double dx = _position.X * factor - position.X;
            double dy = _position.Y * factor - position.Y;
            _position = position;
            _scale = scale;
            if (requestId == 0 && (factor != 1 || dx != 0 || dy != 0))
            {
                _applyDelta(factor, dx, dy);
            }
        });
    }

    public void IdleStateEntered(InteractionTracker sender, InteractionTrackerIdleStateEnteredArgs args)
    {
        if (args.RequestId != 0)
        {
            return;
        }
        Dispatch(() =>
        {
            // Keep the tracker near its neutral range over long sessions.
            if (_scale is < 0.125 or > 8 || Math.Max(Math.Abs(_position.X), Math.Abs(_position.Y)) > 16_000)
            {
                _tracker?.TryUpdateScale(1, Vector3.Zero);
                _tracker?.TryUpdatePosition(Vector3.Zero);
            }
        });
    }

    private void Dispatch(Action update)
    {
        if (_dispatcher.HasThreadAccess)
        {
            update();
        }
        else
        {
            _dispatcher.TryEnqueue(() => update());
        }
    }

    public void InteractingStateEntered(InteractionTracker sender, InteractionTrackerInteractingStateEnteredArgs args) { }
    public void InertiaStateEntered(InteractionTracker sender, InteractionTrackerInertiaStateEnteredArgs args) { }
    public void CustomAnimationStateEntered(InteractionTracker sender, InteractionTrackerCustomAnimationStateEnteredArgs args) { }
    public void RequestIgnored(InteractionTracker sender, InteractionTrackerRequestIgnoredArgs args) { }

    public void Dispose()
    {
        var tracker = _tracker;
        _tracker = null;
        tracker?.InteractionSources.RemoveAll();
        _source?.Dispose();
        _source = null;
        tracker?.Dispose();
    }
}
