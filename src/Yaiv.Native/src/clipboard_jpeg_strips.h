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
    size_t size = 0, scan = 0, sof = 0, sos = 0;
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

inline void* Encode(const core::FrameBuffer& frame) {
    const unsigned w = frame.Width(), h = frame.Height();
    if (w > 65500 || h > 65500 || h < 32 || size_t(w) * h < 1'000'000) return nullptr;
    const unsigned limit = (std::min)(6u, std::thread::hardware_concurrency() / 2);
    if (limit < 2) return nullptr;
    const unsigned cols = (w + 7) / 8, rows = (h + 7) / 8;
    const unsigned blocks = (std::min)(65535u / cols, (rows + limit - 1) / limit);
    const unsigned count = (rows + blocks - 1) / blocks;
    const unsigned interval = cols * blocks;
    std::vector<Strip> strips(count);
    std::atomic_uint next{0};
    auto worker = [&] {
        auto tj = tj3Init(TJINIT_COMPRESS);
        if (!tj) return;
        if (!tj3Set(tj, TJPARAM_QUALITY, 100) && !tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_444) &&
            !tj3Set(tj, TJPARAM_OPTIMIZE, 0)) {
            for (unsigned i; (i = next.fetch_add(1)) < count;) {
                auto& s = strips[i];
                const auto top = i * blocks * 8;
                if (tj3Compress8(tj, reinterpret_cast<const unsigned char*>(frame.Row(top)),
                        w, frame.Stride(), (std::min)(h - top, blocks * 8), TJPF_BGRA, &s.data, &s.size) ||
                    !s.Parse()) break;
            }
        }
        tj3Destroy(tj);
    };
    std::vector<std::future<void>> tasks;
    for (unsigned i = 1; i < (std::min)(limit, count); ++i)
        tasks.push_back(std::async(std::launch::async, worker));
    worker();
    for (auto& task : tasks) task.get();

    const auto& first = strips.front();
    if (!first.scan) return nullptr;
    size_t total = first.scan + 6;
    for (auto& s : strips) {
        if (s.scan != first.scan || s.sof != first.sof || s.sos != first.sos) return nullptr;
        s.data[s.sof + 5] = static_cast<unsigned char>(h >> 8);
        s.data[s.sof + 6] = static_cast<unsigned char>(h);
        if (std::memcmp(s.data, first.data, first.scan) != 0) return nullptr;
        total += s.size - s.scan;
        if (total > (256ull << 20)) return nullptr;
    }
    auto memory = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!memory) return nullptr;
    auto* out = static_cast<unsigned char*>(GlobalLock(memory));
    if (!out) { GlobalFree(memory); return nullptr; }
    const unsigned char dri[]{0xff, 0xdd, 0, 4, static_cast<unsigned char>(interval >> 8),
                              static_cast<unsigned char>(interval)};
    auto append = [&](const void* bytes, size_t n) { std::memcpy(out, bytes, n); out += n; };
    append(first.data, first.sos);
    append(dri, sizeof(dri));
    append(first.data + first.sos, first.scan - first.sos);
    for (unsigned i = 0; i < count; ++i) {
        const auto& s = strips[i];
        append(s.data + s.scan, s.size - s.scan - 2);
        *out++ = 0xff;
        *out++ = i + 1 == count ? 0xd9 : static_cast<unsigned char>(0xd0 + i % 8);
    }
    GlobalUnlock(memory);
    return memory;
}
} // namespace jpeg_strips

inline void* TryClipboardJpegStrips(const core::FrameBuffer& frame) noexcept {
    try { return jpeg_strips::Encode(frame); }
    catch (...) { return nullptr; } // Fall back to the regular whole-image encoder.
}
} // namespace yaiv::native
#endif
