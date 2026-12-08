// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.Foundation;

namespace Yaiv.App.Controls;

/// <summary>
/// Phase 7C welcome polish: a tiny non-virtualising wrap panel that lays its children out in
/// rows and centres every row (the welcome page's quick-start pills). Only a handful of
/// children are ever hosted, so a plain two-pass measure / arrange is enough.
/// Windows-only UI: statically written, to be verified on Windows 11.
/// </summary>
public sealed partial class CenteredWrapPanel : Panel
{
    public static readonly DependencyProperty HorizontalSpacingProperty = DependencyProperty.Register(
        nameof(HorizontalSpacing), typeof(double), typeof(CenteredWrapPanel),
        new PropertyMetadata(8.0, OnLayoutPropertyChanged));

    public static readonly DependencyProperty VerticalSpacingProperty = DependencyProperty.Register(
        nameof(VerticalSpacing), typeof(double), typeof(CenteredWrapPanel),
        new PropertyMetadata(8.0, OnLayoutPropertyChanged));

    public double HorizontalSpacing
    {
        get => (double)GetValue(HorizontalSpacingProperty);
        set => SetValue(HorizontalSpacingProperty, value);
    }

    public double VerticalSpacing
    {
        get => (double)GetValue(VerticalSpacingProperty);
        set => SetValue(VerticalSpacingProperty, value);
    }

    private static void OnLayoutPropertyChanged(DependencyObject d, DependencyPropertyChangedEventArgs e)
        => ((CenteredWrapPanel)d).InvalidateMeasure();

    protected override Size MeasureOverride(Size availableSize)
    {
        double limit = double.IsInfinity(availableSize.Width) ? double.PositiveInfinity : availableSize.Width;
        var childAvailable = new Size(limit, double.PositiveInfinity);
        double rowWidth = 0, rowHeight = 0, width = 0, height = 0;
        bool rowHasItems = false;
        foreach (UIElement child in Children)
        {
            child.Measure(childAvailable);
            Size size = child.DesiredSize;
            if (size.Width <= 0 && size.Height <= 0)
            {
                continue;  // collapsed
            }
            double needed = rowHasItems ? rowWidth + HorizontalSpacing + size.Width : size.Width;
            if (rowHasItems && needed > limit)
            {
                width = Math.Max(width, rowWidth);
                height += rowHeight + VerticalSpacing;
                rowWidth = size.Width;
                rowHeight = size.Height;
            }
            else
            {
                rowWidth = needed;
                rowHeight = Math.Max(rowHeight, size.Height);
            }
            rowHasItems = true;
        }
        if (rowHasItems)
        {
            width = Math.Max(width, rowWidth);
            height += rowHeight;
        }
        return new Size(double.IsInfinity(limit) ? width : Math.Min(width, limit), height);
    }

    protected override Size ArrangeOverride(Size finalSize)
    {
        double limit = finalSize.Width;
        var row = new List<UIElement>(Children.Count);
        double rowWidth = 0, rowHeight = 0, y = 0;
        foreach (UIElement child in Children)
        {
            Size size = child.DesiredSize;
            if (size.Width <= 0 && size.Height <= 0)
            {
                child.Arrange(new Rect(0, 0, 0, 0));
                continue;
            }
            double needed = row.Count > 0 ? rowWidth + HorizontalSpacing + size.Width : size.Width;
            if (row.Count > 0 && needed > limit)
            {
                ArrangeRow(row, rowWidth, rowHeight, y, limit);
                y += rowHeight + VerticalSpacing;
                row.Clear();
                rowWidth = size.Width;
                rowHeight = size.Height;
            }
            else
            {
                rowWidth = needed;
                rowHeight = Math.Max(rowHeight, size.Height);
            }
            row.Add(child);
        }
        if (row.Count > 0)
        {
            ArrangeRow(row, rowWidth, rowHeight, y, limit);
        }
        return finalSize;
    }

    private void ArrangeRow(List<UIElement> row, double rowWidth, double rowHeight, double y, double limit)
    {
        double x = Math.Max(0, (limit - rowWidth) / 2.0);
        foreach (UIElement child in row)
        {
            Size size = child.DesiredSize;
            double width = Math.Min(size.Width, Math.Max(0, limit));
            child.Arrange(new Rect(x, y + (rowHeight - size.Height) / 2.0, width, size.Height));
            x += width + HorizontalSpacing;
        }
    }
}
