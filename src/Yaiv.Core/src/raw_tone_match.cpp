// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/raw_tone_match.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <new>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {

namespace {

constexpr float kInv255 = 1.0f / 255.0f;
constexpr float kInv65535 = 1.0f / 65535.0f;
constexpr float kPi = 3.14159265358979323846f;

float Clamp01(float v) noexcept {
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

float Luma(float r, float g, float b) noexcept {
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

float Quantile(std::vector<float>& sorted, float p) noexcept {
    if (sorted.empty()) {
        return 0.0f;
    }
    const float pos = Clamp01(p) * static_cast<float>(sorted.size() - 1);
    const auto i0 = static_cast<std::size_t>(pos);
    const std::size_t i1 = std::min(i0 + 1, sorted.size() - 1);
    const float t = pos - static_cast<float>(i0);
    return sorted[i0] * (1.0f - t) + sorted[i1] * t;
}

// Fritsch-Carlson monotone piecewise cubic Hermite tangents (C1, zero overshoot).
void ComputePchipTangents(std::vector<ToneKnot>& knots) noexcept {
    const std::size_t n = knots.size();
    if (n < 2) {
        if (n == 1) knots[0].m = 1.0f;
        return;
    }
    std::vector<float> h(n - 1);
    std::vector<float> d(n - 1);
    for (std::size_t i = 0; i + 1 < n; ++i) {
        h[i] = std::max(knots[i + 1].x - knots[i].x, 1e-5f);
        d[i] = (knots[i + 1].y - knots[i].y) / h[i];
    }
    if (n == 2) {
        knots[0].m = d[0];
        knots[1].m = d[0];
        return;
    }
    for (std::size_t i = 1; i + 1 < n; ++i) {
        if (d[i - 1] <= 0.0f || d[i] <= 0.0f) {
            knots[i].m = 0.0f;
        } else {
            const float w1 = 2.0f * h[i] + h[i - 1];
            const float w2 = h[i] + 2.0f * h[i - 1];
            knots[i].m = (w1 + w2) / (w1 / d[i - 1] + w2 / d[i]);
        }
    }
    auto endSlope = [](float h0, float h1, float d0, float d1) noexcept {
        float m = ((2.0f * h0 + h1) * d0 - h0 * d1) / std::max(h0 + h1, 1e-5f);
        if (m < 0.0f) {
            m = 0.0f;
        } else if (d0 > 0.0f && m > 3.0f * d0) {
            m = 3.0f * d0;
        } else if (d0 <= 0.0f) {
            m = 0.0f;
        }
        return m;
    };
    knots[0].m = endSlope(h[0], h[1], d[0], d[1]);
    knots[n - 1].m = endSlope(h[n - 2], h[n - 3], d[n - 2], d[n - 3]);
}

// Gentle photographic S-curve in perceptual sRGB space: deepens shadows
// slightly and adds natural midtone contrast without harsh clipping.
RawToneCurve MakeGentleFallbackCurve(float exposureGain) noexcept {
    RawToneCurve c;
    const float gain = std::clamp(exposureGain, 0.35f, 6.0f);
    c.channelGain = {gain, gain, gain};
    c.matchedPreview = false;
    static constexpr float kXs[] = {0.0f, 0.08f, 0.18f, 0.32f, 0.50f, 0.68f, 0.84f, 0.94f, 1.0f};
    c.knots.reserve(std::size(kXs));
    for (float x : kXs) {
        // Mild S-curve: slope 0.72 near ends, 1.28 at midtones, strictly monotonic.
        const float y = Clamp01(x - 0.045f * std::sin(2.0f * kPi * x));
        c.knots.push_back(ToneKnot{x, y, 1.0f});
    }
    c.knots.front().y = 0.0f;
    c.knots.back().y = 1.0f;
    ComputePchipTangents(c.knots);
    return c;
}

void SampleRgb16Box(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height, std::uint32_t cx,
                    std::uint32_t cy, float out[3]) noexcept {
    const std::uint32_t x0 = cx > 0 ? cx - 1 : 0;
    const std::uint32_t x1 = std::min(cx + 1, width - 1);
    const std::uint32_t y0 = cy > 0 ? cy - 1 : 0;
    const std::uint32_t y1 = std::min(cy + 1, height - 1);
    float sum[3] = {0.0f, 0.0f, 0.0f};
    int count = 0;
    for (std::uint32_t y = y0; y <= y1; ++y) {
        const std::uint16_t* row = rgb16 + static_cast<std::size_t>(y) * width * 3;
        for (std::uint32_t x = x0; x <= x1; ++x) {
            const std::uint16_t* p = row + static_cast<std::size_t>(x) * 3;
            sum[0] += static_cast<float>(p[0]);
            sum[1] += static_cast<float>(p[1]);
            sum[2] += static_cast<float>(p[2]);
            ++count;
        }
    }
    const float inv = kInv65535 / static_cast<float>(std::max(count, 1));
    out[0] = sum[0] * inv;
    out[1] = sum[1] * inv;
    out[2] = sum[2] * inv;
}

float EstimateFallbackExposure(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height) noexcept {
    if (rgb16 == nullptr || width == 0 || height == 0) {
        return 1.0f;
    }
    constexpr std::uint32_t kGridX = 64;
    constexpr std::uint32_t kGridY = 48;
    std::vector<float> vals;
    vals.reserve(static_cast<std::size_t>(kGridX) * kGridY);
    for (std::uint32_t gy = 0; gy < kGridY; ++gy) {
        const std::uint32_t y = static_cast<std::uint32_t>((static_cast<std::uint64_t>(gy) * 2 + 1) * height / (2 * kGridY));
        const std::uint16_t* row = rgb16 + static_cast<std::size_t>(std::min(y, height - 1)) * width * 3;
        for (std::uint32_t gx = 0; gx < kGridX; ++gx) {
            const std::uint32_t x = static_cast<std::uint32_t>((static_cast<std::uint64_t>(gx) * 2 + 1) * width / (2 * kGridX));
            const std::uint16_t* p = row + static_cast<std::size_t>(std::min(x, width - 1)) * 3;
            const float m = static_cast<float>(std::max({p[0], p[1], p[2]})) * kInv65535;
            vals.push_back(m);
        }
    }
    if (vals.empty()) {
        return 1.0f;
    }
    std::sort(vals.begin(), vals.end());
    const float p998 = Quantile(vals, 0.998f);
    if (p998 <= 0.02f) {
        return 1.0f;
    }
    return std::clamp(0.95f / p998, 0.75f, 4.0f);
}

}  // namespace

float RawToneCurve::EvalPerceptual(float u) const noexcept {
    const float x = Clamp01(u);
    if (knots.size() < 2) {
        return x;
    }
    if (x <= knots.front().x) {
        return knots.front().y;
    }
    if (x >= knots.back().x) {
        return knots.back().y;
    }
    // Binary search for the containing interval [knots[lo], knots[lo+1]].
    std::size_t lo = 0;
    std::size_t hi = knots.size() - 1;
    while (lo + 1 < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (knots[mid].x <= x) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    const ToneKnot& k0 = knots[lo];
    const ToneKnot& k1 = knots[lo + 1];
    const float h = std::max(k1.x - k0.x, 1e-6f);
    const float t = (x - k0.x) / h;
    const float t2 = t * t;
    const float t3 = t2 * t;
    const float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
    const float h10 = t3 - 2.0f * t2 + t;
    const float h01 = -2.0f * t3 + 3.0f * t2;
    const float h11 = t3 - t2;
    return Clamp01(h00 * k0.y + h10 * h * k0.m + h01 * k1.y + h11 * h * k1.m);
}

float RawToneCurve::EvalLinear(int channel, float linearVal) const noexcept {
    const float gain = channelGain[static_cast<std::size_t>(std::clamp(channel, 0, 2))];
    const float scaled = Clamp01(linearVal * gain);
    const float u = LinearToSrgb(scaled);
    const float mapped = EvalPerceptual(u);
    return Clamp01(SrgbToLinear(mapped));
}

RawToneCurve FitRawToneCurve(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height,
                             const FrameBuffer* preview) noexcept {
    return FitRawToneCurveWithBalance(rgb16, width, height, preview, 0.85f, 1.18f);
}

RawToneCurve FitRawToneCurveWithBalance(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height,
                                        const FrameBuffer* preview, float minBalance, float maxBalance) noexcept {
    try {
        if (rgb16 == nullptr || width < 16 || height < 16) {
            return MakeGentleFallbackCurve(1.0f);
        }
        if (preview == nullptr || !preview->Valid() || preview->Format() != PixelFormat::Bgra8Premultiplied ||
            preview->Width() < 24 || preview->Height() < 24) {
            return MakeGentleFallbackCurve(EstimateFallbackExposure(rgb16, width, height));
        }

        // Aspect-matched centered crop (92 % interior avoids thin border frames).
        const double srcAspect = static_cast<double>(width) / static_cast<double>(height);
        const double refAspect = static_cast<double>(preview->Width()) / static_cast<double>(preview->Height());
        double srcCropW = static_cast<double>(width);
        double srcCropH = static_cast<double>(height);
        double refCropW = static_cast<double>(preview->Width());
        double refCropH = static_cast<double>(preview->Height());
        if (srcAspect > refAspect * 1.01) {
            srcCropW = srcCropH * refAspect;
        } else if (refAspect > srcAspect * 1.01) {
            refCropW = refCropH * srcAspect;
        }
        srcCropW *= 0.92;
        srcCropH *= 0.92;
        refCropW *= 0.92;
        refCropH *= 0.92;
        const double srcX0 = (static_cast<double>(width) - srcCropW) * 0.5;
        const double srcY0 = (static_cast<double>(height) - srcCropH) * 0.5;
        const double refX0 = (static_cast<double>(preview->Width()) - refCropW) * 0.5;
        const double refY0 = (static_cast<double>(preview->Height()) - refCropH) * 0.5;

        constexpr std::uint32_t kGridX = 96;
        constexpr std::uint32_t kGridY = 64;
        constexpr std::size_t kSamples = static_cast<std::size_t>(kGridX) * kGridY;

        std::vector<std::array<float, 3>> srcRgb;
        std::vector<std::array<float, 3>> refSrgb;
        srcRgb.reserve(kSamples);
        refSrgb.reserve(kSamples);

        double sumS = 0.0, sumR = 0.0, sumSS = 0.0, sumRR = 0.0, sumSR = 0.0;
        std::vector<float> ratiosR;
        std::vector<float> ratiosB;
        ratiosR.reserve(kSamples / 2);
        ratiosB.reserve(kSamples / 2);

        for (std::uint32_t gy = 0; gy < kGridY; ++gy) {
            const double ty = (static_cast<double>(gy) + 0.5) / static_cast<double>(kGridY);
            const auto sy = static_cast<std::uint32_t>(std::clamp(srcY0 + ty * srcCropH, 0.0, static_cast<double>(height - 1)));
            const auto ry = static_cast<std::uint32_t>(
                std::clamp(refY0 + ty * refCropH, 0.0, static_cast<double>(preview->Height() - 1)));
            const auto* refRow = reinterpret_cast<const std::uint8_t*>(preview->Row(ry));
            for (std::uint32_t gx = 0; gx < kGridX; ++gx) {
                const double tx = (static_cast<double>(gx) + 0.5) / static_cast<double>(kGridX);
                const auto sx = static_cast<std::uint32_t>(std::clamp(srcX0 + tx * srcCropW, 0.0, static_cast<double>(width - 1)));
                const auto rx = static_cast<std::uint32_t>(
                    std::clamp(refX0 + tx * refCropW, 0.0, static_cast<double>(preview->Width() - 1)));

                float s[3];
                SampleRgb16Box(rgb16, width, height, sx, sy, s);
                const std::uint8_t* rp = refRow + static_cast<std::size_t>(rx) * 4;
                const float rr = static_cast<float>(rp[2]) * kInv255;
                const float rg = static_cast<float>(rp[1]) * kInv255;
                const float rb = static_cast<float>(rp[0]) * kInv255;

                srcRgb.push_back({s[0], s[1], s[2]});
                refSrgb.push_back({rr, rg, rb});

                const float uS = LinearToSrgb(Clamp01(Luma(s[0], s[1], s[2])));
                const float rLinR = SrgbToLinear(rr);
                const float rLinG = SrgbToLinear(rg);
                const float rLinB = SrgbToLinear(rb);
                const float uR = LinearToSrgb(Clamp01(Luma(rLinR, rLinG, rLinB)));

                sumS += uS;
                sumR += uR;
                sumSS += static_cast<double>(uS) * uS;
                sumRR += static_cast<double>(uR) * uR;
                sumSR += static_cast<double>(uS) * uR;

                // Subtle white-balance ratio on clean, unclipped midtones.
                if (uR > 0.12f && uR < 0.88f && s[1] > 0.004f && rLinG > 0.004f) {
                    const float gRatio = rLinG / s[1];
                    if (gRatio > 1e-4f) {
                        if (s[0] > 0.004f && rLinR > 0.004f && rr < 0.96f) {
                            ratiosR.push_back((rLinR / s[0]) / gRatio);
                        }
                        if (s[2] > 0.004f && rLinB > 0.004f && rb < 0.96f) {
                            ratiosB.push_back((rLinB / s[2]) / gRatio);
                        }
                    }
                }
            }
        }

        const double n = static_cast<double>(kSamples);
        const double meanS = sumS / n;
        const double meanR = sumR / n;
        const double varS = std::max(0.0, sumSS / n - meanS * meanS);
        const double varR = std::max(0.0, sumRR / n - meanR * meanR);
        const double stdS = std::sqrt(varS);
        const double stdR = std::sqrt(varR);

        // Nearly uniform scene (solid wall / lens cap): match global exposure only.
        if (stdS < 0.015 || stdR < 0.015) {
            const float linS = std::max(SrgbToLinear(static_cast<float>(meanS)), 1e-4f);
            const float linR = SrgbToLinear(static_cast<float>(meanR));
            return MakeGentleFallbackCurve(std::clamp(linR / linS, 0.5f, 4.0f));
        }

        const double cov = sumSR / n - meanS * meanR;
        const double corr = cov / (stdS * stdR);
        if (!(corr >= 0.55)) {
            return MakeGentleFallbackCurve(EstimateFallbackExposure(rgb16, width, height));
        }

        // Relative colour-balance alignment. Conventional Bayer RAWs already
        // have camera white balance, so the default is a subtle [0.85, 1.18].
        // Foveon profiles can request a wider range when the embedded preview
        // is the only reliable colour reference.
        const float lower = std::clamp(minBalance, 0.0f, 1.0f);
        const float upper = std::max(1.0f, maxBalance);
        float wbR = 1.0f;
        float wbB = 1.0f;
        if (ratiosR.size() >= 64) {
            std::sort(ratiosR.begin(), ratiosR.end());
            wbR = std::clamp(Quantile(ratiosR, 0.5f), lower, upper);
        }
        if (ratiosB.size() >= 64) {
            std::sort(ratiosB.begin(), ratiosB.end());
            wbB = std::clamp(Quantile(ratiosB, 0.5f), lower, upper);
        }
        const std::array<float, 3> wb = {wbR, 1.0f, wbB};

        // Pool all three channels in perceptual sRGB space so the shared monotonic
        // tone curve matches shadows, midtones, highlights and natural saturation.
        std::vector<float> poolS;
        std::vector<float> poolR;
        poolS.reserve(kSamples * 3);
        poolR.reserve(kSamples * 3);
        for (std::size_t i = 0; i < kSamples; ++i) {
            for (int c = 0; c < 3; ++c) {
                poolS.push_back(LinearToSrgb(Clamp01(srcRgb[i][c] * wb[c])));
                poolR.push_back(refSrgb[i][c]);
            }
        }
        std::sort(poolS.begin(), poolS.end());
        std::sort(poolR.begin(), poolR.end());

        static constexpr float kProbs[] = {0.005f, 0.02f, 0.05f, 0.10f, 0.18f, 0.28f, 0.40f,
                                           0.52f,  0.64f, 0.75f, 0.84f, 0.91f, 0.96f, 0.99f};
        std::vector<ToneKnot> knots;
        knots.reserve(std::size(kProbs) + 2);
        knots.push_back(ToneKnot{0.0f, 0.0f, 1.0f});

        for (float p : kProbs) {
            const float x = Quantile(poolS, p);
            float y = Quantile(poolR, p);
            // Skip knots too close in x so flat/clipped regions never create spikes.
            if (x - knots.back().x < 0.015f || 1.0f - x < 0.015f) {
                continue;
            }
            // If the camera JPEG already clipped at white while RAW still has
            // highlight headroom, keep a tiny smooth rolloff shoulder to 1.0.
            if (y > 0.985f && x < 0.95f) {
                y = 0.985f;
            }
            // Enforce strictly non-decreasing y and smooth secant slope bounds.
            const float dx = x - knots.back().x;
            const float minY = knots.back().y + dx * 0.12f;
            const float maxY = knots.back().y + dx * 3.2f;
            y = std::clamp(y, minY, std::min(maxY, 0.992f));
            knots.push_back(ToneKnot{x, y, 1.0f});
        }
        knots.push_back(ToneKnot{1.0f, 1.0f, 1.0f});

        // Backward pass: guarantee the upper shoulder remains smooth and monotonic.
        for (std::size_t i = knots.size() - 1; i > 1; --i) {
            const float dx = knots[i].x - knots[i - 1].x;
            const float maxPrevY = knots[i].y - dx * 0.05f;
            if (knots[i - 1].y > maxPrevY) {
                knots[i - 1].y = std::max(knots[i - 2].y, maxPrevY);
            }
        }

        ComputePchipTangents(knots);

        RawToneCurve curve;
        curve.channelGain = wb;
        curve.knots = std::move(knots);
        curve.matchedPreview = true;
        return curve;
    } catch (...) {
        return MakeGentleFallbackCurve(1.0f);
    }
}

namespace {

// For a nonnegative half in [0,1], the original sRGB byte is either the
// floor of the reconstructed value or one greater. Check this for every
// entry in the per-image LUT before relying on it, not just sampled pixels.
const auto& RawSrgbFloor() noexcept {
    static const auto table = [] {
        std::array<std::uint8_t, 65536> values{};
        for (std::uint16_t h = 0; h <= 0x3c00; ++h)
            values[h] = static_cast<std::uint8_t>(Clamp01(LinearToSrgb(HalfToFloat(h))) * 255.0f);
        return values;
    }();
    return table;
}

// FrameBuffer rows are tightly packed. Group eight pixels into three bytes,
// so each worker writes whole, independent groups including across rows.
template <class Work>
void RawGroups(std::size_t pixels, const Work& work) {
    const auto groups = (pixels + 7) / 8;
    const auto cores = std::thread::hardware_concurrency();
    const auto limit = pixels >= 16'000'000 && cores >= 12 ? std::min(8u, cores / 2) : 4u;
    const auto count = pixels < 1'000'000 ? 1u :
        std::clamp(ScopedDecodeThreadLimit::Cap(cores), 1u, limit);
    std::array<std::jthread, 7> helpers;
    std::size_t first = 0;
    try {
        for (unsigned i = 1; i < count; ++i) {
            const auto end = groups * i / count;
            helpers[i - 1] = std::jthread(work, first, end);
            first = end;
        }
    } catch (const std::system_error&) {
        // Finish all unstarted groups on this thread.
    } catch (const std::bad_alloc&) {
    }
    work(first, groups);
}

}  // namespace

FrameBuffer RestoreRawBgra8(const DecodedImage& image) {
    const auto& frame = image.frame;
    if (!image.rawCopy.Valid()) return {};
    auto output = FrameBuffer::Allocate(frame.Width(), frame.Height(), PixelFormat::Bgra8Premultiplied);
    if (!output.Valid() || !RestoreRawBgra8Into(image,
        {reinterpret_cast<std::uint8_t*>(output.Data()), output.SizeBytes()}, false)) return {};
    return output;
}

bool RestoreRawBgra8Into(const DecodedImage& image, std::span<std::uint8_t> output, bool bottomUp) {
    const auto& frame = image.frame;
    if (!frame.Valid() || frame.Format() != PixelFormat::Rgba16FloatPremultiplied ||
        frame.Width() != image.sourceWidth || frame.Height() != image.sourceHeight ||
        (image.flags & (kImageFlagDownscaled | kImageFlagEmbeddedPreview)) != 0) return {};
    const auto pixels = frame.SizeBytes() / 8;
    if (image.rawCopy.Size() != (pixels + 7) / 8 * 3 || output.size() != pixels * 4) return false;
    const std::size_t width = frame.Width();
    const auto* bits = reinterpret_cast<const std::uint8_t*>(image.rawCopy.Data());
    const auto* floor = RawSrgbFloor().data();
    RawGroups(pixels, [&](std::size_t first, std::size_t end) {
        const auto* src = reinterpret_cast<const std::uint16_t*>(frame.Data()) + first * 32;
        const auto limit = std::min(end * 8, pixels);
        for (auto p = first * 8; p < limit;) {
            const auto row = p / width;
            const auto stop = std::min(limit, (row + 1) * width);
            const auto offset = bottomUp ? pixels - (row + 1) * width + (p % width) : p;
            auto* dst = output.data() + offset * 4;
            // A correction group may straddle two rows, even inside a band.
            while (p < stop) {
                const auto* b = bits + p / 8 * 3;
                unsigned mask = (b[0] | (b[1] << 8) | (b[2] << 16)) >> (3 * (p % 8));
                const auto next = std::min(stop, (p | 7) + 1);
                for (; p < next; ++p, mask >>= 3, src += 4, dst += 4) {
                    dst[0] = static_cast<std::uint8_t>(floor[src[2]] + ((mask >> 2) & 1));
                    dst[1] = static_cast<std::uint8_t>(floor[src[1]] + ((mask >> 1) & 1));
                    dst[2] = static_cast<std::uint8_t>(floor[src[0]] + (mask & 1));
                    dst[3] = 255;
                }
            }
        }
    });
    return true;
}

FrameBuffer ApplyRawToneCurve(const std::uint16_t* rgb16, std::uint32_t width, std::uint32_t height,
                              const RawToneCurve& curve, bool toScRgb, CancellationToken cancel,
                              PageAlignedBuffer* rawCopy) {
    if (rawCopy) rawCopy->Reset();
    if (rgb16 == nullptr || width == 0 || height == 0) {
        return {};
    }
    FrameBuffer frame =
        FrameBuffer::Allocate(width, height, toScRgb ? PixelFormat::Rgba16FloatPremultiplied : PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        return {};
    }

    try {
        if (toScRgb) {
            std::vector<std::uint16_t> lutR(65536);
            std::vector<std::uint16_t> lutG(65536);
            std::vector<std::uint16_t> lutB(65536);
            const auto pixels = frame.SizeBytes() / 8;
            bool exact = rawCopy != nullptr;
            const auto* floor = rawCopy ? RawSrgbFloor().data() : nullptr;
            const auto encode = [&](float lin, unsigned channel) {
                const auto u = curve.EvalPerceptual(LinearToSrgb(Clamp01(lin * curve.channelGain[channel])));
                const auto h = FloatToHalf(Clamp01(SrgbToLinear(u)));
                if (!exact) return h;
                const int delta = static_cast<int>(u * 255.0f + 0.5f) - floor[h];
                if (delta < 0 || delta > 1) {
                    exact = false;
                    return h;
                }
                // The sign bit is unused in this nonnegative LUT. Separate
                // it before writing the unmodified FP16 display pixels.
                return static_cast<std::uint16_t>(h | (delta << 15));
            };
            for (std::uint32_t i = 0; i < 65536; ++i) {
                const float lin = static_cast<float>(i) * kInv65535;
                lutR[i] = encode(lin, 0);
                lutG[i] = encode(lin, 1);
                lutB[i] = encode(lin, 2);
            }
            const std::uint16_t halfOne = FloatToHalf(1.0f);
            auto corrections = PageAlignedBuffer::Allocate(exact ? (pixels + 7) / 8 * 3 : 0);
            auto* bits = reinterpret_cast<std::uint8_t*>(corrections.Data());
            RawGroups(pixels, [&](std::size_t first, std::size_t end) {
                const auto* src = rgb16 + first * 24;
                auto* dst = reinterpret_cast<std::uint16_t*>(frame.Data()) + first * 32;
                if (!bits) {
                    // Previews and memory-pressure fallback need no mask packing.
                    const auto limit = std::min(pixels, end * 8);
                    for (auto p = first * 8; p < limit; ++p, src += 3, dst += 4) {
                        if ((p & 32767u) == 0 && cancel.IsCancelled()) return;
                        dst[0] = lutR[src[0]] & 0x7fff;
                        dst[1] = lutG[src[1]] & 0x7fff;
                        dst[2] = lutB[src[2]] & 0x7fff;
                        dst[3] = halfOne;
                    }
                    return;
                }
                for (auto g = first; g < end; ++g) {
                    if ((g & 4095u) == 0 && cancel.IsCancelled()) return;
                    unsigned mask = 0;
                    const auto n = std::min<std::size_t>(8, pixels - g * 8);
                    for (std::size_t i = 0; i < n; ++i, src += 3, dst += 4) {
                        const unsigned r = lutR[src[0]], green = lutG[src[1]], b = lutB[src[2]];
                        dst[0] = static_cast<std::uint16_t>(r & 0x7fff);
                        dst[1] = static_cast<std::uint16_t>(green & 0x7fff);
                        dst[2] = static_cast<std::uint16_t>(b & 0x7fff);
                        dst[3] = halfOne;
                        mask |= ((r >> 15) | ((green >> 15) << 1) | ((b >> 15) << 2)) << (3 * i);
                    }
                    bits[g * 3] = static_cast<std::uint8_t>(mask);
                    bits[g * 3 + 1] = static_cast<std::uint8_t>(mask >> 8);
                    bits[g * 3 + 2] = static_cast<std::uint8_t>(mask >> 16);
                }
            });
            if (cancel.IsCancelled()) return {};
            if (rawCopy) *rawCopy = std::move(corrections);
        } else {
            std::vector<std::uint8_t> lutR(65536);
            std::vector<std::uint8_t> lutG(65536);
            std::vector<std::uint8_t> lutB(65536);
            for (std::uint32_t i = 0; i < 65536; ++i) {
                const float lin = static_cast<float>(i) * kInv65535;
                const float uR = curve.EvalPerceptual(LinearToSrgb(Clamp01(lin * curve.channelGain[0])));
                const float uG = curve.EvalPerceptual(LinearToSrgb(Clamp01(lin * curve.channelGain[1])));
                const float uB = curve.EvalPerceptual(LinearToSrgb(Clamp01(lin * curve.channelGain[2])));
                lutR[i] = static_cast<std::uint8_t>(uR * 255.0f + 0.5f);
                lutG[i] = static_cast<std::uint8_t>(uG * 255.0f + 0.5f);
                lutB[i] = static_cast<std::uint8_t>(uB * 255.0f + 0.5f);
            }
            for (std::uint32_t y = 0; y < height; ++y) {
                if ((y & 63u) == 0 && cancel.IsCancelled()) {
                    return {};
                }
                const std::uint16_t* src = rgb16 + static_cast<std::size_t>(y) * width * 3;
                auto* dst = reinterpret_cast<std::uint8_t*>(frame.Row(y));
                for (std::uint32_t x = 0; x < width; ++x, src += 3, dst += 4) {
                    dst[0] = lutB[src[2]];
                    dst[1] = lutG[src[1]];
                    dst[2] = lutR[src[0]];
                    dst[3] = 255;
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return {};
    }
    return frame;
}

}  // namespace yaiv::core
