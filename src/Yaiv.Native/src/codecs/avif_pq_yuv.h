// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if defined(_M_X64)
#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <system_error>
#include <thread>

namespace yaiv::native::codecs {

inline bool HasAvx2() noexcept {
    static const bool supported = [] {
        int info[4]{};
        __cpuid(info, 0);
        if (info[0] < 7) {
            return false;
        }
        __cpuid(info, 1);
        constexpr int required = (1 << 27) | (1 << 28);
        if ((info[2] & required) != required || (_xgetbv(0) & 6) != 6) {
            return false;
        }
        __cpuidex(info, 7, 0);
        return (info[1] & (1 << 5)) != 0;
    }();
    return supported;
}

// Centered 4:2:0 samples use the same bilinear weights as the libavif
// fallback. Convert directly to 16-bit nonlinear R'G'B' for the HDR packer.
class Pq420Rgb {
public:
    explicit Pq420Rgb(const avifImage& image) noexcept
        : image_(image), shift_(image.depth - 8), max_((1u << image.depth) - 1),
          limited_(image.yuvRange == AVIF_RANGE_LIMITED),
          yBias_(limited_ ? float(16u << shift_) : 0.0f), uvBias_(float(128u << shift_)),
          yRange_(limited_ ? float(219u << shift_) : float(max_)),
          uvRange_(limited_ ? float(224u << shift_) : float(max_)) {}

    void Convert(avifRGBImage& rgb, unsigned threads) const {
        const auto band = [&](unsigned worker) {
            const auto first = image_.height * worker / threads;
            const auto stop = image_.height * (worker + 1) / threads;
            for (auto y = first; y < stop; ++y) {
                Row(y, reinterpret_cast<std::uint16_t*>(rgb.pixels + static_cast<std::size_t>(y) * rgb.rowBytes));
            }
        };
        std::array<std::jthread, 5> workers;
        unsigned worker = 1;
        try {
            for (; worker < threads; ++worker) {
                workers[worker - 1] = std::jthread(band, worker);
            }
        } catch (const std::system_error&) {
            // Complete any remaining bands locally if thread creation failed.
        }
        band(0);
        for (; worker < threads; ++worker) {
            band(worker);
        }
    }

    void ConvertRow(std::uint32_t y, std::uint16_t* output) const noexcept {
        Row(y, output);
    }

private:
    static constexpr float kRed = .2627f;
    static constexpr float kBlue = .0593f;
    static constexpr float kGreen = 1.0f - kRed - kBlue;
    static constexpr float kRedScale = 2.0f * (1.0f - kRed);
    static constexpr float kBlueScale = 2.0f * (1.0f - kBlue);
    static constexpr float kRedInGreen = kRed * (1.0f - kRed);
    static constexpr float kBlueInGreen = kBlue * (1.0f - kBlue);

    const std::uint16_t* Plane(unsigned channel, std::uint32_t row) const noexcept {
        return reinterpret_cast<const std::uint16_t*>(
            image_.yuvPlanes[channel] + static_cast<std::size_t>(row) * image_.yuvRowBytes[channel]);
    }

    __m256 Load(const std::uint16_t* src, float bias, float range) const noexcept {
        const auto codes = _mm_min_epu16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src)),
                                         _mm_set1_epi16(static_cast<short>(max_)));
        return _mm256_div_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(_mm256_cvtepu16_epi32(codes)), _mm256_set1_ps(bias)),
                            _mm256_set1_ps(range));
    }

    __m256 Chroma(const std::uint16_t* row, const std::uint16_t* adjacent) const noexcept {
        const auto closest = _mm256_setr_epi32(1, 1, 2, 2, 3, 3, 4, 4);
        const auto neighbor = _mm256_setr_epi32(0, 2, 1, 3, 2, 4, 3, 5);
        const auto current = Load(row, uvBias_, uvRange_);
        const auto other = Load(adjacent, uvBias_, uvRange_);
        auto values = _mm256_mul_ps(_mm256_permutevar8x32_ps(current, closest), _mm256_set1_ps(9.0f / 16));
        values = _mm256_add_ps(values, _mm256_mul_ps(_mm256_permutevar8x32_ps(current, neighbor),
                                                  _mm256_set1_ps(3.0f / 16)));
        values = _mm256_add_ps(values, _mm256_mul_ps(_mm256_permutevar8x32_ps(other, closest),
                                                  _mm256_set1_ps(3.0f / 16)));
        return _mm256_add_ps(values, _mm256_mul_ps(_mm256_permutevar8x32_ps(other, neighbor),
                                                  _mm256_set1_ps(1.0f / 16)));
    }

    static __m128i ToU16(__m256 linear) noexcept {
        const auto clipped = _mm256_min_ps(_mm256_max_ps(linear, _mm256_setzero_ps()), _mm256_set1_ps(1.0f));
        const auto code = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(clipped, _mm256_set1_ps(65535.0f)),
                                                         _mm256_set1_ps(0.5f)));
        return _mm_packus_epi32(_mm256_castsi256_si128(code), _mm256_extracti128_si256(code, 1));
    }

    void Row(std::uint32_t y, std::uint16_t* out) const noexcept {
        const auto chromaRows = (image_.height + 1) / 2;
        const auto chromaCols = (image_.width + 1) / 2;
        const auto cy = y / 2;
        const auto ny = y % 2 ? std::min(cy + 1, chromaRows - 1) : cy - (cy != 0);
        const auto* luma = Plane(0, y);
        const auto* u = Plane(1, cy);
        const auto* v = Plane(2, cy);
        const auto* uNext = Plane(1, ny);
        const auto* vNext = Plane(2, ny);
        const auto scalar = [&](std::uint32_t x) {
            const auto k = x / 2;
            const auto n = x % 2 ? std::min(k + 1, chromaCols - 1) : k - (k != 0);
            const auto uv = [&](std::uint16_t code) { return (std::min<unsigned>(code, max_) - uvBias_) / uvRange_; };
            const auto filtered = [&](const std::uint16_t* a, const std::uint16_t* b) {
                return uv(a[k]) * (9.0f / 16) + uv(a[n]) * (3.0f / 16) +
                       uv(b[k]) * (3.0f / 16) + uv(b[n]) * (1.0f / 16);
            };
            const auto l = (std::min<unsigned>(luma[x], max_) - yBias_) / yRange_;
            const auto cb = filtered(u, uNext);
            const auto cr = filtered(v, vNext);
            const auto toCode = [](float c) {
                return static_cast<std::uint16_t>(0.5f + 65535.0f * std::clamp(c, 0.0f, 1.0f));
            };
            out[x * 4] = toCode(l + kRedScale * cr);
            out[x * 4 + 1] = toCode(l - (2.0f * (kRedInGreen * cr + kBlueInGreen * cb)) / kGreen);
            out[x * 4 + 2] = toCode(l + kBlueScale * cb);
            out[x * 4 + 3] = 65535;
        };

        scalar(0);
        scalar(1);
        const auto alpha = _mm_set1_epi16(-1);
        std::uint32_t x = 2;
        for (; x / 2 + 6 < chromaCols; x += 8) {
            const auto k = x / 2 - 1;
            const auto l = Load(luma + x, yBias_, yRange_);
            const auto cb = Chroma(u + k, uNext + k);
            const auto cr = Chroma(v + k, vNext + k);
            const auto red = ToU16(_mm256_add_ps(l, _mm256_mul_ps(cr, _mm256_set1_ps(kRedScale))));
            const auto blue = ToU16(_mm256_add_ps(l, _mm256_mul_ps(cb, _mm256_set1_ps(kBlueScale))));
            const auto inGreen = _mm256_add_ps(_mm256_mul_ps(cr, _mm256_set1_ps(kRedInGreen)),
                                              _mm256_mul_ps(cb, _mm256_set1_ps(kBlueInGreen)));
            const auto green = ToU16(_mm256_sub_ps(l, _mm256_div_ps(_mm256_add_ps(inGreen, inGreen), _mm256_set1_ps(kGreen))));
            const auto rg0 = _mm_unpacklo_epi16(red, green);
            const auto rg1 = _mm_unpackhi_epi16(red, green);
            const auto ba0 = _mm_unpacklo_epi16(blue, alpha);
            const auto ba1 = _mm_unpackhi_epi16(blue, alpha);
            auto* dest = reinterpret_cast<__m128i*>(out + x * 4);
            _mm_storeu_si128(dest, _mm_unpacklo_epi32(rg0, ba0));
            _mm_storeu_si128(dest + 1, _mm_unpackhi_epi32(rg0, ba0));
            _mm_storeu_si128(dest + 2, _mm_unpacklo_epi32(rg1, ba1));
            _mm_storeu_si128(dest + 3, _mm_unpackhi_epi32(rg1, ba1));
        }
        for (; x < image_.width; ++x) {
            scalar(x);
        }
    }

    const avifImage& image_;
    const unsigned shift_;
    const unsigned max_;
    const bool limited_;
    const float yBias_;
    const float uvBias_;
    const float yRange_;
    const float uvRange_;
};

inline bool CanConvertPq420Rgb(const avifImage& image) noexcept {
    return image.yuvFormat == AVIF_PIXEL_FORMAT_YUV420 && image.yuvPlanes[0] && image.yuvPlanes[1] &&
           image.yuvPlanes[2] && !image.alphaPlane && (image.depth == 10 || image.depth == 12) &&
           image.matrixCoefficients == AVIF_MATRIX_COEFFICIENTS_BT2020_NCL && image.width >= 64 && HasAvx2();
}

inline bool TryPq420Rgb(const avifImage& image, avifRGBImage& rgb) {
    if (!CanConvertPq420Rgb(image)) {
        return false;
    }
    Pq420Rgb(image).Convert(rgb, static_cast<unsigned>(std::clamp(rgb.maxThreads, 1, 6)));
    return true;
}

}  // namespace yaiv::native::codecs
#endif  // _M_X64
