// SPDX-License-Identifier: GPL-3.0-or-later
// Colour transfer functions, gamut conversion, half floats and HDR tone mapping.
//
// Conventions
//   - "linear" values are scene/display-linear RGB with BT.709 primaries.
//   - scRGB: linear BT.709, 1.0 == 80 nits (Windows FP16 swap chain convention),
//     values may exceed 1.0 (HDR) or go negative (wide gamut).
//   - "relative" values (tone mapping): 1.0 == reference (SDR / diffuse) white.
//   - PQ / HLG follow ITU-R BT.2100; reference white is 203 nits (BT.2408).
//
// The HLSL pixel shader of the D3D11 renderer (Yaiv.Native/src/render) is a
// transcription of ShadeLinear()/ToneMap*() below; the unit tests run the CPU
// reference so the GPU path has a verified specification.
#pragma once

#include <array>
#include <cstdint>

namespace yaiv::core {

// ---- constants -------------------------------------------------------------

inline constexpr float kScRgbWhiteNits = 80.0f;        // scRGB 1.0
inline constexpr float kHdrReferenceWhiteNits = 203.0f;  // BT.2408 diffuse white
inline constexpr float kPqPeakNits = 10000.0f;
inline constexpr float kHlgNominalPeakNits = 1000.0f;  // BT.2100 reference display

// ---- transfer characteristics ---------------------------------------------

enum class TransferFunction : std::uint8_t {
    Unknown = 0,
    Srgb = 1,    // IEC 61966-2-1 (also used for BT.709 / gamma 2.2 sources)
    Linear = 2,
    Pq = 3,      // SMPTE ST 2084
    Hlg = 4,     // ARIB STD-B67 / BT.2100 HLG
};

enum class ColorPrimaries : std::uint8_t {
    Unknown = 0,
    Bt709 = 1,      // == sRGB
    Bt2020 = 2,
    DisplayP3 = 3,  // SMPTE EG 432-1 (P3-D65)
};

// sRGB EOTF / inverse EOTF. Sign preserving, so extended (scRGB) values work.
float SrgbToLinear(float encoded) noexcept;
float LinearToSrgb(float linear) noexcept;

// PQ: encoded [0,1] <-> absolute luminance in nits [0, 10000].
float PqToNits(float encoded) noexcept;
float NitsToPq(float nits) noexcept;

// HLG OETF and its inverse: scene-linear [0,1] <-> encoded [0,1].
float HlgOetf(float sceneLinear) noexcept;
float HlgInverseOetf(float encoded) noexcept;
// HLG reference OOTF (BT.2100, black level 0): scene-linear BT.2020 RGB ->
// display light in nits for a display of `peakNits` (gamma 1.2 at 1000 nits).
std::array<float, 3> HlgOotf(const std::array<float, 3>& sceneLinear, float peakNits = kHlgNominalPeakNits) noexcept;

// ---- gamut -------------------------------------------------------------------

using Matrix3 = std::array<float, 9>;  // row-major

// Linear RGB of `from` primaries -> linear BT.709 (identity for BT.709 / Unknown).
const Matrix3& PrimariesToBt709(ColorPrimaries from) noexcept;
std::array<float, 3> Apply(const Matrix3& m, const std::array<float, 3>& rgb) noexcept;

// BT.709 relative luminance of linear RGB.
float LuminanceBt709(float r, float g, float b) noexcept;

// ---- half floats ---------------------------------------------------------------

// IEEE 754 binary16 <-> binary32 (round to nearest even, inf/NaN preserved,
// overflow -> inf, subnormals handled).
std::uint16_t FloatToHalf(float value) noexcept;
float HalfToFloat(std::uint16_t half) noexcept;

// ---- tone mapping ----------------------------------------------------------------

enum class ToneMapOperator : std::uint8_t {
    // Identity below the knee, C1-continuous Reinhard shoulder above it that
    // reaches exactly 1.0 at the content peak; luminance / per-channel blend
    // (Jodie) keeps saturation in mid tones and rolls extreme highlights to white.
    ReinhardJodie = 0,
    // ACES filmic fit (Narkowicz 2015, 0.6 exposure): 1.0 -> ~0.67 linear (~0.84 sRGB).
    AcesFitted = 1,
};

// Knee (fraction of the output range kept linear) used by ShoulderCurve.
inline constexpr float kToneMapKnee = 0.75f;

// Scalar shoulder: x <= knee -> x; above it compresses [knee, white] into
// [knee, 1] with slope 1 at the knee. white <= 1 behaves as a hard clamp.
float ShoulderCurve(float x, float white, float knee = kToneMapKnee) noexcept;

// Tone maps relative linear RGB (1.0 == reference white, `white` == content peak,
// both relative) into display-referred [0,1] linear RGB.
std::array<float, 3> ToneMap(const std::array<float, 3>& relativeRgb, float white,
                             ToneMapOperator op = ToneMapOperator::ReinhardJodie) noexcept;

// HDR display mapping: relative RGB -> relative RGB whose peak stays within
// `displayPeak` (relative to reference white). Content already inside the
// display range passes through unchanged.
std::array<float, 3> DisplayMap(const std::array<float, 3>& relativeRgb, float contentPeak,
                                float displayPeak) noexcept;

}  // namespace yaiv::core
