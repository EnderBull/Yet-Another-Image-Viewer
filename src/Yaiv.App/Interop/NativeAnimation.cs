// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

/// <summary>
/// Owning handle of a native animation. APNG and AVIF decode into an automatic
/// playback cache. GIF and WebP use the existing in-memory player.
/// Internally synchronised; <see cref="Open"/> blocks (call it off the UI thread).
/// </summary>
internal sealed unsafe class NativeAnimation : SafeHandle
{
    private NativeAnimation(nint handle) : base(nint.Zero, ownsHandle: true) => SetHandle(handle);

    public override bool IsInvalid => handle == nint.Zero;

    public NativeAnimInfo Info { get; private set; }

    protected override bool ReleaseHandle()
    {
        nint released = handle;
        if (NativeMethods.AnimCancelBackground(released) == 0 ||
            !ThreadPool.UnsafeQueueUserWorkItem(static animation => NativeMethods.AnimDestroy(animation), released, false))
        {
            NativeMethods.AnimDestroy(released);
        }
        return true;
    }

    public static int Open(string path, DecodeCancellation? cancellation, out NativeAnimation? animation)
    {
        animation = null;
        int status = NativeMethods.AnimOpenBuffered(path, cancellation is null ? null : cancellation.FlagPointer, out nint raw);
        if (status != NativeStatus.Ok || raw == nint.Zero)
        {
            return status == NativeStatus.Ok ? NativeStatus.Failed : status;
        }
        var result = new NativeAnimation(raw);
        var info = new NativeAnimInfo { StructSize = (uint)sizeof(NativeAnimInfo) };
        if (NativeMethods.AnimGetInfo(raw, ref info) != NativeStatus.Ok)
        {
            result.Dispose();
            return NativeStatus.Failed;
        }
        result.Info = info;
        animation = result;
        return NativeStatus.Ok;
    }

    public NativeAnimState State
    {
        get
        {
            var state = new NativeAnimState { StructSize = (uint)sizeof(NativeAnimState) };
            NativeMethods.AnimGetState(handle, ref state);
            return state;
        }
    }

    public int Tick(double elapsedMs, out int changed) => NativeMethods.AnimTick(handle, elapsedMs, out changed);

    public bool HasPendingFrame => NativeMethods.AnimHasPendingFrame(handle) != 0;

    public void SetPlaying(bool playing) => NativeMethods.AnimSetPlaying(handle, playing ? 1 : 0);

    public void TogglePlaying() => NativeMethods.AnimTogglePlaying(handle);

    /// <summary>Pauses and moves <paramref name="delta"/> frames (wraps around).</summary>
    public void Step(int delta) => NativeMethods.AnimStep(handle, delta);

    /// <summary>Composited current frame in its native SDR or HDR format. The caller disposes it.</summary>
    public NativeImage? RenderFrame(bool forCopy = false)
    {
        int status = forCopy ? NativeMethods.AnimCaptureCopy(handle, out nint raw)
                             : NativeMethods.AnimRenderFrame(handle, out raw);
        return status == NativeStatus.Ok &&
               NativeImage.Adopt(raw, out NativeImage? image) == NativeStatus.Ok ? image : null;
    }
}
