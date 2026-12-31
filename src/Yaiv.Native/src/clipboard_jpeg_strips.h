// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if defined(YAIV_HAVE_TURBOJPEG)
#include "yaiv/core/frame_buffer.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <future>
#include <thread>
#include <vector>
#include <windows.h>
#include <turbojpeg.h>

namespace yaiv::native {
namespace jpeg_strips {

// Each independent baseline scan starts with zero DC predictors. Restart
// markers make the same resets in the assembled image. At 4:4:4, one MCU
// covers 8x8 pixels. Never split a block or resample at a strip boundary.
struct Strip {
    unsigned char* data = nullptr;
    size_t size = 0, scan = 0, sof = 0, sos = 0, offset = 0;
    Strip() = default;
    Strip(const Strip&) = delete;
    ~Strip() { tj3Free(data); }

    // Parse only headers produced by our own compressor. Reject anything
    // other than a single baseline scan with no preset restart interval.
    bool Parse() {
        if (size < 8 || data[0] != 0xff || data[1] != 0xd8 ||
            data[size - 2] != 0xff || data[size - 1] != 0xd9) return false;
        for (size_t i = 2; i + 4 <= size - 2;) {
            if (data[i] != 0xff) return false;
            const auto marker = data[i + 1];
            const size_t length = size_t(data[i + 2]) * 256 + data[i + 3];
            if (length < 2 || i + 2 + length > size - 2 || marker == 0xdd) return false;
            if (marker == 0xc0 && length == 17 && data[i + 4] == 8) sof = i;
            if (marker == 0xda) {
                sos = i;
                scan = i + 2 + length;
                return sof && scan < size - 2;
            }
            i += 2 + length;
        }
        return false;
    }
};

inline void* Encode(const unsigned char* pixelsStart, unsigned w, unsigned h, unsigned stride, bool bottomUp) {
    if (w > 65500 || h > 65500 || h < 32 || size_t(w) * h < 1'000'000) return nullptr;
    // Leave room for navigation and the full-resolution DIB. Only increase
    // concurrency and preallocate strips for large images with ample headroom.
    const auto pixels = size_t(w) * h;
    MEMORYSTATUSEX memoryStatus{sizeof(MEMORYSTATUSEX)};
    const bool large = pixels >= 16'000'000 && pixels <= (128ull << 20) &&
        GlobalMemoryStatusEx(&memoryStatus) &&
        (std::min)(memoryStatus.ullAvailPhys, memoryStatus.ullAvailPageFile) > (2ull << 30) + 6 * pixels;
    const unsigned limit = (std::min)(large ? 10u : 6u, std::thread::hardware_concurrency() / 2);
    if (limit < 2) return nullptr;
    const unsigned cols = (w + 7) / 8, rows = (h + 7) / 8;
    const unsigned blocks = (std::min)(65535u / cols, (rows + limit - 1) / limit);
    const unsigned count = (rows + blocks - 1) / blocks;
    const unsigned interval = cols * blocks;
    std::vector<Strip> strips(count);
    std::atomic_uint next{0};
    std::vector<std::future<void>> tasks;
    tasks.reserve(limit - 1);
    auto run = [&](auto work, unsigned threads) {
        next = 0;
        tasks.clear();
        try {
            for (unsigned i = 1; i < (std::min)(threads, count); ++i)
                tasks.push_back(std::async(std::launch::async, work));
        } catch (...) { /* The caller and any started workers can finish all strips. */ }
        work();
        for (auto& task : tasks) task.get();
    };
    auto worker = [&] {
        auto tj = tj3Init(TJINIT_COMPRESS);
        if (!tj) return;
        if (!tj3Set(tj, TJPARAM_QUALITY, 100) && !tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_444) &&
            !tj3Set(tj, TJPARAM_OPTIMIZE, 0) && !tj3Set(tj, TJPARAM_BOTTOMUP, bottomUp ? 1 : 0)) {
            for (unsigned i; (i = next.fetch_add(1)) < count;) {
                auto& s = strips[i];
                const auto top = i * blocks * 8;
                const auto height = (std::min)(h - top, blocks * 8);
                if (large) {
                    // Avoid repeated grow-and-copy on detailed photos. This is
                    // only a hint: TurboJPEG can still allocate or grow as needed.
                    const size_t reserve = (std::min)(size_t(w) * height * 9 / 4 + 4096,
                                                       (size_t(256) << 20) / count);
                    s.data = static_cast<unsigned char*>(tj3Alloc(reserve));
                    if (s.data) s.size = reserve;
                }
                const auto row = bottomUp ? h - top - height : top;
                if (tj3Compress8(tj, pixelsStart + size_t(row) * stride,
                        w, stride, height, TJPF_BGRA, &s.data, &s.size) ||
                    !s.Parse()) break;
            }
        }
        tj3Destroy(tj);
    };
    run(worker, limit);

    const auto& first = strips.front();
    if (!first.scan) return nullptr;
    size_t total = first.scan + 6;
    for (auto& s : strips) {
        if (s.scan != first.scan || s.sof != first.sof || s.sos != first.sos) return nullptr;
        s.data[s.sof + 5] = static_cast<unsigned char>(h >> 8);
        s.data[s.sof + 6] = static_cast<unsigned char>(h);
        if (std::memcmp(s.data, first.data, first.scan) != 0) return nullptr;
        s.offset = total;
        total += s.size - s.scan;
        if (total > (256ull << 20)) return nullptr;
    }
    auto memory = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!memory) return nullptr;
    auto* out = static_cast<unsigned char*>(GlobalLock(memory));
    if (!out) { GlobalFree(memory); return nullptr; }
    auto* const base = out;
    const unsigned char dri[]{0xff, 0xdd, 0, 4, static_cast<unsigned char>(interval >> 8),
                              static_cast<unsigned char>(interval)};
    auto append = [&](const void* bytes, size_t n) { std::memcpy(out, bytes, n); out += n; };
    append(first.data, first.sos);
    append(dri, sizeof(dri));
    append(first.data + first.sos, first.scan - first.sos);
    // Each worker owns a disjoint range. Preserve scan order regardless of
    // completion order and release each source as its range becomes ready.
    auto copy = [&]() noexcept {
        for (unsigned i; (i = next.fetch_add(1)) < count;) {
            auto& s = strips[i];
            auto* dst = base + s.offset;
            const auto n = s.size - s.scan;
            std::memcpy(dst, s.data + s.scan, n - 2);
            dst[n - 2] = 0xff;
            dst[n - 1] = i + 1 == count ? 0xd9 : static_cast<unsigned char>(0xd0 + i % 8);
            tj3Free(s.data);
            s.data = nullptr;
        }
    };
    run(copy, large && total >= (16ull << 20) ? limit : 1u);
    GlobalUnlock(memory);
    return memory;
}
} // namespace jpeg_strips

inline void* TryClipboardJpegStrips(const core::FrameBuffer& frame) noexcept {
    try { return jpeg_strips::Encode(reinterpret_cast<const unsigned char*>(frame.Data()),
                                     frame.Width(), frame.Height(), frame.Stride(), false); }
    catch (...) { return nullptr; } // Fall back to the regular whole-image encoder.
}
} // namespace yaiv::native
#endif
