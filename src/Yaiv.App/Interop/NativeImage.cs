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

    /// <summary>
    /// Decodes on the calling thread (never call on the UI thread).
    /// <paramref name="preferEmbeddedPreview"/> selects the fast Preview tier (RAW: embedded JPEG).
    /// </summary>
    public static int Decode(string path, NativePixelFormat format, uint maxWidth, uint maxHeight,
                             DecodeCancellation? cancellation, out NativeImage? image, bool preferEmbeddedPreview = false)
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
