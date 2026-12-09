// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/pixel_convert.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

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
    // Log2 histogram of max(R,G,B) in scRGB units over [2^-8, 2^12): 1/16 stop bins.
    constexpr int kMinLog = -8;
    constexpr int kMaxLog = 12;
    constexpr int kBinsPerStop = 16;
    constexpr int kBins = (kMaxLog - kMinLog) * kBinsPerStop;
    std::array<std::uint64_t, kBins + 1> histogram{};  // last bin: >= 2^12
    std::uint64_t total = 0;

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
            ++total;
            if (!(m > 0.0f)) {
                ++histogram[0];
                continue;
            }
            const float l = std::log2(m);
            int bin = static_cast<int>(std::floor((l - static_cast<float>(kMinLog)) * kBinsPerStop));
            bin = std::clamp(bin, 0, kBins);
            ++histogram[static_cast<std::size_t>(bin)];
        }
    }
    if (total == 0) {
        return 0.0f;
    }
    const std::uint64_t target = total - total / 2000;  // 99.95 %
    std::uint64_t cumulative = 0;
    for (int bin = 0; bin <= kBins; ++bin) {
        cumulative += histogram[static_cast<std::size_t>(bin)];
        if (cumulative >= target) {
            // Upper edge of the bin, in nits.
            const float upper = std::exp2(static_cast<float>(kMinLog) + static_cast<float>(bin + 1) / kBinsPerStop);
            return upper * kScRgbWhiteNits;
        }
    }
    return std::exp2(static_cast<float>(kMaxLog)) * kScRgbWhiteNits;
}

FrameBuffer ConvertToBgra8(const FrameBuffer& src, const ToBgra8Options& options) {
    if (!src.Valid() || src.Format() != PixelFormat::Rgba16FloatPremultiplied) {
        return {};
    }
    FrameBuffer out = FrameBuffer::Allocate(src.Width(), src.Height(), PixelFormat::Bgra8Premultiplied);
    if (!out.Valid()) {
        return {};
    }
    // Linear [0,1] -> 8-bit sRGB through a 4096 entry table.
    constexpr int kLutSize = 4096;
    std::array<std::uint8_t, kLutSize + 1> encode{};
    for (int i = 0; i <= kLutSize; ++i) {
        const float e = LinearToSrgb(static_cast<float>(i) / kLutSize);
        encode[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(std::lround(std::clamp(e, 0.0f, 1.0f) * 255.0f));
    }
    const float peakNits = options.contentPeakNits > 0.0f ? options.contentPeakNits : kHlgNominalPeakNits;
    const float contentScale = options.hdrContent ? kScRgbWhiteNits / kHdrReferenceWhiteNits : 1.0f;
    const float white = std::max(peakNits / kHdrReferenceWhiteNits, 1.0f);

    for (std::uint32_t y = 0; y < src.Height(); ++y) {
        const std::byte* row = src.Row(y);
        auto* dst = reinterpret_cast<std::uint8_t*>(out.Row(y));
        for (std::uint32_t x = 0; x < src.Width(); ++x) {
            const std::array<float, 4> p = LoadHalf4(row + static_cast<std::size_t>(x) * 8u);
            const float a = std::clamp(p[3], 0.0f, 1.0f);
            std::uint8_t* d = dst + static_cast<std::size_t>(x) * 4u;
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
        }
    }
    return out;
}

}  // namespace yaiv::core
