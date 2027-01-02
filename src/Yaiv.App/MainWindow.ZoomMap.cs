// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Hosting;
using Microsoft.UI.Xaml.Media;
using System.Numerics;
using Windows.Foundation;
using Yaiv.App.Controls;
using Yaiv.App.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private int _mapGeneration = -1;
    private bool _mapLoading;
    private bool _zoomMapEnabled;
    private bool _mapComposited;
    private (double Width, double Height, double Right, double Bottom, int Turns) _mapLayout;

    // Preview the whole overlay without regenerating the image or changing the saved settings.
    private void ApplyZoomMapStyle(bool enabled, double opacity)
    {
        ZoomMap.Opacity = opacity;
        if (enabled && ZoomMap.Visibility == Visibility.Visible) EnsureMapComposition();
        if (_zoomMapEnabled == enabled) return;
        _zoomMapEnabled = enabled;
        UpdateZoomMap();
    }

    // Opacity on a XAML subtree otherwise blends the card, image and mask separately.
    // Sample only this small, live visual, leaving the photo and its render path alone.
    private void EnsureMapComposition()
    {
        if (_mapComposited || ZoomMap.Opacity >= 1) return;
        var source = ElementCompositionPreview.GetElementVisual(MapCard);
        var compositor = source.Compositor;
        var surface = compositor.CreateVisualSurface();
        surface.SourceVisual = source;
        surface.SourceSize = new Vector2((float)MapCard.ActualWidth, (float)MapCard.ActualHeight);
        MapCard.SizeChanged += (_, e) =>
            surface.SourceSize = new Vector2((float)e.NewSize.Width, (float)e.NewSize.Height);
        var output = compositor.CreateSpriteVisual();
        output.RelativeSizeAdjustment = Vector2.One;
        output.Brush = compositor.CreateSurfaceBrush(surface);
        ElementCompositionPreview.SetElementChildVisual(ZoomMap, output);
        ElementCompositionPreview.GetElementVisual(MapSource).Opacity = 0;
        _mapComposited = true;
    }

    private NativeViewport VisibleImageView()
    {
        NativeViewport view = Viewer.CurrentView;
        if (_frameRegion is not { Visible: var rect }) return view;
        return (Viewer.Turns & 1) == 0
            ? view.VisiblePart(rect.Width, rect.Height)
            : view.VisiblePart(rect.Height, rect.Width);
    }

    private void UpdateZoomMap()
    {
        if (_closing || ZoomMap == null) return;
        int generation = Viewer.ImageGeneration;
        if (generation != _mapGeneration || !_zoomMapEnabled)
        {
            _mapGeneration = generation;
            if (MapImage.Source != null) MapImage.Source = null;
        }
        if (!_zoomMapEnabled || !_viewerMode || _editing || _editorStarting ||
            !Viewer.HasImage || Viewer.ShowingAstroGrid || _turnAnimation != null)
        {
            ZoomMap.Visibility = Visibility.Collapsed;
            return;
        }

        var view = VisibleImageView();
        bool swapped = (Viewer.Turns & 1) != 0;
        double sourceW = view.ImageWidth, sourceH = view.ImageHeight;
        double available = ContentHost.ActualWidth - FilmstripHost.Margin.Left - FilmstripHost.Margin.Right;
        double bottom = FilmstripHost.Margin.Bottom + (_filmstrip?.IsShown == true ? FilmstripBar.TotalHeight + 8 : 0);
        double remaining = ContentHost.ActualHeight - bottom;
        if ((sourceW * view.Scale <= view.ViewWidth + 0.5 && sourceH * view.Scale <= view.ViewHeight + 0.5) ||
            sourceW <= 0 || sourceH <= 0 || available < 148 || remaining < 134)
        {
            ZoomMap.Visibility = Visibility.Collapsed;
            return;
        }

        if (MapImage.Source == null)
        {
            ZoomMap.Visibility = Visibility.Collapsed;
            if (Viewer.SoftwarePreview is { } bitmap) MapImage.Source = bitmap;
            else
            {
                if (!_mapLoading && Viewer.RetainBaseImage() is { } source) LoadZoomMap(source, generation);
                return;
            }
        }

        double maxW = Math.Min(186, available * 0.24);
        double maxH = Math.Min(144, remaining * 0.23);
        double scale = Math.Min(maxW / (swapped ? sourceH : sourceW), maxH / (swapped ? sourceW : sourceH));
        double w = Math.Max(2, Math.Round(sourceW * scale)), h = Math.Max(2, Math.Round(sourceH * scale));
        var layout = (w, h, FilmstripHost.Margin.Right, bottom, Viewer.Turns);
        if (_mapLayout != layout)
        {
            _mapLayout = layout;
            ZoomMap.Margin = new Thickness(0, 0, _mapLayout.Right, bottom);
            MapBounds.Width = swapped ? h : w;
            MapBounds.Height = swapped ? w : h;
            MapImage.Width = w;
            MapImage.Height = h;
            MapExtent.Rect = new Rect(0, 0, w, h);
            MapRotation.Matrix = Viewer.Turns switch
            {
                1 => new Matrix(0, 1, -1, 0, h, 0),
                2 => new Matrix(-1, 0, 0, -1, w, h),
                3 => new Matrix(0, -1, 1, 0, 0, w),
                _ => Matrix.Identity,
            };
        }
        var (left, top, right, bottomEdge) = view.VisibleFractions();
        if (Viewer.RegionClip is { } crop)
        {
            left = Math.Max(left, crop.Left / sourceW);
            top = Math.Max(top, crop.Top / sourceH);
            right = Math.Min(right, crop.Right / sourceW);
            bottomEdge = Math.Min(bottomEdge, crop.Bottom / sourceH);
        }
        double bw = Math.Clamp((right - left) * w, Math.Min(4, w), w);
        double bh = Math.Clamp((bottomEdge - top) * h, Math.Min(4, h), h);
        double x = Math.Clamp((left + right) * w / 2 - bw / 2, 0, w - bw);
        double y = Math.Clamp((top + bottomEdge) * h / 2 - bh / 2, 0, h - bh);
        var box = new Rect(x, y, bw, bh);
        if (MapOpening.Rect != box)
        {
            MapOpening.Rect = box;
            Canvas.SetLeft(MapBox, x);
            Canvas.SetTop(MapBox, y);
            MapBox.Width = bw;
            MapBox.Height = bh;
        }
        if (ZoomMap.Visibility != Visibility.Visible)
        {
            EnsureMapComposition();
            ZoomMap.Visibility = Visibility.Visible;
        }
    }

    // One bounded overview per image, including a representative frame for animations.
    // Keep at most one job alive during locked zoom navigation. Never reopen the file.
    private async void LoadZoomMap(NativeImage source, int generation)
    {
        _mapLoading = true;
        try
        {
            using (source)
            using (var small = await Task.Run(() =>
                NativeMethods.ImageOverview(source, out nint raw) == NativeStatus.Ok &&
                NativeImage.Adopt(raw, out var result) == NativeStatus.Ok ? result : null))
            {
                if (!_closing && small != null && _zoomMapEnabled && generation == Viewer.ImageGeneration)
                {
                    MapImage.Source = BitmapBridge.ToWriteableBitmap(small, null);
                    UpdateZoomMap();
                }
            }
        }
        catch (Exception ex) when (ex is OutOfMemoryException or EntryPointNotFoundException or
            System.Runtime.InteropServices.COMException or ArgumentException)
        {
            System.Diagnostics.Debug.WriteLine($"Overview unavailable: {ex.Message}");
        }
        finally
        {
            _mapLoading = false;
            if (!_closing && generation != Viewer.ImageGeneration) UpdateZoomMap();
        }
    }
}
