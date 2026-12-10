// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/fits_stretch.h"
#include "yaiv/core/histogram.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>

#include "yaiv/core/pixel_pack.h"

namespace yaiv::core {

namespace {

// 2x2 CFA cell, row major: [y0x0, y0x1, y1x0, y1x1], 0 = R, 1 = G, 2 = B.
using Cell = std::array<int, 4>;

Cell CellOf(BayerPattern p) noexcept {
    switch (p) {
        case BayerPattern::Rggb: return {0, 1, 1, 2};
        case BayerPattern::Bggr: return {2, 1, 1, 0};
        case BayerPattern::Grbg: return {1, 0, 2, 1};
        case BayerPattern::Gbrg: return {1, 2, 0, 1};
        case BayerPattern::None:
        default: return {1, 1, 1, 1};
    }
}

BayerPattern PatternOf(const Cell& c) noexcept {
    for (BayerPattern p : {BayerPattern::Rggb, BayerPattern::Bggr, BayerPattern::Grbg, BayerPattern::Gbrg}) {
        if (CellOf(p) == c) {
            return p;
        }
    }
    return BayerPattern::None;
}

char Upper(char c) noexcept {
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

std::string_view StripKeyword(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\'' || s.front() == '"' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\'' || s.back() == '"' || s.back() == '\t' ||
                          s.back() == '\0')) {
        s.remove_suffix(1);
    }
    return s;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (Upper(a[i]) != Upper(b[i])) {
            return false;
        }
    }
    return true;
}

// Mirror index without repeating the edge sample (keeps the CFA parity).
std::int64_t Reflect(std::int64_t i, std::int64_t n) noexcept {
    if (n <= 1) {
        return 0;
    }
    if (i < 0) {
        i = -i;
    }
    if (i >= n) {
        i = 2 * n - 2 - i;
    }
    return std::clamp<std::int64_t>(i, 0, n - 1);
}

float Finite(float v) noexcept {
    return std::isfinite(v) ? v : 0.0f;
}

template <class Fetch>
void MalvarPixel(Fetch P, int site, bool redRow, float out[3]) noexcept {
    const float c = P(0, 0);
    const float cross1 = P(-1, 0) + P(1, 0) + P(0, -1) + P(0, 1);
    const float cross2 = P(-2, 0) + P(2, 0) + P(0, -2) + P(0, 2);
    const float diag = P(-1, -1) + P(1, -1) + P(-1, 1) + P(1, 1);
    if (site == 1) {
        // Green site: horizontal neighbours are R (red row) or B (blue row).
        const float horiz = (5.0f * c + 4.0f * (P(-1, 0) + P(1, 0)) - (P(-2, 0) + P(2, 0)) - diag +
                             0.5f * (P(0, -2) + P(0, 2))) * 0.125f;
        const float vert = (5.0f * c + 4.0f * (P(0, -1) + P(0, 1)) - (P(0, -2) + P(0, 2)) - diag +
                            0.5f * (P(-2, 0) + P(2, 0))) * 0.125f;
        out[1] = c;
        out[0] = redRow ? horiz : vert;
        out[2] = redRow ? vert : horiz;
        return;
    }
    const float g = (4.0f * c + 2.0f * cross1 - cross2) * 0.125f;
    const float opposite = (6.0f * c + 2.0f * diag - 1.5f * cross2) * 0.125f;
    out[1] = g;
    out[site] = c;
    out[2 - site] = opposite;
}

}  // namespace

// ---- keywords ------------------------------------------------------------------------

BayerPattern ParseBayerPattern(std::string_view text) noexcept {
    const std::string_view s = StripKeyword(text);
    if (EqualsIgnoreCase(s, "RGGB")) return BayerPattern::Rggb;
    if (EqualsIgnoreCase(s, "BGGR")) return BayerPattern::Bggr;
    if (EqualsIgnoreCase(s, "GRBG")) return BayerPattern::Grbg;
    if (EqualsIgnoreCase(s, "GBRG")) return BayerPattern::Gbrg;
    return BayerPattern::None;
}

BayerPattern ShiftBayerPattern(BayerPattern pattern, std::int64_t xOffset, std::int64_t yOffset) noexcept {
    if (pattern == BayerPattern::None) {
        return pattern;
    }
    const Cell c = CellOf(pattern);
    const std::size_t dx = static_cast<std::size_t>(xOffset & 1);
    const std::size_t dy = static_cast<std::size_t>(yOffset & 1);
    Cell s{};
    for (std::size_t r = 0; r < 2; ++r) {
        for (std::size_t col = 0; col < 2; ++col) {
            s[r * 2 + col] = c[((r + dy) & 1u) * 2 + ((col + dx) & 1u)];
        }
    }
    return PatternOf(s);
}

int BayerColorAt(BayerPattern pattern, std::uint32_t x, std::uint32_t y) noexcept {
    return CellOf(pattern)[(y & 1u) * 2 + (x & 1u)];
}

bool FitsRowsBottomUp(std::string_view rowOrder) noexcept {
    return !EqualsIgnoreCase(StripKeyword(rowOrder), "TOP-DOWN");
}

// ---- statistics & STF ----------------------------------------------------------------------

float Mtf(float m, float x) noexcept {
    if (!(x > 0.0f)) {
        return 0.0f;
    }
    if (x >= 1.0f) {
        return 1.0f;
    }
    if (m == 0.5f) {
        return x;
    }
    if (m <= 0.0f) {
        return 1.0f;
    }
    if (m >= 1.0f) {
        return 0.0f;
    }
    return ((m - 1.0f) * x) / ((2.0f * m - 1.0f) * x - m);
}

ChannelStats ComputeChannelStats(const float* values, std::size_t count, std::size_t maxSamples) {
    ChannelStats s;
    if (values == nullptr || count == 0) {
        return s;
    }
    maxSamples = std::max<std::size_t>(maxSamples, 1);
    const std::size_t step = count > maxSamples ? (count + maxSamples - 1) / maxSamples : 1;
    std::vector<float> sample;
    sample.reserve(std::min(count, maxSamples) + 1);
    float lo = std::numeric_limits<float>::max();
    float hi = std::numeric_limits<float>::lowest();
    for (std::size_t i = 0; i < count; ++i) {
        const float v = values[i];
        if (!std::isfinite(v)) {
            continue;
        }
        lo = std::min(lo, v);
        hi = std::max(hi, v);
        if (i % step == 0) {
            sample.push_back(v);
        }
    }
    if (sample.empty()) {
        return s;
    }
    s.minimum = lo;
    s.maximum = hi;
    s.samples = sample.size();
    const auto mid = sample.begin() + static_cast<std::ptrdiff_t>(sample.size() / 2);
    std::nth_element(sample.begin(), mid, sample.end());
    s.median = *mid;
    for (float& v : sample) {
        v = std::fabs(v - s.median);
    }
    std::nth_element(sample.begin(), mid, sample.end());
    s.mad = *mid;
    return s;
}

StfParams ComputeAutoStf(const ChannelStats& stats, float shadowsClip, float targetBackground) noexcept {
    StfParams p;
    const float median = std::clamp(stats.median, 0.0f, 1.0f);
    const float madn = 1.4826f * stats.mad;
    float c0 = madn > 0.0f ? median + shadowsClip * madn : 0.0f;
    c0 = std::clamp(c0, 0.0f, 1.0f);
    if (c0 >= median) {
        c0 = std::max(0.0f, median - 1e-6f);
    }
    p.shadows = c0;
    const float xb = c0 < 1.0f ? (median - c0) / (1.0f - c0) : 0.0f;
    if (xb > 0.0f && xb < 1.0f) {
        p.midtones = std::clamp(Mtf(targetBackground, xb), 1e-6f, 1.0f - 1e-6f);
    }
    p.highlights = 1.0f;
    return p;
}

float ApplyStf(const StfParams& stf, float x) noexcept {
    if (!(x > stf.shadows)) {
        return 0.0f;
    }
    if (x >= stf.highlights) {
        return 1.0f;
    }
    const float range = stf.highlights - stf.shadows;
    return range > 0.0f ? Mtf(stf.midtones, (x - stf.shadows) / range) : 1.0f;
}

// ---- planes ------------------------------------------------------------------------------------

bool FitsPlanes::Valid() const noexcept {
    if (width == 0 || height == 0 || (channels != 1 && channels != 3)) {
        return false;
    }
    const std::size_t plane = PlaneSize();
    return plane / width == height && data.size() / channels >= plane && data.size() == plane * channels;
}

bool DebayerMalvar(const FitsPlanes& cfa, BayerPattern pattern, FitsPlanes& rgb) {
    if (!cfa.Valid() || cfa.channels != 1 || pattern == BayerPattern::None) {
        return false;
    }
    const std::uint32_t w = cfa.width;
    const std::uint32_t h = cfa.height;
    const std::size_t plane = cfa.PlaneSize();
    try {
        rgb.data.assign(plane * 3, 0.0f);
    } catch (const std::bad_alloc&) {
        return false;
    }
    rgb.width = w;
    rgb.height = h;
    rgb.channels = 3;
    const float* src = cfa.data.data();
    float* r = rgb.data.data();
    float* g = r + plane;
    float* b = g + plane;
    const auto W = static_cast<std::int64_t>(w);
    const auto H = static_cast<std::int64_t>(h);
    for (std::uint32_t y = 0; y < h; ++y) {
        const bool interiorY = y >= 2 && y + 2 < h;
        for (std::uint32_t x = 0; x < w; ++x) {
            const int site = BayerColorAt(pattern, x, y);
            const bool redRow = site == 1 && BayerColorAt(pattern, x ^ 1u, y) == 0;
            float out[3];
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            if (interiorY && x >= 2 && x + 2 < w) {
                const float* c = src + idx;
                auto fetch = [c, w](int dx, int dy) {
                    return Finite(c[static_cast<std::ptrdiff_t>(dy) * static_cast<std::ptrdiff_t>(w) + dx]);
                };
                MalvarPixel(fetch, site, redRow, out);
            } else {
                auto fetch = [&](int dx, int dy) {
                    const std::int64_t xx = Reflect(static_cast<std::int64_t>(x) + dx, W);
                    const std::int64_t yy = Reflect(static_cast<std::int64_t>(y) + dy, H);
                    return Finite(src[static_cast<std::size_t>(yy) * w + static_cast<std::size_t>(xx)]);
                };
                MalvarPixel(fetch, site, redRow, out);
            }
            r[idx] = out[0];
            g[idx] = out[1];
            b[idx] = out[2];
        }
    }
    return true;
}

bool DebayerSuperpixel(const FitsPlanes& cfa, BayerPattern pattern, FitsPlanes& rgb) {
    if (!cfa.Valid() || cfa.channels != 1 || pattern == BayerPattern::None || cfa.width < 2 || cfa.height < 2) {
        return false;
    }
    const std::uint32_t w = cfa.width / 2;
    const std::uint32_t h = cfa.height / 2;
    const std::size_t plane = static_cast<std::size_t>(w) * h;
    try {
        rgb.data.assign(plane * 3, 0.0f);
    } catch (const std::bad_alloc&) {
        return false;
    }
    rgb.width = w;
    rgb.height = h;
    rgb.channels = 3;
    const Cell cell = CellOf(pattern);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            float sum[3] = {0.0f, 0.0f, 0.0f};
            int n[3] = {0, 0, 0};
            for (std::uint32_t k = 0; k < 4; ++k) {
                const std::uint32_t sx = 2 * x + (k & 1u);
                const std::uint32_t sy = 2 * y + (k >> 1);
                const int color = cell[k];
                sum[color] += Finite(cfa.data[static_cast<std::size_t>(sy) * cfa.width + sx]);
                ++n[color];
            }
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            for (int c = 0; c < 3; ++c) {
                rgb.data[static_cast<std::size_t>(c) * plane + idx] = n[c] > 0 ? sum[c] / static_cast<float>(n[c]) : 0.0f;
            }
        }
    }
    return true;
}

bool BinPlanes(const FitsPlanes& src, std::uint32_t factor, FitsPlanes& dst) {
    if (!src.Valid() || factor < 2) {
        return false;
    }
    const std::uint32_t w = std::max(1u, src.width / factor);
    const std::uint32_t h = std::max(1u, src.height / factor);
    const std::size_t plane = static_cast<std::size_t>(w) * h;
    try {
        dst.data.assign(plane * src.channels, 0.0f);
    } catch (const std::bad_alloc&) {
        return false;
    }
    dst.width = w;
    dst.height = h;
    dst.channels = src.channels;
    const std::size_t srcPlane = src.PlaneSize();
    const std::uint32_t fx = std::min(factor, src.width);
    const std::uint32_t fy = std::min(factor, src.height);
    const float inv = 1.0f / static_cast<float>(fx * fy);
    for (std::uint32_t c = 0; c < src.channels; ++c) {
        const float* s = src.data.data() + c * srcPlane;
        float* d = dst.data.data() + c * plane;
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                float sum = 0.0f;
                for (std::uint32_t yy = 0; yy < fy; ++yy) {
                    const float* row = s + static_cast<std::size_t>(y * fy + yy) * src.width + static_cast<std::size_t>(x) * fx;
                    for (std::uint32_t xx = 0; xx < fx; ++xx) {
                        sum += Finite(row[xx]);
                    }
                }
                d[static_cast<std::size_t>(y) * w + x] = sum * inv;
            }
        }
    }
    return true;
}

// ---- pipeline -------------------------------------------------------------------------------------

LuminanceStats MeasureAstronomicalLuminance(const FitsPlanes& planes, CancellationToken cancel,
                                          double integerWhite) {
    if (!planes.Valid()) {
        return {};
    }
    LuminanceAccumulator tally;
    const std::size_t size = planes.PlaneSize();
    for (std::size_t i = 0; i < size; ++i) {
        if ((i & 16383u) == 0 && cancel.IsCancelled()) {
            return {};
        }
        tally.Add(planes.channels == 1 ? planes.data[i] :
                  0.2126 * planes.data[i] + 0.7152 * planes.data[size + i] + 0.0722 * planes.data[2 * size + i]);
    }
    auto stats = tally.Finish();
    if (stats.count == 0) {
        return stats;
    }
    // Unsigned integer images use their code range. Floating-point data already
    // in [0,1] keeps its original scale. Other data uses the observed range.
    double low = 0.0;
    double high = std::max(1.0, integerWhite);
    if (stats.minimum < low || stats.maximum > high) {
        low = stats.minimum;
        high = stats.maximum > low ? stats.maximum : low + 1.0;
    }
    const double range = high - low;
    stats.minimum = (stats.minimum - low) / range;
    stats.maximum = (stats.maximum - low) / range;
    stats.mean = (stats.mean - low) / range;
    stats.deviation /= range;
    return stats;
}

FitsRenderResult RenderFits(FitsPlanes&& input, const FitsRenderOptions& o) {
    FitsRenderResult result;
    FitsPlanes planes = std::move(input);
    if (!planes.Valid()) {
        return result;
    }
    result.sourceWidth = planes.width;
    result.sourceHeight = planes.height;

    // Normalisation range from the original (pre-demosaic) data.
    float lo = std::numeric_limits<float>::max();
    float hi = std::numeric_limits<float>::lowest();
    if (o.originalRange) {
        lo = (*o.originalRange)[0];
        hi = (*o.originalRange)[1];
    } else {
        for (float v : planes.data) {
            if (std::isfinite(v)) {
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        }
    }
    if (lo > hi) {
        lo = 0.0f;
        hi = 1.0f;
    } else if (lo >= 0.0f && hi <= 1.0f) {
        lo = 0.0f;
        hi = 1.0f;  // already normalised (float data): show as is
    } else if (!(hi > lo)) {
        hi = lo + 1.0f;
    }
    result.normalizationLow = lo;
    result.normalizationHigh = hi;

    const auto target = FitWithin(planes.width, planes.height, o.maxWidth, o.maxHeight);
    try {
        if (planes.channels == 1 && o.bayer != BayerPattern::None && planes.width >= 2 && planes.height >= 2) {
            FitsPlanes rgb;
            const bool superpixel = o.fastPreview && target.first * 2 <= planes.width && target.second * 2 <= planes.height;
            const bool ok = superpixel ? DebayerSuperpixel(planes, o.bayer, rgb) : DebayerMalvar(planes, o.bayer, rgb);
            if (!ok) {
                result.status = FitsRenderStatus::OutOfMemory;
                return result;
            }
            planes = std::move(rgb);
            result.debayered = true;
        }
        if (o.cancel.IsCancelled()) {
            result.status = FitsRenderStatus::Cancelled;
            return result;
        }
        if (o.fastPreview && target.first > 0 && target.second > 0) {
            const std::uint32_t f = std::min(planes.width / target.first, planes.height / target.second);
            if (f >= 2) {
                FitsPlanes binned;
                if (!BinPlanes(planes, f, binned)) {
                    result.status = FitsRenderStatus::OutOfMemory;
                    return result;
                }
                planes = std::move(binned);
            }
        }
    } catch (const std::bad_alloc&) {
        result.status = FitsRenderStatus::OutOfMemory;
        return result;
    }

    const float inv = 1.0f / (hi - lo);
    const std::size_t plane = planes.PlaneSize();
    const StfLink link = o.link == StfLink::Auto ? (result.debayered ? StfLink::Unlinked : StfLink::Linked) : o.link;
    result.linked = planes.channels == 1 || link == StfLink::Linked;
    result.stfChannels = result.linked ? 1u : 3u;
    if (!o.linear) {
        std::array<ChannelStats, 3> stats{};
        for (std::uint32_t c = 0; c < planes.channels; ++c) {
            stats[c] = ComputeChannelStats(planes.data.data() + c * plane, plane);
            stats[c].median = (stats[c].median - lo) * inv;
            stats[c].mad *= inv;
        }
        if (result.linked) {
            ChannelStats avg;
            for (std::uint32_t c = 0; c < planes.channels; ++c) {
                avg.median += stats[c].median / static_cast<float>(planes.channels);
                avg.mad += stats[c].mad / static_cast<float>(planes.channels);
            }
            const StfParams p = ComputeAutoStf(avg, o.shadowsClip, o.targetBackground);
            result.stf = {p, p, p};
        } else {
            for (std::uint32_t c = 0; c < 3; ++c) {
                result.stf[c] = ComputeAutoStf(stats[c], o.shadowsClip, o.targetBackground);
            }
        }
    }
    if (o.cancel.IsCancelled()) {
        result.status = FitsRenderStatus::Cancelled;
        return result;
    }

    FrameBuffer frame = FrameBuffer::Allocate(planes.width, planes.height, PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        result.status = FitsRenderStatus::OutOfMemory;
        return result;
    }
    const bool mono = planes.channels == 1;
    for (std::uint32_t y = 0; y < planes.height; ++y) {
        if ((y & 63u) == 0 && o.cancel.IsCancelled()) {
            result.status = FitsRenderStatus::Cancelled;
            return result;
        }
        const std::uint32_t sy = o.bottomUp ? planes.height - 1 - y : y;
        auto* dst = reinterpret_cast<std::uint8_t*>(frame.Row(y));
        const std::size_t rowStart = static_cast<std::size_t>(sy) * planes.width;
        for (std::uint32_t x = 0; x < planes.width; ++x, dst += 4) {
            std::uint8_t out[3];
            for (std::uint32_t c = 0; c < (mono ? 1u : 3u); ++c) {
                float v = (Finite(planes.data[c * plane + rowStart + x]) - lo) * inv;
                v = std::clamp(v, 0.0f, 1.0f);
                if (!o.linear) {
                    v = ApplyStf(result.stf[c], v);
                }
                out[c] = static_cast<std::uint8_t>(v * 255.0f + 0.5f);
            }
            if (mono) {
                out[1] = out[2] = out[0];
            }
            dst[0] = out[2];
            dst[1] = out[1];
            dst[2] = out[0];
            dst[3] = 255;
        }
    }
    planes.data.clear();
    planes.data.shrink_to_fit();
    if (!DownscaleToFit(frame, o.maxWidth, o.maxHeight)) {
        result.status = FitsRenderStatus::OutOfMemory;
        return result;
    }
    result.frame = std::move(frame);
    result.status = FitsRenderStatus::Ok;
    return result;
}

}  // namespace yaiv::core
