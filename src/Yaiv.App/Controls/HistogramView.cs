// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Windows.UI;
using Yaiv.App.Interop;
using ShapePath = Microsoft.UI.Xaml.Shapes.Path;

namespace Yaiv.App.Controls;

/// <summary>
/// Phase 4 (decision Q12): compact exposure histogram — translucent R / G / B fills that add up
/// where channels overlap plus a luminance outline. Code-only (four Paths rebuilt only when the
/// data or the size changes).
/// </summary>
internal sealed class HistogramView : Grid
{
    private readonly ShapePath _red = CreateFill(Color.FromArgb(0x70, 0xFF, 0x45, 0x3A));
    private readonly ShapePath _green = CreateFill(Color.FromArgb(0x70, 0x30, 0xD1, 0x58));
    private readonly ShapePath _blue = CreateFill(Color.FromArgb(0x70, 0x0A, 0x84, 0xFF));
    private readonly ShapePath _luma = new() { StrokeThickness = 1.2, IsHitTestVisible = false };
    private readonly TextBlock _empty = new()
    {
        Text = "正在计算直方图…",
        HorizontalAlignment = HorizontalAlignment.Center,
        VerticalAlignment = VerticalAlignment.Center,
        FontSize = 12,
        Opacity = 0.6,
    };
    private HistogramData? _data;

    public HistogramView()
    {
        Height = 96;
        CornerRadius = new CornerRadius(6);
        Children.Add(_red);
        Children.Add(_green);
        Children.Add(_blue);
        Children.Add(_luma);
        Children.Add(_empty);
        SizeChanged += (_, _) => Redraw();
        ActualThemeChanged += (_, _) => ApplyTheme();
        Loaded += (_, _) => ApplyTheme();
    }

    /// <summary>null shows the "computing" placeholder.</summary>
    public void SetData(HistogramData? data, string? placeholder = null)
    {
        _data = data;
        _empty.Text = placeholder ?? "正在计算直方图…";
        Redraw();
    }

    private static ShapePath CreateFill(Color color) => new()
    {
        Fill = new SolidColorBrush(color),
        IsHitTestVisible = false,
    };

    private void ApplyTheme()
    {
        Background = ThemeBrushes.Get(this, "YaivHistogramBackgroundBrush");
        _luma.Stroke = ThemeBrushes.Get(this, "YaivHistogramLumaBrush") ?? new SolidColorBrush(Colors.White);
    }

    private void Redraw()
    {
        double w = ActualWidth;
        double h = ActualHeight;
        bool has = _data is not null && _data.Samples > 0 && w > 4 && h > 4;
        _empty.Visibility = has ? Visibility.Collapsed : Visibility.Visible;
        if (!has)
        {
            _red.Data = _green.Data = _blue.Data = _luma.Data = null;
            return;
        }
        HistogramData d = _data!;
        // Scale to the tallest bucket ignoring the clipped ends (0 / 255), which would
        // otherwise flatten everything for images with pure black / white areas.
        uint peak = 1;
        for (int i = 1; i < 255; i++)
        {
            peak = Math.Max(peak, Math.Max(Math.Max(d.Red[i], d.Green[i]), Math.Max(d.Blue[i], d.Luma[i])));
        }
        double inset = 2.0;
        double height = h - inset;
        _red.Data = Build(d.Red, peak, w, height, h, closed: true);
        _green.Data = Build(d.Green, peak, w, height, h, closed: true);
        _blue.Data = Build(d.Blue, peak, w, height, h, closed: true);
        _luma.Data = Build(d.Luma, peak, w, height, h, closed: false);
    }

    private static PathGeometry Build(uint[] bins, uint peak, double width, double height, double bottom, bool closed)
    {
        var figure = new PathFigure { IsClosed = closed, IsFilled = closed };
        var segment = new PolyLineSegment();
        double step = width / 255.0;
        for (int i = 0; i < 256; i++)
        {
            double v = Math.Min(1.0, bins[i] / (double)peak);
            var p = new Point(i * step, bottom - v * height);
            if (i == 0)
            {
                figure.StartPoint = closed ? new Point(0, bottom) : p;
                if (closed)
                {
                    segment.Points.Add(p);
                }
            }
            else
            {
                segment.Points.Add(p);
            }
        }
        if (closed)
        {
            segment.Points.Add(new Point(width, bottom));
        }
        figure.Segments.Add(segment);
        var geometry = new PathGeometry();
        geometry.Figures.Add(figure);
        return geometry;
    }
}
