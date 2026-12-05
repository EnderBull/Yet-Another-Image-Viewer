// SPDX-License-Identifier: GPL-3.0-or-later
// P/Invoke bindings for Yaiv.Native.dll. Mirrors src/Yaiv.Native/include/yaiv_native.h.
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

internal static class NativeStatus
{
    public const int Ok = 0;
    public const int InvalidArg = 1;
    public const int NotFound = 2;
    public const int Unsupported = 3;
    public const int Corrupt = 4;
    public const int Cancelled = 5;
    public const int OutOfMemory = 6;
    public const int Empty = 7;
    public const int BufferTooSmall = 8;
    public const int IoError = 9;
    public const int Failed = 10;
    public const int Pending = 11;
}

internal enum NavCommand : int
{
    Next = 0,
    Previous = 1,
    First = 2,
    Last = 3,
}

internal enum NavResult : int
{
    Moved = 0,
    AtStart = 1,
    AtEnd = 2,
    Empty = 3,
}

internal enum ZoomMode : int
{
    Fit = 0,
    ActualSize = 1,
    Custom = 2,
}

internal enum NativePixelFormat : int
{
    Bgra8Premultiplied = 1,
    Rgba16FloatPremultiplied = 2,
}

[Flags]
internal enum NativeImageFlags : uint
{
    None = 0,
    HasAlpha = 1u << 0,
    Hdr = 1u << 1,
    Animated = 1u << 2,
    Downscaled = 1u << 3,
    EmbeddedPreview = 1u << 4,
}

internal enum QualityTier : int
{
    Preview = 0,
    Full = 1,
}

internal enum BurstPolicy : int
{
    Auto = 0,
    Fixed = 1,
    Unlimited = 2,
}

/// <summary>Mirror of <c>yaiv_viewport</c> (64 bytes). All values in physical pixels.</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeViewport
{
    public double ImageWidth;
    public double ImageHeight;
    public double ViewWidth;
    public double ViewHeight;
    public double Scale;
    public double OffsetX;
    public double OffsetY;
    public ZoomMode Mode;
    public int Reserved;
}

/// <summary>Mirror of <c>yaiv_decode_options</c> (32 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeDecodeOptions
{
    public uint StructSize;
    public NativePixelFormat PixelFormat;
    public uint MaxWidth;
    public uint MaxHeight;
    public int ApplyOrientation;
    public int PreferEmbeddedPreview;
    public int* CancelFlag;
}

/// <summary>Mirror of <c>yaiv_image_info</c> (48 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeImageInfo
{
    public uint Width;
    public uint Height;
    public uint Stride;
    public NativePixelFormat PixelFormat;
    public uint SourceWidth;
    public uint SourceHeight;
    public uint FrameCount;
    public NativeImageFlags Flags;
    public int ExifOrientation;
    public int Reserved;
    public ulong PixelsSize;
}

/// <summary>Mirror of <c>yaiv_cache_config</c> (40 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeCacheConfig
{
    public uint StructSize;
    public int WorkerThreads;
    public ulong NormalBudgetBytes;
    public BurstPolicy BurstPolicy;
    public int BurstReleaseDelayMs;
    public ulong BurstFixedBytes;
    public uint FullMaxEdge;
    public int Reserved;
}

/// <summary>Mirror of <c>yaiv_cache_stats</c> (72 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeCacheStats
{
    public uint StructSize;
    public int InBurst;
    public ulong UsedBytes;
    public ulong BudgetBytes;
    public ulong NormalBudgetBytes;
    public ulong BurstBudgetBytes;
    public ulong TotalPhysicalBytes;
    public ulong AvailablePhysicalBytes;
    public uint FrameCount;
    public uint InflightCount;
    public int CurrentIndex;
    public int WorkerThreads;
}

internal static unsafe partial class NativeMethods
{
    public const string LibraryName = "Yaiv.Native";
    public const uint ExpectedAbiVersion = 2;

    // ---- general -------------------------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_native_abi_version")]
    public static partial uint AbiVersion();

    [LibraryImport(LibraryName, EntryPoint = "yaiv_status_message")]
    public static partial nint StatusMessagePtr(int status);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_natural_compare", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int NaturalCompare(string a, string b);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_is_supported_path", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int IsSupportedPath(string utf8Path);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_supported_extensions")]
    public static partial nint SupportedExtensionsPtr();

    // ---- list ----------------------------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_create")]
    public static partial nint ListCreate();

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_destroy")]
    public static partial void ListDestroy(nint list);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_open", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int ListOpen(nint list, string utf8Target);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_count")]
    public static partial int ListCount(nint list);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_current")]
    public static partial int ListCurrent(nint list);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_set_wrap")]
    public static partial void ListSetWrap(nint list, int wrap);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_navigate")]
    public static partial NavResult ListNavigate(nint list, NavCommand command, out int index);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_select")]
    public static partial int ListSelect(nint list, int index);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_get_path")]
    public static partial int ListGetPath(nint list, int index, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_get_directory")]
    public static partial int ListGetDirectory(nint list, byte* buffer, int bufferSize, out int requiredSize);

    // ---- viewport ------------------------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_init")]
    public static partial void ViewportInit(ref NativeViewport vp, double imageWidth, double imageHeight, double viewWidth, double viewHeight);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_set_view_size")]
    public static partial void ViewportSetViewSize(ref NativeViewport vp, double viewWidth, double viewHeight);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_fit")]
    public static partial void ViewportFit(ref NativeViewport vp);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_actual_size")]
    public static partial void ViewportActualSize(ref NativeViewport vp, double anchorX, double anchorY);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_zoom_to")]
    public static partial void ViewportZoomTo(ref NativeViewport vp, double scale, double anchorX, double anchorY);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_pan")]
    public static partial void ViewportPan(ref NativeViewport vp, double dx, double dy);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_toggle_fit_actual")]
    public static partial void ViewportToggleFitActual(ref NativeViewport vp, double anchorX, double anchorY);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_fit_scale")]
    public static partial double ViewportFitScale(in NativeViewport vp);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_wheel_target")]
    public static partial double ViewportWheelTarget(in NativeViewport vp, double fromScale, double wheelDelta);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_viewport_can_pan")]
    public static partial int ViewportCanPan(in NativeViewport vp);

    // ---- decoding ------------------------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_decode_file", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int DecodeFile(string utf8Path, in NativeDecodeOptions options, out nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_get_info")]
    public static partial int ImageGetInfo(nint image, out NativeImageInfo info);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_get_pixels")]
    public static partial byte* ImageGetPixels(nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_get_format_name")]
    public static partial int ImageGetFormatName(nint image, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_release")]
    public static partial void ImageRelease(nint image);

    // ---- system memory (ABI v2) ----------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_query_system_memory")]
    public static partial int QuerySystemMemory(out ulong total, out ulong available);

    // ---- prefetch cache (ABI v2) ---------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_config_init")]
    public static partial void CacheConfigInit(out NativeCacheConfig config);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_create")]
    public static partial nint CacheCreate(in NativeCacheConfig config);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_destroy")]
    public static partial void CacheDestroy(nint cache);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_configure")]
    public static partial int CacheConfigure(nint cache, in NativeCacheConfig config);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_list")]
    public static partial int CacheSetList(nint cache, nint list);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_viewport")]
    public static partial int CacheSetViewport(nint cache, uint width, uint height);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_current")]
    public static partial int CacheSetCurrent(nint cache, int index);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_burst")]
    public static partial int CacheSetBurst(nint cache, int enabled, int direction);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_request")]
    public static partial int CacheRequest(nint cache, int index, QualityTier tier);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_try_get")]
    public static partial int CacheTryGet(nint cache, int index, QualityTier tier, out nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_wait")]
    public static partial int CacheWait(nint cache, int index, QualityTier tier, uint timeoutMs, out nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_release_burst")]
    public static partial int CacheReleaseBurst(nint cache);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_clear")]
    public static partial int CacheClear(nint cache);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_get_stats")]
    public static partial int CacheGetStats(nint cache, ref NativeCacheStats stats);

    // ---- helpers -------------------------------------------------------
    public static string StatusMessage(int status) =>
        Marshal.PtrToStringUTF8(StatusMessagePtr(status)) ?? "failed";

    public static IReadOnlyList<string> SupportedExtensions()
    {
        string joined = Marshal.PtrToStringUTF8(SupportedExtensionsPtr()) ?? string.Empty;
        return joined.Split(';', StringSplitOptions.RemoveEmptyEntries);
    }

    /// <summary>Calls a "copy UTF-8 string into buffer" style export with a stack buffer, growing if needed.</summary>
    public delegate int Utf8Getter(byte* buffer, int bufferSize, out int requiredSize);

    public static string? GetUtf8String(Utf8Getter getter)
    {
        const int StackSize = 1024;
        byte* stackBuffer = stackalloc byte[StackSize];
        int status = getter(stackBuffer, StackSize, out int required);
        if (status == NativeStatus.Ok)
        {
            return Marshal.PtrToStringUTF8((nint)stackBuffer);
        }
        if (status != NativeStatus.BufferTooSmall || required <= 0)
        {
            return null;
        }
        byte[] heap = new byte[required];
        fixed (byte* p = heap)
        {
            return getter(p, required, out _) == NativeStatus.Ok ? Marshal.PtrToStringUTF8((nint)p) : null;
        }
    }
}
