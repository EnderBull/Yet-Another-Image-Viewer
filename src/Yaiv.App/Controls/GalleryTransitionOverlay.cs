// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;

namespace Yaiv.App.Controls;

/// <summary>
/// The existing gallery covers the viewer until its first frame or error.
/// There is no thumbnail copy, animation clock or intermediate opacity.
/// </summary>
internal sealed class GalleryTransitionOverlay(UIElement gallery, UIElement viewer)
{
    private bool _waiting;

    public void Hold()
    {
        _waiting = true;
        gallery.IsHitTestVisible = false;
        viewer.Opacity = 0;
    }

    public bool Reveal()
    {
        if (!_waiting) return false;
        gallery.Visibility = Visibility.Collapsed;
        Cancel();
        return true;
    }

    public void Cancel()
    {
        _waiting = false;
        viewer.Opacity = 1;
        gallery.IsHitTestVisible = true;
    }
}
