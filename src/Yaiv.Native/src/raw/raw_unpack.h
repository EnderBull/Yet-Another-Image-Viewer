// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "raw_color.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>
#include <windows.h>

namespace yaiv::native::raw {

// The caller keeps the same bytes alive from open_buffer() through unpack().
class CameraRaw : public YaivRaw {
public:
    CameraRaw(void* buffer, std::size_t size) : YaivRaw(0), buffer_(buffer), size_(size) {}

private:
    const void* buffer_;
    std::size_t size_;

#if LIBRAW_MAJOR_VERSION == 0 && LIBRAW_MINOR_VERSION == 22 && LIBRAW_PATCH_VERSION == 3
    static constexpr unsigned maxWorkers = 8;

    // LibRaw's buffer stream has a mutable cursor and no locking. Each worker
    // gets a private cursor. The viewer's progress callback only polls an
    // atomic cancel flag, so even a long strip can stop on the next refill.
    struct Input final : LibRaw_buffer_datastream {
        const CameraRaw& source;
        explicit Input(const CameraRaw& raw)
            : LibRaw_buffer_datastream(raw.buffer_, raw.size_), source(raw) {}

        int read(void* data, std::size_t bytes, std::size_t count) override {
            const auto& cb = source.callbacks;
            if (cb.progress_cb && cb.progress_cb(cb.progresscb_data, LIBRAW_PROGRESS_LOAD_RAW, 0, 2))
                throw LIBRAW_EXCEPTION_CANCELLED_BY_CALLBACK;
            return LibRaw_buffer_datastream::read(data, bytes, count);
        }
    };

    // fuji_decode_strip uses the instance's allocation tracker, which is
    // unsynchronised in non-OpenMP builds. Give each worker its own instance.
    // Borrow only the destination mosaic (disjoint columns), never raw_alloc.
    struct Worker final : LibRaw {
        Input input;

        explicit Worker(CameraRaw& raw) : LibRaw(0), input(raw) {
            const auto& src = raw.get_internal_data_pointer()->unpacker_data;
            auto& dst = libraw_internal_data.unpacker_data;
            dst.fuji_total_lines = src.fuji_total_lines;
            dst.fuji_total_blocks = src.fuji_total_blocks;
            dst.fuji_block_width = src.fuji_block_width;
            dst.fuji_bits = src.fuji_bits;
            dst.fuji_raw_type = src.fuji_raw_type;
            dst.fuji_lossless = src.fuji_lossless;
            imgdata.sizes.raw_width = raw.imgdata.sizes.raw_width;
            imgdata.idata.filters = raw.imgdata.idata.filters;
            imgdata.rawdata.raw_image = raw.imgdata.rawdata.raw_image;
            libraw_internal_data.internal_data.input = &input;
        }

        ~Worker() override {
            libraw_internal_data.internal_data.input = nullptr;
            imgdata.rawdata.raw_image = nullptr;
        }

        using LibRaw::fuji_decode_strip;
    };

    unsigned FujiWorkers(int count, const INT64* offsets, const unsigned* sizes) const {
        const auto& u = libraw_internal_data.unpacker_data;
        const auto& s = imgdata.sizes;
        if (!buffer_ || imgdata.params.half_size || !imgdata.rawdata.raw_image ||
            !u.fuji_lossless || u.fuji_raw_type != 0 || u.fuji_bits != 16 ||
            count < 2 || count > 16 || count != u.fuji_total_blocks ||
            u.fuji_block_width != 768 || count != (s.raw_width + 767) / 768 ||
            s.raw_height != 6 * u.fuji_total_lines || s.raw_pitch != s.raw_width * 2u)
            return 1;
        for (int i = 0; i < count; ++i)
            if (!sizes[i] || offsets[i] < 0 || std::uint64_t(offsets[i]) > size_ ||
                sizes[i] > size_ - std::size_t(offsets[i]))
                return 1;

        const auto workers = core::ScopedDecodeThreadLimit::Cap(std::min(
            {maxWorkers, unsigned(count), std::thread::hardware_concurrency() / 2}));
        if (workers < 2) return 1;
        MEMORYSTATUSEX mem{sizeof(mem)};
        // Keep headroom for demosaic, RGB16 and display conversion. A strip
        // worker including its LibRaw instance and scratch needs under 1 MiB.
        const auto reserve = (2ull << 30) + std::uint64_t(s.raw_width) * s.raw_height * 16;
        if (!GlobalMemoryStatusEx(&mem) || std::min(mem.ullAvailPhys, mem.ullAvailPageFile) <
                reserve + workers * (2ull << 20))
            return 1;
        return workers;
    }

    void fuji_decode_loop(fuji_compressed_params* common, int count, INT64* offsets,
                          unsigned* sizes, uchar* quantizers) override {
        const auto workers = quantizers ? 1u : FujiWorkers(count, offsets, sizes);
        std::unique_ptr<Worker> local;
        if (workers > 1) {
            try {
                local = std::make_unique<Worker>(*this);
            } catch (const std::bad_alloc&) {
            }
        }
        if (!local) {
            LibRaw::fuji_decode_loop(common, count, offsets, sizes, quantizers);
            return;
        }

        // The lossless decoder reads common tables without modifying them.
        // Claim each strip once. If thread creation fails the caller and any
        // existing helpers can still consume the entire queue.
        std::atomic<int> next{0};
        auto run = [&](std::unique_ptr<Worker> worker) {
            try {
                for (;;) {
                    const int i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= count) return;
                    worker->fuji_decode_strip(common, i, offsets[i], sizes[i], nullptr);
                }
            } catch (...) {
                next.store(count, std::memory_order_relaxed);
                throw;
            }
        };
        // async futures join even when unwinding an exception, before LibRaw
        // can recycle the common tables or the partially written mosaic.
        std::array<std::future<void>, maxWorkers - 1> tasks;
        for (unsigned i = 1; i < workers; ++i) {
            try {
                tasks[i - 1] = std::async(std::launch::async, run, std::make_unique<Worker>(*this));
            } catch (const std::system_error&) {
                break;
            } catch (const std::bad_alloc&) {
                break;
            }
        }
        run(std::move(local));
        for (auto& task : tasks) if (task.valid()) task.get();
    }
#endif
};

} // namespace yaiv::native::raw
