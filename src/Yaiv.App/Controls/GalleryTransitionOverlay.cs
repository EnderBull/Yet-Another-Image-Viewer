// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;

namespace Yaiv.App.Controls;

/// <summary>
/// Phase 6 (decision Q17): the photo "flying" between its grid card and the viewer canvas.
/// One Image on a top-level, non-hit-testable Canvas is moved and scaled per vsync
/// (<see cref="CompositionTarget.Rendering"/>) along a quintic / cubic ease-out, while the
/// caller cross-fades the grid through the progress callback. A watchdog completes the
/// transition even if no frame is ever rendered (minimised window), and <see cref="Cancel"/>
/// always leaves the layer empty: the overlay can never stay stuck on screen.
/// The same clock can reveal the actual full-screen viewer without flying a card.
/// </summary>
internal sealed class GalleryTransitionOverlay
{
    private readonly Canvas _layer;
    private readonly Image _image;
    private readonly DispatcherQueueTimer _watchdog;
    private readonly Stopwatch _clock = new();

    private Rect _from;
    private Rect _to;
    private double _durationSec;
    private double _viewerElapsed;
    private bool _quintic;
    private Action<double>? _onProgress;
    private Action? _onCompleted;
    private bool _hooked;
    private bool _holdAtEnd;
    private bool _holding;

    public GalleryTransitionOverlay(Canvas layer, DispatcherQueue dispatcher)
    {
        _layer = layer;
        _layer.IsHitTestVisible = false;
        _image = new Image
        {
            Stretch = Stretch.Fill,
            Visibility = Visibility.Collapsed,
            IsHitTestVisible = false,
        };
        _layer.Children.Add(_image);
        _watchdog = dispatcher.CreateTimer();
        _watchdog.IsRepeating = false;
        _watchdog.Tick += (_, _) =>
        {
            if (_holding)
            {
                Release();
            }
            else
            {
                Finish();
            }
        };
    }

    public bool IsRunning { get; private set; }

    /// <summary>
    /// Animates <paramref name="source"/> from <paramref name="from"/> to <paramref name="to"/>
    /// (both in the layer's coordinates). <paramref name="quintic"/>: quintic ease-out (zoom into
    /// the viewer), otherwise cubic (back to the grid). A running transition is completed first.
    /// </summary>
    /// <param name="holdAtEnd">
    /// Keep the picture on screen after the end until <see cref="Release"/> (the viewer's first
    /// frame is on screen) — at most 1.5 s, so a slow decode never leaves it stuck.
    /// </param>
    public void Play(ImageSource? source, Rect from, Rect to, TimeSpan duration, bool quintic,
                     Action<double>? onProgress, Action? onCompleted, bool holdAtEnd = false)
    {
        Finish();
        Release();
        if (source is null || from.Width <= 0 || from.Height <= 0 || to.Width <= 0 || to.Height <= 0)
        {
            onProgress?.Invoke(1.0);
            onCompleted?.Invoke();
            return;
        }
        _from = from;
        _to = to;
        _image.Source = source;
        _image.Opacity = 1.0;
        _image.Visibility = Visibility.Visible;
        Apply(0.0);
        Start(duration, quintic, onProgress, onCompleted, holdAtEnd);
    }

    public void RevealViewer(TimeSpan duration, Action<double> onProgress, Action onCompleted)
    {
        Cancel();
        onProgress(0);
        Start(duration, false, onProgress, onCompleted, false);
    }

    private void Start(TimeSpan duration, bool quintic, Action<double>? onProgress,
                       Action? onCompleted, bool holdAtEnd)
    {
        _durationSec = Math.Max(0.05, duration.TotalSeconds);
        _quintic = quintic;
        _onProgress = onProgress;
        _onCompleted = onCompleted;
        _holdAtEnd = holdAtEnd;
        IsRunning = true;
        // Presenter changes may consume the first few frame intervals.
        // A live viewer must get a frame at its exact starting position.
        if (_image.Source == null)
        {
            _viewerElapsed = 0;
            _clock.Reset();
        }
        else _clock.Restart();
        if (!_hooked)
        {
            _hooked = true;
            CompositionTarget.Rendering += OnRendering;
        }
        _watchdog.Interval = TimeSpan.FromSeconds(_durationSec + 0.6);
        _watchdog.Stop();
        _watchdog.Start();
    }

    /// <summary>Jumps to the end state now (callbacks still run) and clears the layer.</summary>
    public void Cancel()
    {
        Finish();
        Release();
    }

    /// <summary>Removes a picture kept by <c>holdAtEnd</c> (no-op otherwise).</summary>
    public void Release()
    {
        if (!_holding)
        {
            return;
        }
        _holding = false;
        _watchdog.Stop();
        _image.Visibility = Visibility.Collapsed;
        _image.Source = null;
    }

    private void OnRendering(object? sender, object e)
    {
        if (!_clock.IsRunning) _clock.Start();
        double elapsed = _clock.Elapsed.TotalSeconds;
        if (_image.Source == null)
        {
            // A slow window change or decode should not skip half the zoom.
            // Allow up to two 60 Hz intervals per tick. The watchdog still
            // bounds the duration if rendering stops altogether.
            _viewerElapsed += Math.Min(elapsed, 1.0 / 30);
            _clock.Restart();
            elapsed = _viewerElapsed;
        }
        double t = Math.Clamp(elapsed / _durationSec, 0.0, 1.0);
        double eased = _image.Source == null ? t * t * (3 - 2 * t) :
            _quintic ? 1.0 - Math.Pow(1.0 - t, 5) : 1.0 - Math.Pow(1.0 - t, 3);
        Apply(eased);
        _onProgress?.Invoke(eased);
        if (t >= 1.0)
        {
            Finish();
        }
    }

    private void Apply(double t)
    {
        if (_image.Source == null) return;
        double x = _from.X + (_to.X - _from.X) * t;
        double y = _from.Y + (_to.Y - _from.Y) * t;
        double w = _from.Width + (_to.Width - _from.Width) * t;
        double h = _from.Height + (_to.Height - _from.Height) * t;
        Canvas.SetLeft(_image, x);
        Canvas.SetTop(_image, y);
        _image.Width = Math.Max(1, w);
        _image.Height = Math.Max(1, h);
    }

    private void Finish()
    {
        _watchdog.Stop();
        if (_hooked)
        {
            _hooked = false;
            CompositionTarget.Rendering -= OnRendering;
        }
        if (!IsRunning)
        {
            return;
        }
        IsRunning = false;
        Action<double>? progress = _onProgress;
        Action? completed = _onCompleted;
        _onProgress = null;
        _onCompleted = null;
        progress?.Invoke(1.0);
        Apply(1.0);
        if (_holdAtEnd)
        {
            _holding = true;
            _watchdog.Interval = TimeSpan.FromSeconds(1.5);
            _watchdog.Start();
        }
        else
        {
            _image.Visibility = Visibility.Collapsed;
            _image.Source = null;
        }
        completed?.Invoke();
    }
}
