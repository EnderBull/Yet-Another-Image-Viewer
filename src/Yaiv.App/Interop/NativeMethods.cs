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
    public const int DeviceLost = 12;
    /// <summary>Phase 5: export would overwrite a read-only professional source (RAW, PSD, ...).</summary>
    public const int ProtectedSource = 13;
    /// <summary>Phase 5: export destination exists and overwriting was not allowed.</summary>
    public const int FileExists = 14;
    public const int NoComposite = 15;
    public const int AnimationTooLarge = 16;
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
    Vector = 1u << 5,
    HighBitDepth = 1u << 6,
    MultiSize = 1u << 7,
    /// <summary>Phase 3B: astronomical FITS (Auto-STF / linear toggle).</summary>
    Fits = 1u << 8,
    /// <summary>Phase 6: thumbnail served by the on-disk thumbnail cache.</summary>
    ThumbCache = 1u << 9,
    DocumentPreview = 1u << 10,
    Xisf = 1u << 11,
    DdsCube = 1u << 12,
    CameraFull = 1u << 14,
    DdsVolume = 1u << 13,
}

[Flags]
internal enum NativeDecodeFlags : uint
{
    None = 0,
    NoHdrPromotion = 1u << 0,
    /// <summary>Phase 3B: FITS original linear brightness instead of the Auto-STF stretch.</summary>
    FitsLinear = 1u << 1,
    CameraRendition = 1u << 2,
}

/// <summary>Transparency background drawn behind alpha &lt; 1 pixels (decision Q15).</summary>
internal enum BackgroundMode : int
{
    Checkerboard = 0,
    Black = 1,
    White = 2,
    DarkGray = 3,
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

/// <summary>Phase 4 (decision Q11): folder sort key, mirrors <c>yaiv_sort_key</c>.</summary>
internal enum SortKey : int
{
    NaturalName = 0,
    ModifiedTime = 1,
    FileSize = 2,
    /// <summary>Phase 6 (decision Q21): upper-case format badge, natural name inside a format.</summary>
    Format = 3,
}

/// <summary>Phase 4: Dock magnification falloff, mirrors <c>yaiv_dock_falloff</c>.</summary>
internal enum DockFalloff : int
{
    Cosine = 0,
    Gaussian = 1,
}

/// <summary>Mirror of <c>yaiv_histogram</c> (4112 bytes, Phase 4).</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeHistogram
{
    public uint StructSize;
    public uint Step;
    public ulong SampleCount;
    public fixed uint Red[256];
    public fixed uint Green[256];
    public fixed uint Blue[256];
    public fixed uint Luma[256];
}

[StructLayout(LayoutKind.Sequential)]
internal struct NativeLuminanceStats
{
    public ulong Count;
    public double Minimum;
    public double Maximum;
    public double Mean;
    public double Deviation;
}

/// <summary>Mirror of <c>yaiv_dock_params</c> (88 bytes, Phase 4).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeDockParams
{
    public uint StructSize;
    public int Count;
    public double ItemSize;
    public double Gap;
    public double Padding;
    public double PointerX;
    public double Engagement;
    public double MaxScale;
    public double Radius;
    public double BoundsMin;
    public double BoundsMax;
    public DockFalloff Falloff;
    public int ClampToBounds;
}

/// <summary>Mirror of <c>yaiv_dock_item</c> (32 bytes, Phase 4).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeDockItem
{
    public double Left;
    public double Width;
    public double Center;
    public double Scale;
}

/// <summary>Mirror of <c>yaiv_dock_result</c> (56 bytes, Phase 4).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeDockResult
{
    public uint StructSize;
    public int InfluenceFirst;
    public int InfluenceLast;
    public int Reserved;
    public double Shift;
    public double TotalExtra;
    public double RestWidth;
    public double Left;
    public double Right;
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

    internal readonly NativeViewport MagnifiedAt(int factor, double x, double y)
    {
        var view = this;
        NativeMethods.ViewportZoomTo(ref view, factor == 0 ? 1.0 : Scale * factor, x, y);
        return view;
    }

    // The borderless renderer can be larger than the clipped window.
    internal readonly NativeViewport VisiblePart(double width, double height)
    {
        var view = this;
        if (width > 0 && height > 0)
        {
            view.ViewWidth = Math.Min(width, ViewWidth);
            view.ViewHeight = Math.Min(height, ViewHeight);
            view.OffsetX -= (ViewWidth - view.ViewWidth) / 2;
            view.OffsetY -= (ViewHeight - view.ViewHeight) / 2;
        }
        return view;
    }

    internal readonly (double Left, double Top, double Right, double Bottom) VisibleFractions()
    {
        double w = ImageWidth * Scale, h = ImageHeight * Scale;
        if (w <= 0 || h <= 0 || ViewWidth <= 0 || ViewHeight <= 0) return (0, 0, 1, 1);
        return (Math.Clamp(-OffsetX / w, 0, 1), Math.Clamp(-OffsetY / h, 0, 1),
            Math.Clamp((ViewWidth - OffsetX) / w, 0, 1), Math.Clamp((ViewHeight - OffsetY) / h, 0, 1));
    }
}

/// <summary>Mirror of <c>yaiv_decode_options</c> (64 bytes, ABI v3).</summary>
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
    public int SubImageIndex;          // -1 = default (ICO: largest)
    public NativeDecodeFlags DecodeFlags;
    public float VectorScale;          // SVG: raster scale vs. intrinsic size, 0 = 1.0
    public float RegionX;              // SVG: region (intrinsic units), width/height 0 = whole
    public float RegionY;
    public float RegionWidth;
    public float RegionHeight;
    public int Reserved;
}

/// <summary>Mirror of yaiv_source_version. Compare the complete version, including the filesystem change stamp.</summary>
[StructLayout(LayoutKind.Sequential)]
internal readonly record struct NativeFileVersion(
    ulong Volume, ulong FileId, long Length, ulong Created, ulong Written, ulong Changed);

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
    public float ContentPeakNits;      // v3: HDR frames, robust brightest level (nits)
    public ulong PixelsSize;
}

/// <summary>Mirror of <c>yaiv_sub_image</c> (16 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeSubImage
{
    public uint Index;
    public uint Width;
    public uint Height;
    public uint BitsPerPixel;
}

/// <summary>Mirror of <c>yaiv_anim_info</c> (40 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeAnimInfo
{
    public uint StructSize;
    public uint CanvasWidth;
    public uint CanvasHeight;
    public uint FrameCount;
    public uint TotalPlays;
    public NativeImageFlags Flags;
    public ulong TotalDurationMs;
    public ulong RawBytes;
}

/// <summary>Mirror of <c>yaiv_anim_state</c> (32 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeAnimState
{
    public uint StructSize;
    public int FrameIndex;
    public int Playing;
    public int Finished;
    public uint CompletedPlays;
    public uint FrameDelayMs;
    public double ElapsedInFrameMs;
}

/// <summary>Mirror of <c>yaiv_renderer_config</c> (16 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeRendererConfig
{
    public uint StructSize;
    public int ForceWarp;
    public int DebugLayer;
    public int Reserved;
}

/// <summary>Mirror of <c>yaiv_renderer_info</c> (24 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeRendererInfo
{
    public uint StructSize;
    public int IsWarp;
    public uint FeatureLevel;
    public uint MaxTextureDimension;
    public uint DeviceResets;
    public int PanelAttached;
}

/// <summary>Mirror of <c>yaiv_display_info</c> (32 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeDisplayInfo
{
    public uint StructSize;
    public int HdrEnabled;
    public float MaxLuminanceNits;
    public float MinLuminanceNits;
    public float MaxFullFrameLuminanceNits;
    public float SdrWhiteNits;
    public uint BitsPerColor;
    public int ColorSpace;
}

/// <summary>Mirror of <c>yaiv_rect_f</c> (16 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeRectF
{
    public float X;
    public float Y;
    public float Width;
    public float Height;
}

/// <summary>Mirror of <c>yaiv_frosted_circle</c> (32 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeFrostedCircle
{
    public float CenterX;
    public float CenterY;
    public float Radius;
    public float Opacity;
    public float Hover;
    public float Reserved0;
    public float Reserved1;
    public float Reserved2;
}

/// <summary>Mirror of <c>yaiv_frosted_panel</c> (32 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeFrostedPanel
{
    public float Left;
    public float Top;
    public float Right;
    public float Bottom;
    public float CornerRadius;
    public float Opacity;
    public float Reserved0;
    public float Reserved1;
}

/// <summary>Mirror of <c>yaiv_frosted_style</c> (24 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeFrostedStyle
{
    public float ButtonOpacity;
    public float ButtonBlur;
    public float PanelOpacity;
    public float PanelBlur;
    public float ButtonBrightness;
    public float PanelBrightness;
}

/// <summary>Mirror of <c>yaiv_render_params</c> (104 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeRenderParams
{
    public uint StructSize;
    public BackgroundMode Background;
    public double Scale;
    public double OffsetX;
    public double OffsetY;
    public double ImageWidth;
    public double ImageHeight;
    public int DarkTheme;
    public int HdrOutput;
    public float CheckerSizePx;
    public float NearestMagnification;
    public int HdrContent;
    public float ContentPeakNits;
    public int ToneMapOperator;
    public int AstroGrid;
    public float AstroGridProgress;
    public uint ReservedRender;
    public NativeRectF ImageClip;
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

// ---- Phase 5: secondary editor (decisions Q6 / Q13 / Q14) ----------------------------

/// <summary>Crop aspect presets, mirrors <c>yaiv_crop_aspect</c>.</summary>
internal enum CropAspect : int
{
    Free = 0,
    Original = 1,
    Square = 2,
    R4x3 = 3,
    R3x2 = 4,
    R16x9 = 5,
}

/// <summary>Annotation kinds, mirrors <c>yaiv_annotation_type</c>.</summary>
internal enum AnnotationKind : int
{
    Brush = 0,
    Arrow = 1,
    Rectangle = 2,
    Ellipse = 3,
    Text = 4,
    Mosaic = 5,
    Blur = 6,
}

/// <summary>Mirrors the <c>YAIV_ANNOT_FLAG_*</c> bits.</summary>
[Flags]
internal enum AnnotationFlags : uint
{
    None = 0,
    Filled = 1u << 0,
    StrokeRegion = 1u << 1,
    TextOutline = 1u << 2,
    TextBackground = 1u << 3,
}

/// <summary>Export formats, mirrors <c>yaiv_export_format</c>.</summary>
internal enum ExportFormat : int
{
    Jpeg = 0,
    Png = 1,
    Webp = 2,
    Tiff = 3,
    Bmp = 4,
    Jxl = 5,
    Avif = 6,
}

/// <summary>Mirror of <c>yaiv_edit_point</c> (8 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeEditPoint
{
    public float X;
    public float Y;
}

/// <summary>Mirror of <c>yaiv_edit_params</c> (64 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeEditParams
{
    public uint StructSize;
    public int RotateQuarter;
    public int FlipH;
    public int FlipV;
    public float StraightenDeg;
    public float CropX;
    public float CropY;
    public float CropWidth;
    public float CropHeight;
    public float Brightness;
    public float Contrast;
    public float Saturation;
    public uint PreviewMaxEdge;
    public CropAspect CropAspect;
    public int SkipAnnotations;
    public int Reserved;
}

/// <summary>Mirror of <c>yaiv_edit_annotation</c> (48 bytes on x64).</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeEditAnnotation
{
    public AnnotationKind Type;
    public fixed byte Color[4];        // sRGB r, g, b, a
    public fixed byte Background[4];   // text box colour
    public float Size;
    public float Strength;
    public int FirstPoint;
    public int PointCount;
    public AnnotationFlags Flags;
    public float FontSize;
    public fixed byte OutlineColor[4]; // text outline sRGB r, g, b, a (a == 0: auto-contrast)
    public byte* Utf8Text;             // NUL-terminated, may be null
}

/// <summary>Mirror of <c>yaiv_export_options</c> (32 bytes).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeExportOptions
{
    public uint StructSize;
    public ExportFormat Format;
    public int Hdr;
    public int Quality;
    public int KeepExif;
    public int GainmapDownscale;
    public int AllowOverwrite;
    public int Reserved;
}

// ---- Phase 6: thumbnail gallery / card-copy workflow -------------------------------------

/// <summary>Phase 6: <c>yaiv_gallery_build</c> flags.</summary>
[Flags]
internal enum NativeGalleryFlags : uint
{
    None = 0,
    CombineRawJpg = 1u << 0,
    GroupByFormat = 1u << 1,
}

/// <summary>Mirror of <c>yaiv_gallery_entry</c> (40 bytes, Phase 6).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeGalleryEntry
{
    public uint StructSize;
    public int PrimaryIndex;     // yaiv_list index (the RAW of a pair)
    public int CompanionIndex;   // JPEG of a RAW+JPG pair, -1 otherwise
    public int ThumbnailIndex;   // file the card is decoded from
    public int GroupIndex;       // -1 without grouping
    public int Reserved;
    public ulong TotalSize;
    public long MtimeUtcNs;
}

/// <summary>Mirror of <c>yaiv_gallery_group</c> (16 bytes, Phase 6).</summary>
[StructLayout(LayoutKind.Sequential)]
internal struct NativeGalleryGroup
{
    public uint StructSize;
    public int FirstEntry;
    public int EntryCount;
    public int Collapsed;
}

/// <summary>Mirror of <c>yaiv_rename_item</c> (40 bytes on x64, Phase 6).</summary>
[StructLayout(LayoutKind.Sequential)]
internal unsafe struct NativeRenameItem
{
    public uint StructSize;
    public int Reserved;
    public byte* Utf8Path;
    public byte* Utf8CompanionPath;      // null when not a pair
    public long ModifiedLocalSeconds;    // local wall clock seconds since 1970-01-01, long.MinValue = unknown
    public uint Width;
    public uint Height;
}

/// <summary>Phase 6: <c>yaiv_rename_status</c>.</summary>
internal enum NativeRenameStatus : int
{
    Ok = 0,
    Unchanged = 1,
    DuplicateInBatch = 2,
    ExistsOnDisk = 3,
    InvalidName = 4,
}

internal static unsafe partial class NativeMethods
{
    public const uint RenameReadMetadata = 1u << 0;
}

internal static unsafe partial class NativeMethods
{
    public const string LibraryName = "Yaiv.Native";
    public const uint ExpectedAbiVersion = 3;

    public const int LayerBase = 0;
    public const int LayerDetail = 1;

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

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_set_paths")]
    public static unsafe partial int ListSetPaths(nint list, byte* utf8Paths, int byteCount);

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

    // ---- list: Phase 4 sort orders / delete ------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_set_sort")]
    public static partial int ListSetSort(nint list, SortKey key, int descending);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_get_sort")]
    public static partial int ListGetSort(nint list, out SortKey key, out int descending);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_remove")]
    public static partial int ListRemove(nint list, int index, out int current);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_index_of", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int ListIndexOf(nint list, string utf8Path);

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

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_get_source_version")]
    public static partial int ImageGetSourceVersion(NativeImage image, out NativeFileVersion version);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_get_file_version", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int GetFileVersion(string path, out NativeFileVersion version);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_get_pixels")]
    public static partial byte* ImageGetPixels(nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_get_format_name")]
    public static partial int ImageGetFormatName(nint image, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_release")]
    public static partial void ImageRelease(nint image);

    // ---- image helpers (ABI v3) ------------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_retain")]
    public static partial nint ImageRetain(nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_convert_to_bgra8")]
    public static partial int ImageConvertToBgra8(nint image, out nint converted);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_clipboard_rotate")]
    public static partial nint ClipboardRotate(NativeImage image, int turns);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_clipboard_jpeg")]
    public static partial nint ClipboardJpeg(NativeImage bgra);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_clipboard_raw")]
    public static partial nint ClipboardRaw(NativeImage image, out nint dib);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_clipboard_png")]
    public static partial nint ClipboardPng(NativeImage bgra);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_clipboard_pixels")]
    public static partial nint ClipboardPixels(NativeImage image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_clipboard_gif", StringMarshalling = StringMarshalling.Utf8)]
    public static partial nint ClipboardGif(string path, int turns, int* cancelFlag, nint snapshot);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_overview")]
    public static partial int ImageOverview(NativeImage image, out nint overview);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_probe_sub_images", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int ProbeSubImages(string utf8Path, NativeSubImage* items, int capacity, out int count, out int defaultIndex);

    // ---- animation (ABI v3) ----------------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_open_buffered", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int AnimOpenBuffered(string path, int* cancelFlag, out nint anim);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_cancel_background")]
    public static partial int AnimCancelBackground(nint anim);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_has_pending_frame")]
    public static partial int AnimHasPendingFrame(nint anim);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_destroy")]
    public static partial void AnimDestroy(nint anim);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_get_info")]
    public static partial int AnimGetInfo(nint anim, ref NativeAnimInfo info);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_get_state")]
    public static partial int AnimGetState(nint anim, ref NativeAnimState state);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_tick")]
    public static partial int AnimTick(nint anim, double elapsedMs, out int changed);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_set_playing")]
    public static partial int AnimSetPlaying(nint anim, int playing);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_toggle_playing")]
    public static partial int AnimTogglePlaying(nint anim);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_step")]
    public static partial int AnimStep(nint anim, int delta);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_seek")]
    public static partial int AnimSeek(nint anim, int frameIndex);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_render_frame")]
    public static partial int AnimRenderFrame(nint anim, out nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_anim_capture_copy")]
    public static partial int AnimCaptureCopy(nint anim, out nint image);

    // ---- renderer (ABI v3) -----------------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_create")]
    public static partial int RendererCreate(in NativeRendererConfig config, out nint renderer);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_destroy")]
    public static partial void RendererDestroy(nint renderer);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_get_info")]
    public static partial int RendererGetInfo(nint renderer, ref NativeRendererInfo info);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_get_last_error")]
    public static partial int RendererGetLastError(nint renderer, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_attach_panel")]
    public static partial int RendererAttachPanel(nint renderer, nint swapChainPanel);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_detach_panel")]
    public static partial int RendererDetachPanel(nint renderer);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_resize")]
    public static partial int RendererResize(nint renderer, uint width, uint height, float compositionScaleX, float compositionScaleY);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_create_texture")]
    public static partial int RendererCreateTexture(nint renderer, nint image, out nint texture);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_texture_release")]
    public static partial void TextureRelease(nint texture);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_set_layer")]
    public static partial int RendererSetLayer(nint renderer, int layer, nint texture, NativeRectF* imageRect, int isVector);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_set_layer_visible")]
    public static partial int RendererSetLayerVisible(nint renderer, int layer, int visible);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_render")]
    public static partial int RendererRender(nint renderer, in NativeRenderParams parameters);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_hold_frame")]
    public static partial int RendererHoldFrame(nint renderer, in NativeRenderParams parameters, nint hwnd, int turns);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_release_frame")]
    public static partial void RendererReleaseFrame(nint renderer);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_update_display")]
    public static partial int RendererUpdateDisplay(nint renderer, nint hwnd, ref NativeDisplayInfo info, out int changed);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_set_frosted_circles")]
    public static partial int RendererSetFrostedCircles(nint renderer, NativeFrostedCircle* circles, int count);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_set_frosted_panels")]
    public static partial int RendererSetFrostedPanels(nint renderer, NativeFrostedPanel* panels, int count);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_set_frosted_style")]
    public static partial int RendererSetFrostedStyle(nint renderer, ref NativeFrostedStyle style);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_renderer_trim")]
    public static partial int RendererTrim(nint renderer);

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

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_enter_folder")]
    public static partial int CacheEnterFolder(nint cache, nint list, NativeImage preview, uint width, uint height,
                                               int direction, nint adjacent);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_list_with_preview")]
    public static partial int CacheSetListWithPreview(nint cache, nint list, NativeImage preview, uint width, uint height);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_sync_list")]
    public static partial int CacheSyncList(nint cache, nint list);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_viewport")]
    public static partial int CacheSetViewport(nint cache, uint width, uint height);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_current")]
    public static partial int CacheSetCurrent(nint cache, int index);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_burst")]
    public static partial int CacheSetBurst(nint cache, int enabled, int direction);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_set_astro_grid")]
    public static partial int CacheSetAstroGrid(nint cache, int enabled, int linear);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_request")]
    public static partial int CacheRequest(nint cache, int index, QualityTier tier);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_cache_seed_full")]
    public static partial int CacheSeedFull(nint cache, int index, NativeImage image);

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

    // ---- Phase 4: info drawer / filmstrip --------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_read_image_metadata", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int ReadImageMetadata(string utf8Path, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_image_compute_histogram")]
    public static partial int ImageComputeHistogram(nint image, uint maxSamples, NativeHistogram* histogram);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_measure_luminance", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int MeasureLuminance(nint image, string? astroPath, int* cancelFlag, out NativeLuminanceStats stats);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_dock_layout")]
    public static partial int DockLayout(in NativeDockParams parameters, int first, NativeDockItem* items, int itemCount,
                                         ref NativeDockResult result);

    // ---- Phase 5: secondary editor ---------------------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_is_overwritable_path", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int IsOverwritablePath(string utf8Path);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_edit_can_overwrite_file", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int EditCanOverwriteFile(string utf8Path);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_export_format_supported")]
    public static partial int ExportFormatSupported(ExportFormat format, int hdr);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_edit_inscribed_crop")]
    public static partial int EditInscribedCrop(uint width, uint height, int rotateQuarter, float straightenDeg,
                                                CropAspect aspect, out NativeRectF crop);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_edit_render_preview")]
    public static partial int EditRenderPreview(nint source, in NativeEditParams parameters,
                                                NativeEditAnnotation* annotations, int annotationCount,
                                                NativeEditPoint* points, int pointCount, int* cancelFlag,
                                                out nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_edit_export_file", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int EditExportFile(nint source, string? utf8SourcePath, string utf8DestPath,
                                             in NativeEditParams parameters, NativeEditAnnotation* annotations,
                                             int annotationCount, NativeEditPoint* points, int pointCount,
                                             in NativeExportOptions options, int* cancelFlag);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_edit_export_resized_file", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int EditExportResizedFile(nint source, string? utf8SourcePath, string utf8DestPath,
                                                    uint targetWidth, uint targetHeight,
                                                    in NativeExportOptions options, int* cancelFlag);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_edit_measure_text", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int EditMeasureText(string utf8Text, float fontPx, int includeBackground,
                                              float outlineWidthFraction, out NativeRectF outBounds);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_edit_trim")]
    public static partial void EditTrim();

    // ---- Phase 6: thumbnail gallery / card-copy workflow -----------------------------
    [LibraryImport(LibraryName, EntryPoint = "yaiv_list_get_item_meta")]
    public static partial int ListGetItemMeta(nint list, int index, out ulong size, out long mtimeUtcNs);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_format_badge", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int FormatBadge(string utf8Path, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_build", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int GalleryBuild(nint list, NativeGalleryFlags flags, string? utf8CollapsedKeys, out nint gallery);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_destroy")]
    public static partial void GalleryDestroy(nint gallery);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_entry_count")]
    public static partial int GalleryEntryCount(nint gallery);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_group_count")]
    public static partial int GalleryGroupCount(nint gallery);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_get_entries")]
    public static partial int GalleryGetEntries(nint gallery, int first, NativeGalleryEntry* items, int count, uint entryStructSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_get_group")]
    public static partial int GalleryGetGroup(nint gallery, int index, out NativeGalleryGroup group);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_get_badge")]
    public static partial int GalleryGetBadge(nint gallery, int entryIndex, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_gallery_get_group_key")]
    public static partial int GalleryGetGroupKey(nint gallery, int groupIndex, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_is_removable_drive", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int IsRemovableDrive(string utf8Path);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_thumb_cache_configure", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int ThumbCacheConfigure(int enabled, string? utf8Dir, ulong maxBytes, uint maxAgeDays);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_thumb_cache_get_directory")]
    public static partial int ThumbCacheGetDirectory(byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_thumb_cache_stats")]
    public static partial int ThumbCacheStats(out ulong bytes, out uint entries);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_thumb_cache_clear")]
    public static partial int ThumbCacheClear();

    [LibraryImport(LibraryName, EntryPoint = "yaiv_thumb_cache_prune")]
    public static partial int ThumbCachePrune();

    [LibraryImport(LibraryName, EntryPoint = "yaiv_decode_thumbnail", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int DecodeThumbnail(string utf8Path, uint maxEdge, int useDiskCache, int* cancelFlag, out nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_probe_dng_thumbnail", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int ProbeDngThumbnail(string utf8Path, uint maxEdge, int useDiskCache, int* cancelFlag, out nint image);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_pick_folder", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int PickFolder(nint ownerHwnd, string? utf8Title, string? utf8InitialDir, byte* buffer,
                                         int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_pick_save_path", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int PickSavePath(nint owner, string? initialDirectory, string stem, string extension,
                                           string filter, byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_create")]
    public static partial int BatchRenameCreate(NativeRenameItem* items, int count, uint flags, int* cancelFlag, out nint session);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_destroy")]
    public static partial void BatchRenameDestroy(nint session);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_plan", StringMarshalling = StringMarshalling.Utf8)]
    public static partial int BatchRenamePlan(nint session, string utf8Template, out int okCount, out int conflictCount,
                                              out int errorOffset);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_get_status")]
    public static partial int BatchRenameGetStatus(nint session, int index, out NativeRenameStatus status);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_get_new_name")]
    public static partial int BatchRenameGetNewName(nint session, int index, int companion, byte* buffer, int bufferSize,
                                                    out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_last_unrecovered_count")]
    public static partial int BatchRenameUnrecoveredCount(nint session);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_last_unrecovered_path")]
    public static partial int BatchRenameUnrecoveredPath(nint session, int index, int original,
                                                         byte* buffer, int bufferSize, out int requiredSize);

    [LibraryImport(LibraryName, EntryPoint = "yaiv_batch_rename_execute")]
    public static partial int BatchRenameExecute(nint session, out int renamedFiles);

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
