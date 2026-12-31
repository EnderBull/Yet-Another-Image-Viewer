// SPDX-License-Identifier: GPL-3.0-or-later
// CPU pixel conversions between the frame formats of the HDR pipeline.
#pragma once

#include <cstddef>
#include <cstdint>

#include "yaiv/core/color_transfer.h"
#include "yaiv/core/frame_buffer.h"

namespace yaiv::core {

// Converts tightly or loosely packed RGBA 16-bit unsigned (straight alpha,
// non-linear `transfer` encoding, `primaries` gamut) into linear scRGB
// premultiplied half floats (PixelFormat::Rgba16FloatPremultiplied).
//   PQ  : absolute nits / 80
//   HLG : BT.2100 reference OOTF at 1000 nits, then / 80
//   sRGB: SDR, 1.0 == 80 nits (SDR white)
// `dst` must already be allocated with the same size and the half format.
// Returns false on size / format mismatch.
bool ConvertRgba16ToScRgb(const std::uint16_t* src, std::size_t srcStrideBytes, TransferFunction transfer,
                          ColorPrimaries primaries, FrameBuffer& dst) noexcept;

// Robust content peak of an RGBA16F scRGB frame in nits: the 99.95th
// percentile of max(R,G,B) (un-premultiplied), so isolated hot pixels do not
// dictate the tone curve. Returns 0 for an empty / non-half buffer.
float MeasureContentPeakNits(const FrameBuffer& frame, std::uint32_t sampleLimit = 0) noexcept;

struct ToBgra8Options {
    bool hdrContent = false;        // tone map (content is HDR scRGB)
    float contentPeakNits = 0.0f;   // 0 = assume 1000 nits
    ToneMapOperator op = ToneMapOperator::ReinhardJodie;
    bool reuseColors = false;       // offline sequences with many identical pixels
};

// RGBA16F scRGB premultiplied -> BGRA8 sRGB premultiplied (SDR rendition).
// Used by the software fallback path and future thumbnails. Returns an empty
// buffer on allocation failure or when `src` is not a half float frame.
FrameBuffer ConvertToBgra8(const FrameBuffer& src, const ToBgra8Options& options);
FrameBuffer ConvertToBgra8(const FrameBuffer& src, const ToBgra8Options& options, FrameBuffer destination);

#if defined(_M_X64)
// The compact PQ path only initializes the leading blocks in its scratch buffer.
bool ConvertOpaqueHdrPrefix(const FrameBuffer& src, FrameBuffer& dst, std::size_t pixels, float peakNits);
#endif

}  // namespace yaiv::core
