// SPDX-License-Identifier: GPL-3.0-or-later
namespace Yaiv.App.Interop;

/// <summary>
/// Owning wrapper of the native multi-threaded prefetch cache (<c>yaiv_cache</c>,
/// ABI v2). Every call except <see cref="Dispose"/> is non-blocking and safe to
/// make on the UI thread: decoding happens on native worker threads, the UI only
/// polls <see cref="TryGet"/> (a mutex + hash lookup).
/// </summary>
internal sealed class NativeFrameCache : IDisposable
{
    private nint _handle;

    public NativeFrameCache(CacheSettingsSnapshot settings)
    {
        NativeCacheConfig config = BuildConfig(settings);
        _handle = NativeMethods.CacheCreate(in config);
        if (_handle == nint.Zero)
        {
            throw new OutOfMemoryException("yaiv_cache_create failed");
        }
    }

    private nint Handle => _handle != nint.Zero ? _handle : throw new ObjectDisposedException(nameof(NativeFrameCache));

    /// <summary>Applies new memory settings at run time (budgets, burst policy).</summary>
    public void Configure(CacheSettingsSnapshot settings)
    {
        NativeCacheConfig config = BuildConfig(settings);
        NativeMethods.CacheConfigure(Handle, in config);
    }

    /// <summary>Switch folders with a ready frame and optionally its neighbour in the browsing direction.</summary>
    public bool EnterFolder(NativeImageList list, NativeImage preview, uint width, uint height, int direction,
                            NativeImage? adjacent)
    {
        // The adjacent preview is optional. Keep the owner alive across the call.
        int status = NativeMethods.CacheEnterFolder(Handle, list.DangerousHandle, preview, width, height,
                                                    direction, adjacent?.DangerousGetHandle() ?? 0);
        GC.KeepAlive(adjacent);
        return status == NativeStatus.Ok;
    }

    /// <summary>Copies the folder's paths + current index; drops every cached frame (new folder).</summary>
    public void SetList(NativeImageList list) => NativeMethods.CacheSetList(Handle, list.DangerousHandle);

    public void SetList(NativeImageList list, NativeImage? preview, uint width, uint height)
    {
        if (preview is null)
        {
            SetList(list);
        }
        else
        {
            NativeMethods.CacheSetListWithPreview(Handle, list.DangerousHandle, preview, width, height);
        }
    }

    /// <summary>
    /// Reuse frames after sorting or removing entries from the same scan.
    /// A fresh enumeration discards frames even if the paths still match.
    /// </summary>
    public void SyncList(NativeImageList list) => NativeMethods.CacheSyncList(Handle, list.DangerousHandle);

    public void SetViewport(uint width, uint height)
    {
        if (width > 0 && height > 0)
        {
            NativeMethods.CacheSetViewport(Handle, width, height);
        }
    }

    public void SetCurrent(int index)
    {
        if (index >= 0)
        {
            NativeMethods.CacheSetCurrent(Handle, index);
        }
    }

    /// <summary>Burst = arrow key held: the cache keeps the next frames ready in <paramref name="direction"/>.</summary>
    public void SetBurst(bool enabled, int direction) =>
        NativeMethods.CacheSetBurst(Handle, enabled ? 1 : 0, Math.Sign(direction));

    public void SetAstroGrid(bool enabled, bool linear) =>
        NativeMethods.CacheSetAstroGrid(Handle, enabled ? 1 : 0, linear ? 1 : 0);

    public void Request(int index, QualityTier tier)
    {
        if (index >= 0)
        {
            NativeMethods.CacheRequest(Handle, index, tier);
        }
    }

    public void SeedFull(int index, NativeImage image) => NativeMethods.CacheSeedFull(Handle, index, image);

    /// <summary>
    /// Non-blocking lookup. Returns <see cref="NativeStatus.Ok"/> with an owned image,
    /// <see cref="NativeStatus.Pending"/> while decoding, or the cached decode error.
    /// </summary>
    public int TryGet(int index, QualityTier tier, out NativeImage? image)
    {
        image = null;
        int status = NativeMethods.CacheTryGet(Handle, index, tier, out nint raw);
        if (status != NativeStatus.Ok)
        {
            return status;
        }
        return NativeImage.Adopt(raw, out image);
    }

    /// <summary>Leaves burst mode and trims to the normal budget right now.</summary>
    public void ReleaseBurst() => NativeMethods.CacheReleaseBurst(Handle);

    /// <summary>Drops every cached frame (pages returned to the OS); prefetch pauses until the next navigation.</summary>
    public void Clear() => NativeMethods.CacheClear(Handle);

    public NativeCacheStats GetStats()
    {
        var stats = new NativeCacheStats { StructSize = (uint)System.Runtime.InteropServices.Marshal.SizeOf<NativeCacheStats>() };
        NativeMethods.CacheGetStats(Handle, ref stats);
        return stats;
    }

    public void Dispose()
    {
        nint h = Interlocked.Exchange(ref _handle, nint.Zero);
        if (h != nint.Zero)
        {
            NativeMethods.CacheDestroy(h);  // joins the native workers, frees every frame
        }
    }

    private static NativeCacheConfig BuildConfig(CacheSettingsSnapshot settings)
    {
        NativeMethods.CacheConfigInit(out NativeCacheConfig config);
        config.NormalBudgetBytes = settings.NormalBudgetBytes;
        config.BurstPolicy = settings.BurstPolicy;
        config.BurstFixedBytes = settings.BurstFixedBytes;
        config.BurstReleaseDelayMs = settings.BurstReleaseDelayMs;
        return config;
    }
}

/// <summary>Immutable, already validated cache settings in bytes (see <c>Settings.CacheSettings</c>).</summary>
internal readonly record struct CacheSettingsSnapshot(
    ulong NormalBudgetBytes,
    BurstPolicy BurstPolicy,
    ulong BurstFixedBytes,
    int BurstReleaseDelayMs);
