// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: full-chain ICC colour management for every codec.
//
//   embedded profile equivalent to built-in math (sRGB / Display P3 / BT.2020
//   primaries with an sRGB or linear curve, grey sRGB)  -> Yaiv.Core packers,
//   no lcms2 call at all (sRGB 8-bit: zero extra work);
//   any other RGB / grey / CMYK profile (Adobe RGB, ProPhoto, custom, LUT based)
//   -> lcms2 (YAIV_HAVE_LCMS2): to sRGB 8-bit (SDR / CMYK / grey) or to linear
//   BT.709 floats -> RGBA16F scRGB (wide gamut kept as negative / > 1 values);
//   no profile / lcms2 unavailable -> caller supplied transfer + primaries,
//   CMYK through the safe naive conversion.
//
// Thread safety: every thread owns its cmsContext (fast-float plug-in
// registered per context when YAIV_HAVE_LCMS2_FASTFLOAT) and its cached sRGB /
// linear output profiles, so the 12 prefetch workers never share lcms2 state.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/pixel_pack.h"

namespace yaiv::native::color {

// Built with lcms2.
bool LcmsAvailable() noexcept;

// Signed sRGB grid (-0.75 through 1.25), transformed from linear scRGB
// to the legacy SDR monitor's device RGB.
inline constexpr std::uint32_t kDisplayLutEdge = 65;
std::vector<std::uint16_t> MakeDisplayLut(std::span<const std::uint8_t> icc);

struct ConvertRequest {
    core::PixelView view;
    std::span<const std::uint8_t> icc;  // embedded profile, may be empty
    core::PackOptions fallback;         // encoding when there is no (usable) profile
    bool allowWideGamut = true;         // DecodeRequest::allowHdrPromotion
    bool forceScRgb = false;            // HDR / extended float content: always RGBA16F
    bool hdr = false;                   // mark the result HDR (PQ / HLG / > 1.0 floats)
    core::CancellationToken cancel{};
};

// Converts `request.view` into image.frame (BGRA8 or RGBA16F) and sets the
// HasAlpha / HighBitDepth / Hdr flags and contentPeakNits. `note` (optional)
// receives which path was taken ("icc:lcms2", "icc:builtin", "no-icc", ...).
core::DecodeStatus ConvertToImage(core::DecodedImage& image, const ConvertRequest& request,
                                  std::string* note = nullptr);

// Gain map composition needs the SDR base as linear BT.709. Built-in
// equivalent profiles just describe the view through `options`; other RGB /
// grey profiles are converted by lcms2 into float RGB held in `storage`
// (the returned view then points into it). Without a usable profile the base
// is treated as sRGB.
void DescribeLinearBase(const core::PixelView& view, std::span<const std::uint8_t> icc, core::PixelView& outView,
                        core::PackOptions& outOptions, std::vector<float>& storage);

}  // namespace yaiv::native::color
