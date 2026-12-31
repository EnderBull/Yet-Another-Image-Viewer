// SPDX-License-Identifier: GPL-3.0-or-later
#include "dng_sdk_reader.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <libraw/libraw.h>
#if defined(YAIV_DNG_CONCURRENT)
#include "raw_color.h"
#endif
#include <dng_host.h>
#include <dng_area_task.h>
#include <dng_abort_sniffer.h>
#include <dng_exceptions.h>
#if defined(YAIV_DNG_CONCURRENT) && qDNGThreadSafe
#include <dng_opcode_list.h>
#endif

namespace {
// Keep full renders separate from bounded background previews.
// A non-thread-safe SDK must serialize even host construction and teardown.
std::timed_mutex sdkLock;
#if defined(YAIV_DNG_CONCURRENT) && qDNGThreadSafe
std::array<std::timed_mutex, 3> previewLocks;
constexpr unsigned maxReaders = 6;

bool HasHeadroom(std::uint64_t estimate) {
    MEMORYSTATUSEX mem{sizeof(mem)};
    // Allow for a full render, background previews and display conversion,
    // leaving at least 2 GiB for the desktop. Unknown memory => serial.
    return GlobalMemoryStatusEx(&mem) &&
           std::min(mem.ullAvailPhys, mem.ullAvailPageFile) > (2ull << 30) + 4 * estimate;
}

struct TileHost final : dng_host {
    uint32 threads = 1;
    bool fullLinear = false;
    explicit TileHost(dng_abort_sniffer* cancel) : dng_host(nullptr, cancel) {}
    uint32 PerformAreaTaskThreads() override { return threads; }

    void ApplyOpcodeList(dng_opcode_list& list, dng_negative& negative, AutoPtr<dng_image>& image) override {
        // The SDK uses the same task name for many different in-place opcodes.
        // Only allow an entire Stage 2 list of pointwise polynomial mappings.
        bool safe = fullLinear && list.NotEmpty();
        for (uint32 i = 0; safe && i < list.Count(); ++i) {
            const auto& op = list.Entry(i);
            safe = op.Stage() == 2 && op.OpcodeID() == dngOpcode_MapPolynomial;
        }
        struct Restore {
            bool& flag;
            bool previous;
            ~Restore() { flag = previous; }
        } restore{polynomialList, polynomialList};
        polynomialList = safe;
        dng_host::ApplyOpcodeList(list, negative, image);
    }

    void PerformAreaTask(dng_area_task& task, const dng_rect& area, dng_area_task_progress* progress) override {
        if (threads < 2 || progress || !task.Name()) {
            dng_host::PerformAreaTask(task, area, progress);
            return;
        }
        const std::string_view name(task.Name());
        const uint32 limit = std::min({threads, task.MaxThreads(), maxReaders});
        if (name == "dng_read_tiles_task") {
            // SDK 1.7.1 gives each reader a 16x16 work item and a synchronized queue.
            const auto n = area.W() / 16;
            if (n >= 2 && n <= limit && area == dng_rect(0, 0, 16, 16 * n)) {
                Run(task, area, task.FindTileSize(area), n, [](uint32 i) {
                    return dng_rect(0, 16 * i, 16, 16 * (i + 1));
                });
                return;
            }
        } else if (fullLinear && area.t == 0 && area.l == 0 && std::uint64_t(area.W()) * area.H() >= 8000000 &&
                   (name == "dng_linearization_image" || (polynomialList && name == "dng_inplace_opcode_task"))) {
            // Linearization reads immutable tables and writes a separate image.
            // MapPolynomial uses a per-thread SDK buffer. Keep whole SDK tile
            // rows together and join before the next opcode reads the image.
            const auto tile = task.FindTileSize(area);
            const auto rows = (area.H() + tile.v - 1) / tile.v;
            const auto n = std::min(limit, rows);
            if (n >= 2) {
                Run(task, area, tile, n, [&](uint32 i) {
                    auto band = area;
                    band.t = static_cast<int32>(std::uint64_t(rows) * i / n * tile.v);
                    if (i + 1 < n) band.b = static_cast<int32>(std::uint64_t(rows) * (i + 1) / n * tile.v);
                    return band;
                });
                return;
            }
        }
        dng_host::PerformAreaTask(task, area, progress);
    }

private:
    bool polynomialList = false;

    template<class Partition>
    void Run(dng_area_task& task, const dng_rect& area, const dng_point& tile, uint32 n, Partition partition) {
        task.Start(n, area, tile, &Allocator(), Sniffer());
        auto run = [&](uint32 i) {
            task.ProcessOnThread(i, partition(i), tile, Sniffer(), nullptr);
        };
        // Futures join even when a decoder throws or navigation cancels.
        std::array<std::future<void>, maxReaders - 1> workers;
        for (uint32 i = 1; i < n; ++i) {
            try {
                workers[i - 1] = std::async(std::launch::async, run, i);
            } catch (const std::system_error&) {
                run(i);
            } catch (const std::bad_alloc&) {
                run(i);
            }
        }
        run(0);
        for (auto& worker : workers) if (worker.valid()) worker.get();
        task.Finish(n);
    }
};
#endif

#if defined(YAIV_DNG_CONCURRENT)
using ReaderBase = yaiv::native::raw::YaivRaw;
#else
using ReaderBase = LibRaw;
#endif

struct Reader final : ReaderBase {
    Reader() : ReaderBase(0) {}
    void ReleaseSensor() {
        // dcraw_process is finished. Only imgdata.image and the transfer
        // curve are needed by make_mem_image. Use LibRaw's own allocator.
        auto& buffer = imgdata.rawdata.raw_alloc;
        if (buffer && buffer != imgdata.image) {
            free(buffer);
            buffer = nullptr;
        }
    }
};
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
#if defined(YAIV_DNG_CONCURRENT) && qDNGThreadSafe
        TileHost host(&cancel);
#else
        dng_host host(nullptr, &cancel);
#endif
        auto raw = std::make_unique<Reader>();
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
        const bool bayer = raw->imgdata.idata.filters && !raw->is_floating_point();
        const auto cpu = std::max(1u, std::thread::hardware_concurrency());
        const auto estimate = pixels * (bayer ? 24ull : 48ull) + size;
        if (half && pixels && pixels <= 64000000 && size <= 128u * 1024 * 1024 && bayer) {
            const unsigned slots = pixels <= 12000000 ? 3 : cpu >= 8 ? 2 : 1;
            // No large sensor buffers have been allocated yet. Keep a worker
            // available for the foreground and do not queue behind a full RAW.
            while (HasHeadroom(estimate)) {
                for (unsigned i = 0; i < slots; ++i) {
                    std::unique_lock<std::timed_mutex> candidate(previewLocks[i], std::try_to_lock);
                    if (candidate) { lock = std::move(candidate); break; }
                }
                if (lock.owns_lock()) break;
                if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
        }
        if (!lock.owns_lock()) {
            while (!lock.try_lock_for(std::chrono::milliseconds(8))) {
                if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
            }
        }
        if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
        if (pixels >= 8000000 && HasHeadroom(estimate))
            host.threads = std::clamp(cpu / (half ? 4u : 2u), 1u, half ? 3u : maxReaders);
        host.fullLinear = host.threads >= 2 && !half && !raw->imgdata.idata.filters &&
                          raw->imgdata.idata.colors == 3 && !raw->is_floating_point();
#endif
        // Linear JXL DNG can require per-plane polynomials (OpcodeList2)
        // before white balance. For CFA, keep LibRaw's active-area handling.
        if (!raw->imgdata.idata.filters && raw->imgdata.idata.colors == 3)
            raw->imgdata.rawparams.options |= LIBRAW_RAWOPTIONS_DNG_STAGE2_IFPRESENT;
        status = raw->unpack();
        if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
        if (status) return status;
        if (!(raw->imgdata.process_warnings & LIBRAW_WARN_DNGSDK_PROCESSED)) return LIBRAW_FILE_UNSUPPORTED;
        const auto w = raw->imgdata.sizes.width, h = raw->imgdata.sizes.height;
        status = raw->dcraw_process();
        if (status) return status;
        if (cancel.requested()) return LIBRAW_CANCELLED_BY_CALLBACK;
        raw->ReleaseSensor();
#if defined(YAIV_DNG_CONCURRENT)
        auto* image = raw->MakeLinearImage(&status);
#else
        auto* image = raw->dcraw_make_mem_image(&status);
#endif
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
