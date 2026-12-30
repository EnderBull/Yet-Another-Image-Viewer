// SPDX-License-Identifier: GPL-3.0-or-later
#include "dng_sdk_reader.h"

#include <memory>
#include <mutex>
#include <libraw/libraw.h>
#include <dng_host.h>
#include <dng_abort_sniffer.h>
#include <dng_exceptions.h>

namespace {
std::mutex sdkLock; // This SDK build uses qDNGThreadSafe=0.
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
        std::lock_guard<std::mutex> lock(sdkLock);
        Cancel cancel(check, token);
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
