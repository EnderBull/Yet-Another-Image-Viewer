// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices.WindowsRuntime;
using Microsoft.UI.Xaml.Media.Imaging;
using Yaiv.App.Interop;

namespace Yaiv.App.Imaging;

/// <summary>
/// Phase 1 pixel bridge: native BGRA8 premultiplied frame -> XAML WriteableBitmap.
/// Must run on the UI thread. Reuses the previous bitmap when the size matches
/// (typical for time-lapse sequences), avoiding a new GPU surface per frame.
/// Phase 3 replaces this path with a Direct3D 11 / Direct2D FP16 SwapChainPanel renderer.
/// </summary>
internal static unsafe class BitmapBridge
{
    public static WriteableBitmap? ToWriteableBitmap(NativeImage image, WriteableBitmap? reuse)
    {
        NativeImageInfo info = image.Info;
        if (info.PixelFormat != NativePixelFormat.Bgra8Premultiplied || info.Width == 0 || info.Height == 0)
        {
            return null;
        }
        int width = checked((int)info.Width);
        int height = checked((int)info.Height);
        int rowBytes = checked(width * 4);
        byte* pixels = image.Pixels;
        if (pixels == null)
        {
            return null;
        }

        WriteableBitmap bitmap = reuse is not null && reuse.PixelWidth == width && reuse.PixelHeight == height
            ? reuse
            : new WriteableBitmap(width, height);

        using (Stream stream = bitmap.PixelBuffer.AsStream())
        {
            stream.Position = 0;
            if (info.Stride == (uint)rowBytes)
            {
                stream.Write(new ReadOnlySpan<byte>(pixels, checked(rowBytes * height)));
            }
            else
            {
                for (int y = 0; y < height; y++)
                {
                    stream.Write(new ReadOnlySpan<byte>(pixels + (long)y * info.Stride, rowBytes));
                }
            }
        }
        bitmap.Invalidate();
        return bitmap;
    }
}
