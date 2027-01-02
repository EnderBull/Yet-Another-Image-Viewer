// SPDX-License-Identifier: GPL-3.0-or-later
// Smooth preview-guided tone and subtle colour-balance matching for Stage-2
// LibRaw demosaicing.
//
// Why this exists:
//   LibRaw's default dcraw_process() applies aggressive histogram auto-bright
//   (1 % clipping) on top of pure linear sensor values without a camera tone
//   curve. Compared to the camera's own embedded JPEG preview (which carries a
//   filmic S-curve), Stage-2 RAW used to jump toward lifted/milky shadows,
//   compressed highlights and duller colours.
//
// How it works:
//   1. LibRaw decodes clean 16-bit linear sRGB-primaries RGB with
//      `no_auto_bright = 1` (preserving highlight headroom and avoiding wild
//      histogram stretching).
//   2. We sample an aspect-matched interior grid from both the 16-bit linear
//      RAW and a tiny (~256 px) decoded copy of the RAW's own embedded preview,
//      verify spatial correlation (immune to mismatched/corrupt thumbnails),
//      estimate a subtle clamped per-channel WB ratio, and fit a strictly
//      monotonic C1 PCHIP tone curve in perceptual sRGB space.
//   3. A 65,536-entry 16-bit LUT bakes WB + tone curve + linear/sRGB output so
//      transforming a 24–60 MP RAW takes ~15 ms with full 16-bit precision and
//      zero banding.
//   4. If no valid preview is available (or correlation fails), falls back to
//      conservative 99.8 % highlight exposure scaling + a gentle photographic
//      S-curve.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_decoder.h"

namespace yaiv::core {

struct ToneKnot {
    float x = 0.0f;  // perceptual sRGB-encoded source [0, 1]
    float y = 0.0f;  // perceptual sRGB-encoded target [0, 1]
    float m = 1.0f;  // PCHIP tangent dy/dx
};

struct RawToneCurve {
    std::array<float, 3> channelGain = {1.0f, 1.0f, 1.0f};  // linear gain before curve
    std::vector<ToneKnot> knots;
    bool matchedPreview = false;

    // Evaluates the perceptual sRGB curve [0, 1] -> [0, 1].
    float EvalPerceptual(float u) const noexcept;
    // Evaluates a single linear sample [0, 1] for channel `c` (0=R, 1=G, 2=B)
    // and returns linear display RGB in [0, 1].
    float EvalLinear(int channel, float linearVal) const noexcept;
};

// Fits a smooth monotonic tone curve matching 16-bit linear interleaved RGB
// (`rgb16`, stride `width * 3` uint16_t) to an upright sRGB BGRA8 preview
// frame (`preview`, optional — pass nullptr when unavailable).
RawToneCurve FitRawToneCurve(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height,
                             const FrameBuffer* preview) noexcept;

// Same fit with a caller-selected relative colour-balance limit. Foveon files
// have no reliable LibRaw camera white balance; their embedded camera preview
// supplies the reference and may need a wider correction than Bayer RAWs.
RawToneCurve FitRawToneCurveWithBalance(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height,
                                        const FrameBuffer* preview, float minBalance, float maxBalance) noexcept;

// Applies `curve` to 16-bit linear interleaved RGB and packs directly into
// either linear RGBA16F scRGB (`toScRgb == true`) or sRGB BGRA8 (`false`) via
// a 65,536-entry per-channel LUT. Returns an invalid FrameBuffer on OOM or
// cancellation.
FrameBuffer ApplyRawToneCurve(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height,
                              const RawToneCurve& curve, bool toScRgb, CancellationToken cancel = {},
                              PageAlignedBuffer* rawCopy = nullptr);

// Reconstruct the exact BGRA8 rendition of this full RAW, including values
// whose FP16 display rounding crossed an sRGB quantisation threshold.
// An empty result means that a separate decode is needed.
FrameBuffer RestoreRawBgra8(const DecodedImage& image);
// A tightly packed Windows DIB can be filled in place without a second frame.
bool RestoreRawBgra8Into(const DecodedImage& image, std::span<std::uint8_t> output, bool bottomUp);

}  // namespace yaiv::core
