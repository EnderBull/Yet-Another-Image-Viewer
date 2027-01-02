// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B.1: preview-guided RAW tone & subtle colour-balance matching tests.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/raw_tone_match.h"

using namespace yaiv::core;

namespace {

// Synthetic camera tone curve (deeper shadows, brighter punchy midtones/highlights).
float CameraCurve(float lin) noexcept {
    // Typical sensor headroom: raw linear 0.45 maps near SDR white after S-curve.
    const float exposed = std::clamp(lin * 2.0f, 0.0f, 1.0f);
    const float u = LinearToSrgb(exposed);
    // Noticeable S-curve: darkens shadows below 0.35, lifts mid/highlights above 0.5.
    return std::clamp(u - 0.08f * std::sin(2.0f * 3.14159265f * u), 0.0f, 1.0f);
}

}  // namespace

TEST_CASE("RawToneMatch: aligns exposure, shadow depth, highlights and subtle WB to embedded preview") {
    constexpr std::uint32_t kW = 160;
    constexpr std::uint32_t kH = 120;
    std::vector<std::uint16_t> raw(static_cast<std::size_t>(kW) * kH * 3);
    FrameBuffer preview = FrameBuffer::Allocate(kW, kH, PixelFormat::Bgra8Premultiplied);
    REQUIRE(preview.Valid());

    // Simulate a camera RAW whose sensor headroom leaves normal whites around 0.48
    // linear, plus a slight 8 % warm WB difference compared to the embedded preview.
    for (std::uint32_t y = 0; y < kH; ++y) {
        auto* dst = reinterpret_cast<std::uint8_t*>(preview.Row(y));
        for (std::uint32_t x = 0; x < kW; ++x) {
            const float fx = static_cast<float>(x) / static_cast<float>(kW - 1);
            const float fy = static_cast<float>(y) / static_cast<float>(kH - 1);
            // Smooth 2D luminance + colour gradient spanning shadows to highlights.
            const float base = 0.004f + 0.48f * std::pow(0.75f * fx + 0.25f * fy, 2.0f);
            const float rLin = std::clamp(base * (0.90f + 0.20f * fy), 0.0f, 1.0f);
            const float gLin = std::clamp(base, 0.0f, 1.0f);
            const float bLin = std::clamp(base * (1.10f - 0.20f * fy), 0.0f, 1.0f);

            const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 3;
            raw[idx + 0] = static_cast<std::uint16_t>(rLin * 65535.0f + 0.5f);
            raw[idx + 1] = static_cast<std::uint16_t>(gLin * 65535.0f + 0.5f);
            raw[idx + 2] = static_cast<std::uint16_t>(bLin * 65535.0f + 0.5f);

            // Preview has 1.08x warmer R, 0.94x B and the camera S-curve.
            const float pr = CameraCurve(rLin * 1.08f);
            const float pg = CameraCurve(gLin);
            const float pb = CameraCurve(bLin * 0.94f);
            dst[x * 4 + 0] = static_cast<std::uint8_t>(pb * 255.0f + 0.5f);
            dst[x * 4 + 1] = static_cast<std::uint8_t>(pg * 255.0f + 0.5f);
            dst[x * 4 + 2] = static_cast<std::uint8_t>(pr * 255.0f + 0.5f);
            dst[x * 4 + 3] = 255;
        }
    }

    const RawToneCurve curve = FitRawToneCurve(raw.data(), kW, kH, &preview);
    CHECK(curve.matchedPreview);
    CHECK(curve.channelGain[0] > 1.03f && curve.channelGain[0] < 1.13f);
    CHECK(curve.channelGain[2] > 0.89f && curve.channelGain[2] < 0.99f);

    // Monotonicity check across the full [0, 1] domain.
    float prev = -1.0f;
    for (int i = 0; i <= 200; ++i) {
        const float u = static_cast<float>(i) / 200.0f;
        const float v = curve.EvalPerceptual(u);
        CHECK(v >= prev - 1e-6f);
        prev = v;
    }

    // Apply into BGRA8 and verify average perceptual difference vs preview is tiny.
    const FrameBuffer matched8 = ApplyRawToneCurve(raw.data(), kW, kH, curve, false);
    REQUIRE(matched8.Valid());
    double sumAbsErr = 0.0;
    std::size_t count = 0;
    for (std::uint32_t y = 8; y + 8 < kH; ++y) {
        const auto* pRow = reinterpret_cast<const std::uint8_t*>(preview.Row(y));
        const auto* mRow = reinterpret_cast<const std::uint8_t*>(matched8.Row(y));
        for (std::uint32_t x = 8; x + 8 < kW; ++x) {
            for (int c = 0; c < 3; ++c) {
                sumAbsErr += std::abs(static_cast<int>(mRow[x * 4 + c]) - static_cast<int>(pRow[x * 4 + c])) / 255.0;
                ++count;
            }
        }
    }
    const double meanErr = sumAbsErr / static_cast<double>(count);
    CHECK(meanErr < 0.025);

    // Conventional RAW has a 0.85 lower bound (not the reciprocal of 1.18).
    auto cool = FrameBuffer::Allocate(kW, kH, PixelFormat::Bgra8Premultiplied);
    REQUIRE(cool.Valid());
    for (std::uint32_t y = 0; y < kH; ++y) {
        const auto* src = reinterpret_cast<const std::uint8_t*>(preview.Row(y));
        auto* dst = reinterpret_cast<std::uint8_t*>(cool.Row(y));
        for (std::uint32_t i = 0; i < kW * 4; ++i)
            dst[i] = i % 4 == 2 ? static_cast<std::uint8_t>(src[i] * 0.75f) : src[i];
    }
    const auto bounded = FitRawToneCurve(raw.data(), kW, kH, &cool);
    REQUIRE(bounded.matchedPreview);
    CHECK(std::abs(bounded.channelGain[0] / bounded.channelGain[1] - 0.85f) < 1e-5f);

    // Apply into linear RGBA16F scRGB and check finite [0, 1] values.
    const FrameBuffer matched16 = ApplyRawToneCurve(raw.data(), kW, kH, curve, true);
    REQUIRE(matched16.Valid());
    CHECK(matched16.Format() == PixelFormat::Rgba16FloatPremultiplied);
    const auto* mid = reinterpret_cast<const std::uint16_t*>(matched16.Row(kH / 2)) + (kW / 2) * 4;
    CHECK(HalfToFloat(mid[3]) == 1.0f);
    CHECK(HalfToFloat(mid[1]) > 0.05f && HalfToFloat(mid[1]) < 0.95f);
}

TEST_CASE("RawToneMatch: rejects uncorrelated preview and falls back cleanly without preview") {
    constexpr std::uint32_t kW = 96;
    constexpr std::uint32_t kH = 64;
    std::vector<std::uint16_t> raw(static_cast<std::size_t>(kW) * kH * 3);
    FrameBuffer inverted = FrameBuffer::Allocate(kW, kH, PixelFormat::Bgra8Premultiplied);
    REQUIRE(inverted.Valid());

    for (std::uint32_t y = 0; y < kH; ++y) {
        auto* dst = reinterpret_cast<std::uint8_t*>(inverted.Row(y));
        for (std::uint32_t x = 0; x < kW; ++x) {
            const float t = static_cast<float>(x) / static_cast<float>(kW - 1);
            const auto v16 = static_cast<std::uint16_t>((0.01f + 0.40f * t) * 65535.0f);
            const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 3;
            raw[idx + 0] = v16;
            raw[idx + 1] = v16;
            raw[idx + 2] = v16;
            // Anti-correlated preview (bright on left, dark on right).
            const auto v8 = static_cast<std::uint8_t>((1.0f - t) * 240.0f);
            dst[x * 4 + 0] = v8;
            dst[x * 4 + 1] = v8;
            dst[x * 4 + 2] = v8;
            dst[x * 4 + 3] = 255;
        }
    }

    const RawToneCurve rejected = FitRawToneCurve(raw.data(), kW, kH, &inverted);
    CHECK(!rejected.matchedPreview);
    CHECK(rejected.channelGain[1] > 1.5f);  // fallback exposes 0.41 peak up cleanly

    const RawToneCurve noPreview = FitRawToneCurve(raw.data(), kW, kH, nullptr);
    CHECK(!noPreview.matchedPreview);
    const FrameBuffer out = ApplyRawToneCurve(raw.data(), kW, kH, noPreview, true);
    REQUIRE(out.Valid());
    const auto* rightPx = reinterpret_cast<const std::uint16_t*>(out.Row(kH / 2)) + (kW - 2) * 4;
    CHECK(HalfToFloat(rightPx[1]) > 0.7f);
}

TEST_CASE("RawToneMatch: compact rounding bits preserve both full display and independent SDR pixels") {
    // Visit every 16-bit code, including an incomplete last group and rows
    // that cross group boundaries. Exercise both single and multiple workers.
    for (const unsigned width : {257u, 4097u}) {
        constexpr unsigned height = 257;
        const std::size_t pixels = width * height;
        std::vector<std::uint16_t> raw(pixels * 3);
        for (std::size_t i = 0; i < raw.size(); ++i)
            raw[i] = static_cast<std::uint16_t>(i * 137);
        RawToneCurve curve = FitRawToneCurve(raw.data(), width, height, nullptr);
        curve.channelGain = {1.1f, 0.93f, 1.0f};
        DecodedImage image;
        image.sourceWidth = width;
        image.sourceHeight = height;
        image.frame = ApplyRawToneCurve(raw.data(), width, height, curve, true, {}, &image.rawCopy);
        REQUIRE(image.frame.Valid());
        REQUIRE(image.rawCopy.Size() == (pixels + 7) / 8 * 3);
        const auto display = ApplyRawToneCurve(raw.data(), width, height, curve, true);
        REQUIRE(display.Valid());
        CHECK_EQ(std::memcmp(image.frame.Data(), display.Data(), display.SizeBytes()), 0);
        const auto expected = ApplyRawToneCurve(raw.data(), width, height, curve, false);
        const auto actual = RestoreRawBgra8(image);
        REQUIRE(actual.Valid() && expected.Valid() && actual.SizeBytes() == expected.SizeBytes());
        CHECK_EQ(std::memcmp(actual.Data(), expected.Data(), expected.SizeBytes()), 0);
        std::vector<std::uint8_t> dib(expected.SizeBytes());
        CHECK(!RestoreRawBgra8Into(image, {dib.data(), dib.size() - 1}, true));
        REQUIRE(RestoreRawBgra8Into(image, dib, true));
        for (unsigned y = 0; y < height; ++y) {
            CHECK_EQ(std::memcmp(dib.data() + (height - y - 1) * width * 4, expected.Row(y), width * 4), 0);
        }
        image.flags |= kImageFlagEmbeddedPreview;
        CHECK(!RestoreRawBgra8Into(image, dib, true));
        CHECK(!RestoreRawBgra8(image).Valid());
        image.flags = 0;
        std::int32_t cancelled = 1;
        CHECK(!ApplyRawToneCurve(raw.data(), width, height, curve, true,
                                 CancellationToken(&cancelled), &image.rawCopy).Valid());
        CHECK(!image.rawCopy.Valid());
        CHECK(!RestoreRawBgra8(image).Valid());
    }
}

YAIV_TEST_MAIN()
