// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/pixel_convert.h"

#include "hdr_peak_histogram.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>
#if defined(_M_X64)
#include <immintrin.h>
#include <intrin.h>
#endif

namespace yaiv::core {

namespace {

// Linear (display light, scRGB units before the gamut matrix) of every 16-bit
// code value. HLG returns scene-linear here; the OOTF needs all three channels.
std::vector<float> BuildDecodeLut(TransferFunction transfer) {
    std::vector<float> lut(65536);
    for (std::size_t i = 0; i < lut.size(); ++i) {
        const float e = static_cast<float>(i) / 65535.0f;
        switch (transfer) {
            case TransferFunction::Pq: lut[i] = PqToNits(e) / kScRgbWhiteNits; break;
            case TransferFunction::Hlg: lut[i] = HlgInverseOetf(e); break;
            case TransferFunction::Linear: lut[i] = e; break;
            default: lut[i] = SrgbToLinear(e); break;
        }
    }
    return lut;
}

void StoreHalf4(std::byte* dst, float r, float g, float b, float a) noexcept {
    const std::uint16_t h[4] = {FloatToHalf(r), FloatToHalf(g), FloatToHalf(b), FloatToHalf(a)};
    std::memcpy(dst, h, sizeof(h));
}

std::array<float, 4> LoadHalf4(const std::byte* src) noexcept {
    std::uint16_t h[4];
    std::memcpy(h, src, sizeof(h));
    return {HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2]), HalfToFloat(h[3])};
}

}  // namespace

bool ConvertRgba16ToScRgb(const std::uint16_t* src, std::size_t srcStrideBytes, TransferFunction transfer,
                          ColorPrimaries primaries, FrameBuffer& dst) noexcept {
    if (src == nullptr || !dst.Valid() || dst.Format() != PixelFormat::Rgba16FloatPremultiplied ||
        srcStrideBytes < static_cast<std::size_t>(dst.Width()) * 8u) {
        return false;
    }
    std::vector<float> lut;
    try {
        lut = BuildDecodeLut(transfer);
    } catch (...) {
        return false;
    }
    const Matrix3& toBt709 = PrimariesToBt709(primaries);
    const auto* srcBytes = reinterpret_cast<const std::byte*>(src);
    for (std::uint32_t y = 0; y < dst.Height(); ++y) {
        const std::byte* row = srcBytes + static_cast<std::size_t>(y) * srcStrideBytes;
        std::byte* out = dst.Row(y);
        for (std::uint32_t x = 0; x < dst.Width(); ++x) {
            std::uint16_t px[4];
            std::memcpy(px, row + static_cast<std::size_t>(x) * 8u, sizeof(px));
            std::array<float, 3> c = {lut[px[0]], lut[px[1]], lut[px[2]]};
            if (transfer == TransferFunction::Hlg) {
                // OOTF in the source (BT.2020) gamut -> nits -> scRGB units.
                c = HlgOotf(c);
                for (float& v : c) {
                    v /= kScRgbWhiteNits;
                }
            }
            c = Apply(toBt709, c);
            const float a = static_cast<float>(px[3]) / 65535.0f;
            StoreHalf4(out + static_cast<std::size_t>(x) * 8u, c[0] * a, c[1] * a, c[2] * a, a);
        }
    }
    return true;
}

float MeasureContentPeakNits(const FrameBuffer& frame, std::uint32_t sampleLimit) noexcept {
    if (!frame.Valid() || frame.Format() != PixelFormat::Rgba16FloatPremultiplied) {
        return 0.0f;
    }
    HdrPeakHistogram histogram;

    // Sample at most ~4 M pixels (uniform stride) to bound the cost.
    const std::uint64_t pixels = static_cast<std::uint64_t>(frame.Width()) * frame.Height();
    const auto step = sampleLimit == 0 ? std::max<std::uint64_t>(1, pixels / (4u << 20))
                                      : ((pixels + sampleLimit - 1) / sampleLimit) | 1u;
    std::uint64_t index = 0;
    for (std::uint32_t y = 0; y < frame.Height(); ++y) {
        const std::byte* row = frame.Row(y);
        const auto end = static_cast<std::uint64_t>(y + 1) * frame.Width();
        for (; index < end; index += step) {
            const auto x = index - (end - frame.Width());
            const std::array<float, 4> p = LoadHalf4(row + static_cast<std::size_t>(x) * 8u);
            if (!(p[3] > 0.0f)) {
                continue;
            }
            const float m = std::max({p[0], p[1], p[2]}) / p[3];
            histogram.Add(HdrPeakHistogram::Bin(m));
        }
    }
    return histogram.PeakNits();
}

namespace {
constexpr int kLutSize = 4096;
const auto& SrgbEncodeTable() {
    static const auto table = [] {
        std::array<int, kLutSize + 1> encode{};
        for (int i = 0; i <= kLutSize; ++i) {
            const float e = LinearToSrgb(static_cast<float>(i) / kLutSize);
            encode[static_cast<std::size_t>(i)] = static_cast<int>(std::lround(std::clamp(e, 0.0f, 1.0f) * 255.0f));
        }
        return encode;
    }();
    return table;
}
} // namespace

#if defined(_M_X64)
namespace {
bool HasExportSimd() noexcept {
    static const bool supported = [] {
        int cpu[4]{};
        __cpuid(cpu, 0);
        if (cpu[0] < 7) return false;
        __cpuid(cpu, 1);
        constexpr int features = (1 << 27) | (1 << 28) | (1 << 29);
        if ((cpu[2] & features) != features || (_xgetbv(0) & 6) != 6) return false;
        __cpuidex(cpu, 7, 0);
        return (cpu[1] & (1 << 5)) != 0;
    }();
    return supported;
}

// Eight independent copies of the default HDR -> SDR curve. Stop at the
// first nonopaque block so all alpha handling stays on the scalar path.
std::size_t MapOpaque(const FrameBuffer& src, FrameBuffer& out, float white, const int* table, std::size_t n) {
    const auto zero = _mm256_setzero_ps();
    const auto one = _mm256_set1_ps(1.0f);
    const auto knee = _mm256_set1_ps(kToneMapKnee);
    const auto headroom = _mm256_set1_ps(1 - kToneMapKnee);
    const auto scale = _mm256_set1_ps(kScRgbWhiteNits / kHdrReferenceWhiteNits);
    const float wt = (white - kToneMapKnee) / (1 - kToneMapKnee);
    const auto curve = [&](const __m256 x) {
        if (white <= 1) return _mm256_min_ps(x, one);
        const auto t = _mm256_div_ps(_mm256_sub_ps(x, knee), headroom);
        const auto weighted = _mm256_add_ps(one, _mm256_div_ps(t, _mm256_set1_ps(wt * wt)));
        const auto y = _mm256_div_ps(_mm256_mul_ps(t, weighted), _mm256_add_ps(one, t));
        const auto high = _mm256_min_ps(one, _mm256_add_ps(knee, _mm256_mul_ps(headroom, y)));
        return _mm256_blendv_ps(x, high, _mm256_cmp_ps(x, knee, _CMP_GT_OQ));
    };
    const auto mask = _mm256_set1_epi32(65535);
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const auto* input = reinterpret_cast<const __m256i*>(src.Data() + 8 * i);
        auto* output = reinterpret_cast<__m256i*>(out.Data() + 4 * i);
        const auto a = _mm256_loadu_si256(input);
        const auto b = _mm256_loadu_si256(input + 1);
        if (i) {
            auto delta = _mm256_or_si256(_mm256_xor_si256(a, _mm256_loadu_si256(input - 2)),
                                         _mm256_xor_si256(b, _mm256_loadu_si256(input - 1)));
            if (_mm256_testz_si256(delta, delta)) {
                _mm256_storeu_si256(output, _mm256_loadu_si256(output - 1));
                continue;
            }
        }
        const auto rg = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(
            _mm256_castsi256_ps(a), _mm256_castsi256_ps(b), _MM_SHUFFLE(2,0,2,0))), 0xd8);
        const auto ba = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(
            _mm256_castsi256_ps(a), _mm256_castsi256_ps(b), _MM_SHUFFLE(3,1,3,1))), 0xd8);
        const auto alpha = _mm256_xor_si256(_mm256_srli_epi32(ba, 16), _mm256_set1_epi32(0x3c00));
        if (!_mm256_testz_si256(alpha, alpha)) break;
        const auto channel = [&](const __m256i v) {
            const auto half = _mm_packus_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
            return _mm256_max_ps(_mm256_mul_ps(_mm256_cvtph_ps(half), scale), zero);
        };
        const auto red = channel(_mm256_and_si256(rg, mask));
        const auto green = channel(_mm256_srli_epi32(rg, 16));
        const auto blue = channel(_mm256_and_si256(ba, mask));
        const auto lum = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(red, _mm256_set1_ps(.2126f)),
                                                      _mm256_mul_ps(green, _mm256_set1_ps(.7152f))),
                                       _mm256_mul_ps(blue, _mm256_set1_ps(.0722f)));
        const auto ratio = _mm256_div_ps(curve(lum), _mm256_blendv_ps(lum, one, _mm256_cmp_ps(lum, zero, _CMP_EQ_OQ)));
        const auto encode = [&](const __m256 v) {
            const auto byLum = _mm256_mul_ps(v, ratio);
            const auto per = curve(v);
            const auto mixed = _mm256_add_ps(byLum, _mm256_mul_ps(_mm256_sub_ps(per, byLum), per));
            const auto step = _mm256_mul_ps(_mm256_min_ps(_mm256_max_ps(mixed, zero), one), _mm256_set1_ps(4096));
            const auto base = _mm256_cvttps_epi32(step);
            const auto fraction = _mm256_sub_ps(step, _mm256_cvtepi32_ps(base));
            const auto up = _mm256_cmp_ps(fraction, _mm256_set1_ps(.5f), _CMP_GE_OQ);
            return _mm256_i32gather_epi32(table, _mm256_sub_epi32(base, _mm256_castps_si256(up)), 4);
        };
        const auto lo = _mm256_or_si256(encode(blue), _mm256_slli_epi32(encode(green), 8));
        const auto hi = _mm256_or_si256(_mm256_slli_epi32(encode(red), 16), _mm256_set1_epi32(-16777216));
        _mm256_storeu_si256(output, _mm256_or_si256(lo, hi));
    }
    return i;
}
} // namespace

bool ConvertOpaqueHdrPrefix(const FrameBuffer& src, FrameBuffer& dst, std::size_t pixels, float peakNits) {
    if (!HasExportSimd() || !src.Valid() || !dst.Valid() || pixels % 8 ||
        src.Format() != PixelFormat::Rgba16FloatPremultiplied || dst.Format() != PixelFormat::Bgra8Premultiplied ||
        pixels > src.SizeBytes() / 8 || pixels > dst.SizeBytes() / 4 || !(peakNits > 0)) return false;
    const float white = std::max(peakNits / kHdrReferenceWhiteNits, 1.0f);
    return MapOpaque(src, dst, white, SrgbEncodeTable().data(), pixels) == pixels;
}
#endif

template<bool ReuseColors>
static FrameBuffer ConvertHalfFrame(const FrameBuffer& src, const ToBgra8Options& options, FrameBuffer out) {
    if (!src.Valid() || src.Format() != PixelFormat::Rgba16FloatPremultiplied) {
        return {};
    }
    if (out.Width() != src.Width() || out.Height() != src.Height() ||
        out.Format() != PixelFormat::Bgra8Premultiplied || !out.Valid()) {
        out = FrameBuffer::Allocate(src.Width(), src.Height(), PixelFormat::Bgra8Premultiplied);
    }
    if (!out.Valid()) {
        return {};
    }
    // Linear [0,1] -> 8-bit sRGB through a 4096 entry table.
    const auto& encode = SrgbEncodeTable();
    const float peakNits = options.contentPeakNits > 0.0f ? options.contentPeakNits : kHlgNominalPeakNits;
    const float contentScale = options.hdrContent ? kScRgbWhiteNits / kHdrReferenceWhiteNits : 1.0f;
    const float white = std::max(peakNits / kHdrReferenceWhiteNits, 1.0f);
    std::size_t start = 0;
#if defined(_M_X64)
    if constexpr (ReuseColors) {
        if (options.hdrContent && options.op == ToneMapOperator::ReinhardJodie && HasExportSimd())
            start = MapOpaque(src, out, white, encode.data(), src.SizeBytes() / 8);
    }
#endif

    // Exact, per-frame memoization for GIF export. Compare all four halfs,
    // including alpha. Collisions simply fall back to the original calculation.
    struct Entry { std::uint64_t pixel; std::uint32_t bgra; };
    std::array<Entry, ReuseColors ? 1024 : 0> colors{};
    for (auto y = static_cast<std::uint32_t>(start / src.Width()); y < src.Height(); ++y) {
        const std::byte* row = src.Row(y);
        auto* dst = reinterpret_cast<std::uint8_t*>(out.Row(y));
        const auto begin = static_cast<std::uint32_t>(start % src.Width());
        start = 0;
        for (auto x = begin; x < src.Width(); ++x) {
            const auto* sample = row + static_cast<std::size_t>(x) * 8u;
            std::uint8_t* d = dst + static_cast<std::size_t>(x) * 4u;
            Entry* entry = nullptr;
            if constexpr (ReuseColors) {
                std::uint64_t value;
                std::memcpy(&value, sample, sizeof(value));
                entry = &colors[(value * 0x9e3779b97f4a7c15ull) >> 54];
                if (entry->pixel == value) {
                    std::memcpy(d, &entry->bgra, 4);
                    continue;
                }
                entry->pixel = value;
                entry->bgra = 0;
            }
            const std::array<float, 4> p = LoadHalf4(sample);
            const float a = std::clamp(p[3], 0.0f, 1.0f);
            if (!(a > 0.0f)) {
                d[0] = d[1] = d[2] = d[3] = 0;
                continue;
            }
            std::array<float, 3> c = {p[0] / a * contentScale, p[1] / a * contentScale, p[2] / a * contentScale};
            if (options.hdrContent) {
                c = ToneMap(c, white, options.op);
            }
            const auto quantize = [&](float v) {
                const int i = static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * kLutSize));
                // Premultiply in the encoded domain (XAML / D2D convention).
                return static_cast<std::uint8_t>(std::lround(static_cast<float>(encode[static_cast<std::size_t>(i)]) * a));
            };
            d[0] = quantize(c[2]);
            d[1] = quantize(c[1]);
            d[2] = quantize(c[0]);
            d[3] = static_cast<std::uint8_t>(std::lround(a * 255.0f));
            if constexpr (ReuseColors) std::memcpy(&entry->bgra, d, 4);
        }
    }
    return out;
}

FrameBuffer ConvertToBgra8(const FrameBuffer& src, const ToBgra8Options& options) {
    return ConvertToBgra8(src, options, {});
}

FrameBuffer ConvertToBgra8(const FrameBuffer& src, const ToBgra8Options& options, FrameBuffer destination) {
    return options.reuseColors ? ConvertHalfFrame<true>(src, options, std::move(destination))
                               : ConvertHalfFrame<false>(src, options, std::move(destination));
}

}  // namespace yaiv::core
