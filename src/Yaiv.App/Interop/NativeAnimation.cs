// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

/// <summary>
/// Owning handle of a <c>yaiv_anim</c> (ABI v3): every frame of a GIF / animated
/// WebP decoded once, composited natively (disposal methods 0-3, blend modes)
/// and timed by the native player (delays &lt; 20 ms play as 100 ms, loop counts).
/// Internally synchronised; <see cref="Open"/> blocks (call it off the UI thread).
/// </summary>
internal sealed unsafe class NativeAnimation : SafeHandle
{
    /// <summary>Raw frame memory limit; larger animations stay a still first frame.</summary>
    public const ulong MaxRawBytes = 1UL << 30;

    private NativeAnimation(nint handle) : base(nint.Zero, ownsHandle: true) => SetHandle(handle);

    public override bool IsInvalid => handle == nint.Zero;

    public NativeAnimInfo Info { get; private set; }

    protected override bool ReleaseHandle()
    {
        NativeMethods.AnimDestroy(handle);
        return true;
    }

    public static int Open(string path, DecodeCancellation? cancellation, out NativeAnimation? animation)
    {
        animation = null;
        int status = NativeMethods.AnimOpen(path, MaxRawBytes, cancellation is null ? null : cancellation.FlagPointer, out nint raw);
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

    /// <summary>Advances the clock; true when the visible frame changed.</summary>
    public bool Tick(double elapsedMs) =>
        NativeMethods.AnimTick(handle, elapsedMs, out int changed) == NativeStatus.Ok && changed != 0;

    public void SetPlaying(bool playing) => NativeMethods.AnimSetPlaying(handle, playing ? 1 : 0);

    public void TogglePlaying() => NativeMethods.AnimTogglePlaying(handle);

    /// <summary>Pauses and moves <paramref name="delta"/> frames (wraps around).</summary>
    public void Step(int delta) => NativeMethods.AnimStep(handle, delta);

    /// <summary>Composited current frame (canvas size, BGRA8). The caller disposes it.</summary>
    public NativeImage? RenderFrame()
    {
        return NativeMethods.AnimRenderFrame(handle, out nint raw) == NativeStatus.Ok &&
               NativeImage.Adopt(raw, out NativeImage? image) == NativeStatus.Ok ? image : null;
    }
}
