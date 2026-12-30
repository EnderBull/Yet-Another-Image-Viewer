// SPDX-License-Identifier: GPL-3.0-or-later
#include "dng_sdk_reader.h"

#include <chrono>
#include <array>
#include <thread>
#include <memory>
#include <mutex>
#include <libraw/libraw.h>
#include <dng_host.h>
#include <dng_abort_sniffer.h>
#include <dng_exceptions.h>

namespace {
// Lane zero is reserved for full/large images in the threaded build.
// A non-thread-safe SDK must serialize even host construction and teardown.
std::timed_mutex sdkLock;
#if defined(YAIV_DNG_CONCURRENT) && qDNGThreadSafe
std::array<std::timed_mutex, 3> previewLocks;
#endif
struct Cancel final : dng_abort_sniffer {
    YaivDngCancel check;
    void* token;
    Cancel(YaivDngCancel fn, void* value) : check(fn), token(value) {}
    bool requested() const { return check && check(token); }
    void Sniff() override {
        if (requested()) ThrowUserCanceled();
    }
    static int Progress(void* ctx, LibRaw_progress, int, int) {
        return static_cast<Cancel*>(ctx)->requested();
    }
};
}

extern "C" __declspec(dllexport) void yaiv_dng_free(void* owner) noexcept {
    LibRaw::dcraw_clear_mem(static_cast<libraw_processed_image_t*>(owner));
}

extern "C" __declspec(dllexport) int yaiv_dng_read(
    void* data, std::size_t size, int half, int orient, YaivDngCancel check, void* token, YaivDngFrame* result) noexcept {
    if (!data || size < 8 || size > (2ull << 30) || !result) return LIBRAW_DATA_ERROR;
    *result = {};
    try {
        Cancel cancel(check, token);
        std::unique_lock<std::timed_mutex> lock(sdkLock, std::defer_lock);
#if !defined(YAIV_DNG_CONCURRENT) || !qDNGThreadSafe
        while (!lock.try_lock_for(std::chrono::milliseconds(8))) {
            if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
        }
#endif
        if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
        dng_host host(nullptr, &cancel);
        auto raw = std::make_unique<LibRaw>(0);
        raw->set_dng_host(&host);
        raw->set_progress_handler(Cancel::Progress, &cancel);
        raw->imgdata.rawparams.use_dngsdk = LIBRAW_DNG_ALL;
        auto& p = raw->imgdata.params;
        p.half_size = half;
        p.use_camera_wb = 1;
        p.use_auto_wb = 0;
        p.use_camera_matrix = 1;
        p.output_bps = 16;
        p.output_color = 1;
        p.gamm[0] = p.gamm[1] = 1.0;
        p.no_auto_bright = 1;
        p.highlight = 0;
        p.user_flip = orient ? -1 : 0;
        int status = raw->open_buffer(data, size);
        if (status) return status;
        if (!raw->imgdata.idata.dng_version) return LIBRAW_FILE_UNSUPPORTED;
#if defined(YAIV_DNG_CONCURRENT) && qDNGThreadSafe
        const auto& sizes = raw->imgdata.sizes;
        const auto pixels = std::uint64_t(sizes.raw_width) * sizes.raw_height;
        if (half && pixels && pixels <= 12000000 && size <= 32u * 1024 * 1024 &&
            raw->imgdata.idata.filters && !raw->is_floating_point()) {
            // No large sensor buffers have been allocated yet. Keep a worker
            // available for the foreground and do not queue behind a full RAW.
            for (;;) {
                for (auto& slot : previewLocks) {
                    std::unique_lock<std::timed_mutex> candidate(slot, std::try_to_lock);
                    if (candidate) { lock = std::move(candidate); break; }
                }
                if (lock.owns_lock()) break;
                if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
        } else {
            while (!lock.try_lock_for(std::chrono::milliseconds(8))) {
                if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
            }
        }
        if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
#endif
        // Linear JXL DNG can require per-plane polynomials (OpcodeList2)
        // before white balance. For CFA, keep LibRaw's active-area handling.
        if (!raw->imgdata.idata.filters && raw->imgdata.idata.colors == 3)
            raw->imgdata.rawparams.options |= LIBRAW_RAWOPTIONS_DNG_STAGE2_IFPRESENT;
        status = raw->unpack();
        if (status) return status;
        if (!(raw->imgdata.process_warnings & LIBRAW_WARN_DNGSDK_PROCESSED)) return LIBRAW_FILE_UNSUPPORTED;
        const auto w = raw->imgdata.sizes.width, h = raw->imgdata.sizes.height;
        status = raw->dcraw_process();
        if (status) return status;
        if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
        auto* image = raw->dcraw_make_mem_image(&status);
        if (!image || status || image->type != LIBRAW_IMAGE_BITMAP || image->colors != 3 ||
            image->bits != 16 || !image->width || !image->height ||
            image->data_size != 6ull * image->width * image->height) {
            if (image) LibRaw::dcraw_clear_mem(image);
            return LIBRAW_DATA_ERROR;
        }
        const bool swap = orient && (raw->imgdata.sizes.flip & 4);
        result->owner = image;
        result->pixels = reinterpret_cast<const std::uint16_t*>(image->data);
        result->width = image->width;
        result->height = image->height;
        result->fullWidth = half && w && h ? (swap ? h : w) : image->width;
        result->fullHeight = half && w && h ? (swap ? w : h) : image->height;
        return LIBRAW_SUCCESS;
    } catch (const std::bad_alloc&) {
        return LIBRAW_UNSUFFICIENT_MEMORY;
    } catch (...) {
        return LIBRAW_DATA_ERROR;
    }
}
