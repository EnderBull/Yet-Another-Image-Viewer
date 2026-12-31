// SPDX-License-Identifier: GPL-3.0-or-later
// Shared by the Windows DNG SDK reader and the main camera RAW decoder.
#if defined(YAIV_MAIN_RAW_AHD)
#include "yaiv/core/image_decoder.h"
#endif
#define LIBRAW_LIBRARY_BUILD
#include <libraw/libraw.h>

#include <algorithm>
#include <array>
#include <future>
#include <memory>
#include <thread>
#include <windows.h>

namespace {
constexpr int tile = LIBRAW_AHD_TILE;
constexpr int step = tile - 6; // AHD discards a three-pixel border on each side.
constexpr int maxWorkers = 8;

struct Scratch {
    ushort rgb[2][tile][tile][3];
    short lab[2][tile][tile][3];
    char map[tile][tile][2];
};

int WorkerCount(int width, int height, int rows) {
    const auto pixels = std::uint64_t(width) * height;
#if defined(YAIV_MAIN_RAW_AHD)
    // Older camera RAWs often have just 5–10 MP, but even those spend
    // hundreds of milliseconds in AHD. Limit their scratch space to 3 tiles.
    if (pixels < 4'000'000 || rows < 3) return 1;
#else
    if (pixels < 12'000'000 || rows < 3) return 1;
#endif
    MEMORYSTATUSEX mem{sizeof(mem)};
    if (!GlobalMemoryStatusEx(&mem)) return 1;
    // Leave space for RGB16 output, display conversion and the desktop.
    const auto reserve = (2ull << 30) + pixels * 16;
    const auto available = std::min(mem.ullAvailPhys, mem.ullAvailPageFile);
    if (available <= reserve) return 1;
    auto capacity = std::min<std::uint64_t>(maxWorkers, (available - reserve) / sizeof(Scratch));
#if defined(YAIV_MAIN_RAW_AHD)
    if (pixels < 12'000'000) capacity = std::min<std::uint64_t>(capacity, 3);
    capacity = yaiv::core::ScopedDecodeThreadLimit::Cap(static_cast<unsigned>(capacity));
#endif
    return std::max(1, std::min({int(capacity), int(std::thread::hardware_concurrency() / 2), (rows + 1) / 2}));
}
} // namespace

void LibRaw::ahd_interpolate() {
    const int width = imgdata.sizes.width, height = imgdata.sizes.height;
    const int rows = (height - 7 + step - 1) / step;
    cielab(nullptr, nullptr);
    border_interpolate(5);

    int count = imgdata.params.half_size ? 1 : WorkerCount(width, height, rows);
    std::array<std::unique_ptr<Scratch>, maxWorkers> scratch;
    for (int i = 0; i < count; ++i) {
        scratch[i].reset(new (std::nothrow) Scratch{});
        if (!scratch[i]) {
            if (!i) throw LIBRAW_EXCEPTION_ALLOC;
            count = i;
            break;
        }
    }
    // The kernels read a halo in the same image that receives their output.
    // Process even tile rows, join, then odd rows. Horizontal neighbours run
    // serially on the same worker. No two active rows share a halo.
    const int phases = count == 1 ? 1 : 2;
    for (int phase = 0; phase < phases; ++phase) {
        auto run = [&, phase](int worker) {
            auto& s = *scratch[worker];
            for (int row = phase + worker * phases; row < rows; row += count * phases) {
                const int top = 2 + row * step;
                for (int left = 2; left < width - 5; left += step) {
                    if (callbacks.progress_cb && callbacks.progress_cb(callbacks.progresscb_data,
                            LIBRAW_PROGRESS_INTERPOLATE, top - 2, height - 7))
                        throw LIBRAW_EXCEPTION_CANCELLED_BY_CALLBACK;
                    ahd_interpolate_green_h_and_v(top, left, s.rgb);
                    ahd_interpolate_r_and_b_and_convert_to_cielab(top, left, s.rgb, s.lab);
                    ahd_interpolate_build_homogeneity_map(top, left, s.lab, s.map);
                    ahd_interpolate_combine_homogeneous_pixels(top, left, s.rgb, s.map);
                }
            }
        };
        std::array<std::future<void>, maxWorkers - 1> tasks;
        for (int i = 1; i < count; ++i) {
            try {
                tasks[i - 1] = std::async(std::launch::async, run, i);
            } catch (const std::system_error&) {
                run(i);
            } catch (const std::bad_alloc&) {
                run(i);
            }
        }
        run(0);
        for (auto& task : tasks) if (task.valid()) task.get();
    }
}
