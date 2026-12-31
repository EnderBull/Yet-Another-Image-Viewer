// SPDX-License-Identifier: GPL-3.0-or-later
// LibRaw 0.22.3 virtual colour-loop hooks. Keep the same component arithmetic
// and histogram semantics as LibRaw (Copyright 2019-2025 LibRaw LLC, LGPL-2.1).
#pragma once

#include <libraw/libraw.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <system_error>
#include <thread>

#if !defined(YAIV_DNG_CONCURRENT)
#include "yaiv/core/image_decoder.h"
#endif

namespace yaiv::native::raw {

class YaivRaw : public LibRaw {
public:
    using LibRaw::LibRaw;

#if LIBRAW_MAJOR_VERSION == 0 && LIBRAW_MINOR_VERSION == 22 && LIBRAW_PATCH_VERSION == 3
    libraw_processed_image_t* MakeLinearImage(int* status) {
        const auto& s = imgdata.sizes;
        const auto& p = imgdata.params;
        const std::size_t pixels = std::size_t(s.width) * s.height;
        const unsigned count = ColorWorkers(pixels);
        constexpr std::size_t bytesPerPixel = 3 * sizeof(unsigned short);
        if (count < 2 || !(imgdata.progress_flags & LIBRAW_PROGRESS_CONVERT_RGB) ||
            !libraw_internal_data.output_data.histogram || s.flip < 0 || s.flip > 7 ||
            !p.no_auto_bright || p.gamm[0] != 1.0 || p.gamm[1] != 1.0 || p.bright != 1.0f ||
            pixels > (std::numeric_limits<unsigned>::max)() / bytesPerPixel)
            return dcraw_make_mem_image(status);

        // copy_mem_image uses a white point of 8192 << 3 when auto brightness
        // is off. Ask LibRaw for its actual curve before eliding any lookups.
        gamma_curve(p.gamm[0], p.gamm[1], 2, 65536);
        for (unsigned i = 0; i < 65536; ++i)
            if (imgdata.color.curve[i] != i) return dcraw_make_mem_image(status);

        const std::size_t bytes = pixels * bytesPerPixel;
        void* block = ::malloc(sizeof(libraw_processed_image_t) + bytes);
        if (!block) {
            if (status) *status = ENOMEM;
            return nullptr;
        }
        std::unique_ptr<libraw_processed_image_t, decltype(&LibRaw::dcraw_clear_mem)> out(
            ::new (block) libraw_processed_image_t{}, &LibRaw::dcraw_clear_mem);
        const bool transpose = (s.flip & 4) != 0;
        out->type = LIBRAW_IMAGE_BITMAP;
        out->height = transpose ? s.width : s.height;
        out->width = transpose ? s.height : s.width;
        out->colors = 3;
        out->bits = 16;
        out->data_size = static_cast<unsigned>(bytes);

        // LibRaw flip_index swaps axes first, then reflects source rows or
        // columns. Tile transposed reads without a second full-size buffer.
        const int lastRow = (s.flip & 2) ? s.height - 1 : 0;
        const int lastCol = (s.flip & 1) ? s.width - 1 : 0;
        const int origin = lastRow * s.width + lastCol;
        const int dx = (s.flip & 1) ? -1 : 1;
        const int dy = (s.flip & 2) ? -s.width : s.width;
        const int rowStep = transpose ? dx : dy;
        const int colStep = transpose ? dy : dx;
        const int width = out->width;
        const int tileWidth = transpose ? 32 : width;
        const int tileHeight = transpose ? 32 : out->height;
        auto* data = out->data;
        ColorBands(count, out->height, [&](unsigned, std::size_t first, std::size_t end) {
            for (int y = int(first); y < int(end); y += tileHeight) {
                const int bottom = std::min(y + tileHeight, int(end));
                for (int x = 0; x < width; x += tileWidth) {
                    const int right = std::min(x + tileWidth, width);
                    for (int row = y; row < bottom; ++row) {
                        int pos = origin + row * rowStep + x * colStep;
                        auto* dest = data + (row * width + x) * bytesPerPixel;
                        for (int col = x; col < right; ++col, pos += colStep, dest += bytesPerPixel)
                            std::memcpy(dest, imgdata.image[pos], bytesPerPixel);
                    }
                }
            }
        });
        return out.release();
    }

protected:
    // Only the full-resolution RGB16 path. The preview lane and less common
    // component layouts remain entirely in the library.
    void scale_colors_loop(float scale[4]) override {
        const auto pixels = std::size_t(imgdata.sizes.iwidth) * imgdata.sizes.iheight;
        const unsigned count = ColorWorkers(pixels);
        const auto* black = imgdata.color.cblack;
        if (count < 2 || (black[4] && black[5]) ||
            std::any_of(black, black + 4, [](unsigned b) { return b > 65535; })) {
            LibRaw::scale_colors_loop(scale);
            return;
        }
        ColorBands(count, pixels, [&](unsigned, std::size_t first, std::size_t end) {
            for (auto i = first; i < end; ++i) {
                auto& p = imgdata.image[i];
                for (unsigned c = 0; c < 4; ++c) {
                    if (!p[c]) continue;
                    const int v = int(p[c]) - int(black[c]);
                    p[c] = Channel(v * scale[c]);
                }
            }
        });
    }

    void convert_to_rgb_loop(float matrix[3][4]) override {
        const auto pixels = std::size_t(imgdata.sizes.width) * imgdata.sizes.height;
        const unsigned count = ColorWorkers(pixels);
        if (count < 2 || libraw_internal_data.internal_output_params.raw_color) {
            LibRaw::convert_to_rgb_loop(matrix);
            return;
        }
        // Private integer counters avoid sharing cache lines. The global
        // histogram is untouched until every worker has finished.
        struct Histogram { int bins[3][LIBRAW_HISTOGRAM_SIZE]; };
        std::unique_ptr<Histogram[]> parts(new (std::nothrow) Histogram[count]{});
        if (!parts) {
            LibRaw::convert_to_rgb_loop(matrix);
            return;
        }
        ColorBands(count, pixels, [&](unsigned band, std::size_t first, std::size_t end) {
            auto& hist = parts[band].bins;
            for (auto i = first; i < end; ++i) {
                auto& p = imgdata.image[i];
                const float r = p[0], g = p[1], b = p[2];
                for (unsigned c = 0; c < 3; ++c) {
                    const auto* m = matrix[c];
                    p[c] = Channel((m[0] * r + m[1] * g) + m[2] * b);
                    ++hist[c][p[c] >> 3];
                }
            }
        });
        auto* hist = libraw_internal_data.output_data.histogram;
        for (unsigned c = 0; c < 3; ++c) {
            std::copy_n(parts[0].bins[c], LIBRAW_HISTOGRAM_SIZE, hist[c]);
            for (unsigned k = 1; k < count; ++k)
                for (unsigned j = 0; j < LIBRAW_HISTOGRAM_SIZE; ++j)
                    hist[c][j] += parts[k].bins[c][j];
        }
        std::fill_n(hist[3], LIBRAW_HISTOGRAM_SIZE, 0);
    }

private:
    static constexpr unsigned maxColorWorkers = 6;

    static unsigned short Channel(float x) noexcept {
        return static_cast<unsigned short>(std::clamp(static_cast<int>(x), 0, 65535));
    }

    unsigned ColorWorkers(std::size_t pixels) const {
        if (pixels < 8'000'000 || pixels > 0x7fffffff || !imgdata.image ||
            imgdata.params.half_size || imgdata.params.output_bps != 16 || imgdata.idata.colors != 3)
            return 1;
        unsigned count = std::min(maxColorWorkers, std::thread::hardware_concurrency() / 2);
#if !defined(YAIV_DNG_CONCURRENT)
        count = core::ScopedDecodeThreadLimit::Cap(count);
#endif
        return count;
    }

    template<class Work>
    static void ColorBands(unsigned count, std::size_t pixels, const Work& work) {
        std::array<std::thread, maxColorWorkers - 1> helpers;
        unsigned started = 0;
        const auto run = [&](unsigned i) { work(i, pixels * i / count, pixels * (i + 1) / count); };
        try {
            for (; started + 1 < count; ++started)
                helpers[started] = std::thread(run, started);
        } catch (const std::system_error&) {
            // Finish remaining bands locally without touching processed pixels.
        } catch (const std::bad_alloc&) {
        }
        for (unsigned i = started; i < count; ++i) run(i);
        for (unsigned i = 0; i < started; ++i) helpers[i].join();
    }
#else
    libraw_processed_image_t* MakeLinearImage(int* status) { return dcraw_make_mem_image(status); }
#endif
};

} // namespace yaiv::native::raw
