// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

/// <summary>Owning handle of a decoded <c>yaiv_image</c> (immutable, thread-agnostic).</summary>
internal sealed unsafe class NativeImage : SafeHandle
{
    private NativeImage() : base(nint.Zero, ownsHandle: true) { }

    private NativeImage(nint handle) : base(nint.Zero, ownsHandle: true) => SetHandle(handle);

    public override bool IsInvalid => handle == nint.Zero;

    public NativeImageInfo Info { get; private set; }

    public string FormatName { get; private set; } = string.Empty;

    /// <summary>Pointer to the tightly packed pixels. Valid while this handle is alive.</summary>
    public byte* Pixels => NativeMethods.ImageGetPixels(handle);

    protected override bool ReleaseHandle()
    {
        NativeMethods.ImageRelease(handle);
        return true;
    }

    /// <summary>True when the pixels come from a JPEG preview embedded in a RAW file.</summary>
    public bool IsEmbeddedPreview => (Info.Flags & NativeImageFlags.EmbeddedPreview) != 0;

    public bool IsDocumentPreview => (Info.Flags & NativeImageFlags.DocumentPreview) != 0;

    public bool IsHdr => (Info.Flags & NativeImageFlags.Hdr) != 0;

    public bool HasAlpha => (Info.Flags & NativeImageFlags.HasAlpha) != 0;

    public bool IsAnimated => (Info.Flags & NativeImageFlags.Animated) != 0 && Info.FrameCount > 1;

    public bool IsVector => (Info.Flags & NativeImageFlags.Vector) != 0;

    public bool IsMultiSize => (Info.Flags & NativeImageFlags.MultiSize) != 0;

    /// <summary>Phase 3B: astronomical FITS image (stretch toggle available).</summary>
    public bool IsAstronomical => (Info.Flags & (NativeImageFlags.Fits | NativeImageFlags.Xisf)) != 0;

    /// <summary>Raw <c>yaiv_image*</c> for native calls; valid while this handle is alive.</summary>
    internal nint RawHandle => handle;

    /// <summary>New handle sharing the same immutable pixels (ABI v3 yaiv_image_retain).</summary>
    public NativeImage? Retain()
    {
        bool addedRef = false;
        try
        {
            DangerousAddRef(ref addedRef);
            nint raw = NativeMethods.ImageRetain(handle);
            return raw != nint.Zero && Adopt(raw, out NativeImage? image) == NativeStatus.Ok ? image : null;
        }
        catch (ObjectDisposedException)
        {
            return null;
        }
        finally
        {
            if (addedRef)
            {
                DangerousRelease();
            }
        }
    }

    /// <summary>SDR BGRA8 rendition (tone mapped when HDR); shares the pixels when already BGRA8.</summary>
    public NativeImage? ConvertToBgra8()
    {
        return NativeMethods.ImageConvertToBgra8(handle, out nint raw) == NativeStatus.Ok &&
               Adopt(raw, out NativeImage? image) == NativeStatus.Ok ? image : null;
    }

    /// <summary>
    /// Phase 3A decode (off the UI thread): ICO sub-image and SVG raster scale / region.
    /// <paramref name="region"/> is in intrinsic (source) units; null = whole image.
    /// </summary>
    public static int DecodeEx(string path, uint maxWidth, uint maxHeight, int subImageIndex, float vectorScale,
                               NativeRectF? region, DecodeCancellation? cancellation, out NativeImage? image,
                               bool thumbnail = false)
    {
        image = null;
        NativeRectF r = region ?? default;
        var options = new NativeDecodeOptions
        {
            StructSize = (uint)sizeof(NativeDecodeOptions),
            PixelFormat = NativePixelFormat.Bgra8Premultiplied,
            MaxWidth = maxWidth,
            MaxHeight = maxHeight,
            ApplyOrientation = 1,
            PreferEmbeddedPreview = thumbnail ? 1 : 0,
            CancelFlag = cancellation is null ? null : cancellation.FlagPointer,
            SubImageIndex = subImageIndex,
            DecodeFlags = thumbnail ? NativeDecodeFlags.NoHdrPromotion : NativeDecodeFlags.None,
            VectorScale = vectorScale,
            RegionX = r.X,
            RegionY = r.Y,
            RegionWidth = r.Width,
            RegionHeight = r.Height,
        };
        int status = NativeMethods.DecodeFile(path, in options, out nint raw);
        if (status != NativeStatus.Ok || raw == nint.Zero)
        {
            return status == NativeStatus.Ok ? NativeStatus.Failed : status;
        }
        return Adopt(raw, out image);
    }

    /// <summary>
    /// Phase 4: RGB + luma histogram of these pixels (sampled to at most <paramref name="maxSamples"/>
    /// pixels). Thread-safe; call it off the UI thread. Returns null on failure.
    /// </summary>
    public static NativeLuminanceStats? MeasureLuminance(NativeImage? image, string? astroPath, DecodeCancellation cancellation)
    {
        int status = NativeMethods.MeasureLuminance(image?.RawHandle ?? 0, astroPath, cancellation.FlagPointer, out var stats);
        return status == NativeStatus.Ok && stats.Count != 0 ? stats : null;
    }

    public HistogramData? ComputeHistogram(uint maxSamples = 0)
    {
        NativeHistogram h = default;
        h.StructSize = (uint)sizeof(NativeHistogram);
        if (NativeMethods.ImageComputeHistogram(handle, maxSamples, &h) != NativeStatus.Ok)
        {
            return null;
        }
        var data = new HistogramData(h.SampleCount);
        new ReadOnlySpan<uint>(h.Red, 256).CopyTo(data.Red);
        new ReadOnlySpan<uint>(h.Green, 256).CopyTo(data.Green);
        new ReadOnlySpan<uint>(h.Blue, 256).CopyTo(data.Blue);
        new ReadOnlySpan<uint>(h.Luma, 256).CopyTo(data.Luma);
        return data;
    }

    /// <summary>
    /// Phase 4: EXIF / FITS header / colour facts of a file as "key\tvalue" lines (see
    /// yaiv_read_image_metadata). A few small reads; still blocking I/O: off the UI thread.
    /// </summary>
    public static string? ReadMetadataText(string path)
    {
        const int InitialSize = 8192;
        byte[] buffer = new byte[InitialSize];
        int status;
        int required;
        fixed (byte* p = buffer)
        {
            status = NativeMethods.ReadImageMetadata(path, p, buffer.Length, out required);
        }
        if (status == NativeStatus.BufferTooSmall && required > buffer.Length)
        {
            buffer = new byte[required];
            fixed (byte* p = buffer)
            {
                status = NativeMethods.ReadImageMetadata(path, p, buffer.Length, out required);
            }
        }
        if (status != NativeStatus.Ok || required <= 0)
        {
            return null;
        }
        return System.Text.Encoding.UTF8.GetString(buffer, 0, required - 1);
    }

    /// <summary>Embedded sizes of a multi-size icon (empty for single images). Off the UI thread.</summary>
    public static IReadOnlyList<NativeSubImage> ProbeSubImages(string path, out int defaultIndex)
    {
        defaultIndex = -1;
        const int Capacity = 64;
        var items = new NativeSubImage[Capacity];
        int status;
        int count;
        fixed (NativeSubImage* p = items)
        {
            status = NativeMethods.ProbeSubImages(path, p, Capacity, out count, out defaultIndex);
        }
        if ((status != NativeStatus.Ok && status != NativeStatus.BufferTooSmall) || count <= 0)
        {
            return Array.Empty<NativeSubImage>();
        }
        return items.AsSpan(0, Math.Min(count, Capacity)).ToArray();
    }

    /// <summary>
    /// Decodes on the calling thread (never call on the UI thread).
    /// <paramref name="preferEmbeddedPreview"/> selects the fast Preview tier (RAW: embedded JPEG).
    /// </summary>
    public static int Decode(string path, NativePixelFormat format, uint maxWidth, uint maxHeight,
                             DecodeCancellation? cancellation, out NativeImage? image, bool preferEmbeddedPreview = false,
                             NativeDecodeFlags decodeFlags = NativeDecodeFlags.None)
    {
        image = null;
        var options = new NativeDecodeOptions
        {
            StructSize = (uint)sizeof(NativeDecodeOptions),
            PixelFormat = format,
            MaxWidth = maxWidth,
            MaxHeight = maxHeight,
            ApplyOrientation = 1,
            PreferEmbeddedPreview = preferEmbeddedPreview ? 1 : 0,
            CancelFlag = cancellation is null ? null : cancellation.FlagPointer,
            SubImageIndex = -1,
            DecodeFlags = decodeFlags,
        };
        int status = NativeMethods.DecodeFile(path, in options, out nint raw);
        if (status != NativeStatus.Ok || raw == nint.Zero)
        {
            return status == NativeStatus.Ok ? NativeStatus.Failed : status;
        }
        return Adopt(raw, out image);
    }

    /// <summary>
    /// Takes ownership of a raw <c>yaiv_image*</c> (from yaiv_decode_file or the prefetch
    /// cache) and reads its info. The handle is released on failure.
    /// </summary>
    internal static int Adopt(nint raw, out NativeImage? image)
    {
        image = null;
        if (raw == nint.Zero)
        {
            return NativeStatus.Failed;
        }
        var result = new NativeImage(raw);
        if (NativeMethods.ImageGetInfo(raw, out NativeImageInfo info) != NativeStatus.Ok)
        {
            result.Dispose();
            return NativeStatus.Failed;
        }
        result.Info = info;
        result.FormatName = NativeMethods.GetUtf8String(
            (byte* b, int s, out int r) => NativeMethods.ImageGetFormatName(raw, b, s, out r)) ?? string.Empty;
        image = result;
        return NativeStatus.Ok;
    }
}

/// <summary>Phase 4: 256-bucket R / G / B / luma histogram (managed copy).</summary>
internal sealed class HistogramData
{
    public HistogramData(ulong samples) => Samples = samples;

    public ulong Samples { get; }
    public uint[] Red { get; } = new uint[256];
    public uint[] Green { get; } = new uint[256];
    public uint[] Blue { get; } = new uint[256];
    public uint[] Luma { get; } = new uint[256];
}

/// <summary>
/// Cancellation flag living in unmanaged memory so the native decoder can poll
/// it while running. Set() and the native read may race (by design); the memory
/// is freed only after the decode call that uses it has returned.
/// </summary>
internal sealed unsafe class DecodeCancellation : IDisposable
{
    private readonly object _gate = new();
    private int* _flag;

    public DecodeCancellation()
    {
        _flag = (int*)NativeMemory.AllocZeroed(sizeof(int));
    }

    public int* FlagPointer => _flag;

    public bool IsCancelled
    {
        get
        {
            lock (_gate)
            {
                return _flag != null && Volatile.Read(ref *_flag) != 0;
            }
        }
    }

    public void Cancel()
    {
        lock (_gate)
        {
            if (_flag != null)
            {
                Volatile.Write(ref *_flag, 1);
            }
        }
    }

    public void Dispose()
    {
        lock (_gate)
        {
            if (_flag != null)
            {
                NativeMemory.Free(_flag);
                _flag = null;
            }
        }
    }
}
