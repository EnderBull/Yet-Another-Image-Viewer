// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.UI;

namespace Yaiv.App.Controls;

public sealed partial class WelcomeView : UserControl
{
    private Microsoft.UI.Composition.DropShadow? _welcomeIconShadow;
    private bool _welcomeArtworkLoaded;

    internal event RoutedEventHandler? OpenImage;
    internal event RoutedEventHandler? OpenFolder;
    internal event RoutedEventHandler? OpenPersonalGallery;
    private void PersonalGallery_Click(object sender, RoutedEventArgs e) => OpenPersonalGallery?.Invoke(sender, e);
    internal event Action<string>? OpenShortcut;

    public WelcomeView()
    {
        InitializeComponent();
        ActualThemeChanged += (_, _) => ApplyWelcomeTheme(ActualTheme != ElementTheme.Light);
        Loaded += (_, _) => PrepareArtwork();
    }

    internal void FocusOpenImage() => WelcomeOpenImageButton.Focus(FocusState.Programmatic);

    internal void ShowError(string message)
    {
        WelcomeError.Text = message;
        WelcomeError.Visibility = Visibility.Visible;
    }

    internal void ClearError() => WelcomeError.Visibility = Visibility.Collapsed;

    internal void SetShortcuts(List<WelcomeFolderShortcut> shortcuts)
    {
        WelcomeShortcuts.ItemsSource = shortcuts;
        WelcomeQuickStart.Visibility = shortcuts.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    internal void PrepareArtwork()
    {
        ApplyWelcomeTheme(ActualTheme != ElementTheme.Light);
        if (!_welcomeArtworkLoaded) DispatcherQueue.TryEnqueue(DispatcherQueuePriority.Low, LoadWelcomeArtwork);
    }

    private void OpenFile_Click(object sender, RoutedEventArgs e) => OpenImage?.Invoke(sender, e);
    private void OpenFolder_Click(object sender, RoutedEventArgs e) => OpenFolder?.Invoke(sender, e);

    private void WelcomeShortcut_Click(object sender, RoutedEventArgs e)
    {
        if (sender is Button { Tag: string folder }) OpenShortcut?.Invoke(folder);
    }

    private void WelcomePanel_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        // Fill the viewport on tall windows while still letting taller content scroll.
        WelcomeScrollContent.MinHeight = e.NewSize.Height;
    }

    /// <summary>
    /// Welcome icon halo and shadow: dreamy but never glaring in dark mode, much fainter in light
    /// mode so the cyan / violet feathering never looks muddy on the bright Mica.
    /// </summary>
    private void ApplyWelcomeTheme(bool dark)
    {
        WelcomeHalo.Opacity = dark ? 1.0 : 0.42;
        if (_welcomeIconShadow is not null)
        {
            _welcomeIconShadow.Opacity = dark ? 0.50f : 0.20f;
        }
    }

    private void LoadWelcomeArtwork()
    {
        if (Visibility != Visibility.Visible || _welcomeArtworkLoaded || !IsLoaded)
        {
            return;
        }
        _welcomeArtworkLoaded = true;
        WelcomeIcon.ImageOpened += (_, _) => RefreshWelcomeIconShadowMask();
        WelcomeIcon.Source = SettingsDialog.LoadAppIcon();
        WelcomeHalo.Source = CreateDitheredHaloBitmap(360);
        WelcomeIconFallback.Visibility = WelcomeIcon.Source is null ? Visibility.Visible : Visibility.Collapsed;
        AttachWelcomeIconShadow();
    }

    /// <summary>
    /// Restrained floating depth for the welcome icon: a soft composition drop shadow that follows
    /// the icon's own alpha (rounded corners included), hosted on a sibling just behind it.
    /// </summary>
    private void AttachWelcomeIconShadow()
    {
        if (_welcomeIconShadow is not null || WelcomeIcon.Source is null)
        {
            return;
        }
        try
        {
            Microsoft.UI.Composition.Compositor compositor =
                Microsoft.UI.Xaml.Hosting.ElementCompositionPreview.GetElementVisual(WelcomeIconShadowHost).Compositor;
            Microsoft.UI.Composition.DropShadow shadow = compositor.CreateDropShadow();
            shadow.Mask = WelcomeIcon.GetAlphaMask();
            shadow.BlurRadius = 32f;
            shadow.Offset = new System.Numerics.Vector3(0f, 12f, 0f);
            shadow.Color = Color.FromArgb(0xFF, 0x0A, 0x0E, 0x30);
            Microsoft.UI.Composition.SpriteVisual visual = compositor.CreateSpriteVisual();
            visual.Size = new System.Numerics.Vector2((float)WelcomeIcon.Width, (float)WelcomeIcon.Height);
            visual.Shadow = shadow;
            Microsoft.UI.Xaml.Hosting.ElementCompositionPreview.SetElementChildVisual(WelcomeIconShadowHost, visual);
            _welcomeIconShadow = shadow;
            ApplyWelcomeTheme(ActualTheme != ElementTheme.Light);
        }
        catch (Exception)
        {
            _welcomeIconShadow = null;  // purely decorative: the icon still shows without it
        }
    }

    private void RefreshWelcomeIconShadowMask()
    {
        if (_welcomeIconShadow is not null)
        {
            _welcomeIconShadow.Mask = WelcomeIcon.GetAlphaMask();  // the decoded pixels are now in
        }
    }

    /// <summary>
    /// Pre-renders a 3-lobe smooth Gaussian cyan-sapphire-violet ambient halo into a premultiplied
    /// BGRA8 bitmap with triangular-PDF (TPDF) dithering so dark/HDR displays show zero 8-bit banding.
    /// </summary>
    private static Microsoft.UI.Xaml.Media.Imaging.WriteableBitmap CreateDitheredHaloBitmap(int size)
    {
        var bmp = new Microsoft.UI.Xaml.Media.Imaging.WriteableBitmap(size, size);
        byte[] pixels = new byte[size * size * 4];

        // Lobe centres in normalized [0..1] coordinates matching the 5C-1 icon gradient direction.
        const double inv2SigmaSide = 1.0 / (2.0 * 0.148 * 0.148);
        const double inv2SigmaCore = 1.0 / (2.0 * 0.115 * 0.115);
        double invSize = 1.0 / (size - 1);
        uint rng = 0x9E3779B9u;

        static double NextUnit(ref uint state)
        {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return (state & 0x00FFFFFFu) * (1.0 / 16777216.0);
        }

        int offset = 0;
        for (int y = 0; y < size; y++)
        {
            double ny = y * invSize;
            double dyTL = ny - 0.42;
            double dyBR = ny - 0.58;
            double dyC = ny - 0.50;
            for (int x = 0; x < size; x++)
            {
                double nx = x * invSize;
                double dxTL = nx - 0.42;
                double dxBR = nx - 0.58;
                double dxC = nx - 0.50;

                // Soft circular vignette reaching 0 cleanly before the square boundary.
                double r2 = dxC * dxC + dyC * dyC;
                double edgeFade = r2 >= 0.24 ? 0.0 : 1.0 - (r2 / 0.24) * (r2 / 0.24);

                double gTL = Math.Exp(-(dxTL * dxTL + dyTL * dyTL) * inv2SigmaSide) * 0.25 * edgeFade;
                double gBR = Math.Exp(-(dxBR * dxBR + dyBR * dyBR) * inv2SigmaSide) * 0.25 * edgeFade;
                double gC = Math.Exp(-r2 * inv2SigmaCore) * 0.16 * edgeFade;

                // Screen-like additive premultiplied blend of the 3 soft Gaussian lobes:
                // TL cyan-azure (#14BAFA), BR royal-violet (#8B46FF), center sapphire (#2B6BFF).
                double a = 1.0 - (1.0 - gTL) * (1.0 - gBR) * (1.0 - gC);
                if (a <= 1e-5)
                {
                    offset += 4;
                    continue;
                }

                double pr = gTL * (20.0 / 255.0) + gBR * (139.0 / 255.0) + gC * (43.0 / 255.0);
                double pg = gTL * (186.0 / 255.0) + gBR * (70.0 / 255.0) + gC * (107.0 / 255.0);
                double pb = gTL * (250.0 / 255.0) + gBR * (255.0 / 255.0) + gC * (255.0 / 255.0);

                // Clamp premultiplied channels to alpha and apply ±1 LSB TPDF dithering.
                double tpdf = (NextUnit(ref rng) + NextUnit(ref rng) - 1.0) / 255.0;
                byte ba = (byte)Math.Clamp((int)Math.Floor((a + tpdf) * 255.0 + 0.5), 0, 255);
                byte bb = (byte)Math.Clamp((int)Math.Floor((Math.Min(pb, a) + tpdf) * 255.0 + 0.5), 0, ba);
                byte bg = (byte)Math.Clamp((int)Math.Floor((Math.Min(pg, a) + tpdf) * 255.0 + 0.5), 0, ba);
                byte br = (byte)Math.Clamp((int)Math.Floor((Math.Min(pr, a) + tpdf) * 255.0 + 0.5), 0, ba);

                pixels[offset++] = bb;
                pixels[offset++] = bg;
                pixels[offset++] = br;
                pixels[offset++] = ba;
            }
        }

        using Stream stream = System.Runtime.InteropServices.WindowsRuntime.WindowsRuntimeBufferExtensions.AsStream(bmp.PixelBuffer);
        stream.Write(pixels, 0, pixels.Length);
        bmp.Invalidate();
        return bmp;
    }
}
