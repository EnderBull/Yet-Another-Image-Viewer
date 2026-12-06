// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: zero-dependency ICC profile inspection.
//
// Reads the header (data colour space) and, for matrix/TRC ("matrix-shaper")
// profiles, the rXYZ/gXYZ/bXYZ colorants and the rTRC/gTRC/bTRC (or kTRC)
// curves ('curv' and 'para' types). The summary tells Yaiv.Native whether an
// embedded profile is equivalent to built-in math — sRGB, Display P3 or BT.2020
// primaries with an sRGB (or gamma 2.2) / linear curve — so the common cases
// skip lcms2 entirely and the rest (Adobe RGB, ProPhoto, CMYK, LUT profiles)
// go through lcms2. Every offset is bounds checked.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {

enum class IccColorSpace : std::uint8_t {
    Unknown = 0,
    Rgb = 1,
    Gray = 2,
    Cmyk = 3,
    Lab = 4,
    Other = 5,
};

struct IccSummary {
    bool valid = false;           // header and tag table are sane
    IccColorSpace colorSpace = IccColorSpace::Unknown;
    bool matrixShaper = false;    // colorants + TRCs present (RGB) or kTRC (grey)
    // Matched colorants (D50-adapted, tolerance 0.004); Unknown otherwise.
    ColorPrimaries primaries = ColorPrimaries::Unknown;
    // Srgb when every curve matches the sRGB EOTF (gamma 2.2 accepted), Linear
    // for identity curves, Unknown otherwise.
    TransferFunction transfer = TransferFunction::Unknown;
};

IccSummary ParseIccProfile(const std::uint8_t* data, std::size_t size) noexcept;

// True when built-in math reproduces the profile: an RGB matrix-shaper with
// known primaries and an sRGB / linear curve, or a grey profile with such a curve.
bool IccIsBuiltinEquivalent(const IccSummary& summary) noexcept;

// sRGB-equivalent (no conversion at all for 8-bit sRGB output).
inline bool IccIsSrgbEquivalent(const IccSummary& s) noexcept {
    return IccIsBuiltinEquivalent(s) && s.transfer == TransferFunction::Srgb &&
           (s.colorSpace == IccColorSpace::Gray || s.primaries == ColorPrimaries::Bt709);
}

// Fast-path representation of ANY RGB matrix-shaper ICC profile (e.g. Adobe RGB,
// ProPhoto RGB, Display P3, ColorMatch, custom monitor profiles without A2B0):
//   linearSourceRgb[c] = lut[c][sample]
//   linearBt709Rgb     = toBt709 * linearSourceRgb  (Bradford D50 -> D65)
struct IccMatrixShaper {
    Matrix3 toBt709{};
    std::array<std::vector<float>, 3> trcLut;  // size == lutSize (256 or 65536)
};

// Extracts a general RGB matrix-shaper ICC profile into linear 1D TRC LUTs and
// a 3x3 D50->D65 linear BT.709 matrix. Returns nullopt for non-RGB, LUT (A2B0),
// non-zero-black-point, or malformed profiles so callers fall back to lcms2.
std::optional<IccMatrixShaper> ExtractIccMatrixShaper(const std::uint8_t* data, std::size_t size,
                                                      std::size_t lutSize) noexcept;

// Phase 4: human readable profile name from the 'desc' tag — ICC v2
// textDescriptionType (ASCII) or v4 multiLocalizedUnicodeType (UTF-16BE, the
// English record preferred) — as UTF-8, trimmed, control characters removed,
// at most 128 bytes. Empty when absent or malformed.
std::string IccProfileDescription(const std::uint8_t* data, std::size_t size);

}  // namespace yaiv::core
