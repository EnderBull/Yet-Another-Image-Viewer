// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/pixel_pack.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_M_X64)
#include <immintrin.h>
#include <intrin.h>
#endif

#include "yaiv/core/pixel_convert.h"
#include "yaiv/core/image_decoder.h"
#include "hdr_peak_histogram.h"

namespace yaiv::core {

namespace {

template <typename Work>
void RunRowBands(std::uint32_t height, unsigned count, const Work& run) {
    const auto boundary = [&](unsigned i) {
        return static_cast<std::uint32_t>(static_cast<std::uint64_t>(height) * i / count);
    };
    std::array<std::jthread, 7> workers;
    unsigned next = 1;
    try {
        for (; next < count; ++next) {
            workers[next - 1] = std::jthread(run, boundary(next), boundary(next + 1));
        }
    } catch (const std::system_error&) {
        // Complete unstarted bands on this thread.
    } catch (const std::bad_alloc&) {
    }
    run(0, boundary(1));
    if (next < count) {
        run(boundary(next), height);
    }
}

constexpr float kInv255 = 1.0f / 255.0f;
constexpr float kInv65535 = 1.0f / 65535.0f;

#if defined(_M_X64)
float ToLinearScRgb(float v, TransferFunction t) noexcept;

bool HasF16c() noexcept {
    static const bool supported = [] {
        int cpu[4]{};
        __cpuid(cpu, 1);
        constexpr int required = (1 << 27) | (1 << 28) | (1 << 29);
        return (cpu[2] & required) == required && (_xgetbv(0) & 6) == 6;
    }();
    return supported;
}

const auto& PqTable() noexcept {
    static const auto pq = [] {
        std::array<float, 65536> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            values[i] = ToLinearScRgb(static_cast<float>(i) * kInv65535, TransferFunction::Pq);
        }
        return values;
    }();
    return pq;
}

template <bool HasAlpha, bool Swap = false>
bool PackPqBand(const PixelView& view, const PackOptions& options, FrameBuffer& frame,
                std::uint32_t first, std::uint32_t end) noexcept {
    const auto& pq = PqTable();
    const auto& m = PrimariesToBt709(options.primaries);
    const auto red = _mm_setr_ps(m[0], m[3], m[6], 0.0f);
    const auto green = _mm_setr_ps(m[1], m[4], m[7], 0.0f);
    const auto blue = _mm_setr_ps(m[2], m[5], m[8], 0.0f);
    bool transparent = false;
    for (auto y = first; y < end; ++y) {
        const auto* src = static_cast<const std::uint8_t*>(view.data) + static_cast<std::size_t>(y) * view.stride;
        auto* dst = reinterpret_cast<std::uint16_t*>(frame.Row(y));
        for (std::uint32_t x = 0; x < view.width; ++x, src += HasAlpha ? 8 : 6, dst += 4) {
            if constexpr (Swap) {
                // PQ APNG after unfiltering. Only compare within this worker's
                // band. Equal bytes include alpha, already counted on y-1.
                constexpr unsigned block = 64, bytes = HasAlpha ? 8 : 6;
                if (y != first && x % block == 0 && view.width - x >= block &&
                    !std::memcmp(src, src - view.stride, block * bytes)) {
                    std::memcpy(dst, frame.Row(y - 1) + x * 8, block * 8);
                    x += block - 1;
                    src += (block - 1) * bytes;
                    dst += (block - 1) * 4;
                    continue;
                }
            }
            std::uint16_t samples[HasAlpha ? 4 : 3];
            if constexpr (Swap && HasAlpha) {
                std::uint64_t pixel;
                std::memcpy(&pixel, src, sizeof(pixel));
                pixel = ((pixel & 0xff00ff00ff00ff00ull) >> 8) | ((pixel & 0x00ff00ff00ff00ffull) << 8);
                std::memcpy(samples, &pixel, sizeof(samples));
            } else {
                std::memcpy(samples, src, sizeof(samples));
                if constexpr (Swap) {
                    for (auto& s : samples) {
                        s = static_cast<std::uint16_t>((s >> 8) | (s << 8));
                    }
                }
            }
            auto rgb = _mm_add_ps(_mm_add_ps(_mm_mul_ps(red, _mm_set1_ps(pq[samples[0]])),
                                           _mm_mul_ps(green, _mm_set1_ps(pq[samples[1]]))),
                                  _mm_mul_ps(blue, _mm_set1_ps(pq[samples[2]])));
            float alpha = 1.0f;
            if constexpr (HasAlpha) {
                alpha = samples[3] * kInv65535;
                transparent |= samples[3] != 65535;
                rgb = _mm_mul_ps(rgb, _mm_set1_ps(alpha));
            }
            rgb = _mm_blend_ps(rgb, _mm_set1_ps(alpha), 8);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), _mm_cvtps_ph(rgb, 0));
        }
    }
    return transparent;
}
#endif

float LoadF32(const std::uint8_t* p) noexcept {
    float v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint16_t LoadU16(const std::uint8_t* p) noexcept {
    std::uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

float Clamp01(float v) noexcept {
    // NaN -> 0
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

std::uint8_t ToU8(float v01) noexcept {
    return static_cast<std::uint8_t>(Clamp01(v01) * 255.0f + 0.5f);
}

std::uint8_t Premul8(std::uint32_t c, std::uint32_t a) noexcept {
    return static_cast<std::uint8_t>((c * a + 127u) / 255u);
}

TransferFunction Effective(TransferFunction t) noexcept {
    return t == TransferFunction::Unknown ? TransferFunction::Srgb : t;
}

// Encoded [0,1] (or linear float) -> linear light in scRGB units (1.0 = 80 nits
// for SDR transfers; PQ absolute nits / 80). HLG is handled per pixel (OOTF).
float ToLinearScRgb(float v, TransferFunction t) noexcept {
    switch (t) {
        case TransferFunction::Linear: return v;
        case TransferFunction::Pq: return PqToNits(Clamp01(v)) / kScRgbWhiteNits;
        case TransferFunction::Hlg: return HlgInverseOetf(Clamp01(v));  // scene linear, OOTF later
        case TransferFunction::Srgb:
        case TransferFunction::Unknown:
        default: return SrgbToLinear(v);
    }
}

float LoadAlpha(const std::uint8_t* p, SampleType type) noexcept {
    switch (type) {
        case SampleType::U8: return static_cast<float>(*p) * kInv255;
        case SampleType::U16: return static_cast<float>(LoadU16(p)) * kInv65535;
        case SampleType::F32:
        default: return Clamp01(LoadF32(p));
    }
}

// Normalised encoded sample (no transfer), used by CMYK.
float LoadNorm(const std::uint8_t* p, SampleType type) noexcept {
    return LoadAlpha(p, type);
}

bool IsIdentityPrimaries(ColorPrimaries p) noexcept {
    return p == ColorPrimaries::Bt709 || p == ColorPrimaries::Unknown;
}

// ---- BGRA8 fast paths (8-bit sRGB, the overwhelmingly common case) ----------------

bool FastPathBgra8(const PixelView& v, const PackOptions& o) noexcept {
    const TransferFunction t = Effective(o.transfer);
    return (v.type == SampleType::U8 || v.type == SampleType::U16) && t == TransferFunction::Srgb &&
           IsIdentityPrimaries(o.primaries) && !(v.hasAlpha && v.alphaPremultiplied);
}

std::uint32_t ReadEncoded8(const std::uint8_t* p, SampleType type) noexcept {
    if (type == SampleType::U8) {
        return *p;
    }
    return (static_cast<std::uint32_t>(LoadU16(p)) * 255u + 32767u) / 65535u;
}

void PackRowFast(const PixelView& v, const std::uint8_t* src, std::uint8_t* dst, bool& transparent) noexcept {
    const std::size_t b = SampleBytes(v.type);
    const std::uint32_t ch = v.Channels();
    const std::size_t pxBytes = ch * b;
    for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
        std::uint32_t r, g, bl;
        if (v.model == ColorModel::Gray) {
            r = g = bl = ReadEncoded8(src, v.type);
        } else if (v.model == ColorModel::Rgb) {
            r = ReadEncoded8(src, v.type);
            g = ReadEncoded8(src + b, v.type);
            bl = ReadEncoded8(src + 2 * b, v.type);
        } else {
            std::uint32_t c = ReadEncoded8(src, v.type), m = ReadEncoded8(src + b, v.type),
                          y = ReadEncoded8(src + 2 * b, v.type), k = ReadEncoded8(src + 3 * b, v.type);
            if (v.cmykInverted) {
                c = 255u - c;
                m = 255u - m;
                y = 255u - y;
                k = 255u - k;
            }
            r = ((255u - c) * (255u - k) + 127u) / 255u;
            g = ((255u - m) * (255u - k) + 127u) / 255u;
            bl = ((255u - y) * (255u - k) + 127u) / 255u;
        }
        std::uint32_t a = 255u;
        if (v.hasAlpha) {
            a = ReadEncoded8(src + ColorChannels(v.model) * b, v.type);
        }
        if (a != 255u) {
            transparent = true;
            dst[0] = Premul8(bl, a);
            dst[1] = Premul8(g, a);
            dst[2] = Premul8(r, a);
        } else {
            dst[0] = static_cast<std::uint8_t>(bl);
            dst[1] = static_cast<std::uint8_t>(g);
            dst[2] = static_cast<std::uint8_t>(r);
        }
        dst[3] = static_cast<std::uint8_t>(a);
    }
}

// Shared lookup for half -> float (64K entries, built once, thread-safe init).
const float* HalfTable() {
    static const std::vector<float> table = [] {
        std::vector<float> t(65536);
        for (std::size_t i = 0; i < t.size(); ++i) {
            t[i] = HalfToFloat(static_cast<std::uint16_t>(i));
        }
        return t;
    }();
    return table.data();
}

struct Tap {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::size_t weightIndex = 0;
};

// Area (box) filter taps for src -> dst (dst <= src).
void BuildTaps(std::uint32_t src, std::uint32_t dst, std::vector<Tap>& taps, std::vector<float>& weights) {
    taps.resize(dst);
    weights.clear();
    const double scale = static_cast<double>(src) / static_cast<double>(dst);
    for (std::uint32_t d = 0; d < dst; ++d) {
        const double s0 = d * scale;
        const double s1 = std::min(static_cast<double>(src), (d + 1) * scale);
        const auto i0 = static_cast<std::uint32_t>(std::floor(s0));
        auto i1 = static_cast<std::uint32_t>(std::ceil(s1));
        i1 = std::min(std::max(i1, i0 + 1), src);
        Tap t;
        t.first = i0;
        t.count = i1 - i0;
        t.weightIndex = weights.size();
        double sum = 0.0;
        for (std::uint32_t i = i0; i < i1; ++i) {
            const double w = std::max(0.0, std::min(s1, i + 1.0) - std::max(s0, static_cast<double>(i)));
            weights.push_back(static_cast<float>(w));
            sum += w;
        }
        if (sum > 0.0) {
            for (std::uint32_t k = 0; k < t.count; ++k) {
                weights[t.weightIndex + k] = static_cast<float>(weights[t.weightIndex + k] / sum);
            }
        }
        taps[d] = t;
    }
}

}  // namespace

// ---- basics -------------------------------------------------------------------------

std::uint32_t ColorChannels(ColorModel model) noexcept {
    switch (model) {
        case ColorModel::Gray: return 1;
        case ColorModel::Cmyk: return 4;
        case ColorModel::Rgb:
        default: return 3;
    }
}

std::size_t SampleBytes(SampleType type) noexcept {
    switch (type) {
        case SampleType::U16: return 2;
        case SampleType::F32: return 4;
        case SampleType::U8:
        default: return 1;
    }
}

std::size_t PixelView::MinStride() const noexcept {
    return static_cast<std::size_t>(width) * Channels() * SampleBytes(type);
}

bool PixelView::Valid() const noexcept {
    if (data == nullptr || width == 0 || height == 0 || width > (1u << 28) || height > (1u << 28)) {
        return false;
    }
    const std::size_t min = MinStride();
    if (min / Channels() / SampleBytes(type) != width || stride < min) {
        return false;
    }
    return stride <= std::numeric_limits<std::size_t>::max() / height;
}

bool NeedsScRgb(TransferFunction transfer, ColorPrimaries primaries) noexcept {
    return transfer == TransferFunction::Pq || transfer == TransferFunction::Hlg || !IsIdentityPrimaries(primaries);
}

// ---- LinearRowReader ---------------------------------------------------------------------

LinearRowReader::LinearRowReader(const PixelView& view, const PackOptions& options)
    : view_(view), options_(options), transfer_(Effective(options.transfer)) {
    const std::size_t samples = static_cast<std::size_t>(view.width) * view.height * ColorChannels(view.model);
    if (view.type == SampleType::U8) {
        lut_.resize(256);
        for (std::size_t i = 0; i < 256; ++i) {
            lut_[i] = ToLinearScRgb(static_cast<float>(i) * kInv255, transfer_);
        }
    } else if (view.type == SampleType::U16 && samples > 65536) {
        lut_.resize(65536);
        for (std::size_t i = 0; i < 65536; ++i) {
            lut_[i] = ToLinearScRgb(static_cast<float>(i) * kInv65535, transfer_);
        }
    }
    matrix_ = &PrimariesToBt709(options.primaries);
    convertPrimaries_ = !IsIdentityPrimaries(options.primaries);
}

float LinearRowReader::Linear(const std::uint8_t* p) const noexcept {
    switch (view_.type) {
        case SampleType::U8: return lut_[*p];
        case SampleType::U16: {
            const std::uint16_t v = LoadU16(p);
            return lut_.empty() ? ToLinearScRgb(static_cast<float>(v) * kInv65535, transfer_) : lut_[v];
        }
        case SampleType::F32:
        default: {
            float v = LoadF32(p) * (options_.floatScale != 0.0f ? options_.floatScale : 1.0f);
            if (!std::isfinite(v)) {
                v = 0.0f;
            }
            return options_.floatIsEncoded ? ToLinearScRgb(v, transfer_) : v;
        }
    }
}

float LinearRowReader::Sample(const std::uint8_t* p, float unpremul) const noexcept {
    if (unpremul == 1.0f) {
        return Linear(p);
    }
    // Premultiplied encoded data: un-premultiply in the encoded domain first.
    float e = view_.type == SampleType::F32
                  ? LoadF32(p) * (options_.floatScale != 0.0f ? options_.floatScale : 1.0f)
                  : LoadNorm(p, view_.type);
    e *= unpremul;
    if (view_.type == SampleType::F32 && !options_.floatIsEncoded) {
        return std::isfinite(e) ? e : 0.0f;
    }
    return ToLinearScRgb(e, transfer_);
}

void LinearRowReader::ReadPixel(const std::uint8_t* px, float out[4]) const noexcept {
    const std::size_t b = SampleBytes(view_.type);
    const float alpha = view_.hasAlpha ? LoadAlpha(px + ColorChannels(view_.model) * b, view_.type) : 1.0f;
    out[3] = alpha;
    if (view_.model == ColorModel::Cmyk) {
        // Naive, safe CMYK -> sRGB (used without an ICC profile).
        float c = LoadNorm(px, view_.type), m = LoadNorm(px + b, view_.type), y = LoadNorm(px + 2 * b, view_.type),
              k = LoadNorm(px + 3 * b, view_.type);
        if (view_.cmykInverted) {
            c = 1.0f - c;
            m = 1.0f - m;
            y = 1.0f - y;
            k = 1.0f - k;
        }
        out[0] = SrgbToLinear((1.0f - c) * (1.0f - k));
        out[1] = SrgbToLinear((1.0f - m) * (1.0f - k));
        out[2] = SrgbToLinear((1.0f - y) * (1.0f - k));
        return;
    }
    float unpremul = 1.0f;
    if (view_.hasAlpha && view_.alphaPremultiplied) {
        unpremul = alpha > 0.0f ? 1.0f / alpha : 0.0f;
    }
    std::array<float, 3> rgb;
    if (view_.model == ColorModel::Gray) {
        const float g = Sample(px, unpremul);
        rgb = {g, g, g};
    } else {
        rgb = {Sample(px, unpremul), Sample(px + b, unpremul), Sample(px + 2 * b, unpremul)};
    }
    if (transfer_ == TransferFunction::Hlg) {
        // Scene linear BT.2100 -> display light (1000 nit reference) -> scRGB.
        const std::array<float, 3> nits = HlgOotf(rgb);
        rgb = {nits[0] / kScRgbWhiteNits, nits[1] / kScRgbWhiteNits, nits[2] / kScRgbWhiteNits};
    }
    if (convertPrimaries_) {
        rgb = Apply(*matrix_, rgb);
    }
    out[0] = rgb[0];
    out[1] = rgb[1];
    out[2] = rgb[2];
}

void LinearRowReader::ReadRow(std::uint32_t y, float* rgba) const noexcept {
    const auto* src = static_cast<const std::uint8_t*>(view_.data) + static_cast<std::size_t>(y) * view_.stride;
    const std::size_t pxBytes = view_.Channels() * SampleBytes(view_.type);
    for (std::uint32_t x = 0; x < view_.width; ++x, src += pxBytes, rgba += 4) {
        ReadPixel(src, rgba);
    }
}

// ---- packers --------------------------------------------------------------------------

PackResult PackToBgra8(const PixelView& v, const PackOptions& o) {
    PackResult result;
    if (!v.Valid()) {
        return result;
    }
    FrameBuffer frame = FrameBuffer::Allocate(v.width, v.height, PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        return result;
    }
    const auto* base = static_cast<const std::uint8_t*>(v.data);
    std::atomic<bool> transparent{false};
    const std::uint64_t totalPx = static_cast<std::uint64_t>(v.width) * v.height;
    const unsigned hw = ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency());
    const unsigned threads = (totalPx >= 1'000'000 && v.height >= 64 && hw >= 2) ? std::min<unsigned>(8u, hw) : 1u;

    if (FastPathBgra8(v, o)) {
        auto runFast = [&](std::uint32_t y0, std::uint32_t y1) {
            bool localTrans = false;
            for (std::uint32_t y = y0; y < y1; ++y) {
                PackRowFast(v, base + static_cast<std::size_t>(y) * v.stride,
                            reinterpret_cast<std::uint8_t*>(frame.Row(y)), localTrans);
            }
            if (localTrans) {
                transparent.store(true, std::memory_order_relaxed);
            }
        };
        RunRowBands(v.height, threads, runFast);
    } else {
        const LinearRowReader dec(v, o);
        const std::size_t pxBytes = v.Channels() * SampleBytes(v.type);
        const TransferFunction t = Effective(o.transfer);
        // SDR rendition of absolute HDR signals: reference white (203 nits) -> 1.0.
        const float scale = (t == TransferFunction::Pq || t == TransferFunction::Hlg)
                                ? kScRgbWhiteNits / kHdrReferenceWhiteNits
                                : 1.0f;
        auto runSlow = [&](std::uint32_t y0, std::uint32_t y1) {
            bool localTrans = false;
            for (std::uint32_t y = y0; y < y1; ++y) {
                const std::uint8_t* src = base + static_cast<std::size_t>(y) * v.stride;
                auto* dst = reinterpret_cast<std::uint8_t*>(frame.Row(y));
                for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
                    float p[4];
                    dec.ReadPixel(src, p);
                    const std::uint8_t a8 = ToU8(Clamp01(p[3]));
                    if (a8 != 255) {
                        localTrans = true;
                    }
                    const float af = static_cast<float>(a8) * kInv255;
                    dst[0] = ToU8(LinearToSrgb(Clamp01(p[2] * scale)) * af);
                    dst[1] = ToU8(LinearToSrgb(Clamp01(p[1] * scale)) * af);
                    dst[2] = ToU8(LinearToSrgb(Clamp01(p[0] * scale)) * af);
                    dst[3] = a8;
                }
            }
            if (localTrans) {
                transparent.store(true, std::memory_order_relaxed);
            }
        };
        RunRowBands(v.height, threads, runSlow);
    }
    result.frame = std::move(frame);
    result.hasTransparency = transparent.load(std::memory_order_relaxed);
    return result;
}

PackResult PackToScRgb(const PixelView& v, const PackOptions& o, FrameBuffer frame, std::endian order) {
    PackResult result;
    if (!v.Valid()) {
        return result;
    }
    const bool swap = v.type == SampleType::U16 && order != std::endian::native;
    if (!frame.Valid() || frame.Width() != v.width || frame.Height() != v.height ||
        frame.Format() != PixelFormat::Rgba16FloatPremultiplied) {
        frame = FrameBuffer::Allocate(v.width, v.height, PixelFormat::Rgba16FloatPremultiplied);
    }
    if (!frame.Valid()) {
        return result;
    }
#if defined(_M_X64)
    if (o.hdrPeakSamples != 0 && o.transfer == TransferFunction::Pq && v.type == SampleType::U16 &&
        v.model == ColorModel::Rgb && !v.alphaPremultiplied && HasF16c()) {
        std::atomic<bool> transparent{false};
        const auto pixels = static_cast<std::uint64_t>(v.width) * v.height;
        const auto threads = pixels >= 1'000'000 ? std::clamp(ScopedDecodeThreadLimit::Cap(
                                                std::thread::hardware_concurrency()), 1u, 6u) : 1u;
        RunRowBands(v.height, threads, [&](std::uint32_t first, std::uint32_t end) {
            const auto pack = v.hasAlpha ? (swap ? PackPqBand<true, true> : PackPqBand<true>)
                                         : (swap ? PackPqBand<false, true> : PackPqBand<false>);
            const bool bandTransparent = pack(v, o, frame, first, end);
            if (bandTransparent) {
                transparent.store(true, std::memory_order_relaxed);
            }
        });
        result.contentPeakNits = MeasureContentPeakNits(frame, o.hdrPeakSamples);
        result.hasTransparency = transparent.load(std::memory_order_relaxed);
        result.frame = std::move(frame);
        return result;
    }
#endif
    const auto* base = static_cast<const std::uint8_t*>(v.data);
    const LinearRowReader dec(v, o);
    const std::size_t pxBytes = v.Channels() * SampleBytes(v.type);
    std::atomic<bool> transparent{false};
    auto runBand = [&](std::uint32_t y0, std::uint32_t y1) {
        bool localTrans = false;
        for (std::uint32_t y = y0; y < y1; ++y) {
            const std::uint8_t* src = base + static_cast<std::size_t>(y) * v.stride;
            auto* dst = reinterpret_cast<std::uint16_t*>(frame.Row(y));
            for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
                float p[4];
                if (swap) {
                    std::uint8_t native[10];  // at most CMYK + alpha
                    for (std::size_t i = 0; i < pxBytes; i += 2) {
                        native[i] = src[i + 1];
                        native[i + 1] = src[i];
                    }
                    dec.ReadPixel(native, p);
                } else {
                    dec.ReadPixel(src, p);
                }
                const float a = Clamp01(p[3]);
                if (a < 1.0f) {
                    localTrans = true;
                }
                for (int c = 0; c < 3; ++c) {
                    float value = p[c] * a;
                    if (!std::isfinite(value)) {
                        value = 0.0f;
                    }
                    dst[c] = FloatToHalf(value);
                }
                dst[3] = FloatToHalf(a);
            }
        }
        if (localTrans) {
            transparent.store(true, std::memory_order_relaxed);
        }
    };
    const std::uint64_t totalPx = static_cast<std::uint64_t>(v.width) * v.height;
    const unsigned hw = ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency());
    const unsigned threads = (totalPx >= 1'000'000 && v.height >= 64 && hw >= 2) ? std::min<unsigned>(8u, hw) : 1u;
    RunRowBands(v.height, threads, runBand);
    result.contentPeakNits = MeasureContentPeakNits(frame, o.hdrPeakSamples);
    result.frame = std::move(frame);
    result.hasTransparency = transparent.load(std::memory_order_relaxed);
    return result;
}

// ---- sizes & resampling ----------------------------------------------------------------

std::pair<std::uint32_t, std::uint32_t> FitWithin(std::uint32_t width, std::uint32_t height, std::uint32_t maxWidth,
                                                  std::uint32_t maxHeight) noexcept {
    if (width == 0 || height == 0) {
        return {width, height};
    }
    double s = 1.0;
    if (maxWidth != 0 && width > maxWidth) {
        s = std::min(s, static_cast<double>(maxWidth) / width);
    }
    if (maxHeight != 0 && height > maxHeight) {
        s = std::min(s, static_cast<double>(maxHeight) / height);
    }
    if (s >= 1.0) {
        return {width, height};
    }
    auto w = static_cast<std::uint32_t>(std::lround(width * s));
    auto h = static_cast<std::uint32_t>(std::lround(height * s));
    w = std::clamp<std::uint32_t>(w, 1u, maxWidth != 0 ? std::min(maxWidth, width) : width);
    h = std::clamp<std::uint32_t>(h, 1u, maxHeight != 0 ? std::min(maxHeight, height) : height);
    return {w, h};
}

FrameBuffer ResampleArea(const FrameBuffer& source, std::uint32_t width, std::uint32_t height) {
    if (!source.Valid() || width == 0 || height == 0 || width > source.Width() || height > source.Height()) {
        return {};
    }
    const PixelFormat format = source.Format();
    if (format != PixelFormat::Bgra8Premultiplied && format != PixelFormat::Rgba16FloatPremultiplied) {
        return {};
    }
    FrameBuffer out = FrameBuffer::Allocate(width, height, format);
    if (!out.Valid()) {
        return {};
    }
    std::vector<Tap> xTaps;
    std::vector<Tap> yTaps;
    std::vector<float> xWeights;
    std::vector<float> yWeights;
    BuildTaps(source.Width(), width, xTaps, xWeights);
    BuildTaps(source.Height(), height, yTaps, yWeights);

    const bool half = format == PixelFormat::Rgba16FloatPremultiplied;
    const float* halfTable = half ? HalfTable() : nullptr;

    auto runBand = [&](std::uint32_t yBegin, std::uint32_t yEnd) {
        std::vector<float> rowH(static_cast<std::size_t>(width) * 4);
        std::vector<float> acc(static_cast<std::size_t>(width) * 4);
        auto horizontal = [&](std::uint32_t sy) {
            const std::byte* row = source.Row(sy);
            for (std::uint32_t dx = 0; dx < width; ++dx) {
                const Tap& t = xTaps[dx];
                float s[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                for (std::uint32_t k = 0; k < t.count; ++k) {
                    const float w = xWeights[t.weightIndex + k];
                    const std::uint32_t sx = t.first + k;
                    if (half) {
                        const auto* p = reinterpret_cast<const std::uint16_t*>(row) + static_cast<std::size_t>(sx) * 4;
                        for (int c = 0; c < 4; ++c) {
                            s[c] += w * halfTable[p[c]];
                        }
                    } else {
                        const auto* p = reinterpret_cast<const std::uint8_t*>(row) + static_cast<std::size_t>(sx) * 4;
                        for (int c = 0; c < 4; ++c) {
                            s[c] += w * static_cast<float>(p[c]);
                        }
                    }
                }
                std::memcpy(&rowH[static_cast<std::size_t>(dx) * 4], s, sizeof(s));
            }
        };
        for (std::uint32_t dy = yBegin; dy < yEnd; ++dy) {
            std::fill(acc.begin(), acc.end(), 0.0f);
            const Tap& t = yTaps[dy];
            for (std::uint32_t k = 0; k < t.count; ++k) {
                horizontal(t.first + k);
                const float w = yWeights[t.weightIndex + k];
                for (std::size_t i = 0; i < acc.size(); ++i) {
                    acc[i] += w * rowH[i];
                }
            }
            if (half) {
                auto* dst = reinterpret_cast<std::uint16_t*>(out.Row(dy));
                for (std::size_t i = 0; i < acc.size(); ++i) {
                    dst[i] = FloatToHalf(acc[i]);
                }
            } else {
                auto* dst = reinterpret_cast<std::uint8_t*>(out.Row(dy));
                for (std::size_t i = 0; i < acc.size(); ++i) {
                    const float v = acc[i] + 0.5f;
                    dst[i] = static_cast<std::uint8_t>(v <= 0.0f ? 0.0f : (v >= 255.0f ? 255.0f : v));
                }
            }
        }
    };

    const std::uint64_t srcPx = static_cast<std::uint64_t>(source.Width()) * source.Height();
    const unsigned hw = ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency());
    const unsigned threads = (srcPx >= 1'000'000 && height >= 64 && hw >= 2) ? std::min<unsigned>(8u, hw) : 1u;
    RunRowBands(height, threads, runBand);
    return out;
}

#if defined(_M_X64)
static const auto& OpaquePeakBins() noexcept {
    static const auto table = [] {
        std::array<std::uint16_t, 32768> bins{};
        for (std::size_t i = 0; i < bins.size(); ++i) {
            bins[i] = HdrPeakHistogram::Bin(HalfToFloat(static_cast<std::uint16_t>(i)));
        }
        return bins;
    }();
    return table;
}

bool PackSparsePqToBgra8(FrameBuffer& frame, const PackOptions& options, const void* source,
                         SparsePqRowWriter write, SparsePqScratch& scratch) {
    if (!source || !write || !HasF16c() || !frame.Valid() || frame.Format() != PixelFormat::Bgra8Premultiplied ||
        !options.hdrPeakSamples || options.transfer != TransferFunction::Pq) return false;
    const auto width = frame.Width(), height = frame.Height();
    constexpr auto block = kSparsePqBlock;
    constexpr auto right = block - 2;
    if (width < 512 || width % block || height < 64) return false;
    const auto pixels = static_cast<std::uint64_t>(width) * height;
    const auto step = ((pixels + options.hdrPeakSamples - 1) / options.hdrPeakSamples) | 1u;
    const auto blocks = width / block - 1;
    const auto capacity = height / 4;
    const auto ensure = [&](FrameBuffer& storage, PixelFormat format) {
        if (!storage.Valid() || storage.Format() != format || storage.Width() != width || storage.Height() != capacity)
            storage = FrameBuffer::Allocate(width, capacity, format);
        return storage.Valid();
    };
    if (!ensure(scratch.linear, PixelFormat::Rgba16FloatPremultiplied) ||
        !ensure(scratch.sdr, PixelFormat::Bgra8Premultiplied)) return false;
    try {
        scratch.row.resize(size_t(width) * 4);
        scratch.same.resize(size_t(blocks) * height);
    } catch (const std::bad_alloc&) {
        return false;
    }
    auto* row = scratch.row.data();
    auto* linear = reinterpret_cast<std::uint16_t*>(scratch.linear.Data());
    const auto* pq = PqTable().data();
    const auto& m = PrimariesToBt709(options.primaries);
    const auto& bins = OpaquePeakBins();
    HdrPeakHistogram histogram;
    size_t used = 0;
    std::uint64_t index = 0;
    for (std::uint32_t y = 0; y < height; ++y) {
        // Leave space for a whole row. Abort early on detailed photographs.
        if (used + width > size_t(width) * capacity || (y == 16 && used > size_t(width) * 8)) return false;
        auto* same = scratch.same.data() + size_t(y) * blocks;
        write(source, y, row, pq, m, same);
        const auto base = static_cast<std::uint64_t>(y) * width;
        // Sample the original global grid, including all repeated pixels.
        for (; index < base + width; index += step) {
            const auto* p = row + 4 * (index - base);
            const auto positive = [](std::uint16_t v) { return (v & 0x8000) ? 0u : v; };
            histogram.Add(bins[std::max({positive(p[0]), positive(p[1]), positive(p[2])})]);
        }
        // The bilinear vector loop begins at x=2. Bundle both margins in
        // a single block, then append only changed interior blocks.
        std::memcpy(linear + used * 4, row, 2 * 8);
        std::memcpy(linear + (used + 2) * 4, row + (width - right) * 4, right * 8);
        used += block;
        for (std::uint32_t b = 0; b < blocks; ++b) {
            if (y && same[b]) continue;
            std::memcpy(linear + used * 4, row + (2 + b * block) * 4, block * 8);
            used += block;
        }
    }
    if (!ConvertOpaqueHdrPrefix(scratch.linear, scratch.sdr, used, histogram.PeakNits())) return false;
    auto* src = scratch.sdr.Data();
    for (std::uint32_t y = 0; y < height; ++y) {
        auto* dest = frame.Row(y);
        const auto* same = scratch.same.data() + size_t(y) * blocks;
        std::memcpy(dest, src, 2 * 4);
        std::memcpy(dest + (width - right) * 4, src + 2 * 4, right * 4);
        src += block * 4;
        dest += 2 * 4;
        for (std::uint32_t b = 0; b < blocks; ++b, dest += block * 4) {
            if (y && same[b]) std::memcpy(dest, dest - frame.Stride(), block * 4);
            else {
                std::memcpy(dest, src, block * 4);
                src += block * 4;
            }
        }
    }
    return true;
}

bool PackOpaquePqFrame(FrameBuffer& frame, const PackOptions& options, const void* source,
                       LinearPqRowWriter write, float& peak) {
    if (!source || !write || !HasF16c() || !frame.Valid() || frame.Format() != PixelFormat::Rgba16FloatPremultiplied ||
        !options.hdrPeakSamples || options.transfer != TransferFunction::Pq) {
        return false;
    }
    const auto width = frame.Width();
    const auto height = frame.Height();
    const auto pixels = static_cast<std::uint64_t>(width) * height;
    const auto step = ((pixels + options.hdrPeakSamples - 1) / options.hdrPeakSamples) | 1u;
    const auto* pq = PqTable().data();
    const auto& m = PrimariesToBt709(options.primaries);
    const auto& bins = OpaquePeakBins();
    const unsigned workers = pixels >= 1'000'000 ? std::min(height, ScopedDecodeThreadLimit::Cap(6)) : 1;
    std::array<HdrPeakHistogram, 6> histograms{};
    RunRowBands(workers, workers, [&](unsigned begin, unsigned end) {
        const auto first = height * begin / workers;
        const auto stop = height * end / workers;
        auto& histogram = histograms[begin];
        // Match MeasureContentPeakNits' global sampling grid, including across
        // band boundaries. Read each finished row while it is still in cache.
        auto index = (static_cast<std::uint64_t>(first) * width + step - 1) / step * step;
        for (auto y = first; y < stop; ++y) {
            auto* row = reinterpret_cast<std::uint16_t*>(frame.Row(y));
            write(source, y, row, pq, m);
            const auto base = static_cast<std::uint64_t>(y) * width;
            for (; index < base + width; index += step) {
                const auto* p = row + 4 * (index - base);
                const auto positive = [](std::uint16_t v) { return (v & 0x8000) ? 0u : v; };
                histogram.Add(bins[std::max({positive(p[0]), positive(p[1]), positive(p[2])})]);
            }
        }
    });
    for (unsigned i = 1; i < workers; ++i) {
        histograms[0].Merge(histograms[i]);
    }
    peak = histograms[0].PeakNits();
    return true;
}

PackResult PackOpaquePqThumbnail(std::uint32_t sourceWidth, std::uint32_t sourceHeight,
                                std::uint32_t width, std::uint32_t height, ColorPrimaries primaries,
                                const void* source, OpaquePqRowReader readRow) {
    if (!HasF16c() || !width || !height || width > sourceWidth || height > sourceHeight) {
        return {};
    }
    PackResult result;
    result.frame = FrameBuffer::Allocate(width, height, PixelFormat::Rgba16FloatPremultiplied);
    if (!result.frame.Valid()) {
        return {};
    }

    std::vector<Tap> xTaps, yTaps;
    std::vector<float> xWeights, yWeights;
    BuildTaps(sourceWidth, width, xTaps, xWeights);
    BuildTaps(sourceHeight, height, yTaps, yWeights);
    const auto* halves = HalfTable();
    const auto& peakBin = OpaquePeakBins();

    struct Scratch {
        std::vector<std::uint16_t> encoded;
        FrameBuffer linear;
        std::vector<float> horizontal;
        std::vector<float> accumulator;
        HdrPeakHistogram histogram;
    };
    std::array<Scratch, 2> scratch;
    const unsigned bands = height > 1 ? ScopedDecodeThreadLimit::Cap(2) : 1;
    for (unsigned i = 0; i < bands; ++i) {
        auto& work = scratch[i];
        work.encoded.resize(static_cast<std::size_t>(sourceWidth) * 4);
        work.linear = FrameBuffer::Allocate(sourceWidth, 1, PixelFormat::Rgba16FloatPremultiplied);
        if (!work.linear.Valid()) {
            return {};
        }
        work.horizontal.resize(static_cast<std::size_t>(width) * 4);
        work.accumulator.resize(static_cast<std::size_t>(width) * 4);
    }

    const PackOptions options{TransferFunction::Pq, primaries};
    RunRowBands(height, bands, [&](std::uint32_t begin, std::uint32_t end) {
        auto& work = scratch[begin == 0 ? 0 : 1];
        const PixelView view{work.encoded.data(), work.encoded.size() * sizeof(std::uint16_t),
                             sourceWidth, 1, SampleType::U16, ColorModel::Rgb, true};
        const auto* linear = reinterpret_cast<const std::uint16_t*>(work.linear.Row(0));
        // Adjacent destination bands can share a source row. Count it in the later band only.
        const auto countUntil = end < height ? yTaps[end].first : sourceHeight;
        std::uint32_t last = sourceHeight;
        for (auto y = begin; y < end; ++y) {
            std::fill(work.accumulator.begin(), work.accumulator.end(), 0.0f);
            const auto& ty = yTaps[y];
            for (std::uint32_t j = 0; j < ty.count; ++j) {
                const auto sy = ty.first + j;
                if (sy != last) {
                    readRow(source, sy, work.encoded.data());
                    PackPqBand<true>(view, options, work.linear, 0, 1);
                    if (sy < countUntil) {
                        for (std::size_t i = 0; i < work.encoded.size(); i += 4) {
                            // For opaque pixels, max nonnegative half codes preserve float order.
                            const auto r = (linear[i] & 0x8000) != 0 ? 0u : linear[i];
                            const auto g = (linear[i + 1] & 0x8000) != 0 ? 0u : linear[i + 1];
                            const auto b = (linear[i + 2] & 0x8000) != 0 ? 0u : linear[i + 2];
                            work.histogram.Add(peakBin[std::max({r, g, b})]);
                        }
                    }
                    for (std::uint32_t x = 0; x < width; ++x) {
                        const auto& tx = xTaps[x];
                        float sum[4]{};
                        for (std::uint32_t i = 0; i < tx.count; ++i) {
                            const auto w = xWeights[tx.weightIndex + i];
                            const auto* pixel = linear + static_cast<std::size_t>(tx.first + i) * 4;
                            for (int c = 0; c < 4; ++c) {
                                sum[c] += w * halves[pixel[c]];
                            }
                        }
                        std::memcpy(work.horizontal.data() + static_cast<std::size_t>(x) * 4, sum, sizeof(sum));
                    }
                    last = sy;
                }
                const auto w = yWeights[ty.weightIndex + j];
                for (std::size_t i = 0; i < work.accumulator.size(); ++i) {
                    work.accumulator[i] += w * work.horizontal[i];
                }
            }
            auto* dest = reinterpret_cast<std::uint16_t*>(result.frame.Row(y));
            for (std::size_t i = 0; i < work.accumulator.size(); ++i) {
                dest[i] = FloatToHalf(work.accumulator[i]);
            }
        }
    });
    scratch[0].histogram.Merge(scratch[1].histogram);
    if (scratch[0].histogram.Count() != static_cast<std::uint64_t>(sourceWidth) * sourceHeight) {
        return {};
    }
    result.contentPeakNits = scratch[0].histogram.PeakNits();
    return result;
}
#endif

bool DownscaleToFit(FrameBuffer& frame, std::uint32_t maxWidth, std::uint32_t maxHeight) {
    if (!frame.Valid()) {
        return true;
    }
    const auto [w, h] = FitWithin(frame.Width(), frame.Height(), maxWidth, maxHeight);
    if (w == frame.Width() && h == frame.Height()) {
        return true;
    }
    FrameBuffer scaled = ResampleArea(frame, w, h);
    if (!scaled.Valid()) {
        return false;
    }
    frame = std::move(scaled);
    return true;
}

}  // namespace yaiv::core
