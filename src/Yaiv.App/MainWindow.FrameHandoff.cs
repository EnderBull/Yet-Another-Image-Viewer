// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Dispatching;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Media;
using Windows.Graphics;
using WinRT.Interop;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private nint _frameWindow;
    private DispatcherQueueTimer? _frameExpiry;
    private bool _frameCloaked;
    private int _frameGeneration;
    private bool _raisedFullscreen;

    // Dropping back after just one refresh can expose the taskbar again
    // later. Match the lifetime of the active fullscreen presentation.
    private void UpdateFullscreenLayer(bool active)
    {
        if (_closing) return;
        bool raise = active && _displayMode == 2;
        if (raise == _raisedFullscreen) return;
        nint hwnd = WindowNative.GetWindowHandle(this);
        if (raise) _raisedFullscreen = WindowChrome.RaiseActiveFullscreen(hwnd);
        else if (WindowChrome.LowerFullscreen(hwnd)) _raisedFullscreen = false;
    }

    // Window size changes reach DWM before WinUI can commit a resized
    // composition tree. Keep one complete frame in screen coordinates while
    // the original window changes its presenter, client origin and clip.
    private void HoldPicture(int preparedMode = 0)
    {
        if (_frameWindow != 0 || _closing || _initialReveal != null || !_viewerMode ||
            !Viewer.HasPresentedImage || !AppWindow.IsVisible || _editing) return;
        nint owner = WindowNative.GetWindowHandle(this);
        RectInt32 bounds;
        if (preparedMode != 0)
        {
            var area = DisplayArea.GetFromWindowId(AppWindow.Id, DisplayAreaFallback.Nearest);
            if (area == null) return;
            bounds = preparedMode == 2 ? area.OuterBounds : FrameBounds(area.WorkArea, VisibleFrame());
        }
        else if (_displayMode != 0) bounds = VisibleFrame();
        else
        {
            var origin = WindowChrome.ClientOrigin(owner);
            var offset = ContentHost.TransformToVisual(RootGrid).TransformPoint(default);
            double dpi = RootGrid.XamlRoot.RasterizationScale;
            // The top system border is outside the XAML root but inside
            // the Win32 client on a restored window.
            int border = AppWindow.ClientSize.Height - (int)Math.Round(RootGrid.ActualHeight * dpi);
            if (border is > 0 and <= 4) origin.Y += border;
            bounds = new(origin.X + (int)Math.Round(offset.X * dpi), origin.Y + (int)Math.Round(offset.Y * dpi),
                (int)Math.Round(ContentHost.ActualWidth * dpi), (int)Math.Round(ContentHost.ActualHeight * dpi));
        }
        if (bounds.Width <= 0 || bounds.Height <= 0) return;

        nint window = WindowChrome.CreateFrameWindow(bounds);
        if (window == 0) return;
        try
        {
            bool coversMonitor = preparedMode == 2 || _displayMode == 2;
            if (!Viewer.HoldFrame(window) || !WindowChrome.ShowFrameWindow(window, owner, coversMonitor)) return;
            _frameWindow = window;
            _frameCloaked = WindowChrome.Cloak(owner, true);
            _frameExpiry ??= CreateTimer(TimeSpan.FromMilliseconds(300), ReleasePicture);
            _frameExpiry.Start();
        }
        finally
        {
            if (_frameWindow == 0)
            {
                WindowChrome.DestroyWindow(window);
                Viewer.ReleaseFrame();
            }
        }
    }

    private void AwaitPictureLayout()
    {
        if (_frameWindow == 0) return;
        ++_frameGeneration;
        CompositionTarget.Rendered -= PictureLayoutRendered;
        CompositionTarget.Rendering -= PictureLayoutRendering;
        CompositionTarget.Rendering += PictureLayoutRendering;
    }

    private void PictureLayoutRendering(object? sender, object args)
    {
        CompositionTarget.Rendering -= PictureLayoutRendering;
        CompositionTarget.Rendered += PictureLayoutRendered;
    }

    private async void PictureLayoutRendered(object? sender, object args)
    {
        CompositionTarget.Rendered -= PictureLayoutRendered;
        int generation = _frameGeneration;
        try
        {
            // Rendered signals submission, not the end of the compositor
            // commit. Releasing here can uncover the previous client for a
            // refresh, particularly when returning from a cropped frame.
            await ElementCompositionPreview.GetElementVisual(RootGrid).Compositor.RequestCommitAsync();
        }
        catch (Exception ex) when (ex is System.Runtime.InteropServices.COMException or OperationCanceledException)
        {
            // The compositor can disappear during shutdown or a device reset.
        }
        if (_frameWindow == 0 || generation != _frameGeneration) return;
        WindowChrome.DwmFlush();
        ReleasePicture();
    }

    private void ReleasePicture()
    {
        if (_frameWindow == 0) return;
        ++_frameGeneration;
        CompositionTarget.Rendering -= PictureLayoutRendering;
        CompositionTarget.Rendered -= PictureLayoutRendered;
        _frameExpiry?.Stop();
        if (_frameCloaked && !_closing)
        {
            UpdateFullscreenLayer(true);
            WindowChrome.Cloak(WindowNative.GetWindowHandle(this), false);
        }
        _frameCloaked = false;
        WindowChrome.DestroyWindow(_frameWindow);
        _frameWindow = 0;
        Viewer.ReleaseFrame();
    }
}
