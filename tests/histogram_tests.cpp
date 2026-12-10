// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4: RGB + luma histogram of decoded frames (BGRA8 premultiplied and
// RGBA16F linear scRGB), alpha handling, HDR / out-of-gamut clamping, uniform
// sampling of large frames and its cost.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>

#include "test_harness.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/histogram.h"

using namespace yaiv::core;

namespace {

FrameBuffer SolidBgra(std::uint32_t w, std::uint32_t h, std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a) {
    FrameBuffer f = FrameBuffer::Allocate(w, h, PixelFormat::Bgra8Premultiplied);
    for (std::uint32_t y = 0; y < h; ++y) {
        auto* row = reinterpret_cast<std::uint8_t*>(f.Row(y));
        for (std::uint32_t x = 0; x < w; ++x) {
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = a;
        }
    }
    return f;
}

void SetHalfPixel(FrameBuffer& f, std::uint32_t x, std::uint32_t y, float r, float g, float b, float a) {
    const std::uint16_t px[4] = {FloatToHalf(r), FloatToHalf(g), FloatToHalf(b), FloatToHalf(a)};
    std::memcpy(f.Row(y) + static_cast<std::size_t>(x) * 8u, px, sizeof px);
}

std::uint64_t Sum(const std::array<std::uint32_t, kHistogramBins>& bins) {
    return std::accumulate(bins.begin(), bins.end(), std::uint64_t{0});
}

}  // namespace

TEST_CASE("histogram: opaque BGRA8 counts every channel and the BT.709 luma") {
    const FrameBuffer f = SolidBgra(40, 30, 10, 200, 100, 255);
    const Histogram h = ComputeHistogram(f);
    CHECK_EQ(h.samples, 1200u);
    CHECK_EQ(h.red[100], 1200u);
    CHECK_EQ(h.green[200], 1200u);
    CHECK_EQ(h.blue[10], 1200u);
    CHECK_EQ(h.luma[HistogramLuma(100, 200, 10)], 1200u);
    CHECK_EQ(Sum(h.red), 1200u);
    CHECK_EQ(Sum(h.luma), 1200u);
    CHECK_EQ(HistogramLuma(255, 255, 255), 255);
    CHECK_EQ(HistogramLuma(0, 0, 0), 0);
    CHECK_EQ(HistogramLuma(255, 0, 0), 54);
}

TEST_CASE("histogram: premultiplied alpha is undone, transparent pixels are skipped") {
    FrameBuffer f = SolidBgra(4, 1, 0, 0, 0, 0);  // fully transparent
    auto* px = reinterpret_cast<std::uint8_t*>(f.Row(0));
    // pixel 1: 50 % alpha, colour 200 premultiplied -> 100 stored
    px[4] = 100;
    px[5] = 100;
    px[6] = 100;
    px[7] = 128;
    const Histogram h = ComputeHistogram(f);
    CHECK_EQ(h.samples, 1u);
    CHECK_EQ(h.red[199] + h.red[200], 1u);
}

TEST_CASE("histogram: RGBA16F scRGB is sRGB encoded, HDR highlights / negatives clamp to the ends") {
    FrameBuffer f = FrameBuffer::Allocate(5, 1, PixelFormat::Rgba16FloatPremultiplied);
    SetHalfPixel(f, 0, 0, 1.0f, 1.0f, 1.0f, 1.0f);    // white
    SetHalfPixel(f, 1, 0, 4.0f, 0.5f, 0.0f, 1.0f);    // HDR red, mid green
    SetHalfPixel(f, 2, 0, -0.2f, 0.0f, 0.0f, 1.0f);   // out of gamut
    SetHalfPixel(f, 3, 0, 0.25f, 0.25f, 0.25f, 0.5f); // premultiplied 0.5 grey at 50 %
    SetHalfPixel(f, 4, 0, 0.0f, 0.0f, 0.0f, 0.0f);    // transparent
    const Histogram h = ComputeHistogram(f);
    CHECK_EQ(h.samples, 4u);
    CHECK_EQ(h.red[255], 2u);  // white + HDR red
    CHECK_EQ(h.red[0], 1u);    // negative
    const std::uint8_t mid = HistogramBinOfLinear(0.5f);
    CHECK_EQ(mid, static_cast<std::uint8_t>(188));
    CHECK_EQ(h.green[mid], 2u);  // the HDR pixel's green and the un-premultiplied grey
    CHECK_EQ(h.red[mid], 1u);
    CHECK_EQ(HistogramBinOfLinear(std::nanf("")), 0);
    CHECK_EQ(HistogramBinOfLinear(100.0f), 255);
}

TEST_CASE("histogram: large frames are sampled on a uniform grid within the budget, fast") {
    CHECK_EQ(HistogramSampleStep(100, 100, 1u << 20), 1u);
    CHECK_EQ(HistogramSampleStep(4000, 3000, 1u << 20), 4u);
    CHECK_EQ(HistogramSampleStep(0, 10, 100), 1u);
    for (std::uint32_t w : {1u, 7u, 1000u, 12345u}) {
        for (std::uint32_t hgt : {1u, 3u, 999u, 4321u}) {
            const std::uint32_t s = HistogramSampleStep(w, hgt, 1000);
            CHECK(static_cast<std::uint64_t>((w + s - 1) / s) * ((hgt + s - 1) / s) <= 1000u);
        }
    }
    const FrameBuffer big = SolidBgra(6000, 4000, 1, 2, 3, 255);  // 24 MP
    REQUIRE(big.Valid());
    const auto start = std::chrono::steady_clock::now();
    const Histogram h = ComputeHistogram(big);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("    24 MP histogram: %.2f ms, %llu samples, step %u\n", ms,
                static_cast<unsigned long long>(h.samples), h.stepX);
    CHECK(h.samples <= kDefaultHistogramSamples);
    CHECK(h.samples > kDefaultHistogramSamples / 2);
    CHECK_EQ(h.red[3], static_cast<std::uint32_t>(h.samples));
    CHECK(!ComputeHistogram(FrameBuffer{}).samples);
}

TEST_CASE("luminance: counts whole decoded image with HDR headroom and skips transparent samples") {
    FrameBuffer f = FrameBuffer::Allocate(4, 1, PixelFormat::Rgba16FloatPremultiplied);
    SetHalfPixel(f, 0, 0, 0.0f, 0.0f, 0.0f, 1.0f);
    SetHalfPixel(f, 1, 0, 0.25f, 0.25f, 0.25f, 0.5f);
    SetHalfPixel(f, 2, 0, 2.0f, 2.0f, 2.0f, 1.0f);
    SetHalfPixel(f, 3, 0, 0.0f, 0.0f, 0.0f, 0.0f);
    const auto stats = ComputeLuminance(f, {});
    CHECK_EQ(stats.count, 3u);
    CHECK_EQ(stats.minimum, 0.0);
    CHECK(std::abs(stats.maximum - 2.0) < 1e-8);
    CHECK(std::abs(stats.mean - 5.0 / 6.0) < 1e-8);
    CHECK(std::abs(stats.deviation - std::sqrt(13.0 / 18.0)) < 1e-8);
    std::int32_t cancelled = 1;
    CHECK_EQ(ComputeLuminance(f, CancellationToken(&cancelled)).count, 0u);
}

YAIV_TEST_MAIN()
