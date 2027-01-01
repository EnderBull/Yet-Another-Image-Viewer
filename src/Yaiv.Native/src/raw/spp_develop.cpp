// SPDX-License-Identifier: GPL-3.0-or-later
#include "raw/spp_develop.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

#include "yaiv/core/color_transfer.h"

namespace yaiv::native::raw {
namespace {

constexpr float kInv255 = 1.0f / 255.0f;
constexpr float kInv65535 = 1.0f / 65535.0f;
constexpr float kWorkingScale = 0.08f;           // 16-bit linear RGB -> SPP working units
constexpr float kLumaR = 0.2126f;
constexpr float kLumaG = 0.7152f;
constexpr float kLumaB = 0.0722f;
constexpr float kOffset = 5.0f / 32766.0f;      // the measured +5 in luminance units
constexpr float kMix = 0.1945982426404953f;     // directional/raw luminance blend
constexpr float kContrast = 8.0f / 3.0f;        // reciprocal local-contrast expansion
constexpr float kClipFraction = 0.35f;          // maximum detail increment
constexpr float kClipAbsolute = 1000.0f / 32766.0f;
constexpr int kBaseRadius = 3;
constexpr float kBaseEpsilon = 0.00002f;
constexpr int kChromaRadius = 1;
constexpr float kChromaEpsilon = 0.00002f;
constexpr int kFilterRadius = 1;
constexpr float kFilterEpsilon = 0.0000005f;

float Clamp(float v, float lo, float hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Separable moving box mean. Clamping at the border is deterministic and keeps
// the same filter footprint for the whole image, including the last row/column.
bool BoxBlur(const float* src, float* dst, std::uint32_t width, std::uint32_t height, int radius,
             float* scratch, const core::CancellationToken& cancel) {
    if (!src || !dst || !scratch || !width || !height || radius < 0) return false;
    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    const int span = radius * 2 + 1;
    const float inv = 1.0f / static_cast<float>(span);
    auto clampIndex = [](int i, int n) noexcept { return i < 0 ? 0 : (i >= n ? n - 1 : i); };

    for (int y = 0; y < h; ++y) {
        if ((y & 63) == 0 && cancel.IsCancelled()) return false;
        const float* row = src + static_cast<std::size_t>(y) * width;
        float* out = scratch + static_cast<std::size_t>(y) * width;
        float sum = 0.0f;
        for (int k = -radius; k <= radius; ++k) sum += row[clampIndex(k, w)];
        for (int x = 0; x < w; ++x) {
            out[x] = sum * inv;
            sum += row[clampIndex(x + radius + 1, w)] - row[clampIndex(x - radius, w)];
        }
    }

    std::vector<float> sums(static_cast<std::size_t>(width));
    for (int y = -radius; y <= radius; ++y) {
        const float* row = scratch + static_cast<std::size_t>(clampIndex(y, h)) * width;
        for (std::uint32_t x = 0; x < width; ++x) sums[x] += row[x];
    }
    for (int y = 0; y < h; ++y) {
        if ((y & 63) == 0 && cancel.IsCancelled()) return false;
        float* out = dst + static_cast<std::size_t>(y) * width;
        for (std::uint32_t x = 0; x < width; ++x) out[x] = sums[x] * inv;
        const float* add = scratch + static_cast<std::size_t>(clampIndex(y + radius + 1, h)) * width;
        const float* sub = scratch + static_cast<std::size_t>(clampIndex(y - radius, h)) * width;
        for (std::uint32_t x = 0; x < width; ++x) sums[x] += add[x] - sub[x];
    }
    return true;
}

// Self-guided edge-preserving filter (He et al.). The same linear-time box
// means are shared with the base/chroma separation below.
bool GuidedFilterSelf(const std::vector<float>& input, std::uint32_t width, std::uint32_t height,
                      int radius, float eps, const core::CancellationToken& cancel,
                      std::vector<float>& output) {
    const std::size_t count = input.size();
    std::vector<float> mean(count), work(count), scratch(count);
    if (!BoxBlur(input.data(), mean.data(), width, height, radius, scratch.data(), cancel)) return false;
    for (std::size_t i = 0; i < count; ++i) work[i] = input[i] * input[i];
    if (!BoxBlur(work.data(), work.data(), width, height, radius, scratch.data(), cancel)) return false;
    for (std::size_t i = 0; i < count; ++i) {
        const float variance = std::max(0.0f, work[i] - mean[i] * mean[i]);
        const float a = variance / (variance + eps);
        work[i] = mean[i] * (1.0f - a);
        mean[i] = a;
    }
    if (!BoxBlur(mean.data(), mean.data(), width, height, radius, scratch.data(), cancel)) return false;
    if (!BoxBlur(work.data(), work.data(), width, height, radius, scratch.data(), cancel)) return false;
    output.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        output[i] = mean[i] * input[i] + work[i];
    }
    return true;
}

// Edge-guided filter with a separate guide and input. Used at half resolution
// for the colour ratios, where chroma is low-frequency and a luminance step
// must not bleed a tint into a bright line.
bool GuidedFilter(const std::vector<float>& guide, const std::vector<float>& input,
                  std::uint32_t width, std::uint32_t height, int radius, float eps,
                  const core::CancellationToken& cancel, std::vector<float>& output) {
    const std::size_t count = guide.size();
    std::vector<float> meanI(count), meanP(count), corr(count), a(count), b(count), scratch(count);
    if (!BoxBlur(guide.data(), meanI.data(), width, height, radius, scratch.data(), cancel)) return false;
    for (std::size_t i = 0; i < count; ++i) corr[i] = guide[i] * guide[i];
    if (!BoxBlur(corr.data(), corr.data(), width, height, radius, scratch.data(), cancel)) return false;
    for (std::size_t i = 0; i < count; ++i) corr[i] = std::max(0.0f, corr[i] - meanI[i] * meanI[i]);
    if (!BoxBlur(input.data(), meanP.data(), width, height, radius, scratch.data(), cancel)) return false;
    for (std::size_t i = 0; i < count; ++i) a[i] = guide[i] * input[i];
    if (!BoxBlur(a.data(), a.data(), width, height, radius, scratch.data(), cancel)) return false;
    for (std::size_t i = 0; i < count; ++i) {
        const float cov = a[i] - meanI[i] * meanP[i];
        a[i] = cov / (corr[i] + eps);
        b[i] = meanP[i] - a[i] * meanI[i];
    }
    if (!BoxBlur(a.data(), a.data(), width, height, radius, scratch.data(), cancel)) return false;
    if (!BoxBlur(b.data(), b.data(), width, height, radius, scratch.data(), cancel)) return false;
    output.resize(count);
    for (std::size_t i = 0; i < count; ++i) output[i] = a[i] * guide[i] + b[i];
    return true;
}

float SampleBilinear(const std::vector<float>& plane, std::uint32_t width, std::uint32_t height,
                     float x, float y) {
    x = std::clamp(x, 0.0f, static_cast<float>(width - 1));
    y = std::clamp(y, 0.0f, static_cast<float>(height - 1));
    const auto x0 = static_cast<std::uint32_t>(x);
    const auto y0 = static_cast<std::uint32_t>(y);
    const auto x1 = std::min(x0 + 1, width - 1);
    const auto y1 = std::min(y0 + 1, height - 1);
    const float tx = x - static_cast<float>(x0);
    const float ty = y - static_cast<float>(y0);
    const auto at = [&](std::uint32_t px, std::uint32_t py) {
        return plane[static_cast<std::size_t>(py) * width + px];
    };
    const float top = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * tx;
    const float bottom = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * tx;
    return top + (bottom - top) * ty;
}

bool Solve3x3(const double a[3][3], const double b[3], double out[3]) {
    double m[3][4] = {};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) m[r][c] = a[r][c];
        m[r][3] = b[r];
    }
    for (int col = 0; col < 3; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 3; ++r) {
            if (std::fabs(m[r][col]) > std::fabs(m[pivot][col])) pivot = r;
        }
        if (std::fabs(m[pivot][col]) < 1e-12) return false;
        if (pivot != col) {
            for (int c = col; c < 4; ++c) std::swap(m[pivot][c], m[col][c]);
        }
        const double divisor = m[col][col];
        for (int c = col; c < 4; ++c) m[col][c] /= divisor;
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            const double factor = m[r][col];
            if (factor == 0.0) continue;
            for (int c = col; c < 4; ++c) m[r][c] -= factor * m[col][c];
        }
    }
    for (int r = 0; r < 3; ++r) out[r] = m[r][3];
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

}  // namespace

bool FitPreviewColorMatrix(const std::uint16_t* rgb, std::uint32_t width, std::uint32_t height,
                           const core::FrameBuffer& preview, SppColorMatrix& matrix) {
    if (!rgb || width < 16 || height < 16 || !preview.Valid() ||
        preview.Format() != core::PixelFormat::Bgra8Premultiplied || preview.Width() < 24 ||
        preview.Height() < 24)
        return false;

    const double srcAspect = static_cast<double>(width) / height;
    const double refAspect = static_cast<double>(preview.Width()) / preview.Height();
    double srcW = width, srcH = height, refW = preview.Width(), refH = preview.Height();
    if (srcAspect > refAspect * 1.01) {
        srcW = srcH * refAspect;
    } else if (refAspect > srcAspect * 1.01) {
        refW = refH * srcAspect;
    }
    srcW *= 0.92;
    srcH *= 0.92;
    refW *= 0.92;
    refH *= 0.92;
    const double srcX0 = (width - srcW) * 0.5;
    const double srcY0 = (height - srcH) * 0.5;
    const double refX0 = (preview.Width() - refW) * 0.5;
    const double refY0 = (preview.Height() - refH) * 0.5;

    constexpr std::uint32_t kGridX = 96;
    constexpr std::uint32_t kGridY = 64;
    double normal[3][3] = {};
    double rhs[3][3] = {};
    std::uint32_t samples = 0;
    for (std::uint32_t gy = 0; gy < kGridY; ++gy) {
        const double ty = (static_cast<double>(gy) + 0.5) / kGridY;
        const auto sy = static_cast<std::uint32_t>(
            std::clamp(srcY0 + ty * srcH, 0.0, static_cast<double>(height - 1)));
        const auto ry = static_cast<std::uint32_t>(
            std::clamp(refY0 + ty * refH, 0.0, static_cast<double>(preview.Height() - 1)));
        const auto* refRow = reinterpret_cast<const std::uint8_t*>(preview.Row(ry));
        for (std::uint32_t gx = 0; gx < kGridX; ++gx) {
            const double tx = (static_cast<double>(gx) + 0.5) / kGridX;
            const auto sx = static_cast<std::uint32_t>(
                std::clamp(srcX0 + tx * srcW, 0.0, static_cast<double>(width - 1)));
            const auto rx = static_cast<std::uint32_t>(
                std::clamp(refX0 + tx * refW, 0.0, static_cast<double>(preview.Width() - 1)));
            float s[3] = {};
            int n = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                const int yy = std::clamp(static_cast<int>(sy) + dy, 0, static_cast<int>(height) - 1);
                for (int dx = -1; dx <= 1; ++dx) {
                    const int xx = std::clamp(static_cast<int>(sx) + dx, 0, static_cast<int>(width) - 1);
                    const std::size_t at = (static_cast<std::size_t>(yy) * width + xx) * 3;
                    s[0] += rgb[at];
                    s[1] += rgb[at + 1];
                    s[2] += rgb[at + 2];
                    ++n;
                }
            }
            for (float& value : s) value /= n * 65535.0f;
            const auto* rp = refRow + static_cast<std::size_t>(rx) * 4;
            const double rr = core::SrgbToLinear(rp[2] * kInv255);
            const double rg = core::SrgbToLinear(rp[1] * kInv255);
            const double rb = core::SrgbToLinear(rp[0] * kInv255);
            const double target[3] = {rr, rg, rb};
            const double targetMean = (rr + rg + rb) / 3.0;
            const double sourceMean = (s[0] + s[1] + s[2]) / 3.0;
            if (targetMean <= 0.003 || targetMean >= 0.7 || sourceMean <= 0.005) continue;
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) {
                    normal[i][j] += static_cast<double>(s[i]) * s[j];
                    rhs[i][j] += static_cast<double>(s[i]) * target[j];
                }
            }
            ++samples;
        }
    }
    if (samples < 128) return false;
    for (int i = 0; i < 3; ++i) normal[i][i] += 1e-9;
    SppColorMatrix fitted;
    for (int out = 0; out < 3; ++out) {
        const double b[3] = {rhs[0][out], rhs[1][out], rhs[2][out]};
        double x[3];
        if (!Solve3x3(normal, b, x)) return false;
        for (int in = 0; in < 3; ++in) {
            // SD10's three layers are nearly co-linear; its camera-rendered
            // thumbnail still contains usable colour, but the inverse needs
            // larger cross-channel coefficients than the Quattro profiles.
            if (std::fabs(x[in]) > 16.0) return false;
            fitted.value[out * 3 + in] = static_cast<float>(x[in]);
        }
    }
    matrix = fitted;
    return true;
}

void ApplyColorMatrix(std::uint16_t* rgb, std::uint32_t width, std::uint32_t height,
                      const SppColorMatrix& matrix) {
    if (!rgb || !width || !height) return;
    const std::size_t count = static_cast<std::size_t>(width) * height;
    for (std::size_t i = 0; i < count; ++i) {
        const float in[3] = {rgb[i * 3] * kInv65535, rgb[i * 3 + 1] * kInv65535,
                             rgb[i * 3 + 2] * kInv65535};
        for (int out = 0; out < 3; ++out) {
            const float* row = matrix.value + out * 3;
            const float value = row[0] * in[0] + row[1] * in[1] + row[2] * in[2];
            rgb[i * 3 + out] = static_cast<std::uint16_t>(Clamp(value, 0.0f, 1.0f) * 65535.0f + 0.5f);
        }
    }
}

float SppContrastGain(float ratio, float contrast) noexcept {
    ratio = std::max(ratio, 1e-8f);
    return ratio >= 1.0f
        ? 1.0f + (ratio - 1.0f) * contrast
        : 1.0f / (1.0f + (1.0f / ratio - 1.0f) * contrast);
}

bool DevelopFoveon(std::uint16_t* rgb, std::uint32_t width, std::uint32_t height,
                   const core::CancellationToken& cancel, const SppDevelopOptions& options) {
    if (!rgb || !width || !height || width > (1ull << 20) || height > (1ull << 20)) return false;
    if (cancel.IsCancelled()) return false;

    const std::size_t count = static_cast<std::size_t>(width) * height;
    constexpr float inv16 = 1.0f / 65535.0f;
    const bool applyDetail = options.sharpness > 0.0f;
    const float contrast = std::max(0.0f, kContrast * options.contrast);

    std::vector<float> luma(count);
    std::vector<float> denoised;
    std::vector<float> base;
    std::vector<float> weight;
    std::array<std::vector<float>, 3> color;
    std::vector<float> scratch(count);

    for (std::size_t i = 0; i < count; ++i) {
        const float r = rgb[i * 3] * (inv16 * kWorkingScale);
        const float g = rgb[i * 3 + 1] * (inv16 * kWorkingScale);
        const float b = rgb[i * 3 + 2] * (inv16 * kWorkingScale);
        luma[i] = kLumaR * r + kLumaG * g + kLumaB * b;
    }
    denoised = luma;
    if (!BoxBlur(denoised.data(), denoised.data(), width, height, 1, scratch.data(), cancel)) return false;
    if (!BoxBlur(denoised.data(), denoised.data(), width, height, 1, scratch.data(), cancel)) return false;
    if (!GuidedFilterSelf(denoised, width, height, kBaseRadius, kBaseEpsilon, cancel, base)) return false;

    // Direction-aware luminance. The reference pipeline weights this branch at
    // 19.46%; keeping it separate from the base preserves edge direction.
    if (!GuidedFilterSelf(luma, width, height, kFilterRadius, kFilterEpsilon, cancel, weight)) return false;
    for (std::size_t i = 0; i < count; ++i) {
        weight[i] = (weight[i] + kOffset) / (base[i] + kOffset);
    }

    // Keep the full-resolution luminance, but stabilise colour ratios first.
    // Chroma is smoothed on a half-resolution grid with luminance as guide.
    // This is the high-frequency-preserving part of the joint denoise: dark
    // neighbours cannot tint a bright edge, while colour noise within a flat
    // patch is averaged out before the luminance detail is restored.
    const std::uint32_t lowWidth = (width + 1) / 2;
    const std::uint32_t lowHeight = (height + 1) / 2;
    std::vector<float> lowGuide(static_cast<std::size_t>(lowWidth) * lowHeight);
    for (std::uint32_t y = 0; y < lowHeight; ++y) {
        for (std::uint32_t x = 0; x < lowWidth; ++x) {
            float sum = 0.0f;
            int samples = 0;
            for (std::uint32_t dy = 0; dy < 2 && y * 2 + dy < height; ++dy) {
                for (std::uint32_t dx = 0; dx < 2 && x * 2 + dx < width; ++dx) {
                    sum += luma[static_cast<std::size_t>(y * 2 + dy) * width + x * 2 + dx];
                    ++samples;
                }
            }
            lowGuide[static_cast<std::size_t>(y) * lowWidth + x] = sum / static_cast<float>(samples);
        }
    }
    for (int c = 0; c < 3; ++c) {
        std::vector<float> lowRatio(static_cast<std::size_t>(lowWidth) * lowHeight);
        for (std::uint32_t y = 0; y < lowHeight; ++y) {
            for (std::uint32_t x = 0; x < lowWidth; ++x) {
                float channelSum = 0.0f;
                float lumaSum = 0.0f;
                for (std::uint32_t dy = 0; dy < 2 && y * 2 + dy < height; ++dy) {
                    for (std::uint32_t dx = 0; dx < 2 && x * 2 + dx < width; ++dx) {
                        const std::size_t at = static_cast<std::size_t>(y * 2 + dy) * width + x * 2 + dx;
                        channelSum += rgb[at * 3 + c] * (inv16 * kWorkingScale);
                        lumaSum += luma[at];
                    }
                }
                lowRatio[static_cast<std::size_t>(y) * lowWidth + x] =
                    channelSum / std::max(lumaSum, 1e-8f);
            }
        }
        std::vector<float> lowSmooth;
        if (!GuidedFilter(lowGuide, lowRatio, lowWidth, lowHeight, kChromaRadius, kChromaEpsilon,
                          cancel, lowSmooth))
            return false;
        color[c].resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t x = static_cast<std::uint32_t>(i % width);
            const std::uint32_t y = static_cast<std::uint32_t>(i / width);
            const float ratio = SampleBilinear(lowSmooth, lowWidth, lowHeight,
                                               (static_cast<float>(x) + 0.5f) * 0.5f - 0.5f,
                                               (static_cast<float>(y) + 0.5f) * 0.5f - 0.5f);
            color[c][i] = base[i] * std::max(ratio, 0.0f);
        }
    }
    if (cancel.IsCancelled()) return false;

    // Two branches share the measured base and luminance ratios:
    //   T = C * g(r)                         local contrast, reciprocal on the dark side
    //   detail = V - mean3x3(V), V = sum(C) * W   pre-enhancement high frequency
    std::vector<float> detail(count);
    for (std::size_t i = 0; i < count; ++i) {
        const float ratioRaw = (denoised[i] + kOffset) / (base[i] + kOffset);
        const float ratio = (1.0f - kMix) * ratioRaw + kMix * weight[i];
        const float gain = SppContrastGain(ratio, contrast);
        const float sum = color[0][i] + color[1][i] + color[2][i];
        detail[i] = sum * weight[i];
        color[0][i] *= gain;
        color[1][i] *= gain;
        color[2][i] *= gain;
    }

    std::vector<float>().swap(base);
    std::vector<float>().swap(weight);
    std::vector<float>().swap(denoised);
    if (applyDetail) {
        for (std::size_t i = 0; i < count; ++i) luma[i] = detail[i];
        if (!BoxBlur(luma.data(), luma.data(), width, height, 1, scratch.data(), cancel)) return false;
        for (std::size_t i = 0; i < count; ++i) detail[i] -= luma[i];
    }
    if (cancel.IsCancelled()) return false;

    const float outScale = 65535.0f / kWorkingScale;
    for (std::size_t i = 0; i < count; ++i) {
        const float sum = color[0][i] + color[1][i] + color[2][i];
        float factor = 1.0f;
        if (applyDetail && sum > 1e-8f) {
            const float limit = std::min(kClipFraction * sum, kClipAbsolute);
            const float delta = Clamp(options.sharpness * detail[i], -limit, limit);
            factor = 1.0f + delta / sum;
        }
        for (int c = 0; c < 3; ++c) {
            const float value = color[c][i] * factor * outScale;
            rgb[i * 3 + c] = static_cast<std::uint16_t>(Clamp(value, 0.0f, 65535.0f) + 0.5f);
        }
    }
    return true;
}

}  // namespace yaiv::native::raw
