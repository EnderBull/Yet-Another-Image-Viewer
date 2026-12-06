// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/color_transfer.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace yaiv::core {

namespace {

// SMPTE ST 2084 constants.
constexpr float kPqM1 = 2610.0f / 16384.0f;
constexpr float kPqM2 = 2523.0f / 4096.0f * 128.0f;
constexpr float kPqC1 = 3424.0f / 4096.0f;
constexpr float kPqC2 = 2413.0f / 4096.0f * 32.0f;
constexpr float kPqC3 = 2392.0f / 4096.0f * 32.0f;

// BT.2100 HLG constants.
constexpr float kHlgA = 0.17883277f;
constexpr float kHlgB = 0.28466892f;  // 1 - 4a
constexpr float kHlgC = 0.55991073f;  // 0.5 - a * ln(4a)

constexpr Matrix3 kIdentity = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};

// Linear BT.2020 -> linear BT.709 (both D65).
constexpr Matrix3 kBt2020ToBt709 = {
    1.6604910f,  -0.5876411f, -0.0728499f,  //
    -0.1245505f, 1.1328999f,  -0.0083494f,  //
    -0.0181508f, -0.1005789f, 1.1187297f,
};

// Linear Display P3 (D65) -> linear BT.709.
constexpr Matrix3 kP3ToBt709 = {
    1.2249401f,  -0.2249404f, 0.0f,  //
    -0.0420569f, 1.0420571f,  0.0f,  //
    -0.0196376f, -0.0786361f, 1.0982735f,
};

float Clamp01(float v) noexcept {
    return std::clamp(v, 0.0f, 1.0f);
}

}  // namespace

// ---- sRGB ---------------------------------------------------------------------

float SrgbToLinear(float encoded) noexcept {
    const float a = std::fabs(encoded);
    const float l = a <= 0.04045f ? a / 12.92f : std::pow((a + 0.055f) / 1.055f, 2.4f);
    return std::copysign(l, encoded);
}

float LinearToSrgb(float linear) noexcept {
    const float a = std::fabs(linear);
    const float e = a <= 0.0031308f ? a * 12.92f : 1.055f * std::pow(a, 1.0f / 2.4f) - 0.055f;
    return std::copysign(e, linear);
}

// ---- PQ -------------------------------------------------------------------------

float PqToNits(float encoded) noexcept {
    const float e = Clamp01(encoded);
    const float p = std::pow(e, 1.0f / kPqM2);
    const float num = std::max(p - kPqC1, 0.0f);
    const float den = kPqC2 - kPqC3 * p;
    if (den <= 0.0f) {
        return kPqPeakNits;
    }
    return kPqPeakNits * std::pow(num / den, 1.0f / kPqM1);
}

float NitsToPq(float nits) noexcept {
    const float y = std::clamp(nits / kPqPeakNits, 0.0f, 1.0f);
    const float ym = std::pow(y, kPqM1);
    return std::pow((kPqC1 + kPqC2 * ym) / (1.0f + kPqC3 * ym), kPqM2);
}

// ---- HLG ------------------------------------------------------------------------

float HlgOetf(float sceneLinear) noexcept {
    const float e = std::max(sceneLinear, 0.0f);
    if (e <= 1.0f / 12.0f) {
        return std::sqrt(3.0f * e);
    }
    return kHlgA * std::log(12.0f * e - kHlgB) + kHlgC;
}

float HlgInverseOetf(float encoded) noexcept {
    const float e = Clamp01(encoded);
    if (e <= 0.5f) {
        return e * e / 3.0f;
    }
    return (std::exp((e - kHlgC) / kHlgA) + kHlgB) / 12.0f;
}

std::array<float, 3> HlgOotf(const std::array<float, 3>& s, float peakNits) noexcept {
    const float peak = peakNits > 0.0f ? peakNits : kHlgNominalPeakNits;
    const float gamma = 1.2f + 0.42f * std::log10(peak / 1000.0f);
    // BT.2020 luminance of the scene-linear signal.
    const float ys = std::max(0.2627f * s[0] + 0.6780f * s[1] + 0.0593f * s[2], 0.0f);
    const float gain = ys > 0.0f ? peak * std::pow(ys, gamma - 1.0f) : 0.0f;
    return {gain * s[0], gain * s[1], gain * s[2]};
}

// ---- gamut ------------------------------------------------------------------------

const Matrix3& PrimariesToBt709(ColorPrimaries from) noexcept {
    switch (from) {
        case ColorPrimaries::Bt2020: return kBt2020ToBt709;
        case ColorPrimaries::DisplayP3: return kP3ToBt709;
        default: return kIdentity;
    }
}

std::array<float, 3> Apply(const Matrix3& m, const std::array<float, 3>& c) noexcept {
    return {m[0] * c[0] + m[1] * c[1] + m[2] * c[2], m[3] * c[0] + m[4] * c[1] + m[5] * c[2],
            m[6] * c[0] + m[7] * c[1] + m[8] * c[2]};
}

float LuminanceBt709(float r, float g, float b) noexcept {
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

// ---- half floats ---------------------------------------------------------------------

std::uint16_t FloatToHalf(float value) noexcept {
    const std::uint32_t f = std::bit_cast<std::uint32_t>(value);
    const auto sign = static_cast<std::uint16_t>((f >> 16) & 0x8000u);
    const std::uint32_t absBits = f & 0x7FFFFFFFu;

    if (absBits >= 0x7F800000u) {  // inf or NaN
        const bool nan = absBits > 0x7F800000u;
        return static_cast<std::uint16_t>(sign | 0x7C00u | (nan ? 0x0200u : 0u));
    }
    if (absBits >= 0x477FF000u) {  // rounds to >= 65520 -> overflow to inf
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }
    if (absBits < 0x38800000u) {  // below the smallest normal half (2^-14): subnormal or zero
        if (absBits < 0x33000000u) {  // < 2^-25 rounds to zero
            return sign;
        }
        // value = mantissa24 * 2^(exponent - 150); a half subnormal is q * 2^-24,
        // so q = mantissa24 >> (126 - exponent), rounded to nearest even.
        const std::uint32_t exponent = absBits >> 23;                      // 102..112 here
        const std::uint32_t mantissa = (absBits & 0x7FFFFFu) | 0x800000u;  // implicit 1
        const std::uint32_t drop = 126u - exponent;                        // 14..24
        const std::uint32_t q = mantissa >> drop;
        const std::uint32_t rem = mantissa & ((1u << drop) - 1u);
        const std::uint32_t half = 1u << (drop - 1u);
        std::uint32_t rounded = q;
        if (rem > half || (rem == half && (q & 1u) != 0u)) {
            ++rounded;
        }
        return static_cast<std::uint16_t>(sign | rounded);
    }
    // Normal range: rebias exponent (127 -> 15) and round the mantissa to 10 bits.
    std::uint32_t bits = absBits - 0x38000000u;  // (127 - 15) << 23
    const std::uint32_t rem = bits & 0x1FFFu;
    bits >>= 13;
    if (rem > 0x1000u || (rem == 0x1000u && (bits & 1u) != 0u)) {
        ++bits;  // may carry into the exponent, which is still correct
    }
    return static_cast<std::uint16_t>(sign | bits);
}

float HalfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exponent = (h >> 10) & 0x1Fu;
    std::uint32_t mantissa = h & 0x3FFu;
    std::uint32_t bits = 0;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {  // subnormal: normalise
            std::uint32_t e = 113;  // 127 - 15 + 1
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                --e;
            }
            mantissa &= 0x3FFu;
            bits = sign | (e << 23) | (mantissa << 13);
        }
    } else if (exponent == 0x1F) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    return std::bit_cast<float>(bits);
}

// ---- tone mapping ------------------------------------------------------------------------

float ShoulderCurve(float x, float white, float knee) noexcept {
    if (!(x > knee)) {  // also handles NaN
        return x > 0.0f ? x : 0.0f;
    }
    if (white <= 1.0f) {
        return std::min(x, 1.0f);
    }
    const float r = 1.0f - knee;  // output headroom above the knee
    const float t = (x - knee) / r;
    const float wt = (white - knee) / r;
    const float curve = t * (1.0f + t / (wt * wt)) / (1.0f + t);
    return std::min(knee + r * curve, 1.0f);
}

std::array<float, 3> ToneMap(const std::array<float, 3>& c, float white, ToneMapOperator op) noexcept {
    const std::array<float, 3> in = {std::max(c[0], 0.0f), std::max(c[1], 0.0f), std::max(c[2], 0.0f)};
    if (op == ToneMapOperator::AcesFitted) {
        std::array<float, 3> out{};
        for (int i = 0; i < 3; ++i) {
            const float x = in[static_cast<std::size_t>(i)] * 0.6f;
            out[static_cast<std::size_t>(i)] = Clamp01((x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f));
        }
        return out;
    }
    const float w = std::max(white, 1.0f);
    const float lum = LuminanceBt709(in[0], in[1], in[2]);
    const float lumOut = ShoulderCurve(lum, w);
    const float lumScale = lum > 0.0f ? lumOut / lum : 0.0f;
    std::array<float, 3> out{};
    for (std::size_t i = 0; i < 3; ++i) {
        const float byLum = in[i] * lumScale;
        const float perChannel = ShoulderCurve(in[i], w);
        // Jodie blend: bright channels lean towards the per-channel curve
        // (natural desaturation to white), mid tones keep the luminance ratio.
        out[i] = Clamp01(byLum + (perChannel - byLum) * perChannel);
    }
    return out;
}

std::array<float, 3> DisplayMap(const std::array<float, 3>& c, float contentPeak, float displayPeak) noexcept {
    std::array<float, 3> in = {std::max(c[0], 0.0f), std::max(c[1], 0.0f), std::max(c[2], 0.0f)};
    if (!(displayPeak > 0.0f) || contentPeak <= displayPeak) {
        return in;
    }
    const float maxRgb = std::max({in[0], in[1], in[2]});
    if (maxRgb <= 0.0f) {
        return in;
    }
    const float x = maxRgb / displayPeak;
    const float mapped = ShoulderCurve(x, contentPeak / displayPeak);
    const float scale = mapped / x;
    return {in[0] * scale, in[1] * scale, in[2] * scale};
}

}  // namespace yaiv::core
