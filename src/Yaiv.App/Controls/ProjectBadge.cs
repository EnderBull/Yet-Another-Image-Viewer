// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.UI;

namespace Yaiv.App.Controls;

internal readonly record struct ProjectBadge(string Text, uint Fill, uint Ink)
{
    internal static ProjectBadge? For(string? path)
    {
        ReadOnlySpan<char> ext = Path.GetExtension(path.AsSpan());
        if (ext.Equals(".psd", StringComparison.OrdinalIgnoreCase)) return new("PSD", 0x09284A, 0x79CBFF);
        if (ext.Equals(".psb", StringComparison.OrdinalIgnoreCase)) return new("PSB", 0x09284A, 0x79CBFF);
        if (ext.Equals(".ai", StringComparison.OrdinalIgnoreCase)) return new("Ai", 0x421C06, 0xFFB24C);
        if (ext.Equals(".eps", StringComparison.OrdinalIgnoreCase)) return new("EPS", 0x793509, 0xFFF2DC);
        return null;
    }

    internal void Apply(Border plate)
    {
        var label = (TextBlock)plate.Child;
        if (label.Text == Text && plate.Tag is ProjectBadge) return;
        plate.Tag = this;
        plate.Background = Brush(Fill);
        label.Foreground = Brush(Ink);
        label.Text = Text;
    }

    internal static Border CreateCompact() => new()
    {
        HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Bottom,
        IsHitTestVisible = false, Padding = new Thickness(3, 0, 3, 1), Margin = new Thickness(2),
        CornerRadius = new CornerRadius(3),
        Child = new TextBlock { FontSize = 10, FontWeight = Microsoft.UI.Text.FontWeights.Bold }
    };

    private static SolidColorBrush Brush(uint rgb) => new(Color.FromArgb(255,
        (byte)(rgb >> 16), (byte)(rgb >> 8), (byte)rgb));
}
