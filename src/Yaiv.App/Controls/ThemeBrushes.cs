// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Media;

namespace Yaiv.App.Controls;

/// <summary>
/// Resolves the app's theme-dictionary brushes (App.xaml) for an element's actual theme.
/// Looking a key up in <c>Application.Current.Resources</c> from code returns the
/// application-level theme's value, which is wrong once the user forces dark / light in
/// settings (RootGrid.RequestedTheme), so code-built visuals use this helper and refresh on
/// ActualThemeChanged.
/// </summary>
internal static class ThemeBrushes
{
    public static Brush? Get(FrameworkElement element, string key)
    {
        ResourceDictionary resources = Application.Current.Resources;
        string dictionary = element.ActualTheme == ElementTheme.Light ? "Light" : "Default";
        if (resources.ThemeDictionaries.TryGetValue(dictionary, out object? themed) && themed is ResourceDictionary rd &&
            rd.TryGetValue(key, out object? value) && value is Brush brush)
        {
            return brush;
        }
        return resources.TryGetValue(key, out object? any) && any is Brush fallback ? fallback : null;
    }
}
