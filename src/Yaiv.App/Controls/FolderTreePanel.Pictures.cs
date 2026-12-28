// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Yaiv.App.Imaging;

namespace Yaiv.App.Controls;

public sealed partial class FolderTreePanel
{
    private const int PictureHeight = 46;
    private sealed record PictureButton(Button Button, Image Image, string Path);
    private readonly Dictionary<int, PictureButton> _pictures = [];
    private ThumbnailCache? _pictureCache;
    private Func<int, string?>? _picturePath;
    private Func<string, string>? _pictureLabel;
    private int _pictureCount, _pictureIndex;
    internal event Action<int>? PictureInvoked;

    internal void SetPictures(ThumbnailCache? cache, int count = 0, int index = -1,
        Func<int, string?>? path = null, Func<string, string>? label = null)
    {
        if (_pictureCache != null)
        {
            _pictureCache.ThumbnailReady -= PictureReady;
            if (cache == null) _pictureCache.SetSidebar([]);
        }
        _pictureCache = cache;
        _picturePath = path;
        _pictureLabel = label;
        _pictureCount = count;
        _pictureIndex = index;
        _pictures.Clear();
        PictureRows.Children.Clear();
        PictureRows.Height = count * (double)PictureHeight;
        PictureSection.Visibility = cache == null ? Visibility.Collapsed : Visibility.Visible;
        PictureRow.Height = cache == null ? new GridLength(0) : new GridLength(.85, GridUnitType.Star);
        if (cache == null) return;
        cache.ThumbnailReady += PictureReady;
        RevealPicture();
        // Wait for the new extent before scrolling to a distant selection.
        DispatcherQueue.TryEnqueue(RevealPicture);
    }

    internal void SelectPicture(int index)
    {
        if (_pictureCache == null || index == _pictureIndex) return;
        _pictureIndex = index;
        RevealPicture();
    }

    private void RevealPicture()
    {
        if (_pictureCache == null) return;
        PictureCount.Text = $"{Math.Max(0, _pictureIndex + 1)} / {_pictureCount}";
        double top = _pictureIndex * (double)PictureHeight, height = PictureScroll.ActualHeight;
        // Short lists always start directly below the heading. For long lists
        // scroll only far enough to bring the whole selected row into view.
        if (height > 0)
        {
            double offset = Math.Clamp(PictureScroll.VerticalOffset,
                Math.Max(0, top + Math.Min(height, PictureHeight) - height), Math.Max(0, top));
            if (PictureRows.Height <= height) offset = 0;
            if (Math.Abs(offset - PictureScroll.VerticalOffset) > .1)
                PictureScroll.ChangeView(null, offset, null, true);
        }
        RenderPictures();
    }

    // Keep only the viewport and a one-row buffer, even for very large directories.
    private void RenderPictures()
    {
        if (_pictureCache == null || _picturePath == null) return;
        int first = Math.Max(0, (int)(PictureScroll.VerticalOffset / PictureHeight) - 1);
        int end = Math.Min(_pictureCount, first + 3 + (int)Math.Ceiling(PictureScroll.ActualHeight / PictureHeight));
        foreach (int index in _pictures.Keys.ToArray())
        {
            if (index >= first && index < end) continue;
            PictureRows.Children.Remove(_pictures[index].Button);
            _pictures.Remove(index);
        }
        List<(string, int)> wanted = [];
        for (int i = first; i < end; i++)
        {
            if (!_pictures.TryGetValue(i, out var item))
            {
                if (_picturePath(i) is not string path) continue;
                string name = _pictureLabel?.Invoke(path) ?? System.IO.Path.GetFileName(path);
                var image = new Image { Width = 48, Height = 36, Stretch = Stretch.Uniform, Source = _pictureCache.TryGet(path) };
                var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 10 };
                row.Children.Add(image);
                row.Children.Add(new TextBlock { Text = name, Width = 154, TextTrimming = TextTrimming.CharacterEllipsis,
                    VerticalAlignment = VerticalAlignment.Center });
                var button = new Button { Style = (Style)Application.Current.Resources["StatusBarButtonStyle"],
                    Content = row, Width = 234, Height = PictureHeight - 2, Padding = new Thickness(6, 2, 6, 2),
                    HorizontalContentAlignment = HorizontalAlignment.Left };
                AutomationProperties.SetName(button, name);
                ToolTipService.SetToolTip(button, name);
                int index = i;
                button.Click += (_, _) =>
                {
                    if (_picturePath?.Invoke(index) == path) PictureInvoked?.Invoke(index);
                };
                Canvas.SetTop(button, i * (double)PictureHeight);
                Canvas.SetLeft(button, 8);
                PictureRows.Children.Add(button);
                _pictures[i] = item = new(button, image, path);
            }
            if (i == _pictureIndex)
                item.Button.Background = (Brush)Application.Current.Resources["SubtleFillColorSecondaryBrush"];
            else item.Button.ClearValue(Control.BackgroundProperty);
            wanted.Add((item.Path, Math.Abs(i - _pictureIndex)));
        }
        _pictureCache.SetSidebar(wanted.ToArray());
    }

    private void PictureReady(string path)
    {
        foreach (var item in _pictures.Values)
            if (item.Path == path) item.Image.Source = _pictureCache?.TryGet(path);
    }
}
