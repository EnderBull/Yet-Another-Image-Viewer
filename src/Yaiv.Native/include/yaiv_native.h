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
 * YAIV_IMAGE_EMBEDDED_PREVIEW, yaiv_decode_options.prefer_embedded_preview. */
#define YAIV_NATIVE_ABI_VERSION 2u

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
    YAIV_E_PENDING = 11   /* cache: frame not decoded yet (queued / in flight) */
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
    int32_t reserved;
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
    YAIV_IMAGE_EMBEDDED_PREVIEW = 1u << 4
};

typedef struct yaiv_decode_options {
    uint32_t struct_size;         /* sizeof(yaiv_decode_options) */
    yaiv_pixel_format pixel_format;
    uint32_t max_width;           /* 0 = no limit (full resolution) */
    uint32_t max_height;          /* 0 = no limit */
    int32_t apply_orientation;    /* non-zero: apply EXIF orientation */
    int32_t prefer_embedded_preview; /* non-zero: Preview tier (RAW: embedded JPEG, milliseconds) */
    int32_t* cancel_flag;         /* optional; set *cancel_flag != 0 to cancel */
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
    int32_t reserved;
    uint64_t pixels_size;    /* bytes */
} yaiv_image_info;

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
/* Preview box in physical pixels (canvas size). */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_viewport(yaiv_cache* cache, uint32_t width, uint32_t height);
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_current(yaiv_cache* cache, int32_t index);
/* enabled: non-zero = burst. direction: +1 forward, -1 backward, 0 = keep. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_set_burst(yaiv_cache* cache, int32_t enabled, int32_t direction);
/* Asynchronous top-priority decode of one frame. */
YAIV_API yaiv_status YAIV_CALL yaiv_cache_request(yaiv_cache* cache, int32_t index, yaiv_quality_tier tier);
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

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* YAIV_NATIVE_H */
