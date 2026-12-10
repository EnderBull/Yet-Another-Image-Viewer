// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4 (decision Q12): RGB + luminance exposure histogram for the info
// drawer. Computed from an already decoded frame (the preview on screen), only
// while the drawer is open.
//
//   BGRA8 premultiplied   sRGB-encoded samples, alpha un-premultiplied,
//                         fully transparent pixels skipped.
//   RGBA16F premultiplied linear scRGB: encoded with the sRGB curve, values
//                         above 1.0 (HDR highlights) land in the last bucket,
//                         negative (out-of-sRGB-gamut) values in the first.
//
// Luma = BT.709 weights on the encoded values (the usual photo-editor
// "luminosity" histogram). Large frames are sampled on a uniform grid so at
// most `maxSamples` pixels are visited (well under 10 ms for 1 M samples).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_decoder.h"

namespace yaiv::core {

struct LuminanceStats {
    std::uint64_t count = 0;
    double minimum = 0;
    double maximum = 0;
    double mean = 0;
    double deviation = 0;
};

// Accumulate independent blocks, then combine their moments without subtracting
// two nearly equal values across a whole image.
class LuminanceAccumulator {
public:
    void Add(double value) noexcept;
    LuminanceStats Finish() noexcept;

private:
    void Flush() noexcept;
    LuminanceStats stats_;
    unsigned blockCount_ = 0;
    double origin_ = 0;
    double sum_ = 0;
    double squares_ = 0;
    double m2_ = 0;
};

LuminanceStats ComputeLuminance(const FrameBuffer& frame, CancellationToken cancel);

inline constexpr std::size_t kHistogramBins = 256;
inline constexpr std::size_t kDefaultHistogramSamples = 1u << 20;

struct Histogram {
    std::array<std::uint32_t, kHistogramBins> red{};
    std::array<std::uint32_t, kHistogramBins> green{};
    std::array<std::uint32_t, kHistogramBins> blue{};
    std::array<std::uint32_t, kHistogramBins> luma{};
    std::uint64_t samples = 0;  // pixels counted (transparent pixels excluded)
    std::uint32_t stepX = 1;    // sampling grid actually used
    std::uint32_t stepY = 1;
};

// Grid step so that ceil(w / step) * ceil(h / step) <= maxSamples (>= 1).
std::uint32_t HistogramSampleStep(std::uint32_t width, std::uint32_t height, std::size_t maxSamples) noexcept;

// Integer BT.709 luma of encoded 8-bit RGB: (54 r + 183 g + 19 b + 128) >> 8.
inline std::uint8_t HistogramLuma(std::uint8_t r, std::uint8_t g, std::uint8_t b) noexcept {
    return static_cast<std::uint8_t>((54u * r + 183u * g + 19u * b + 128u) >> 8);
}

// Bucket (0..255) of one linear scRGB channel value (sRGB encoded, clamped).
std::uint8_t HistogramBinOfLinear(float linear) noexcept;

// Empty histogram (samples == 0) for an invalid / unknown-format frame.
Histogram ComputeHistogram(const FrameBuffer& frame, std::size_t maxSamples = kDefaultHistogramSamples);

}  // namespace yaiv::core
