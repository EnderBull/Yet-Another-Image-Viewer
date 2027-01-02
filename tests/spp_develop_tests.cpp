// SPDX-License-Identifier: GPL-3.0-or-later
// Independent Foveon development: reciprocal contrast gain and detail pass.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "raw/spp_develop.h"
#include "test_harness.h"
#include "yaiv/core/color_transfer.h"

using namespace yaiv::native::raw;

namespace {

double HighFrequency(const std::vector<std::uint16_t>& rgb, std::uint32_t width, std::uint32_t height) {
    double sum = 0.0;
    for (std::uint32_t y = 1; y + 1 < height; ++y) {
        for (std::uint32_t x = 1; x + 1 < width; ++x) {
            auto luma = [&](std::uint32_t px, std::uint32_t py) {
                const std::size_t at = (static_cast<std::size_t>(py) * width + px) * 3;
                return 0.2126 * rgb[at] + 0.7152 * rgb[at + 1] + 0.0722 * rgb[at + 2];
            };
            double mean = 0.0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) mean += luma(x + dx, y + dy);
            }
            sum += std::abs(luma(x, y) - mean / 9.0);
        }
    }
    return sum / (static_cast<double>(width - 2) * (height - 2));
}

}  // namespace

TEST_CASE("SppDevelop: local contrast uses the reciprocal gain on the dark side") {
    constexpr float kMeasured = 8.0f / 3.0f;
    CHECK_NEAR(SppContrastGain(1.0f, kMeasured), 1.0f, 1e-6f);
    CHECK_NEAR(SppContrastGain(1.5f, kMeasured), 1.0f + 0.5f * kMeasured, 1e-6f);
    CHECK_NEAR(SppContrastGain(0.5f, kMeasured), 1.0f / (1.0f + kMeasured), 1e-6f);

    for (float ratio : {0.1f, 0.25f, 0.5f, 0.8f, 1.0f, 1.2f, 2.0f, 4.0f, 10.0f}) {
        const float gain = SppContrastGain(ratio, kMeasured);
        CHECK(gain > 0.0f);
        CHECK_NEAR(gain * SppContrastGain(1.0f / ratio, kMeasured), 1.0f, 1e-5f);
    }
    // A linear expansion would go negative here; the reciprocal branch stays positive.
    CHECK(SppContrastGain(0.25f, kMeasured) > 0.0f);
    CHECK(SppContrastGain(0.25f, kMeasured) < SppContrastGain(0.5f, kMeasured));
}

TEST_CASE("SppDevelop: a constant neutral or coloured field is left unchanged") {
    constexpr std::uint32_t kWidth = 24;
    constexpr std::uint32_t kHeight = 20;
    for (const auto& colour : {std::vector<std::uint16_t>{12000, 12000, 12000},
                               std::vector<std::uint16_t>{9000, 5000, 2500}}) {
        std::vector<std::uint16_t> rgb(kWidth * kHeight * 3);
        for (std::size_t i = 0; i < kWidth * kHeight; ++i) {
            rgb[i * 3] = colour[0];
            rgb[i * 3 + 1] = colour[1];
            rgb[i * 3 + 2] = colour[2];
        }
        const auto original = rgb;
        const yaiv::core::CancellationToken cancel;
        REQUIRE(DevelopFoveon(rgb.data(), kWidth, kHeight, cancel));
        for (std::size_t i = 0; i < rgb.size(); ++i) CHECK_EQ(rgb[i], original[i]);
    }
}

TEST_CASE("SppDevelop: chroma noise is smoothed before the luminance detail pass") {
    constexpr std::uint32_t kWidth = 64;
    constexpr std::uint32_t kHeight = 48;
    std::vector<std::uint16_t> rgb(kWidth * kHeight * 3);
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const float sign = ((x + y) & 1) ? 1.0f : -1.0f;
            const float base = 14000.0f;
            const std::size_t at = (static_cast<std::size_t>(y) * kWidth + x) * 3;
            rgb[at] = static_cast<std::uint16_t>(base * (1.0f + 0.18f * sign));
            rgb[at + 1] = static_cast<std::uint16_t>(base);
            rgb[at + 2] = static_cast<std::uint16_t>(base * (1.0f - 0.18f * sign));
        }
    }
    auto chromaJump = [&](const std::vector<std::uint16_t>& image) {
        double sum = 0.0;
        std::size_t count = 0;
        for (std::uint32_t y = 0; y + 1 < kHeight; ++y) {
            for (std::uint32_t x = 0; x + 1 < kWidth; ++x) {
                const std::size_t a = (static_cast<std::size_t>(y) * kWidth + x) * 3;
                const std::size_t b = a + 3;
                sum += std::abs((static_cast<int>(image[a]) - image[a + 1]) -
                                (static_cast<int>(image[b]) - image[b + 1]));
                ++count;
            }
        }
        return sum / count;
    };
    const double before = chromaJump(rgb);
    const yaiv::core::CancellationToken cancel;
    REQUIRE(DevelopFoveon(rgb.data(), kWidth, kHeight, cancel));
    const double after = chromaJump(rgb);
    CHECK(after < before * 0.25);

    double meanBefore = 0.0;
    double meanAfter = 0.0;
    for (std::size_t i = 0; i < kWidth * kHeight; ++i) {
        meanAfter += rgb[i * 3 + 1];
        meanBefore += 14000.0;
    }
    CHECK_NEAR(meanAfter / (kWidth * kHeight), meanBefore / (kWidth * kHeight), 20.0);
}

TEST_CASE("SppDevelop: the detail amount adds high-frequency content after local contrast") {
    constexpr std::uint32_t kWidth = 96;
    constexpr std::uint32_t kHeight = 72;
    std::vector<std::uint16_t> source(kWidth * kHeight * 3);
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const float ramp = 6000.0f + 90.0f * static_cast<float>(x);
            const float texture = ((x / 3 + y / 3) & 1) ? 900.0f : -900.0f;
            const auto value = static_cast<std::uint16_t>(std::clamp(ramp + texture, 0.0f, 65535.0f));
            const std::size_t at = (static_cast<std::size_t>(y) * kWidth + x) * 3;
            source[at] = source[at + 1] = source[at + 2] = value;
        }
    }
    auto withoutDetail = source;
    auto withDetail = source;
    SppDevelopOptions contrastOnly;
    contrastOnly.contrast = 1.0f;
    contrastOnly.sharpness = 0.0f;
    SppDevelopOptions full;
    const yaiv::core::CancellationToken cancel;
    REQUIRE(DevelopFoveon(withoutDetail.data(), kWidth, kHeight, cancel, contrastOnly));
    REQUIRE(DevelopFoveon(withDetail.data(), kWidth, kHeight, cancel, full));
    const double base = HighFrequency(withoutDetail, kWidth, kHeight);
    const double detail = HighFrequency(withDetail, kWidth, kHeight);
    CHECK(base > 0.0);
    CHECK(detail > base * 1.02);
}

TEST_CASE("SppDevelop: cancellation is checked and malformed input is rejected") {
    std::vector<std::uint16_t> rgb(32 * 32 * 3, 10000);
    std::int32_t cancelled = 1;
    const yaiv::core::CancellationToken cancel(&cancelled);
    CHECK(!DevelopFoveon(rgb.data(), 32, 32, cancel));
    const yaiv::core::CancellationToken live;
    CHECK(!DevelopFoveon(nullptr, 32, 32, live));
    CHECK(!DevelopFoveon(rgb.data(), 0, 32, live));
}

TEST_CASE("SppDevelop: preview colour calibration recovers a known linear camera matrix") {
    constexpr std::uint32_t kWidth = 144;
    constexpr std::uint32_t kHeight = 96;
    constexpr float kMatrix[9] = {2.0f, 0.8f, 0.2f, -0.4f, 2.2f, 1.1f, 0.1f, 0.9f, 2.6f};
    std::vector<std::uint16_t> raw(kWidth * kHeight * 3);
    yaiv::core::FrameBuffer preview =
        yaiv::core::FrameBuffer::Allocate(kWidth, kHeight, yaiv::core::PixelFormat::Bgra8Premultiplied);
    REQUIRE(preview.Valid());
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        auto* row = reinterpret_cast<std::uint8_t*>(preview.Row(y));
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / kWidth;
            const float v = (static_cast<float>(y) + 0.5f) / kHeight;
            const float in[3] = {0.01f + 0.18f * u, 0.01f + 0.18f * v,
                                 0.01f + 0.18f * (1.0f - 0.7f * u * v)};
            const std::size_t at = (static_cast<std::size_t>(y) * kWidth + x) * 3;
            for (int c = 0; c < 3; ++c) raw[at + c] = static_cast<std::uint16_t>(in[c] * 65535.0f + 0.5f);
            for (int c = 0; c < 3; ++c) {
                const float out = kMatrix[c * 3] * in[0] + kMatrix[c * 3 + 1] * in[1] +
                                  kMatrix[c * 3 + 2] * in[2];
                row[x * 4 + c] = static_cast<std::uint8_t>(
                    std::clamp(yaiv::core::LinearToSrgb(std::clamp(out, 0.0f, 1.0f)), 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        }
    }
    // BGRA storage: the blue byte is stored first.
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        auto* row = reinterpret_cast<std::uint8_t*>(preview.Row(y));
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            std::swap(row[x * 4], row[x * 4 + 2]);
            row[x * 4 + 3] = 255;
        }
    }

    SppColorMatrix fitted;
    REQUIRE(FitPreviewColorMatrix(raw.data(), kWidth, kHeight, preview, fitted));
    const auto before = raw;
    ApplyColorMatrix(raw.data(), kWidth, kHeight, fitted);
    double error = 0.0;
    int channels = 0;
    for (std::uint32_t y = 8; y + 8 < kHeight; y += 7) {
        for (std::uint32_t x = 8; x + 8 < kWidth; x += 7) {
            const std::size_t at = (static_cast<std::size_t>(y) * kWidth + x) * 3;
            const float in[3] = {before[at] / 65535.0f, before[at + 1] / 65535.0f,
                                 before[at + 2] / 65535.0f};
            for (int c = 0; c < 3; ++c) {
                const float expected = std::clamp(kMatrix[c * 3] * in[0] + kMatrix[c * 3 + 1] * in[1] +
                                                      kMatrix[c * 3 + 2] * in[2], 0.0f, 1.0f);
                error += std::fabs(raw[at + c] / 65535.0f - expected);
                ++channels;
            }
        }
    }
    CHECK(channels > 100);
    CHECK(error / channels < 0.01);
}

YAIV_TEST_MAIN()
