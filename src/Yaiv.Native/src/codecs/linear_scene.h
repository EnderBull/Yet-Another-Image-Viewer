// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <optional>

#include "codecs/codec_common.h"
#include "yaiv/core/pixel_convert.h"

namespace yaiv::native::codecs {

using Tristimulus = std::array<float, 3>;

inline constexpr core::Matrix3 kXyzToBt709{
    3.240970f, -1.537383f, -0.498611f,
    -0.969244f, 1.875968f, 0.041555f,
    0.055630f, -0.203977f, 1.056972f};

inline Tristimulus Cross(const Tristimulus& a, const Tristimulus& b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

inline float Dot(const Tristimulus& a, const Tristimulus& b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline std::optional<core::Matrix3> ScenePrimariesToBt709(const std::array<float, 8>& xy) {
    const Tristimulus r{xy[0], xy[1], 1 - xy[0] - xy[1]};
    const Tristimulus g{xy[2], xy[3], 1 - xy[2] - xy[3]};
    const Tristimulus b{xy[4], xy[5], 1 - xy[4] - xy[5]};
    const float determinant = Dot(r, Cross(g, b));
    if (!std::isfinite(determinant) || std::abs(determinant) < 1e-7f || !(xy[7] > 0)) {
        return std::nullopt;
    }
    const Tristimulus white{xy[6] / xy[7], 1, (1 - xy[6] - xy[7]) / xy[7]};
    // Bradford white-point adaptation to the scRGB D65 white.
    constexpr core::Matrix3 bradford{0.8951f, 0.2664f, -0.1614f, -0.7502f, 1.7135f, 0.0367f,
                                    0.0389f, -0.0685f, 1.0296f};
    constexpr core::Matrix3 inverse{0.986993f, -0.147054f, 0.159963f, 0.432305f, 0.518360f, 0.049291f,
                                   -0.008529f, 0.040043f, 0.968487f};
    const auto srcWhite = core::Apply(bradford, white);
    const auto dstWhite = core::Apply(bradford, {0.950456f, 1.0f, 1.089058f});
    if (std::any_of(srcWhite.begin(), srcWhite.end(), [](float v) { return !(v > 1e-6f) || !std::isfinite(v); })) {
        return std::nullopt;
    }
    const std::array<Tristimulus, 3> basis{r, g, b};
    const Tristimulus coefficients{Dot(white, Cross(g, b)) / determinant, Dot(white, Cross(b, r)) / determinant,
                                  Dot(white, Cross(r, g)) / determinant};
    core::Matrix3 matrix{};
    for (std::size_t c = 0; c < 3; ++c) {
        auto cone = core::Apply(bradford, basis[c]);
        for (std::size_t j = 0; j < 3; ++j) {
            cone[j] *= coefficients[c] * dstWhite[j] / srcWhite[j];
        }
        const auto rgb = core::Apply(kXyzToBt709, core::Apply(inverse, cone));
        for (std::size_t row = 0; row < 3; ++row) {
            matrix[3 * row + c] = rgb[row];
        }
    }
    return matrix;
}

inline float FiniteSceneSample(float v) noexcept {
    return std::isfinite(v) ? std::clamp(v, -65504.0f, 65504.0f) : 0.0f;
}

// Average scene-linear samples before allocating a display frame. The source
// rectangle can contain holes (EXR dataWindow); missing samples count as zero.
class SceneBins {
public:
    SceneBins(std::uint32_t sourceWidth, std::uint32_t sourceHeight, std::uint32_t step, std::uint32_t channels)
        : sourceWidth(sourceWidth), sourceHeight(sourceHeight), step(step), channels(channels),
          width((sourceWidth - 1) / step + 1), height((sourceHeight - 1) / step + 1),
          data(static_cast<std::size_t>(width) * height * channels) {}

    float* At(std::uint32_t x, std::uint32_t y) noexcept {
        return data.data() + (static_cast<std::size_t>(y / step) * width + x / step) * channels;
    }

    core::DecodeResult Finish(const char* format, std::uint32_t originalWidth, std::uint32_t originalHeight,
                              bool alpha, const core::DecodeRequest& request,
                              const std::optional<core::Matrix3>& matrix = std::nullopt) {
        core::DecodedImage image;
        image.formatName = format;
        image.frame = core::FrameBuffer::Allocate(width, height, core::PixelFormat::Rgba16FloatPremultiplied);
        if (!image.frame.Valid()) {
            return Fail(core::DecodeStatus::OutOfMemory, "cannot allocate linear scene");
        }
        bool transparency = false;
        for (std::uint32_t y = 0; y < height; ++y) {
            if (request.cancel.IsCancelled()) {
                return Fail(core::DecodeStatus::Cancelled, "cancelled");
            }
            const auto countY = std::min(step, sourceHeight - y * step);
            auto* out = reinterpret_cast<std::uint16_t*>(image.frame.Row(y));
            for (std::uint32_t x = 0; x < width; ++x) {
                const auto* row = data.data() + (static_cast<std::size_t>(y) * width + x) * channels;
                const auto countX = std::min(step, sourceWidth - x * step);
                const float scale = 1.0f / (static_cast<float>(countX) * countY);
                Tristimulus rgb{row[0], row[1], row[2]};
                if (matrix) {
                    rgb = core::Apply(*matrix, rgb);
                }
                // EXR stores premultiplied linear RGB, including emissive
                // colors in fully transparent pixels. Preserve those values.
                for (unsigned c = 0; c < 3; ++c) {
                    out[c] = core::FloatToHalf(FiniteSceneSample(rgb[c] * scale));
                }
                const float a = alpha ? std::min(row[3] * scale, 1.0f) : 1.0f;
                out[3] = core::FloatToHalf(a);
                transparency |= a < 1.0f;
                out += 4;
            }
        }
        image.flags = core::kImageFlagHdr | core::kImageFlagHighBitDepth;
        if (transparency) {
            image.flags |= core::kImageFlagHasAlpha;
        }
        image.contentPeakNits = core::MeasureContentPeakNits(image.frame);
        const auto status = FinishFrame(image, 1, originalWidth, originalHeight, request);
        return status == core::DecodeStatus::Ok ? core::DecodeResult{status, std::move(image), {}} :
                                                  Fail(status, "cannot render linear scene");
    }

private:
    std::uint32_t sourceWidth;
    std::uint32_t sourceHeight;
    std::uint32_t step;
    std::uint32_t channels;
    std::uint32_t width;
    std::uint32_t height;
    std::vector<float> data;
};

inline std::uint32_t SceneBinStep(std::uint32_t width, std::uint32_t height, const core::DecodeRequest& request) {
    const auto [w, h] = core::FitWithin(width, height, request.maxWidth, request.maxHeight);
    auto step = std::max(1u, std::min(width / w, height / h));
#ifdef YAIV_SHELL_EXTENDED
    // A very thin panorama may round one target axis to 1. Avoid keeping
    // hundreds of millions of floating-point bins for a small Shell icon.
    while (std::uint64_t{(width - 1) / step + 1} * ((height - 1) / step + 1) > (4u << 20)) {
        ++step;
    }
#endif
    return step;
}

}  // namespace yaiv::native::codecs
