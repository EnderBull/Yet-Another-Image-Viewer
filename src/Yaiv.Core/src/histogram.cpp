// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/histogram.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {
namespace {

// Half-float bit pattern -> bucket, built once (64 KiB).
const std::vector<std::uint8_t>& HalfBinTable() {
    static const std::vector<std::uint8_t> table = [] {
        std::vector<std::uint8_t> t(65536);
        for (std::uint32_t h = 0; h < 65536; ++h) {
            t[h] = HistogramBinOfLinear(HalfToFloat(static_cast<std::uint16_t>(h)));
        }
        return t;
    }();
    return table;
}

std::uint8_t Unpremultiply8(std::uint8_t c, std::uint8_t a) noexcept {
    const std::uint32_t v = (static_cast<std::uint32_t>(c) * 255u + a / 2u) / a;
    return static_cast<std::uint8_t>(std::min<std::uint32_t>(v, 255u));
}

void Count(Histogram& h, std::uint8_t r, std::uint8_t g, std::uint8_t b) noexcept {
    ++h.red[r];
    ++h.green[g];
    ++h.blue[b];
    ++h.luma[HistogramLuma(r, g, b)];
    ++h.samples;
}

}  // namespace

void LuminanceAccumulator::Add(double value) noexcept {
    if (!std::isfinite(value)) {
        return;
    }
    if (stats_.count == 0 && blockCount_ == 0) {
        stats_.minimum = stats_.maximum = value;
    }
    stats_.minimum = std::min(stats_.minimum, value);
    stats_.maximum = std::max(stats_.maximum, value);
    if (blockCount_ == 0) {
        origin_ = value;
    }
    const double delta = value - origin_;
    sum_ += delta;
    squares_ += delta * delta;
    if (++blockCount_ == 1024) {
        Flush();
    }
}

void LuminanceAccumulator::Flush() noexcept {
    if (blockCount_ == 0) {
        return;
    }
    const double blockMean = origin_ + sum_ / blockCount_;
    const double delta = blockMean - stats_.mean;
    const auto total = stats_.count + blockCount_;
    const double fraction = static_cast<double>(blockCount_) / static_cast<double>(total);
    m2_ += std::max(0.0, squares_ - sum_ * sum_ / blockCount_) +
           delta * delta * static_cast<double>(stats_.count) * fraction;
    stats_.mean += delta * fraction;
    stats_.count = total;
    blockCount_ = 0;
    sum_ = squares_ = 0.0;
}

LuminanceStats LuminanceAccumulator::Finish() noexcept {
    Flush();
    if (stats_.count != 0) {
        stats_.deviation = std::sqrt(m2_ / static_cast<double>(stats_.count));
    }
    return stats_;
}

LuminanceStats ComputeLuminance(const FrameBuffer& frame, CancellationToken cancel) {
    if (!frame.Valid()) {
        return {};
    }
    static const auto linear = [] {
        std::array<float, 256> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            values[i] = SrgbToLinear(static_cast<float>(i) / 255.0f);
        }
        return values;
    }();
    LuminanceAccumulator tally;
    for (std::uint32_t y = 0; y < frame.Height(); ++y) {
        if (cancel.IsCancelled()) {
            return {};
        }
        if (frame.Format() == PixelFormat::Bgra8Premultiplied) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(frame.Row(y));
            for (std::uint32_t x = 0; x < frame.Width(); ++x, p += 4) {
                const auto a = p[3];
                if (a != 0) {
                    const auto r = a == 255 ? p[2] : Unpremultiply8(p[2], a);
                    const auto g = a == 255 ? p[1] : Unpremultiply8(p[1], a);
                    const auto b = a == 255 ? p[0] : Unpremultiply8(p[0], a);
                    tally.Add(0.2126 * linear[r] + 0.7152 * linear[g] + 0.0722 * linear[b]);
                }
            }
        } else if (frame.Format() == PixelFormat::Rgba16FloatPremultiplied) {
            const auto* row = frame.Row(y);
            for (std::uint32_t x = 0; x < frame.Width(); ++x) {
                std::uint16_t p[4];
                std::memcpy(p, row + static_cast<std::size_t>(x) * sizeof(p), sizeof(p));
                const double a = HalfToFloat(p[3]);
                if (a > 0 && std::isfinite(a)) {
                    const double value = (0.2126 * HalfToFloat(p[0]) + 0.7152 * HalfToFloat(p[1]) +
                                          0.0722 * HalfToFloat(p[2])) / a;
                    tally.Add(std::isfinite(value) ? std::max(0.0, value) : value);
                }
            }
        }
    }
    return tally.Finish();
}

std::uint32_t HistogramSampleStep(std::uint32_t width, std::uint32_t height, std::size_t maxSamples) noexcept {
    if (width == 0 || height == 0 || maxSamples == 0) {
        return 1;
    }
    const double pixels = static_cast<double>(width) * static_cast<double>(height);
    if (pixels <= static_cast<double>(maxSamples)) {
        return 1;
    }
    auto step = static_cast<std::uint32_t>(std::ceil(std::sqrt(pixels / static_cast<double>(maxSamples))));
    step = std::max<std::uint32_t>(step, 1);
    // sqrt rounding: grow until the grid really fits.
    while (static_cast<double>((width + step - 1) / step) * static_cast<double>((height + step - 1) / step) >
           static_cast<double>(maxSamples)) {
        ++step;
    }
    return step;
}

std::uint8_t HistogramBinOfLinear(float linear) noexcept {
    if (!(linear > 0.0f)) {
        return 0;  // negative, zero and NaN
    }
    if (linear >= 1.0f) {
        return 255;
    }
    const float encoded = LinearToSrgb(linear);
    const long bin = std::lround(encoded * 255.0f);
    return static_cast<std::uint8_t>(std::clamp<long>(bin, 0, 255));
}

Histogram ComputeHistogram(const FrameBuffer& frame, std::size_t maxSamples) {
    Histogram h;
    if (!frame.Valid() || frame.Width() == 0 || frame.Height() == 0) {
        return h;
    }
    const std::uint32_t step = HistogramSampleStep(frame.Width(), frame.Height(), maxSamples);
    h.stepX = step;
    h.stepY = step;
    const std::uint32_t x0 = step / 2;
    const std::uint32_t y0 = step / 2;

    if (frame.Format() == PixelFormat::Bgra8Premultiplied) {
        for (std::uint32_t y = std::min(y0, frame.Height() - 1); y < frame.Height(); y += step) {
            const std::byte* row = frame.Row(y);
            for (std::uint32_t x = std::min(x0, frame.Width() - 1); x < frame.Width(); x += step) {
                const auto* p = reinterpret_cast<const std::uint8_t*>(row) + static_cast<std::size_t>(x) * 4u;
                const std::uint8_t a = p[3];
                if (a == 0) {
                    continue;
                }
                if (a == 255) {
                    Count(h, p[2], p[1], p[0]);
                } else {
                    Count(h, Unpremultiply8(p[2], a), Unpremultiply8(p[1], a), Unpremultiply8(p[0], a));
                }
            }
        }
        return h;
    }

    if (frame.Format() == PixelFormat::Rgba16FloatPremultiplied) {
        const std::vector<std::uint8_t>& table = HalfBinTable();
        constexpr std::uint16_t kHalfOne = 0x3C00;
        for (std::uint32_t y = std::min(y0, frame.Height() - 1); y < frame.Height(); y += step) {
            const std::byte* row = frame.Row(y);
            for (std::uint32_t x = std::min(x0, frame.Width() - 1); x < frame.Width(); x += step) {
                std::uint16_t px[4];
                std::memcpy(px, row + static_cast<std::size_t>(x) * 8u, sizeof px);
                if (px[3] == kHalfOne) {
                    Count(h, table[px[0]], table[px[1]], table[px[2]]);
                    continue;
                }
                const float a = HalfToFloat(px[3]);
                if (!(a > 0.0f)) {
                    continue;
                }
                const float inv = a >= 1.0f ? 1.0f : 1.0f / a;
                Count(h, HistogramBinOfLinear(HalfToFloat(px[0]) * inv), HistogramBinOfLinear(HalfToFloat(px[1]) * inv),
                      HistogramBinOfLinear(HalfToFloat(px[2]) * inv));
            }
        }
    }
    return h;
}

}  // namespace yaiv::core
