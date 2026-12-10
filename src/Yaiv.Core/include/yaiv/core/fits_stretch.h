// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: astronomical FITS display math (decision Q9), codec independent.
//
//   Auto-STF   PixInsight / Siril style screen transfer function: per channel
//              median and MAD (sampled), shadows c0 = median + clip * 1.4826 MAD,
//              midtones m so that the background lands on `targetBackground`,
//              highlights 1, display = MTF(m, (x - c0) / (1 - c0)). Linked
//              (one STF for all channels) or unlinked (per channel) for RGB.
//   Linear     original brightness: data already in [0,1] is shown as is,
//              anything else is mapped from its valid (finite) min..max.
//   Debayer    BAYERPAT RGGB / BGGR / GRBG / GBRG (case / blank / quote
//              insensitive, XBAYROFF / YBAYROFF aware): Malvar-He-Cutler
//              gradient-corrected 5x5 interpolation, or a 2x2 superpixel for
//              fast screen-sized previews. No pattern -> monochrome.
//   Row order  FITS stores the bottom row first; frames are flipped for display
//              unless ROWORDER = 'TOP-DOWN'.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_decoder.h"

namespace yaiv::core {

enum class BayerPattern : std::uint8_t {
    None = 0,
    Rggb = 1,
    Bggr = 2,
    Grbg = 3,
    Gbrg = 4,
};

// "RGGB", " rggb ", "'GRBG    '" ... -> pattern; anything else -> None.
BayerPattern ParseBayerPattern(std::string_view text) noexcept;
// Pattern as seen from pixel (xOffset, yOffset) (only the parity matters).
BayerPattern ShiftBayerPattern(BayerPattern pattern, std::int64_t xOffset, std::int64_t yOffset) noexcept;
// Colour (0 = R, 1 = G, 2 = B) of CFA pixel (x, y); pattern must not be None.
int BayerColorAt(BayerPattern pattern, std::uint32_t x, std::uint32_t y) noexcept;

// ROWORDER keyword: true when rows are stored bottom-up (FITS default).
bool FitsRowsBottomUp(std::string_view rowOrderKeyword) noexcept;

// Midtones transfer function: MTF(m, 0) = 0, MTF(m, m) = 0.5, MTF(m, 1) = 1.
float Mtf(float midtones, float x) noexcept;

struct ChannelStats {
    float median = 0.0f;
    float mad = 0.0f;  // median absolute deviation (raw, not scaled by 1.4826)
    float minimum = 0.0f;
    float maximum = 0.0f;
    std::size_t samples = 0;  // finite samples used
};

// Statistics of the finite values of `values` (sampled with a uniform stride
// when there are more than maxSamples).
ChannelStats ComputeChannelStats(const float* values, std::size_t count, std::size_t maxSamples = 1u << 19);

struct StfParams {
    float shadows = 0.0f;
    float midtones = 0.5f;
    float highlights = 1.0f;
};

inline constexpr float kStfShadowsClip = -2.8f;
inline constexpr float kStfTargetBackground = 0.25f;

// Auto-STF from normalised ([0,1]) statistics.
StfParams ComputeAutoStf(const ChannelStats& stats, float shadowsClip = kStfShadowsClip,
                         float targetBackground = kStfTargetBackground) noexcept;
// Applies an STF to a normalised value.
float ApplyStf(const StfParams& stf, float x) noexcept;

// Planar float image: channel c occupies data[c * width * height, ...).
struct FitsPlanes {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channels = 0;  // 1 (mono / CFA) or 3 (RGB)
    std::vector<float> data;

    std::size_t PlaneSize() const noexcept { return static_cast<std::size_t>(width) * height; }
    bool Valid() const noexcept;
};

LuminanceStats MeasureAstronomicalLuminance(const FitsPlanes& planes, CancellationToken cancel,
                                          double integerWhite = 0);

// Malvar-He-Cutler demosaic of a CFA plane into 3 planes (same size).
// Non-finite inputs are treated as 0. Returns false on invalid input / OOM.
bool DebayerMalvar(const FitsPlanes& cfa, BayerPattern pattern, FitsPlanes& rgb);
// 2x2 superpixel demosaic: (width / 2) x (height / 2) RGB planes.
bool DebayerSuperpixel(const FitsPlanes& cfa, BayerPattern pattern, FitsPlanes& rgb);
// Integer box binning (factor >= 2) of every plane.
bool BinPlanes(const FitsPlanes& src, std::uint32_t factor, FitsPlanes& dst);

enum class StfLink : std::uint8_t {
    Auto = 0,      // linked for RGB data, unlinked for debayered CFA data (neutral background)
    Linked = 1,
    Unlinked = 2,
};

struct FitsRenderOptions {
    bool linear = false;                   // DecodeRequest::fitsLinear
    BayerPattern bayer = BayerPattern::None;  // CFA pattern relative to stored row 0 (mono data only)
    bool bottomUp = true;                  // flip rows for display
    StfLink link = StfLink::Auto;
    std::uint32_t maxWidth = 0;            // output box (0 = unbounded)
    std::uint32_t maxHeight = 0;
    bool fastPreview = false;              // superpixel debayer + box binning towards the box
    float shadowsClip = kStfShadowsClip;
    float targetBackground = kStfTargetBackground;
    CancellationToken cancel{};
    std::optional<std::array<float, 2>> originalRange;  // finite min/max before decoder-side binning
};

enum class FitsRenderStatus : std::uint8_t {
    Ok = 0,
    Invalid = 1,
    Cancelled = 2,
    OutOfMemory = 3,
};

struct FitsRenderResult {
    FitsRenderStatus status = FitsRenderStatus::Invalid;
    FrameBuffer frame;                 // BGRA8 premultiplied (opaque), display orientation
    std::uint32_t sourceWidth = 0;     // full image size (CFA pixels for Bayer data)
    std::uint32_t sourceHeight = 0;
    bool debayered = false;
    bool linked = true;
    std::uint32_t stfChannels = 0;     // 1 (linked / mono) or 3
    std::array<StfParams, 3> stf{};    // valid when !linear
    float normalizationLow = 0.0f;     // data value mapped to 0
    float normalizationHigh = 1.0f;    // data value mapped to 1
};

// Full pipeline: (debayer) -> normalise -> Auto-STF or linear -> BGRA8, flipped
// for display and downscaled into the box. Consumes `planes`.
FitsRenderResult RenderFits(FitsPlanes&& planes, const FitsRenderOptions& options);

}  // namespace yaiv::core
