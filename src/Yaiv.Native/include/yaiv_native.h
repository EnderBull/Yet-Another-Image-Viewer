/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * yaiv_native.h — C ABI of Yaiv.Native.dll
 *
 * Conventions
 *   - All strings are NUL-terminated UTF-8.
 *   - Functions returning yaiv_status return YAIV_OK (0) on success.
 *   - Every exported function is noexcept from the caller's point of view
 *     (C++ exceptions never cross the boundary).
 *   - Handles (yaiv_list*, yaiv_image*, yaiv_cache*) are opaque. yaiv_list and
 *     yaiv_cache functions are internally synchronised; a yaiv_image is
 *     immutable after creation and may be read from any thread. Images handed
 *     out by the cache share the cached pixels (reference counted): releasing
 *     the handle never invalidates the cache and vice versa.
 *   - Struct layouts are blittable and mirrored 1:1 in
 *     src/Yaiv.App/Interop/NativeMethods.cs. Bump YAIV_NATIVE_ABI_VERSION on
 *     any incompatible change.
 */
#ifndef YAIV_NATIVE_H
#define YAIV_NATIVE_H

#include <stddef.h>
#include <stdint.h>

/* v2 (Phase 2): yaiv_cache prefetch engine, YAIV_E_PENDING,
 * YAIV_IMAGE_EMBEDDED_PREVIEW, yaiv_decode_options.prefer_embedded_preview.
 * v3 (Phase 3A): Direct3D 11 FP16 scRGB renderer (yaiv_renderer_*), animation
 * player (yaiv_anim_*), ICO sub-images, SVG rasterisation options, HDR
 * promotion, yaiv_image_info.content_peak_nits, yaiv_image_retain and
 * yaiv_image_convert_to_bgra8. yaiv_decode_options grew to 64 bytes (the
 * 32-byte v2 layout is still accepted).
 * Phase 3B (still v3, binary compatible: no struct changes): YAIV_IMAGE_FITS
 * and YAIV_DECODE_FITS_LINEAR.
 * Phase 4 (still v3, additive only: every existing signature and struct is
 * unchanged): folder sort orders, yaiv_list_remove / yaiv_list_index_of,
 * yaiv_cache_sync_list, yaiv_read_image_metadata, yaiv_image_compute_histogram
 * and yaiv_dock_layout.
 * Phase 5 (still v3, additive only): secondary editor — yaiv_edit_* preview /
 * export / inscribed crop / trim, yaiv_is_overwritable_path,
 * yaiv_export_format_supported and the
 * status codes YAIV_E_PROTECTED_SOURCE / YAIV_E_FILE_EXISTS.
 * Phase 6 (still v3, additive only: every existing signature, value and struct
 * is unchanged): YAIV_SORT_FORMAT, yaiv_list_get_item_meta, format badges,
 * yaiv_gallery_* (RAW+JPG cards, format groups), YAIV_IMAGE_THUMB_CACHE,
 * yaiv_is_removable_drive, yaiv_thumb_cache_*, yaiv_decode_thumbnail,
 * yaiv_pick_folder and yaiv_batch_rename_*. */
#define YAIV_NATIVE_ABI_VERSION 3u

#if defined(YAIV_NATIVE_STATIC)
#  define YAIV_API
#elif defined(_WIN32)
#  if defined(YAIV_NATIVE_BUILD)
#    define YAIV_API __declspec(dllexport)
#  else
#    define YAIV_API __declspec(dllimport)
#  endif
#else
#  define YAIV_API __attribute__((visibility("default")))
#endif

#if defined(_WIN32)
#  define YAIV_CALL __cdecl
#else
#  define YAIV_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- status --------------------------------------------------------- */

typedef int32_t yaiv_status;
enum {
    YAIV_OK = 0,
    YAIV_E_INVALID_ARG = 1,
    YAIV_E_NOT_FOUND = 2,
    YAIV_E_UNSUPPORTED = 3,
    YAIV_E_CORRUPT = 4,
    YAIV_E_CANCELLED = 5,
    YAIV_E_OUT_OF_MEMORY = 6,
    YAIV_E_EMPTY = 7,
    YAIV_E_BUFFER_TOO_SMALL = 8,
    YAIV_E_IO = 9,
    YAIV_E_FAILED = 10,
    YAIV_E_PENDING = 11,  /* cache: frame not decoded yet (queued / in flight) */
    YAIV_E_DEVICE_LOST = 12, /* renderer: GPU device lost and could not be recreated */
    /* Phase 5 */
    YAIV_E_PROTECTED_SOURCE = 13, /* export: would overwrite a read-only professional source (RAW, PSD, ...) */
    YAIV_E_FILE_EXISTS = 14,      /* export: destination exists and allow_overwrite is 0 */
    YAIV_E_NO_COMPOSITE = 15,     /* Photoshop document has no displayable composite or preview */
    YAIV_E_ANIMATION_TOO_LARGE = 16  /* decoded frames exceed the configured playback budget */
};

YAIV_API uint32_t YAIV_CALL yaiv_native_abi_version(void);
YAIV_API const char* YAIV_CALL yaiv_native_version_string(void);
/* Static English description of a status code (never NULL). */
YAIV_API const char* YAIV_CALL yaiv_status_message(yaiv_status status);

/* ---- natural sort / format support ---------------------------------- */

/* Windows Explorer style natural compare of two UTF-8 strings: <0, 0, >0. */
YAIV_API int32_t YAIV_CALL yaiv_natural_compare(const char* a, const char* b);
/* 1 if a registered decoder claims the path's extension, else 0. */
YAIV_API int32_t YAIV_CALL yaiv_is_supported_path(const char* utf8_path);
/* Semicolon separated, lower-case, no dots: "bmp;gif;jpg;...". Static storage. */
YAIV_API const char* YAIV_CALL yaiv_supported_extensions(void);

/* ---- image list (directory index + navigation) ---------------------- */

typedef struct yaiv_list yaiv_list;

typedef int32_t yaiv_nav_command;
enum { YAIV_NAV_NEXT = 0, YAIV_NAV_PREVIOUS = 1, YAIV_NAV_FIRST = 2, YAIV_NAV_LAST = 3 };

typedef int32_t yaiv_nav_result;
enum { YAIV_NAV_MOVED = 0, YAIV_NAV_AT_START = 1, YAIV_NAV_AT_END = 2, YAIV_NAV_EMPTY = 3 };

YAIV_API yaiv_list* YAIV_CALL yaiv_list_create(void);
YAIV_API void YAIV_CALL yaiv_list_destroy(yaiv_list* list);
/* Opens an image file (scans its folder, selects it) or a folder (selects the
 * first image). Blocking I/O: call it off the UI thread.
 * Returns YAIV_E_NOT_FOUND, YAIV_E_UNSUPPORTED (file type), YAIV_E_EMPTY
 * (folder without images) or YAIV_E_IO on failure; the list is then empty. */
YAIV_API yaiv_status YAIV_CALL yaiv_list_open(yaiv_list* list, const char* utf8_target);
/* Set an explicit ordered list with no browse directory. Paths must be unique.
 * utf8_paths contains consecutive NUL-terminated paths; byte_count includes all terminators. */
YAIV_API yaiv_status YAIV_CALL yaiv_list_set_paths(yaiv_list* list, const char* utf8_paths, int32_t byte_count);
YAIV_API int32_t YAIV_CALL yaiv_list_count(const yaiv_list* list);
/* -1 when empty. */
YAIV_API int32_t YAIV_CALL yaiv_list_current(const yaiv_list* list);
/* 0 = stop at the ends (default), 1 = wrap around. */
YAIV_API void YAIV_CALL yaiv_list_set_wrap(yaiv_list* list, int32_t wrap);
/* Returns a yaiv_nav_result; *out_index (optional) receives the current index. */
YAIV_API yaiv_nav_result YAIV_CALL yaiv_list_navigate(yaiv_list* list, yaiv_nav_command command, int32_t* out_index);
YAIV_API yaiv_status YAIV_CALL yaiv_list_select(yaiv_list* list, int32_t index);
/* Copies the UTF-8 path (with NUL) into buffer. *required_size (optional)
 * receives the needed size including NUL. Returns YAIV_E_BUFFER_TOO_SMALL
 * when buffer is NULL or too small. */
YAIV_API yaiv_status YAIV_CALL yaiv_list_get_path(const yaiv_list* list, int32_t index, char* buffer,
                                                  int32_t buffer_size, int32_t* required_size);
YAIV_API yaiv_status YAIV_CALL yaiv_list_get_directory(const yaiv_list* list, char* buffer, int32_t buffer_size,
                                                       int32_t* required_size);

/* Phase 4 (decision Q11): sort order of the list. The order is kept by the
 * list object and applied by every later yaiv_list_open. Changing it re-sorts
 * in place and keeps the current image selected (its index moves); follow with
 * yaiv_cache_sync_list. Time / size come from the folder scan (no extra I/O).
 * Ties always fall back to the ascending natural name order. */
typedef int32_t yaiv_sort_key;
enum {
    YAIV_SORT_NATURAL_NAME = 0,
    YAIV_SORT_MODIFIED_TIME = 1,
    YAIV_SORT_FILE_SIZE = 2,
    /* Phase 6 (decision Q21): upper-case format badge ("ARW" < "JPG" < "PNG"),
     * natural name inside a format. */
    YAIV_SORT_FORMAT = 3
};
YAIV_API yaiv_status YAIV_CALL yaiv_list_set_sort(yaiv_list* list, yaiv_sort_key key, int32_t descending);
YAIV_API yaiv_status YAIV_CALL yaiv_list_get_sort(const yaiv_list* list, yaiv_sort_key* out_key,
                                                  int32_t* out_descending);
/* Phase 4 (delete to recycle bin): removes one entry. The selection stays on
 * the same index (the next image) or moves to the new last one; *out_current
 * (optional) receives it, -1 when the list became empty. */
YAIV_API yaiv_status YAIV_CALL yaiv_list_remove(yaiv_list* list, int32_t index, int32_t* out_current);
/* Index of a path (exact, then case / separator insensitive match), -1 if absent. */
YAIV_API int32_t YAIV_CALL yaiv_list_index_of(const yaiv_list* list, const char* utf8_path);

/* ---- viewport math (stateless, operates on a caller-owned struct) --- */

typedef int32_t yaiv_zoom_mode;
enum { YAIV_ZOOM_FIT = 0, YAIV_ZOOM_ACTUAL = 1, YAIV_ZOOM_CUSTOM = 2 };

/* All values in physical pixels. view = offset + image * scale. */
typedef struct yaiv_viewport {
    double image_width;
    double image_height;
    double view_width;
    double view_height;
    double scale;
    double offset_x;
    double offset_y;
    yaiv_zoom_mode mode;
    int32_t reserved;  /* 1 = allow upscaling on fit, 0 (default) = cap at actual size */
} yaiv_viewport;

YAIV_API void YAIV_CALL yaiv_viewport_init(yaiv_viewport* vp, double image_width, double image_height,
                                           double view_width, double view_height);
YAIV_API void YAIV_CALL yaiv_viewport_set_view_size(yaiv_viewport* vp, double view_width, double view_height);
YAIV_API void YAIV_CALL yaiv_viewport_fit(yaiv_viewport* vp);
YAIV_API void YAIV_CALL yaiv_viewport_actual_size(yaiv_viewport* vp, double anchor_x, double anchor_y);
YAIV_API void YAIV_CALL yaiv_viewport_zoom_to(yaiv_viewport* vp, double scale, double anchor_x, double anchor_y);
YAIV_API void YAIV_CALL yaiv_viewport_pan(yaiv_viewport* vp, double dx, double dy);
YAIV_API void YAIV_CALL yaiv_viewport_toggle_fit_actual(yaiv_viewport* vp, double anchor_x, double anchor_y);
YAIV_API double YAIV_CALL yaiv_viewport_fit_scale(const yaiv_viewport* vp);
YAIV_API double YAIV_CALL yaiv_viewport_wheel_target(const yaiv_viewport* vp, double from_scale, double wheel_delta);
YAIV_API int32_t YAIV_CALL yaiv_viewport_can_pan(const yaiv_viewport* vp);

/* ---- decoding ------------------------------------------------------- */

typedef int32_t yaiv_pixel_format;
enum {
    YAIV_PIXEL_BGRA8_PREMULTIPLIED = 1,   /* 4 B/px, sRGB */
    YAIV_PIXEL_RGBA16F_PREMULTIPLIED = 2  /* 8 B/px, linear scRGB half float */
};

enum {
    YAIV_IMAGE_HAS_ALPHA = 1u << 0,
    YAIV_IMAGE_HDR = 1u << 1,
    YAIV_IMAGE_ANIMATED = 1u << 2,
    YAIV_IMAGE_DOWNSCALED = 1u << 3,
    /* Pixels come from the JPEG preview embedded in a RAW file (stage one), or a
     * full-quality request fell back to it because no RAW codec is installed. */
    YAIV_IMAGE_EMBEDDED_PREVIEW = 1u << 4,
    /* v3 */
    YAIV_IMAGE_VECTOR = 1u << 5,         /* SVG: re-rasterise (vector_scale / region) when zooming */
    YAIV_IMAGE_HIGH_BIT_DEPTH = 1u << 6, /* > 8 bits per channel in the source */
    YAIV_IMAGE_MULTI_SIZE = 1u << 7,     /* several embedded sizes (ICO): yaiv_probe_sub_images */
    /* Phase 3B */
    YAIV_IMAGE_FITS = 1u << 8,           /* astronomical FITS: Auto-STF / linear via YAIV_DECODE_FITS_LINEAR */
    /* Phase 6 */
    YAIV_IMAGE_THUMB_CACHE = 1u << 9,    /* yaiv_decode_thumbnail: served by the on-disk thumbnail cache */
    YAIV_IMAGE_DOCUMENT_PREVIEW = 1u << 10, /* Saved preview only (Photoshop or Illustrator) */
    YAIV_IMAGE_DDS_CUBE = 1u << 12,       /* frame_count counts faces (+X,-X,+Y,-Y,+Z,-Z) */
    YAIV_IMAGE_CAMERA_FULL = 1u << 14, /* display only, not high-bit-depth RAW */
    YAIV_IMAGE_DDS_VOLUME = 1u << 13,     /* frame_count counts base-level slices */
    YAIV_IMAGE_XISF = 1u << 11              /* astronomical XISF: Auto-STF / linear via YAIV_DECODE_FITS_LINEAR */
};

/* yaiv_decode_options.decode_flags (v3) */
enum {
    /* Keep BGRA8 even for HDR sources (default: HDR sources are returned as
     * RGBA16F linear scRGB with YAIV_IMAGE_HDR so they can be shown in HDR). */
    YAIV_DECODE_NO_HDR_PROMOTION = 1u << 0,
    /* Phase 3B: FITS original linear brightness instead of the default
     * Auto-STF stretch (valid min..max, or 0..1 for normalised float data). */
    YAIV_DECODE_CAMERA_RENDITION = 1u << 2,
    YAIV_DECODE_FITS_LINEAR = 1u << 1
};

typedef struct yaiv_decode_options {
    uint32_t struct_size;         /* sizeof(yaiv_decode_options) */
    yaiv_pixel_format pixel_format;
    uint32_t max_width;           /* 0 = no limit (full resolution) */
    uint32_t max_height;          /* 0 = no limit */
    int32_t apply_orientation;    /* non-zero: apply EXIF orientation */
    int32_t prefer_embedded_preview; /* non-zero: Preview tier (RAW: embedded JPEG, milliseconds) */
    int32_t* cancel_flag;         /* optional; set *cancel_flag != 0 to cancel */
    /* ---- v3 (struct_size >= 64) ---- */
    int32_t sub_image_index;      /* -1 = default. DDS: zero-based item/slice, 65536 + cube number for a cross. */
    uint32_t decode_flags;        /* YAIV_DECODE_* */
    float vector_scale;           /* SVG: raster scale vs. intrinsic size, 0 = 1.0 */
    float region_x;               /* SVG: region (intrinsic units) to rasterise; */
    float region_y;               /*      width / height 0 = whole image        */
    float region_width;
    float region_height;
    int32_t reserved;
} yaiv_decode_options;

typedef struct yaiv_image yaiv_image;

typedef struct yaiv_image_info {
    uint32_t width;          /* decoded buffer size */
    uint32_t height;
    uint32_t stride;         /* bytes per row (tightly packed) */
    yaiv_pixel_format pixel_format;
    uint32_t source_width;   /* full image size, display orientation */
    uint32_t source_height;
    uint32_t frame_count;
    uint32_t flags;          /* YAIV_IMAGE_* */
    int32_t exif_orientation;
    float content_peak_nits; /* v3: HDR frames, robust brightest level in nits (0 = SDR / unknown) */
    uint64_t pixels_size;    /* bytes */
} yaiv_image_info;

/* Opaque comparison fields except for size (bytes). A zero change stamp is
 * invalid. Captured before decode, preserved even for prefetched images. */
typedef struct yaiv_source_version {
    uint64_t volume, file_id, size, created, written, changed;
} yaiv_source_version;

YAIV_API int32_t YAIV_CALL yaiv_image_get_source_version(const yaiv_image* image, yaiv_source_version* out_version);
YAIV_API int32_t YAIV_CALL yaiv_get_file_version(const char* utf8_path, yaiv_source_version* out_version);

/* Decodes the first frame. Thread-safe; call off the UI thread.
 * options may be NULL (full resolution BGRA8, orientation applied). */
YAIV_API yaiv_status YAIV_CALL yaiv_decode_file(const char* utf8_path, const yaiv_decode_options* options,
                                                yaiv_image** out_image);
YAIV_API yaiv_status YAIV_CALL yaiv_image_get_info(const yaiv_image* image, yaiv_image_info* out_info);
YAIV_API const uint8_t* YAIV_CALL yaiv_image_get_pixels(const yaiv_image* image);
/* Writes the container format name ("JPEG", "PNG", ...) as UTF-8. */
YAIV_API yaiv_status YAIV_CALL yaiv_image_get_format_name(const yaiv_image* image, char* buffer,
                                                          int32_t buffer_size, int32_t* required_size);
YAIV_API void YAIV_CALL yaiv_image_release(yaiv_image* image);
/* v3: new handle sharing the same immutable pixels (release both). NULL on failure. */
YAIV_API yaiv_image* YAIV_CALL yaiv_image_retain(const yaiv_image* image);
/* v3: SDR BGRA8 rendition of an RGBA16F image (tone mapped when HDR); a BGRA8
 * image is simply retained. Used by the software fallback path. */
YAIV_API yaiv_status YAIV_CALL yaiv_image_convert_to_bgra8(const yaiv_image* image, yaiv_image** out_image);

#ifdef _WIN32
/* Lossless quarter turns of an already decoded bitmap. Own with yaiv_image_release. */
YAIV_API yaiv_image* YAIV_CALL yaiv_clipboard_rotate(const yaiv_image* image, int32_t turns);
YAIV_API yaiv_image* YAIV_CALL yaiv_clipboard_pixels(const yaiv_image* image);
// Full RAW only. On success the caller owns both movable global handles.
YAIV_API void* YAIV_CALL yaiv_clipboard_raw(const yaiv_image* image, void** dib);
/* Ready-to-transfer GMEM_MOVEABLE handles. Caller owns each non-null
 * result until SetClipboardData succeeds, otherwise release with GlobalFree. */
YAIV_API void* YAIV_CALL yaiv_clipboard_jpeg(const yaiv_image* bgra);
YAIV_API void* YAIV_CALL yaiv_clipboard_png(const yaiv_image* bgra);
/* Optional snapshot must have been captured from this same source version. */
YAIV_API void* YAIV_CALL yaiv_clipboard_gif(const char* utf8_path, int32_t turns, int32_t* cancel_flag,
                                          const yaiv_image* snapshot);
#endif

/* Small BGRA8 overview of already decoded pixels. Downsample before HDR tone mapping. */
YAIV_API yaiv_status YAIV_CALL yaiv_image_overview(const yaiv_image* image, yaiv_image** out_image);

/* ---- sub-images (v3): ICO embedded sizes ------------------------------ */

typedef struct yaiv_sub_image {
    uint32_t index;          /* pass as yaiv_decode_options.sub_image_index */
    uint32_t width;
    uint32_t height;
    uint32_t bits_per_pixel; /* 0 = unknown */
} yaiv_sub_image;

/* Lists the embedded sizes. *out_count receives the total; up to `capacity`
 * entries are copied (YAIV_E_BUFFER_TOO_SMALL when capacity < total).
 * *out_default_index (optional) receives the index decoded by default.
 * A single-image file returns YAIV_OK with *out_count == 0. */
YAIV_API yaiv_status YAIV_CALL yaiv_probe_sub_images(const char* utf8_path, yaiv_sub_image* items, int32_t capacity,
                                                     int32_t* out_count, int32_t* out_default_index);

/* ---- animation (v3): GIF / animated WebP ------------------------------ */
/*
 * yaiv_anim decodes every frame once (raw sub-rectangles, bounded by
 * max_raw_bytes) and composites on demand (disposal methods 0-3, blend modes),
 * with a playback state machine: delays < 20 ms play as 100 ms, loop counts,
 * play / pause, single-frame stepping. Internally synchronised.
 */
typedef struct yaiv_anim yaiv_anim;

typedef struct yaiv_anim_info {
    uint32_t struct_size;       /* in: sizeof(yaiv_anim_info) */
    uint32_t canvas_width;
    uint32_t canvas_height;
    uint32_t frame_count;
    uint32_t total_plays;       /* 0 = loop forever */
    uint32_t flags;             /* YAIV_IMAGE_ANIMATED | YAIV_IMAGE_HAS_ALPHA */
    uint64_t total_duration_ms; /* one play, effective (clamped) delays */
    uint64_t raw_bytes;         /* memory held by the decoded frames */
} yaiv_anim_info;

typedef struct yaiv_anim_state {
    uint32_t struct_size;       /* in: sizeof(yaiv_anim_state) */
    int32_t frame_index;
    int32_t playing;
    int32_t finished;           /* all plays done: resting on the last frame */
    uint32_t completed_plays;
    uint32_t frame_delay_ms;    /* effective delay of the current frame */
    double elapsed_in_frame_ms;
} yaiv_anim_state;

/* Blocking (decodes all frames): call off the UI thread. max_raw_bytes 0 = 1 GiB.
 * YAIV_E_UNSUPPORTED when the file is not animated. */
YAIV_API yaiv_status YAIV_CALL yaiv_anim_open(const char* utf8_path, uint64_t max_raw_bytes, int32_t* cancel_flag,
                                              yaiv_anim** out_anim);
/* Opens APNG / AVIF with a bounded, automatically sized playback cache. Other formats
 * use the existing player. Call off the UI thread. */
YAIV_API yaiv_status YAIV_CALL yaiv_anim_open_buffered(const char* utf8_path, int32_t* cancel_flag,
                                                      yaiv_anim** out_anim);
/* Requests cancellation and returns 1 if destruction should wait on a background thread. */
YAIV_API int32_t YAIV_CALL yaiv_anim_cancel_background(yaiv_anim* anim);
YAIV_API int32_t YAIV_CALL yaiv_anim_has_pending_frame(const yaiv_anim* anim);
YAIV_API void YAIV_CALL yaiv_anim_destroy(yaiv_anim* anim);
YAIV_API yaiv_status YAIV_CALL yaiv_anim_get_info(const yaiv_anim* anim, yaiv_anim_info* out_info);
YAIV_API yaiv_status YAIV_CALL yaiv_anim_get_state(const yaiv_anim* anim, yaiv_anim_state* out_state);
/* Advances the playback clock; *out_changed (optional) = 1 when the frame changed. */
YAIV_API yaiv_status YAIV_CALL yaiv_anim_tick(yaiv_anim* anim, double elapsed_ms, int32_t* out_changed);
YAIV_API yaiv_status YAIV_CALL yaiv_anim_set_playing(yaiv_anim* anim, int32_t playing);
YAIV_API yaiv_status YAIV_CALL yaiv_anim_toggle_playing(yaiv_anim* anim);
/* Pauses and moves by delta frames (wraps around). */
YAIV_API yaiv_status YAIV_CALL yaiv_anim_step(yaiv_anim* anim, int32_t delta);
YAIV_API yaiv_status YAIV_CALL yaiv_anim_seek(yaiv_anim* anim, int32_t frame_index);
/* Composites the current frame into a new immutable image (canvas size, BGRA8). */
YAIV_API yaiv_status YAIV_CALL yaiv_anim_render_frame(yaiv_anim* anim, yaiv_image** out_image);
YAIV_API yaiv_status YAIV_CALL yaiv_anim_capture_copy(yaiv_anim* anim, yaiv_image** out_image);

/* ---- system memory -------------------------------------------------- */

/* Total / currently available physical memory in bytes (either pointer may be NULL). */
YAIV_API yaiv_status YAIV_CALL yaiv_query_system_memory(uint64_t* out_total, uint64_t* out_available);

/* ---- prefetch cache (Phase 2) --------------------------------------- */
/*
 * Multi-threaded, direction-aware decode cache over one image list.
 *   - normal browsing: current image + small window biased to the travel
 *     direction, inside the normal budget (default 1.5 GiB);
 *   - burst (arrow key held): all workers decode ahead (+1, +2, ... +N) inside
 *     the burst budget (default: 50 % of RAM, capped by 80 % of available);
 *   - leaving burst: after burst_release_delay_ms frames beyond the normal
 *     budget are evicted and their pages returned to the OS (VirtualFree).
 * All functions are non-blocking except yaiv_cache_wait and yaiv_cache_destroy.
 */

typedef struct yaiv_cache yaiv_cache;

typedef int32_t yaiv_quality_tier;
enum { YAIV_TIER_PREVIEW = 0, YAIV_TIER_FULL = 1 };

typedef int32_t yaiv_burst_policy;
enum {
    YAIV_BURST_AUTO = 0,      /* min(50 % of total RAM, 80 % of available) */
    YAIV_BURST_FIXED = 1,     /* burst_fixed_bytes (still under the 85 % red line) */
    YAIV_BURST_UNLIMITED = 2  /* only the 85 %-of-available red line */
};

typedef struct yaiv_cache_config {
    uint32_t struct_size;           /* sizeof(yaiv_cache_config) */
    int32_t worker_threads;         /* 0 = clamp(cores - 2, 2, 12); used at creation only */
    uint64_t normal_budget_bytes;   /* 0 = 1.5 GiB */
    yaiv_burst_policy burst_policy;
    int32_t burst_release_delay_ms; /* < 0 = default (500 ms); 0 = release immediately */
    uint64_t burst_fixed_bytes;     /* YAIV_BURST_FIXED only */
    uint32_t full_max_edge;         /* box of YAIV_TIER_FULL decodes, 0 = 16384; creation only */
    int32_t reserved;
} yaiv_cache_config;

typedef struct yaiv_cache_stats {
    uint32_t struct_size;           /* in: sizeof(yaiv_cache_stats) */
    int32_t in_burst;
    uint64_t used_bytes;            /* OS memory held by cached frames */
    uint64_t budget_bytes;          /* budget in force right now */
    uint64_t normal_budget_bytes;   /* effective normal budget */
    uint64_t burst_budget_bytes;    /* effective burst budget */
    uint64_t total_physical_bytes;
    uint64_t available_physical_bytes;
    uint32_t frame_count;
    uint32_t inflight_count;
    int32_t current_index;
    int32_t worker_threads;
} yaiv_cache_stats;

/* Fills *config with the defaults (struct_size set). */
YAIV_API void YAIV_CALL yaiv_cache_config_init(yaiv_cache_config* config);
/* config may be NULL (defaults). Returns NULL on failure. */
YAIV_API yaiv_cache* YAIV_CALL yaiv_cache_create(const yaiv_cache_config* config);
/* Cancels in-flight work, joins the worker threads and frees every cached frame. */
YAIV_API void YAIV_CALL yaiv_cache_destroy(yaiv_cache* cache);
/* Updates the memory policy and the burst release delay at run time. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_configure(yaiv_cache* cache, const yaiv_cache_config* config);
/* Copies the list's paths and current index; drops all cached frames (new folder). */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_list(yaiv_cache* cache, const yaiv_list* list);
// Same operation, sharing the already decoded preview for the selected file.
// Width and height are the original preview request's box, in physical pixels.
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_list_with_preview(yaiv_cache* cache, const yaiv_list* list,
                                                             const yaiv_image* preview, uint32_t width, uint32_t height);
/* As above, with an optional preview for current + direction (one step). */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_enter_folder(yaiv_cache* cache, const yaiv_list* list, const yaiv_image* preview,
                                               uint32_t width, uint32_t height, int32_t direction, const yaiv_image* adjacent);
/* Reindex frames on sort/removal within a scan. A new scan invalidates
 * previous frames even when the paths are identical. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_sync_list(yaiv_cache* cache, const yaiv_list* list);
/* Preview box in physical pixels (canvas size). */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_viewport(yaiv_cache* cache, uint32_t width, uint32_t height);
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_current(yaiv_cache* cache, int32_t index);
/* enabled: non-zero = burst. direction: +1 forward, -1 backward, 0 = keep. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_burst(yaiv_cache* cache, int32_t enabled, int32_t direction);
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_astro_grid(yaiv_cache* cache, int32_t enabled, int32_t linear);
/* Asynchronous top-priority decode of one frame. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_request(yaiv_cache* cache, int32_t index, yaiv_quality_tier tier);
/* Optionally share a matching standalone full frame with the current slot. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_seed_full(yaiv_cache* cache, int32_t index, const yaiv_image* image);
/* Non-blocking. YAIV_OK + *out_image (release with yaiv_image_release), YAIV_E_PENDING,
 * or the cached decode error (YAIV_E_CORRUPT, YAIV_E_UNSUPPORTED, ...). */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_try_get(yaiv_cache* cache, int32_t index, yaiv_quality_tier tier,
                                                  yaiv_image** out_image);
/* Like try_get but requests the frame and blocks up to timeout_ms (YAIV_E_PENDING on timeout). */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_wait(yaiv_cache* cache, int32_t index, yaiv_quality_tier tier,
                                               uint32_t timeout_ms, yaiv_image** out_image);
/* Leaves burst mode and trims to the normal budget now (pages returned to the OS). */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_release_burst(yaiv_cache* cache);
/* Drops every cached frame now; prefetching pauses until the next navigation call. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_clear(yaiv_cache* cache);
YAIV_API yaiv_status YAIV_CALL yaiv_cache_get_stats(const yaiv_cache* cache, yaiv_cache_stats* out_stats);

/* ---- renderer (v3): Direct3D 11 FP16 scRGB SwapChainPanel ------------ */
/*
 * R16G16B16A16_FLOAT flip-model composition swap chain, colour space
 * DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 (scRGB), premultiplied alpha (the
 * window's Mica shows around the picture). Hardware device with automatic
 * WARP fallback; device-removed / reset is recovered transparently.
 *
 * Threading: yaiv_renderer_create and yaiv_renderer_create_texture may run on
 * any thread; every other yaiv_renderer_* call belongs to the UI thread that
 * owns the SwapChainPanel. On non-Windows builds every call returns
 * YAIV_E_UNSUPPORTED unless a test backend is linked in.
 */
typedef struct yaiv_renderer yaiv_renderer;
typedef struct yaiv_texture yaiv_texture;

typedef struct yaiv_renderer_config {
    uint32_t struct_size;   /* sizeof(yaiv_renderer_config) */
    int32_t force_warp;     /* non-zero: WARP software rasteriser */
    int32_t debug_layer;    /* non-zero: D3D11 debug layer when installed */
    int32_t reserved;
} yaiv_renderer_config;

typedef struct yaiv_renderer_info {
    uint32_t struct_size;   /* in: sizeof(yaiv_renderer_info) */
    int32_t is_warp;
    uint32_t feature_level; /* D3D_FEATURE_LEVEL value, e.g. 0xb000 = 11_0 */
    uint32_t max_texture_dimension;
    uint32_t device_resets; /* device-lost recoveries so far */
    int32_t panel_attached;
} yaiv_renderer_info;

typedef struct yaiv_display_info {
    uint32_t struct_size;   /* in: sizeof(yaiv_display_info) */
    int32_t hdr_enabled;    /* Windows HDR on for the monitor showing the window */
    float max_luminance_nits;
    float min_luminance_nits;
    float max_full_frame_luminance_nits;
    float sdr_white_nits;   /* "SDR content brightness" white level (80 = default) */
    uint32_t bits_per_color;
    int32_t color_space;    /* DXGI_COLOR_SPACE_TYPE of the output */
} yaiv_display_info;

typedef struct yaiv_rect_f {
    float x;
    float y;
    float width;
    float height;
} yaiv_rect_f;

typedef int32_t yaiv_background;
enum {
    YAIV_BACKGROUND_CHECKERBOARD = 0, /* soft, follows the light / dark theme */
    YAIV_BACKGROUND_BLACK = 1,
    YAIV_BACKGROUND_WHITE = 2,
    YAIV_BACKGROUND_DARK_GRAY = 3
};

enum { YAIV_LAYER_BASE = 0, YAIV_LAYER_DETAIL = 1 };

typedef struct yaiv_render_params {
    uint32_t struct_size;          /* sizeof(yaiv_render_params) */
    yaiv_background background;
    double scale;                  /* swap chain pixels: view = offset + image * scale */
    double offset_x;
    double offset_y;
    double image_width;            /* logical (source) size of the picture */
    double image_height;
    int32_t dark_theme;
    int32_t hdr_output;            /* user toggle: 1 = HDR, 0 = SDR comparison (tone mapped) */
    float checker_size_px;         /* checkerboard cell, swap chain pixels */
    float nearest_magnification;   /* 0 = 2.0: from 200 % texels are drawn as sharp blocks */
    int32_t hdr_content;           /* picture is HDR (YAIV_IMAGE_HDR); also inferred from layers */
    float content_peak_nits;       /* 0 = from the textures / 1000 */
    int32_t tone_map_operator;     /* 0 = Reinhard-Jodie shoulder, 1 = ACES fitted */
    int32_t astro_grid;            /* 1 = nine original-scale regions */
    float astro_grid_progress;     /* 0 = whole image, 1 = nine regions, in between = transition */
    uint32_t reserved_render;     /* must be zero */
    yaiv_rect_f image_clip;        /* image pixels; empty means the entire image */
} yaiv_render_params;

YAIV_API yaiv_status YAIV_CALL yaiv_renderer_create(const yaiv_renderer_config* config, yaiv_renderer** out_renderer);
YAIV_API void YAIV_CALL yaiv_renderer_destroy(yaiv_renderer* renderer);
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_get_info(const yaiv_renderer* renderer, yaiv_renderer_info* out_info);
/* Last diagnostic message (UTF-8), e.g. a shader compile error or HRESULT. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_get_last_error(const yaiv_renderer* renderer, char* buffer,
                                                            int32_t buffer_size, int32_t* required_size);
/* swap_chain_panel: IUnknown / IInspectable of a Microsoft.UI.Xaml.Controls.SwapChainPanel
 * (WinUI 3 ISwapChainPanelNative {63AAD0B8-7C24-40FF-85A8-640D944CC325}). */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_attach_panel(yaiv_renderer* renderer, void* swap_chain_panel);
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_detach_panel(yaiv_renderer* renderer);
/* Physical pixel size + SwapChainPanel.CompositionScaleX/Y (DPI inverse transform). */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_resize(yaiv_renderer* renderer, uint32_t width, uint32_t height,
                                                    float composition_scale_x, float composition_scale_y);
/* Uploads a decoded image to the GPU. Any thread. The texture keeps the image's
 * pixels alive (shared) so it can be re-uploaded after a device reset. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_create_texture(yaiv_renderer* renderer, const yaiv_image* image,
                                                            yaiv_texture** out_texture);
YAIV_API void YAIV_CALL yaiv_texture_release(yaiv_texture* texture);
/* texture NULL clears the layer; image_rect NULL = the whole picture.
 * is_vector: rasterised vector art (never drawn with nearest-neighbour). */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_set_layer(yaiv_renderer* renderer, int32_t layer,
                                                       const yaiv_texture* texture, const yaiv_rect_f* image_rect,
                                                       int32_t is_vector);
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_set_layer_visible(yaiv_renderer* renderer, int32_t layer, int32_t visible);
/* Draws and presents one frame (Present(0, 0): never blocks the UI thread on vsync). */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_render(yaiv_renderer* renderer, const yaiv_render_params* params);
/* UI thread. Draw one independent, unscaled frame into a temporary presentation
 * window. The renderer owns its surface until release_frame or destruction. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_hold_frame(yaiv_renderer* renderer, const yaiv_render_params* params,
                                                       void* hwnd, int32_t quarter_turns);
YAIV_API void YAIV_CALL yaiv_renderer_release_frame(yaiv_renderer* renderer);
/* Updates the output mode, brightness and calibration of the dominant monitor
 * for `hwnd`. *out_changed = 1 when the current frame should be redrawn. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_update_display(yaiv_renderer* renderer, void* hwnd,
                                                            yaiv_display_info* out_info, int32_t* out_changed);
typedef struct yaiv_frosted_circle {
    float center_x;  /* swap chain physical pixels */
    float center_y;
    float radius;
    float opacity;   /* 0..1 proximity reveal */
    float hover;     /* 0..1 hover brighten */
    float reserved[3];
} yaiv_frosted_circle;

/* Sets up to 4 GPU-blurred frosted-glass backdrop circles (for floating buttons).
 * Passing count == 0 or circles == NULL clears all circles. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_set_frosted_circles(yaiv_renderer* renderer,
                                                                 const yaiv_frosted_circle* circles, int32_t count);

typedef struct yaiv_frosted_panel {
    float left;          /* swap chain physical pixels */
    float top;
    float right;
    float bottom;
    float corner_radius;
    float opacity;       /* 0..1 visibility / morph alpha */
    float reserved[2];
} yaiv_frosted_panel;

typedef struct yaiv_frosted_style {
    float button_opacity;    /* 0..1 tint opacity for 4 circular buttons */
    float button_blur;       /* 0..2 blur strength for 4 circular buttons */
    float panel_opacity;     /* 0..1 tint opacity for Dock + Left/Right panels */
    float panel_blur;        /* 0..2 blur strength for Dock + Left/Right panels */
    float button_brightness; /* 0..2 perceptual brightness for 4 circular buttons (1.0 = default) */
    float panel_brightness;  /* 0..2 perceptual brightness for Dock + Left/Right panels (1.0 = default) */
} yaiv_frosted_style;

/* Sets up to 3 GPU-blurred frosted-glass rounded-rectangle panels (folder tree,
 * info drawer, filmstrip dock). Passing count == 0 or panels == NULL clears all. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_set_frosted_panels(yaiv_renderer* renderer,
                                                                const yaiv_frosted_panel* panels, int32_t count);
/* Configures separate frosted-glass tint opacity & blur strength for floating
 * buttons vs. Dock/panels. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_set_frosted_style(yaiv_renderer* renderer,
                                                               const yaiv_frosted_style* style);
/* Releases driver-internal memory while the window is hidden / minimised. */
YAIV_API yaiv_status YAIV_CALL yaiv_renderer_trim(yaiv_renderer* renderer);

/* ---- Phase 4: info drawer (decision Q12) ------------------------------- */

/* Reads EXIF / FITS header / colour facts with a few small reads (never the
 * pixel data; a multi-GB PSB costs a few KiB) and writes them as UTF-8
 * "key\tvalue\n" lines, e.g. "exif.exposure\t1/250 s". Keys: container, raw,
 * color.profile, color.icc, color.space, color.transfer, color.bit_depth,
 * hdr.kind, hdr.intensity_nits, exif.* and fits.* (see Yaiv.Core
 * image_metadata.h). Blocking I/O: call it off the UI thread. A file without
 * metadata yields an empty string (YAIV_OK). Buffer protocol as
 * yaiv_list_get_path. */
YAIV_API yaiv_status YAIV_CALL yaiv_read_image_metadata(const char* utf8_path, char* buffer, int32_t buffer_size,
                                                        int32_t* required_size);

typedef struct yaiv_histogram {
    uint32_t struct_size;   /* in: sizeof(yaiv_histogram) */
    uint32_t step;          /* sampling grid step actually used */
    uint64_t sample_count;  /* pixels counted (fully transparent ones are skipped) */
    uint32_t red[256];      /* sRGB-encoded buckets; HDR > 1.0 lands in 255 */
    uint32_t green[256];
    uint32_t blue[256];
    uint32_t luma[256];     /* BT.709 weights on the encoded values */
} yaiv_histogram;

/* RGB + luma histogram of a decoded image (BGRA8 or RGBA16F scRGB). Frames
 * above max_samples pixels are sampled on a uniform grid (0 = 1 Mi samples).
 * Thread-safe (the image is immutable). */
YAIV_API yaiv_status YAIV_CALL yaiv_image_compute_histogram(const yaiv_image* image, uint32_t max_samples,
                                                            yaiv_histogram* out_histogram);

typedef struct yaiv_luminance_stats {
    uint64_t count;
    double minimum;
    double maximum;
    double mean;
    double deviation;
} yaiv_luminance_stats;

/* Pass a decoded frame for ordinary images or a path for unstretched FITS/XISF. */
YAIV_API yaiv_status YAIV_CALL yaiv_measure_luminance(const yaiv_image* image, const char* astro_path,
                                                     int32_t* cancel_flag, yaiv_luminance_stats* result);

/* ---- Phase 4: Dock-style filmstrip magnification (decision Q4 / Q11) ---- */

typedef int32_t yaiv_dock_falloff;
enum { YAIV_DOCK_FALLOFF_COSINE = 0, YAIV_DOCK_FALLOFF_GAUSSIAN = 1 };

typedef struct yaiv_dock_params {
    uint32_t struct_size;   /* sizeof(yaiv_dock_params) */
    int32_t count;          /* items in the strip */
    double item_size;       /* rest edge (DIPs) */
    double gap;
    double padding;         /* before the first item */
    double pointer_x;       /* strip content coordinates */
    double engagement;      /* 0 = rest .. 1 = fully magnified (animated by the caller) */
    double max_scale;       /* peak magnification, clamped to [1, 4] */
    double radius;          /* influence radius (DIPs) */
    double bounds_min;      /* used when clamp_to_bounds != 0 */
    double bounds_max;
    yaiv_dock_falloff falloff;
    int32_t clamp_to_bounds;
} yaiv_dock_params;

typedef struct yaiv_dock_item {
    double left;
    double width;
    double center;
    double scale;
} yaiv_dock_item;

typedef struct yaiv_dock_result {
    uint32_t struct_size;   /* in: sizeof(yaiv_dock_result) */
    int32_t influence_first;  /* [first, last): items with scale > 1 */
    int32_t influence_last;
    int32_t reserved;
    double shift;
    double total_extra;
    double rest_width;
    double left;            /* magnified row extent */
    double right;
} yaiv_dock_result;

/* Lays out items [first, first + item_count) (clipped to count). Pure math:
 * any thread. out_result may be NULL; items may be NULL when item_count is 0. */
YAIV_API yaiv_status YAIV_CALL yaiv_dock_layout(const yaiv_dock_params* params, int32_t first, yaiv_dock_item* items,
                                                int32_t item_count, yaiv_dock_result* out_result);

/* ---- Phase 5: secondary editor (decisions Q6 / Q13 / Q14) ---------------- */
/*
 * Non-destructive edits are described by plain structs and rendered by the
 * pure C++20 pipeline of Yaiv.Core (edit_model.h / edit_pipeline.h) in linear
 * scRGB float: HDR highlights above SDR white are never clipped by an edit.
 *
 * Coordinates: the crop rectangle and every annotation point are normalised
 * [0, 1] coordinates of the "canvas" — the decoded picture after the quarter
 * turn (clockwise), the mirrors (left/right, then top/bottom) and the
 * straighten rotation (canvas keeps the oriented size). Annotation sizes are
 * fractions of the long edge of the oriented picture.
 *
 * All functions are thread-safe and stateless; call them off the UI thread.
 */

typedef int32_t yaiv_crop_aspect;
enum {
    YAIV_CROP_FREE = 0,
    YAIV_CROP_ORIGINAL = 1,
    YAIV_CROP_1_1 = 2,
    YAIV_CROP_4_3 = 3,   /* portrait pictures use 3:4 (same for 3:2, 16:9) */
    YAIV_CROP_3_2 = 4,
    YAIV_CROP_16_9 = 5
};

typedef int32_t yaiv_annotation_type;
enum {
    YAIV_ANNOT_BRUSH = 0,     /* polyline, >= 1 point */
    YAIV_ANNOT_ARROW = 1,     /* 2 points: tail, tip */
    YAIV_ANNOT_RECTANGLE = 2, /* 2 points: opposite corners */
    YAIV_ANNOT_ELLIPSE = 3,   /* 2 points: bounding box corners */
    YAIV_ANNOT_TEXT = 4,      /* 1 point: top-left anchor; utf8_text */
    YAIV_ANNOT_MOSAIC = 5,    /* 2 points rectangle, or a stroke (YAIV_ANNOT_FLAG_STROKE_REGION) */
    YAIV_ANNOT_BLUR = 6       /* same as mosaic */
};

/* yaiv_edit_annotation.flags */
enum {
    YAIV_ANNOT_FLAG_FILLED = 1u << 0,          /* rectangle / ellipse: filled */
    YAIV_ANNOT_FLAG_STROKE_REGION = 1u << 1,   /* mosaic / blur: brush stroke of width `size` */
    YAIV_ANNOT_FLAG_TEXT_OUTLINE = 1u << 2,    /* text: thin contrasting outline */
    YAIV_ANNOT_FLAG_TEXT_BACKGROUND = 1u << 3  /* text: box in `background` behind it */
};

typedef struct yaiv_edit_point {
    float x;
    float y;
} yaiv_edit_point;

typedef struct yaiv_edit_params {
    uint32_t struct_size;        /* sizeof(yaiv_edit_params) == 64 */
    int32_t rotate_quarter;      /* 0..3 clockwise quarter turns */
    int32_t flip_h;              /* non-zero: mirror left/right (after the turn) */
    int32_t flip_v;              /* non-zero: mirror top/bottom */
    float straighten_deg;        /* -45..+45, positive = clockwise */
    float crop_x;                /* canvas space; 0,0,1,1 = no crop */
    float crop_y;
    float crop_width;
    float crop_height;
    float brightness;            /* -1..+1 (exposure, +-2 stops) */
    float contrast;              /* -1..+1 (mid-grey pivot) */
    float saturation;            /* -1..+1 */
    uint32_t preview_max_edge;   /* render_preview: bound of the output long edge, 0 = full size */
    yaiv_crop_aspect crop_aspect;/* informational (the UI's preset) */
    int32_t skip_annotations;    /* render_preview: non-zero = geometry + colour only */
    int32_t reserved;
} yaiv_edit_params;

typedef struct yaiv_edit_annotation {
    yaiv_annotation_type type;
    uint8_t color[4];            /* sRGB r, g, b, a (straight) */
    uint8_t background[4];       /* text box colour (YAIV_ANNOT_FLAG_TEXT_BACKGROUND) */
    float size;                  /* stroke width, fraction of long edge; text: outline width fraction of fontPx (0 = 0.06) */
    float strength;              /* mosaic block size / blur radius, fraction of the long edge */
    int32_t first_point;         /* index into the points array */
    int32_t point_count;
    uint32_t flags;              /* YAIV_ANNOT_FLAG_* */
    float font_size;             /* text em size, fraction of the long edge */
    uint8_t outline_color[4];    /* text outline sRGB RGBA (a == 0: auto-contrast black/white) */
    const char* utf8_text;       /* text only, NUL-terminated (may be NULL) */
} yaiv_edit_annotation;

typedef int32_t yaiv_export_format;
enum {
    YAIV_EXPORT_JPEG = 0,  /* SDR JPEG; HDR: Ultra HDR JPEG (gain map, ISO 21496-1 + hdrgm XMP + MPF) */
    YAIV_EXPORT_PNG = 1,   /* SDR 8-bit; HDR: 16-bit BT.2100 PQ, cICP 9/16/0/1 */
    YAIV_EXPORT_WEBP = 2,  /* SDR only */
    YAIV_EXPORT_TIFF = 3,  /* SDR only */
    YAIV_EXPORT_BMP = 4,   /* SDR only */
    YAIV_EXPORT_JXL = 5,   /* SDR 8-bit; HDR: 16-bit PQ BT.2020 */
    YAIV_EXPORT_AVIF = 6   /* reserved: never supported by the current build (no AV1 encoder) */
};

typedef struct yaiv_export_options {
    uint32_t struct_size;        /* sizeof(yaiv_export_options) == 32 */
    yaiv_export_format format;
    int32_t hdr;                 /* non-zero: keep HDR; 0: SDR (HDR sources are tone mapped) */
    int32_t quality;             /* lossy formats 1..100 (100 = lossless WebP / JPEG XL), 0 = 90 */
    int32_t keep_exif;           /* non-zero: copy the source EXIF, Orientation -> 1 */
    int32_t gainmap_downscale;   /* Ultra HDR gain map size divisor 1..8, 0 = 2 */
    int32_t allow_overwrite;     /* destination may exist (replacing the source itself additionally
                                    requires an overwritable source format) */
    int32_t reserved;
} yaiv_export_options;

/* 1 when the file's format may be overwritten by the editor (jpg / jpeg /
 * png / webp / bmp / tif / tiff), 0 for export-only professional sources
 * (RAW, PSD / PSB, FITS, SVG, ICO, GIF, HEIC / HEIF, AVIF, JXL, JXR, unknown). */
YAIV_API int32_t YAIV_CALL yaiv_is_overwritable_path(const char* utf8_path);
/* Content-aware check for an existing file, including TIFF page/depth/metadata protection. */
YAIV_API int32_t YAIV_CALL yaiv_edit_can_overwrite_file(const char* utf8_path);
/* 1 when this build can write `format` in the given mode (hdr non-zero = HDR). */
YAIV_API int32_t YAIV_CALL yaiv_export_format_supported(yaiv_export_format format, int32_t hdr);
/* Largest crop (canvas space) of the preset aspect that leaves no transparent
 * corner after straightening a width x height (decoded, before the quarter
 * turn) picture. */
YAIV_API yaiv_status YAIV_CALL yaiv_edit_inscribed_crop(uint32_t width, uint32_t height, int32_t rotate_quarter,
                                                        float straighten_deg, yaiv_crop_aspect aspect,
                                                        yaiv_rect_f* out_crop);
/* Renders the edit of `source` for display: an RGBA16F scRGB image (HDR
 * source: YAIV_IMAGE_HDR + content_peak_nits, so the D3D11 viewer shows real
 * HDR while editing) or BGRA8 (SDR source). Annotations reference
 * points[first_point .. first_point + point_count). Release with yaiv_image_release. */
YAIV_API yaiv_status YAIV_CALL yaiv_edit_render_preview(const yaiv_image* source, const yaiv_edit_params* params,
                                                        const yaiv_edit_annotation* annotations,
                                                        int32_t annotation_count, const yaiv_edit_point* points,
                                                        int32_t point_count, int32_t* cancel_flag,
                                                        yaiv_image** out_image);
/* Renders the edit at full resolution and writes it to utf8_dest_path
 * atomically (temporary file in the destination folder, flushed, then moved
 * over the destination: the original is never left half written).
 * utf8_source_path (optional) supplies the EXIF block and guards the original:
 * writing onto it fails with YAIV_E_PROTECTED_SOURCE unless its format is
 * overwritable, the source is not animated and allow_overwrite is set. */
YAIV_API yaiv_status YAIV_CALL yaiv_edit_export_file(const yaiv_image* source, const char* utf8_source_path,
                                                     const char* utf8_dest_path, const yaiv_edit_params* params,
                                                     const yaiv_edit_annotation* annotations,
                                                     int32_t annotation_count, const yaiv_edit_point* points,
                                                     int32_t point_count, const yaiv_export_options* options,
                                                     int32_t* cancel_flag);
/* Resizes `source` in linear float (preserving HDR when requested) to exact
 * target_width x target_height (1..16384) and writes atomically to utf8_dest_path. */
YAIV_API yaiv_status YAIV_CALL yaiv_edit_export_resized_file(const yaiv_image* source, const char* utf8_source_path,
                                                             const char* utf8_dest_path, uint32_t target_width,
                                                             uint32_t target_height, const yaiv_export_options* options,
                                                             int32_t* cancel_flag);
/* Measures the tight rendered pixel bounds of a text annotation relative to
 * its top-left anchor, using the exact same DirectWrite rasteriser that draws
 * it. include_background non-zero expands to the rounded background card;
 * outline_width_fraction > 0 expands by the outline radius. */
YAIV_API yaiv_status YAIV_CALL yaiv_edit_measure_text(const char* utf8_text, float font_px,
                                                      int32_t include_background, float outline_width_fraction,
                                                      yaiv_rect_f* out_bounds);
/* Releases the preview proxy kept between yaiv_edit_render_preview calls
 * (call when the editor closes; previews keep working afterwards). */
YAIV_API void YAIV_CALL yaiv_edit_trim(void);

/* ---- Phase 6: thumbnail gallery / card-copy workflow (decisions Q17-Q23) ---- */

/* Size (bytes) and modified time (nanoseconds since 1970-01-01 UTC) of a list
 * entry, as captured by the folder scan: no file system access, so thousands
 * of SD card photos cost nothing. Either pointer may be NULL. */
YAIV_API yaiv_status YAIV_CALL yaiv_list_get_item_meta(const yaiv_list* list, int32_t index, uint64_t* out_size,
                                                       int64_t* out_mtime_utc_ns);

/* Short upper-case format badge of a path: "JPG" (jpg / jpeg / jpe / jfif),
 * "TIFF", "FITS", "ARW", "CR3", "HEIC", ... ("FILE" without extension).
 * Buffer protocol as yaiv_list_get_path. */
YAIV_API yaiv_status YAIV_CALL yaiv_format_badge(const char* utf8_path, char* buffer, int32_t buffer_size,
                                                 int32_t* required_size);

/*
 * Gallery model: the cards of the thumbnail grid built from a yaiv_list
 * (its current sort order). With YAIV_GALLERY_COMBINE_RAW_JPG a camera RAW
 * and the JPEG with the same case-insensitive stem in the same folder form one
 * card (badge "RAW+JPG", thumbnail decoded from the JPEG, file operations act
 * on both). With YAIV_GALLERY_GROUP_BY_FORMAT the cards are grouped by badge
 * (group-major order), each group independently collapsible. Immutable after
 * creation; any thread.
 */
typedef struct yaiv_gallery yaiv_gallery;

enum {
    YAIV_GALLERY_COMBINE_RAW_JPG = 1u << 0,
    YAIV_GALLERY_GROUP_BY_FORMAT = 1u << 1
};

typedef struct yaiv_gallery_entry {
    uint32_t struct_size;     /* written: sizeof(yaiv_gallery_entry) == 40 */
    int32_t primary_index;    /* yaiv_list index of the file (the RAW of a pair) */
    int32_t companion_index;  /* JPEG of a RAW+JPG pair, -1 otherwise */
    int32_t thumbnail_index;  /* file to decode the card from */
    int32_t group_index;      /* -1 without grouping */
    int32_t reserved;
    uint64_t total_size;      /* bytes of the primary (+ companion) */
    int64_t mtime_utc_ns;     /* primary's modified time */
} yaiv_gallery_entry;

typedef struct yaiv_gallery_group {
    uint32_t struct_size;     /* written: sizeof(yaiv_gallery_group) == 16 */
    int32_t first_entry;
    int32_t entry_count;
    int32_t collapsed;
} yaiv_gallery_group;

/* utf8_collapsed_keys: ';' separated group keys that start collapsed (may be NULL). */
YAIV_API yaiv_status YAIV_CALL yaiv_gallery_build(const yaiv_list* list, uint32_t flags,
                                                  const char* utf8_collapsed_keys, yaiv_gallery** out_gallery);
YAIV_API void YAIV_CALL yaiv_gallery_destroy(yaiv_gallery* gallery);
YAIV_API int32_t YAIV_CALL yaiv_gallery_entry_count(const yaiv_gallery* gallery);
YAIV_API int32_t YAIV_CALL yaiv_gallery_group_count(const yaiv_gallery* gallery);
/* Copies entries [first, first + count); entry_struct_size = sizeof(yaiv_gallery_entry). */
YAIV_API yaiv_status YAIV_CALL yaiv_gallery_get_entries(const yaiv_gallery* gallery, int32_t first,
                                                        yaiv_gallery_entry* items, int32_t count,
                                                        uint32_t entry_struct_size);
YAIV_API yaiv_status YAIV_CALL yaiv_gallery_get_group(const yaiv_gallery* gallery, int32_t index,
                                                      yaiv_gallery_group* out_group);
YAIV_API yaiv_status YAIV_CALL yaiv_gallery_get_badge(const yaiv_gallery* gallery, int32_t entry_index, char* buffer,
                                                      int32_t buffer_size, int32_t* required_size);
YAIV_API yaiv_status YAIV_CALL yaiv_gallery_get_group_key(const yaiv_gallery* gallery, int32_t group_index,
                                                          char* buffer, int32_t buffer_size, int32_t* required_size);

/*
 * Thumbnails (decision Q23). The on-disk cache lives in one folder chosen by
 * the app (default %LOCALAPPDATA%\YetAnotherImageViewer\ThumbCache); only
 * pictures on fixed local disks use it: SD cards, USB sticks, optical and
 * network drives are served from memory only, and nothing is ever written
 * next to the photos. Entries: "<16 hex>.ytc", lossless compact blocks for
 * thumbnails with transparency, Q85 JPEG (libjpeg-turbo) for opaque ones.
 * The cache is disabled until yaiv_thumb_cache_configure is called.
 */

/* 1 for DRIVE_REMOVABLE / DRIVE_CDROM / DRIVE_REMOTE (and unknown drive types),
 * 0 for fixed local disks. Always 0 off Windows. */
YAIV_API int32_t YAIV_CALL yaiv_is_removable_drive(const char* utf8_path);
/* utf8_dir NULL / "" = the default folder. max_bytes 0 = 512 MiB; max_age_days
 * 0 = no time limit (entries are evicted after max_age_days without access). */
YAIV_API yaiv_status YAIV_CALL yaiv_thumb_cache_configure(int32_t enabled, const char* utf8_dir, uint64_t max_bytes,
                                                          uint32_t max_age_days);
/* Folder in use (after resolving the default). Buffer protocol as yaiv_list_get_path. */
YAIV_API yaiv_status YAIV_CALL yaiv_thumb_cache_get_directory(char* buffer, int32_t buffer_size,
                                                              int32_t* required_size);
YAIV_API yaiv_status YAIV_CALL yaiv_thumb_cache_stats(uint64_t* out_bytes, uint32_t* out_entries);
/* Deletes every cache file of the folder (only "*.ytc" cache files). */
YAIV_API yaiv_status YAIV_CALL yaiv_thumb_cache_clear(void);
/* Applies the age and size limits now. */
YAIV_API yaiv_status YAIV_CALL yaiv_thumb_cache_prune(void);
/* Fast BGRA8 thumbnail fitting max_edge x max_edge (0 = 360): disk cache hit
 * (YAIV_IMAGE_THUMB_CACHE) when use_disk_cache is non-zero and the picture is
 * on a fixed disk, otherwise the preview tier (RAW embedded JPEG, TurboJPEG
 * DCT scaling, PSD composite, FITS Auto-STF, no HDR promotion, orientation
 * applied), which is then stored in the cache. Blocking: worker threads only. */
YAIV_API yaiv_status YAIV_CALL yaiv_decode_thumbnail(const char* utf8_path, uint32_t max_edge, int32_t use_disk_cache,
                                                     int32_t* cancel_flag, yaiv_image** out_image);

/* Cache hit or transient DNG preview. Never writes to disk. */
YAIV_API yaiv_status YAIV_CALL yaiv_probe_dng_thumbnail(const char* path, uint32_t edge, int32_t disk,
                                               int32_t* cancel, yaiv_image** out);

/* Native folder picker (IFileOpenDialog, FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM
 * | FOS_PATHMUSTEXIST) opened at utf8_initial_dir when it exists. Runs on the
 * calling (UI) thread. Pass a buffer of at least 32768 bytes: the dialog cannot
 * be replayed, so YAIV_E_BUFFER_TOO_SMALL loses the choice. YAIV_E_CANCELLED
 * when dismissed; YAIV_E_UNSUPPORTED off Windows. */
YAIV_API yaiv_status YAIV_CALL yaiv_pick_folder(void* owner_hwnd, const char* utf8_title, const char* utf8_initial_dir,
                                                char* buffer, int32_t buffer_size, int32_t* required_size);

/* Selects a filesystem path for export without creating the file. Extension excludes the dot. */
YAIV_API yaiv_status YAIV_CALL yaiv_pick_save_path(void* owner_hwnd, const char* utf8_initial_dir,
    const char* utf8_stem, const char* utf8_extension, const char* utf8_filter, char* buffer,
    int32_t buffer_size, int32_t* required_size);

/*
 * Variable-capsule batch rename (decision Q21). Template syntax (Yaiv.Core
 * batch_rename.h): literal text, "{{" / "}}" for braces, and the capsules
 * {name} {seq:digits=3,start=1,step=1} {date:YYYY-MM-DD,exif|modified}
 * {time:HH-mm-ss|HHmmss,exif|modified} {camera:fallback=...} {res:sep=x|×|_}
 * {folder} {format}. Every file keeps its own extension; both files of a
 * RAW+JPG pair get the same new stem. Execution is two-phase (all sources to
 * unique temporary names in their folder, then to the final names, never
 * replacing an existing file) and rolled back on failure.
 */
typedef struct yaiv_batch_rename yaiv_batch_rename;

typedef struct yaiv_rename_item {
    uint32_t struct_size;            /* sizeof(yaiv_rename_item) == 40 */
    int32_t reserved;
    const char* utf8_path;           /* primary file */
    const char* utf8_companion_path; /* JPEG of a RAW+JPG pair, NULL otherwise */
    int64_t modified_local_seconds;  /* modified time as local wall clock seconds since 1970-01-01;
                                        INT64_MIN = unknown */
    uint32_t width;                  /* pixels, 0 = unknown */
    uint32_t height;
} yaiv_rename_item;

enum {
    /* Read EXIF capture time and camera model of every item at creation. */
    YAIV_RENAME_READ_METADATA = 1u << 0
};

typedef int32_t yaiv_rename_status;
enum {
    YAIV_RENAME_OK = 0,
    YAIV_RENAME_UNCHANGED = 1,
    YAIV_RENAME_DUPLICATE_IN_BATCH = 2,
    YAIV_RENAME_EXISTS_ON_DISK = 3,
    YAIV_RENAME_INVALID_NAME = 4
};

/* Blocking (metadata reads, folder listings): call off the UI thread. */
YAIV_API yaiv_status YAIV_CALL yaiv_batch_rename_create(const yaiv_rename_item* items, int32_t count, uint32_t flags,
                                                        int32_t* cancel_flag, yaiv_batch_rename** out_session);
YAIV_API void YAIV_CALL yaiv_batch_rename_destroy(yaiv_batch_rename* session);
/* Plans the template (fast, no I/O). YAIV_E_INVALID_ARG on a template syntax
 * error (*out_error_offset = byte offset). Counts are optional. */
YAIV_API yaiv_status YAIV_CALL yaiv_batch_rename_plan(yaiv_batch_rename* session, const char* utf8_template,
                                                      int32_t* out_ok_count, int32_t* out_conflict_count,
                                                      int32_t* out_error_offset);
YAIV_API yaiv_status YAIV_CALL yaiv_batch_rename_get_status(const yaiv_batch_rename* session, int32_t index,
                                                            yaiv_rename_status* out_status);
/* New file name (no folder) of item `index`; companion non-zero = the pair's JPEG. */
YAIV_API yaiv_status YAIV_CALL yaiv_batch_rename_get_new_name(const yaiv_batch_rename* session, int32_t index,
                                                              int32_t companion, char* buffer, int32_t buffer_size,
                                                              int32_t* required_size);
/* Re-lists the folders, re-plans the last template and renames. YAIV_OK;
 * YAIV_E_FILE_EXISTS when a conflict exists now (nothing renamed); YAIV_E_IO
 * when a step failed and everything was rolled back; YAIV_E_FAILED when the
 * rollback was incomplete. *out_renamed_files (optional) = files at their new name. */
YAIV_API yaiv_status YAIV_CALL yaiv_batch_rename_execute(yaiv_batch_rename* session, int32_t* out_renamed_files);
/* Recovery paths from the most recent execution. Set original != 0 for the original path. */
YAIV_API int32_t YAIV_CALL yaiv_batch_rename_last_unrecovered_count(yaiv_batch_rename* session);
YAIV_API yaiv_status YAIV_CALL yaiv_batch_rename_last_unrecovered_path(yaiv_batch_rename* session, int32_t index,
    int32_t original, char* buffer, int32_t buffer_size, int32_t* required_size);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* YAIV_NATIVE_H */
