// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/edit_pipeline.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <numbers>
#include <utility>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {

namespace {

constexpr std::uint32_t kCancelRowStride = 64;

float LoadHalf(const std::byte* p) noexcept {
    std::uint16_t h = 0;
    std::memcpy(&h, p, sizeof(h));
    return HalfToFloat(h);
}

void StoreHalf(std::byte* p, float v) noexcept {
    const std::uint16_t h = FloatToHalf(v);
    std::memcpy(p, &h, sizeof(h));
}

float Luma(const float* p) noexcept {
    return LuminanceBt709(p[0], p[1], p[2]);
}

int RoundToInt(double v) noexcept {
    if (!(v > -2.0e9)) {
        return -2000000000;
    }
    if (!(v < 2.0e9)) {
        return 2000000000;
    }
    return static_cast<int>(std::lround(v));
}

std::uint32_t RoundDim(double v) noexcept {
    return v < 1.0 ? 1u : static_cast<std::uint32_t>(std::min(std::lround(v), 1L << 30));
}

// ---- sampling -------------------------------------------------------------------------

// Mitchell-Netravali B = C = 1/3.
float Mitchell(float x) noexcept {
    x = std::fabs(x);
    constexpr float B = 1.0f / 3.0f;
    constexpr float C = 1.0f / 3.0f;
    if (x < 1.0f) {
        return ((12.0f - 9.0f * B - 6.0f * C) * x * x * x + (-18.0f + 12.0f * B + 6.0f * C) * x * x +
                (6.0f - 2.0f * B)) /
               6.0f;
    }
    if (x < 2.0f) {
        return ((-B - 6.0f * C) * x * x * x + (6.0f * B + 30.0f * C) * x * x + (-12.0f * B - 48.0f * C) * x +
                (8.0f * B + 24.0f * C)) /
               6.0f;
    }
    return 0.0f;
}

// Premultiplied sample of `img` at continuous pixel coordinates (pixel
// centres at i + 0.5). Texels outside the picture are transparent.
void SamplePremul(const FloatImage& img, double fx, double fy, ResampleFilter filter, float out[4]) noexcept {
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    const double sx = fx - 0.5;
    const double sy = fy - 0.5;
    const auto w = static_cast<std::int64_t>(img.width);
    const auto h = static_cast<std::int64_t>(img.height);
    const auto ix = static_cast<std::int64_t>(std::floor(sx));
    const auto iy = static_cast<std::int64_t>(std::floor(sy));
    const auto tx = static_cast<float>(sx - static_cast<double>(ix));
    const auto ty = static_cast<float>(sy - static_cast<double>(iy));
    const int radius = filter == ResampleFilter::Mitchell ? 2 : 1;
    float wx[4] = {0, 0, 0, 0};
    float wy[4] = {0, 0, 0, 0};
    const int taps = radius * 2;
    for (int k = 0; k < taps; ++k) {
        const float dx = tx - static_cast<float>(k - radius + 1);
        const float dy = ty - static_cast<float>(k - radius + 1);
        if (filter == ResampleFilter::Mitchell) {
            wx[k] = Mitchell(dx);
            wy[k] = Mitchell(dy);
        } else {
            wx[k] = std::max(0.0f, 1.0f - std::fabs(dx));
            wy[k] = std::max(0.0f, 1.0f - std::fabs(dy));
        }
    }
    for (int j = 0; j < taps; ++j) {
        const std::int64_t y = iy + j - radius + 1;
        if (y < 0 || y >= h || wy[j] == 0.0f) {
            continue;
        }
        const float* row = img.Row(static_cast<std::uint32_t>(y));
        for (int i = 0; i < taps; ++i) {
            const std::int64_t x = ix + i - radius + 1;
            if (x < 0 || x >= w || wx[i] == 0.0f) {
                continue;
            }
            const float* p = row + static_cast<std::size_t>(x) * 4u;
            const float k = wx[i] * wy[j];
            const float a = p[3];
            out[0] += p[0] * a * k;
            out[1] += p[1] * a * k;
            out[2] += p[2] * a * k;
            out[3] += a * k;
        }
    }
}

void StoreUnpremul(float* dst, const float premul[4]) noexcept {
    const float a = std::clamp(premul[3], 0.0f, 1.0f);
    if (a <= 1e-6f) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
        return;
    }
    const float inv = 1.0f / premul[3];
    dst[0] = premul[0] * inv;
    dst[1] = premul[1] * inv;
    dst[2] = premul[2] * inv;
    dst[3] = a;
}

// ---- coverage helpers ---------------------------------------------------------------------

struct Vec2 {
    double x = 0.0;
    double y = 0.0;
};

double Dot(Vec2 a, Vec2 b) noexcept { return a.x * b.x + a.y * b.y; }
Vec2 Sub(Vec2 a, Vec2 b) noexcept { return {a.x - b.x, a.y - b.y}; }

double SegmentDistance(Vec2 p, Vec2 a, Vec2 b) noexcept {
    const Vec2 ab = Sub(b, a);
    const Vec2 ap = Sub(p, a);
    const double len2 = Dot(ab, ab);
    double t = len2 > 0.0 ? Dot(ap, ab) / len2 : 0.0;
    t = std::clamp(t, 0.0, 1.0);
    const Vec2 q{a.x + ab.x * t - p.x, a.y + ab.y * t - p.y};
    return std::sqrt(Dot(q, q));
}

float CoverageFromDistance(double signedDistance) noexcept {
    // 1 px wide linear ramp centred on the edge.
    return static_cast<float>(std::clamp(0.5 - signedDistance, 0.0, 1.0));
}

// Coverage mask over an integer bounding box of the image.
struct Mask {
    std::int32_t x0 = 0;
    std::int32_t y0 = 0;
    std::int32_t x1 = 0;  // exclusive
    std::int32_t y1 = 0;
    std::vector<float> cov;

    bool Empty() const noexcept { return x1 <= x0 || y1 <= y0; }
    std::uint32_t Width() const noexcept { return static_cast<std::uint32_t>(x1 - x0); }
    std::uint32_t Height() const noexcept { return static_cast<std::uint32_t>(y1 - y0); }
    float& At(std::int32_t x, std::int32_t y) noexcept {
        return cov[static_cast<std::size_t>(y - y0) * Width() + static_cast<std::size_t>(x - x0)];
    }
    float Get(std::int32_t x, std::int32_t y) const noexcept {
        return cov[static_cast<std::size_t>(y - y0) * Width() + static_cast<std::size_t>(x - x0)];
    }
};

// Bounding box (clamped to the image) of [minX, maxX] x [minY, maxY] in pixels.
Mask MakeMask(const FloatImage& img, double minX, double minY, double maxX, double maxY) {
    Mask m;
    m.x0 = std::clamp(RoundToInt(std::floor(minX)), 0, static_cast<int>(img.width));
    m.y0 = std::clamp(RoundToInt(std::floor(minY)), 0, static_cast<int>(img.height));
    m.x1 = std::clamp(RoundToInt(std::ceil(maxX)) + 1, 0, static_cast<int>(img.width));
    m.y1 = std::clamp(RoundToInt(std::ceil(maxY)) + 1, 0, static_cast<int>(img.height));
    if (!m.Empty()) {
        m.cov.assign(static_cast<std::size_t>(m.Width()) * m.Height(), 0.0f);
    }
    return m;
}

// Max-combines a capsule (segment a-b, full width `width`) into the mask.
void StrokeSegment(Mask& m, Vec2 a, Vec2 b, double width) {
    const double r = width * 0.5 + 1.0;
    const int x0 = std::max(m.x0, RoundToInt(std::floor(std::min(a.x, b.x) - r)));
    const int y0 = std::max(m.y0, RoundToInt(std::floor(std::min(a.y, b.y) - r)));
    const int x1 = std::min(m.x1, RoundToInt(std::ceil(std::max(a.x, b.x) + r)) + 1);
    const int y1 = std::min(m.y1, RoundToInt(std::ceil(std::max(a.y, b.y) + r)) + 1);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const double d = SegmentDistance({x + 0.5, y + 0.5}, a, b) - width * 0.5;
            float& c = m.At(x, y);
            c = std::max(c, CoverageFromDistance(d));
        }
    }
}

void StrokePolyline(Mask& m, const std::vector<Vec2>& pts, double width) {
    if (pts.empty()) {
        return;
    }
    if (pts.size() == 1) {
        StrokeSegment(m, pts[0], pts[0], width);
        return;
    }
    for (std::size_t i = 1; i < pts.size(); ++i) {
        StrokeSegment(m, pts[i - 1], pts[i], width);
    }
}

// Convex polygon (counter-clockwise or clockwise) filled with AA edges.
void FillConvex(Mask& m, const std::vector<Vec2>& poly) {
    if (poly.size() < 3) {
        return;
    }
    double minX = poly[0].x, maxX = poly[0].x, minY = poly[0].y, maxY = poly[0].y;
    double area = 0.0;
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const Vec2 a = poly[i];
        const Vec2 b = poly[(i + 1) % poly.size()];
        area += a.x * b.y - b.x * a.y;
        minX = std::min(minX, a.x);
        maxX = std::max(maxX, a.x);
        minY = std::min(minY, a.y);
        maxY = std::max(maxY, a.y);
    }
    const double orient = area >= 0.0 ? 1.0 : -1.0;
    const int x0 = std::max(m.x0, RoundToInt(std::floor(minX - 1.0)));
    const int y0 = std::max(m.y0, RoundToInt(std::floor(minY - 1.0)));
    const int x1 = std::min(m.x1, RoundToInt(std::ceil(maxX + 1.0)) + 1);
    const int y1 = std::min(m.y1, RoundToInt(std::ceil(maxY + 1.0)) + 1);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const Vec2 p{x + 0.5, y + 0.5};
            double sd = -std::numeric_limits<double>::infinity();
            for (std::size_t i = 0; i < poly.size(); ++i) {
                const Vec2 a = poly[i];
                const Vec2 b = poly[(i + 1) % poly.size()];
                const Vec2 e = Sub(b, a);
                const double len = std::sqrt(Dot(e, e));
                if (len <= 0.0) {
                    continue;
                }
                // Interior points have cross * orient > 0: distance is positive outside.
                const double cross = e.x * (p.y - a.y) - e.y * (p.x - a.x);
                const double d = -orient * cross / len;
                sd = std::max(sd, d);
            }
            float& c = m.At(x, y);
            c = std::max(c, CoverageFromDistance(sd));
        }
    }
}

double BoxSdf(Vec2 p, Vec2 c, Vec2 half) noexcept {
    const double qx = std::fabs(p.x - c.x) - half.x;
    const double qy = std::fabs(p.y - c.y) - half.y;
    const double ox = std::max(qx, 0.0);
    const double oy = std::max(qy, 0.0);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0);
}

// Approximate signed distance to an ellipse (Inigo Quilez' gradient estimate).
double EllipseSdf(Vec2 p, Vec2 c, Vec2 r) noexcept {
    const double px = p.x - c.x;
    const double py = p.y - c.y;
    if (r.x <= 0.0 || r.y <= 0.0) {
        return std::sqrt(px * px + py * py);
    }
    const double k0 = std::sqrt((px / r.x) * (px / r.x) + (py / r.y) * (py / r.y));
    const double k1 = std::sqrt((px / (r.x * r.x)) * (px / (r.x * r.x)) + (py / (r.y * r.y)) * (py / (r.y * r.y)));
    if (k1 <= 1e-12) {
        return -std::min(r.x, r.y);
    }
    return k0 * (k0 - 1.0) / k1;
}

template <typename Sdf>
void FillSdf(Mask& m, Sdf sdf, bool outline, double width) {
    for (int y = m.y0; y < m.y1; ++y) {
        for (int x = m.x0; x < m.x1; ++x) {
            const double d = sdf(Vec2{x + 0.5, y + 0.5});
            const double e = outline ? std::fabs(d) - width * 0.5 : d;
            float& c = m.At(x, y);
            c = std::max(c, CoverageFromDistance(e));
        }
    }
}

// Straight-alpha "over" of a solid linear colour with per-pixel coverage.
void CompositeSolid(FloatImage& img, const Mask& m, const float color[3], float alpha) {
    if (m.Empty() || alpha <= 0.0f) {
        return;
    }
    for (int y = m.y0; y < m.y1; ++y) {
        float* row = img.Row(static_cast<std::uint32_t>(y));
        for (int x = m.x0; x < m.x1; ++x) {
            const float sa = m.Get(x, y) * alpha;
            if (sa <= 0.0f) {
                continue;
            }
            float* p = row + static_cast<std::size_t>(x) * 4u;
            const float da = p[3];
            const float oa = sa + da * (1.0f - sa);
            if (oa <= 1e-6f) {
                continue;
            }
            for (int c = 0; c < 3; ++c) {
                p[c] = (color[c] * sa + p[c] * da * (1.0f - sa)) / oa;
            }
            p[3] = oa;
        }
    }
}

void LinearColor(const ColorRgba8& c, float referenceWhite, float out[3]) noexcept {
    out[0] = SrgbToLinear(static_cast<float>(c.r) / 255.0f) * referenceWhite;
    out[1] = SrgbToLinear(static_cast<float>(c.g) / 255.0f) * referenceWhite;
    out[2] = SrgbToLinear(static_cast<float>(c.b) / 255.0f) * referenceWhite;
}

// Region mask of a Mosaic / Blur annotation (rectangle or brush stroke).
Mask RegionMask(const FloatImage& img, const std::vector<Vec2>& pts, bool stroke, double width) {
    if (pts.empty()) {
        return {};
    }
    if (stroke || pts.size() == 1) {
        double minX = pts[0].x, maxX = pts[0].x, minY = pts[0].y, maxY = pts[0].y;
        for (const Vec2& p : pts) {
            minX = std::min(minX, p.x);
            maxX = std::max(maxX, p.x);
            minY = std::min(minY, p.y);
            maxY = std::max(maxY, p.y);
        }
        const double r = width * 0.5 + 1.0;
        Mask m = MakeMask(img, minX - r, minY - r, maxX + r, maxY + r);
        if (!m.Empty()) {
            StrokePolyline(m, pts, width);
        }
        return m;
    }
    const double minX = std::min(pts[0].x, pts[1].x);
    const double maxX = std::max(pts[0].x, pts[1].x);
    const double minY = std::min(pts[0].y, pts[1].y);
    const double maxY = std::max(pts[0].y, pts[1].y);
    Mask m = MakeMask(img, minX, minY, maxX, maxY);
    if (!m.Empty()) {
        const Vec2 c{(minX + maxX) * 0.5, (minY + maxY) * 0.5};
        const Vec2 half{(maxX - minX) * 0.5, (maxY - minY) * 0.5};
        FillSdf(m, [&](Vec2 p) { return BoxSdf(p, c, half); }, false, 0.0);
    }
    return m;
}

void BlendStraight(float* p, const float* q, float k) noexcept {
    for (int c = 0; c < 4; ++c) {
        p[c] += (q[c] - p[c]) * k;
    }
}

void ApplyMosaic(FloatImage& img, const Mask& m, int block) {
    if (m.Empty()) {
        return;
    }
    block = std::max(block, 2);
    const int bx0 = m.x0 / block;
    const int by0 = m.y0 / block;
    const int bx1 = (m.x1 - 1) / block;
    const int by1 = (m.y1 - 1) / block;
    for (int by = by0; by <= by1; ++by) {
        for (int bx = bx0; bx <= bx1; ++bx) {
            const int x0 = bx * block;
            const int y0 = by * block;
            const int x1 = std::min(x0 + block, static_cast<int>(img.width));
            const int y1 = std::min(y0 + block, static_cast<int>(img.height));
            // Does the block touch the region at all?
            bool touched = false;
            for (int y = std::max(y0, m.y0); y < std::min(y1, m.y1) && !touched; ++y) {
                for (int x = std::max(x0, m.x0); x < std::min(x1, m.x1); ++x) {
                    if (m.Get(x, y) > 0.0f) {
                        touched = true;
                        break;
                    }
                }
            }
            if (!touched) {
                continue;
            }
            double acc[4] = {0, 0, 0, 0};
            for (int y = y0; y < y1; ++y) {
                const float* row = img.Row(static_cast<std::uint32_t>(y));
                for (int x = x0; x < x1; ++x) {
                    const float* p = row + static_cast<std::size_t>(x) * 4u;
                    acc[0] += static_cast<double>(p[0]) * p[3];
                    acc[1] += static_cast<double>(p[1]) * p[3];
                    acc[2] += static_cast<double>(p[2]) * p[3];
                    acc[3] += p[3];
                }
            }
            const double n = static_cast<double>(x1 - x0) * (y1 - y0);
            float mean[4] = {0, 0, 0, 0};
            if (acc[3] > 1e-9) {
                mean[0] = static_cast<float>(acc[0] / acc[3]);
                mean[1] = static_cast<float>(acc[1] / acc[3]);
                mean[2] = static_cast<float>(acc[2] / acc[3]);
            }
            mean[3] = static_cast<float>(acc[3] / n);
            for (int y = std::max(y0, m.y0); y < std::min(y1, m.y1); ++y) {
                float* row = img.Row(static_cast<std::uint32_t>(y));
                for (int x = std::max(x0, m.x0); x < std::min(x1, m.x1); ++x) {
                    const float k = m.Get(x, y);
                    if (k > 0.0f) {
                        BlendStraight(row + static_cast<std::size_t>(x) * 4u, mean, k);
                    }
                }
            }
        }
    }
}

// One box blur pass (radius r) over a premultiplied RGBA buffer, along x or y.
void BoxPass(std::vector<float>& buf, std::uint32_t w, std::uint32_t h, int r, bool horizontal,
             std::vector<float>& tmp) {
    const std::uint32_t n = horizontal ? w : h;
    const std::uint32_t lines = horizontal ? h : w;
    tmp.resize(static_cast<std::size_t>(n) * 4u);
    const float inv = 1.0f / static_cast<float>(2 * r + 1);
    for (std::uint32_t line = 0; line < lines; ++line) {
        const auto idx = [&](std::int64_t i) {
            const auto c = static_cast<std::uint32_t>(std::clamp<std::int64_t>(i, 0, static_cast<std::int64_t>(n) - 1));
            return horizontal ? (static_cast<std::size_t>(line) * w + c) * 4u
                              : (static_cast<std::size_t>(c) * w + line) * 4u;
        };
        double sum[4] = {0, 0, 0, 0};
        for (std::int64_t i = -r; i <= r; ++i) {
            const std::size_t k = idx(i);
            for (int c = 0; c < 4; ++c) {
                sum[c] += buf[k + static_cast<std::size_t>(c)];
            }
        }
        for (std::uint32_t i = 0; i < n; ++i) {
            for (int c = 0; c < 4; ++c) {
                tmp[static_cast<std::size_t>(i) * 4u + static_cast<std::size_t>(c)] = static_cast<float>(sum[c]) * inv;
            }
            const std::size_t add = idx(static_cast<std::int64_t>(i) + r + 1);
            const std::size_t sub = idx(static_cast<std::int64_t>(i) - r);
            for (int c = 0; c < 4; ++c) {
                sum[c] += buf[add + static_cast<std::size_t>(c)] - buf[sub + static_cast<std::size_t>(c)];
            }
        }
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::size_t k = idx(i);
            for (int c = 0; c < 4; ++c) {
                buf[k + static_cast<std::size_t>(c)] = tmp[static_cast<std::size_t>(i) * 4u + static_cast<std::size_t>(c)];
            }
        }
    }
}

void ApplyBlur(FloatImage& img, const Mask& m, int radius) {
    if (m.Empty()) {
        return;
    }
    radius = std::max(radius, 1);
    // Work area: the region plus the blur support, clamped to the image.
    const int margin = radius * 3;
    const int x0 = std::max(0, m.x0 - margin);
    const int y0 = std::max(0, m.y0 - margin);
    const int x1 = std::min(static_cast<int>(img.width), m.x1 + margin);
    const int y1 = std::min(static_cast<int>(img.height), m.y1 + margin);
    const auto w = static_cast<std::uint32_t>(x1 - x0);
    const auto h = static_cast<std::uint32_t>(y1 - y0);
    std::vector<float> buf(static_cast<std::size_t>(w) * h * 4u);
    for (std::uint32_t y = 0; y < h; ++y) {
        const float* src = img.At(static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0) + y);
        float* dst = buf.data() + static_cast<std::size_t>(y) * w * 4u;
        for (std::uint32_t x = 0; x < w; ++x) {
            const float a = src[x * 4u + 3u];
            dst[x * 4u + 0u] = src[x * 4u + 0u] * a;
            dst[x * 4u + 1u] = src[x * 4u + 1u] * a;
            dst[x * 4u + 2u] = src[x * 4u + 2u] * a;
            dst[x * 4u + 3u] = a;
        }
    }
    std::vector<float> tmp;
    for (int pass = 0; pass < 3; ++pass) {
        BoxPass(buf, w, h, radius, true, tmp);
        BoxPass(buf, w, h, radius, false, tmp);
    }
    for (int y = m.y0; y < m.y1; ++y) {
        float* row = img.Row(static_cast<std::uint32_t>(y));
        const float* blurred = buf.data() + static_cast<std::size_t>(y - y0) * w * 4u;
        for (int x = m.x0; x < m.x1; ++x) {
            const float k = m.Get(x, y);
            if (k <= 0.0f) {
                continue;
            }
            float q[4];
            StoreUnpremul(q, blurred + static_cast<std::size_t>(x - x0) * 4u);
            BlendStraight(row + static_cast<std::size_t>(x) * 4u, q, k);
        }
    }
}

// Dilates an 8-bit mask by `r` pixels (square structuring element).
std::vector<std::uint8_t> Dilate(const std::vector<std::uint8_t>& src, std::uint32_t w, std::uint32_t h, int r) {
    std::vector<std::uint8_t> tmp(src.size());
    std::vector<std::uint8_t> out(src.size());
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t v = 0;
            const int lo = std::max(0, static_cast<int>(x) - r);
            const int hi = std::min(static_cast<int>(w) - 1, static_cast<int>(x) + r);
            for (int i = lo; i <= hi; ++i) {
                v = std::max(v, src[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(i)]);
            }
            tmp[static_cast<std::size_t>(y) * w + x] = v;
        }
    }
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t v = 0;
            const int lo = std::max(0, static_cast<int>(y) - r);
            const int hi = std::min(static_cast<int>(h) - 1, static_cast<int>(y) + r);
            for (int i = lo; i <= hi; ++i) {
                v = std::max(v, tmp[static_cast<std::size_t>(i) * w + x]);
            }
            out[static_cast<std::size_t>(y) * w + x] = v;
        }
    }
    return out;
}

// Composites an 8-bit mask placed at (left, top) (may be partly outside).
void CompositeMask8(FloatImage& img, const std::vector<std::uint8_t>& mask, std::uint32_t mw, std::uint32_t mh,
                    int left, int top, const float color[3], float alpha) {
    Mask m;
    m.x0 = std::clamp(left, 0, static_cast<int>(img.width));
    m.y0 = std::clamp(top, 0, static_cast<int>(img.height));
    m.x1 = std::clamp(left + static_cast<int>(mw), 0, static_cast<int>(img.width));
    m.y1 = std::clamp(top + static_cast<int>(mh), 0, static_cast<int>(img.height));
    if (m.Empty()) {
        return;
    }
    m.cov.resize(static_cast<std::size_t>(m.Width()) * m.Height());
    for (int y = m.y0; y < m.y1; ++y) {
        for (int x = m.x0; x < m.x1; ++x) {
            m.At(x, y) = static_cast<float>(
                             mask[static_cast<std::size_t>(y - top) * mw + static_cast<std::size_t>(x - left)]) /
                         255.0f;
        }
    }
    CompositeSolid(img, m, color, alpha);
}

void RasterizeText(FloatImage& img, const EditAnnotation& a, Vec2 anchor, double longEdge, float referenceWhite,
                   const TextRasterizer* text) {
    if (text == nullptr || !*text || a.text.empty()) {
        return;
    }
    const auto fontPx = static_cast<float>(std::max(1.0, a.fontSize * longEdge));
    TextMask mask;
    if (!(*text)(a.text, fontPx, mask) || mask.width == 0 || mask.height == 0 ||
        mask.alpha.size() != static_cast<std::size_t>(mask.width) * mask.height) {
        return;
    }
    const int left = RoundToInt(anchor.x) - mask.originX;
    const int top = RoundToInt(anchor.y) - mask.originY;
    if (a.textBackground) {
        const double pad = std::max(2.0, fontPx * 0.15);
        Mask box = MakeMask(img, left - pad, top - pad, left + mask.width + pad, top + mask.height + pad);
        if (!box.Empty()) {
            const Vec2 c{left + mask.width * 0.5, top + mask.height * 0.5};
            const Vec2 half{mask.width * 0.5 + pad, mask.height * 0.5 + pad};
            const double radius = std::min(pad, std::min(half.x, half.y));
            FillSdf(box, [&](Vec2 p) { return BoxSdf(p, c, {half.x - radius, half.y - radius}) - radius; }, false, 0.0);
            float bg[3];
            LinearColor(a.backgroundColor, referenceWhite, bg);
            CompositeSolid(img, box, bg, static_cast<float>(a.backgroundColor.a) / 255.0f);
        }
    }
    float fg[3];
    LinearColor(a.color, referenceWhite, fg);
    const float alpha = static_cast<float>(a.color.a) / 255.0f;
    if (a.textOutline) {
        const float outlineFrac = (a.textOutlineWidth > 0.0f) ? a.textOutlineWidth : 0.06f;
        const int r = std::max(1, static_cast<int>(std::lround(fontPx * outlineFrac)));
        // Pad the mask so the outline is not clipped at its border.
        const std::uint32_t pw = mask.width + static_cast<std::uint32_t>(2 * r);
        const std::uint32_t ph = mask.height + static_cast<std::uint32_t>(2 * r);
        std::vector<std::uint8_t> padded(static_cast<std::size_t>(pw) * ph, 0);
        for (std::uint32_t y = 0; y < mask.height; ++y) {
            std::memcpy(padded.data() + (static_cast<std::size_t>(y) + static_cast<std::size_t>(r)) * pw +
                            static_cast<std::size_t>(r),
                        mask.alpha.data() + static_cast<std::size_t>(y) * mask.width, mask.width);
        }
        const std::vector<std::uint8_t> outline = Dilate(padded, pw, ph, r);
        float oc[3];
        float oAlpha;
        if (a.outlineColor.a > 0) {
            LinearColor(a.outlineColor, referenceWhite, oc);
            oAlpha = alpha * (static_cast<float>(a.outlineColor.a) / 255.0f);
        } else {
            const float lum = LuminanceBt709(fg[0], fg[1], fg[2]) / std::max(referenceWhite, 1e-6f);
            const float edge = lum > 0.5f ? 0.0f : referenceWhite;
            oc[0] = edge;
            oc[1] = edge;
            oc[2] = edge;
            oAlpha = alpha * 0.85f;
        }
        CompositeMask8(img, outline, pw, ph, left - r, top - r, oc, oAlpha);
    }
    CompositeMask8(img, mask.alpha, mask.width, mask.height, left, top, fg, alpha);
}

FloatImage Copy(const FloatImage& s) {
    FloatImage d = FloatImage::Create(s.width, s.height);
    if (d.Valid()) {
        std::memcpy(d.pixels.data(), s.pixels.data(), s.pixels.size() * sizeof(float));
    }
    return d;
}

}  // namespace

// ---- FloatImage --------------------------------------------------------------------------

FloatImage FloatImage::Create(std::uint32_t width, std::uint32_t height) {
    FloatImage img;
    if (width == 0 || height == 0) {
        return img;
    }
    const std::uint64_t n = static_cast<std::uint64_t>(width) * height * 4u;
    if (n > (std::numeric_limits<std::size_t>::max() / sizeof(float)) || n > (1ull << 36)) {
        return img;
    }
    try {
        img.pixels.assign(static_cast<std::size_t>(n), 0.0f);
    } catch (const std::bad_alloc&) {
        return {};
    }
    img.width = width;
    img.height = height;
    return img;
}

// ---- conversions in -------------------------------------------------------------------------

FloatImage FloatFromFrame(const FrameBuffer& frame) {
    if (!frame.Valid()) {
        return {};
    }
    FloatImage img = FloatImage::Create(frame.Width(), frame.Height());
    if (!img.Valid()) {
        return img;
    }
    if (frame.Format() == PixelFormat::Bgra8Premultiplied) {
        std::array<float, 256> lut{};
        for (std::size_t i = 0; i < 256; ++i) {
            lut[i] = SrgbToLinear(static_cast<float>(i) / 255.0f);
        }
        for (std::uint32_t y = 0; y < frame.Height(); ++y) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(frame.Row(y));
            float* dst = img.Row(y);
            for (std::uint32_t x = 0; x < frame.Width(); ++x) {
                const std::uint8_t* p = src + static_cast<std::size_t>(x) * 4u;
                float* d = dst + static_cast<std::size_t>(x) * 4u;
                const std::uint8_t a8 = p[3];
                if (a8 == 255) {
                    d[0] = lut[p[2]];
                    d[1] = lut[p[1]];
                    d[2] = lut[p[0]];
                    d[3] = 1.0f;
                } else if (a8 == 0) {
                    d[0] = d[1] = d[2] = d[3] = 0.0f;
                } else {
                    const float a = static_cast<float>(a8) / 255.0f;
                    // Premultiplied in the encoded domain: encoded = stored / alpha.
                    d[0] = SrgbToLinear(std::min(1.0f, static_cast<float>(p[2]) / 255.0f / a));
                    d[1] = SrgbToLinear(std::min(1.0f, static_cast<float>(p[1]) / 255.0f / a));
                    d[2] = SrgbToLinear(std::min(1.0f, static_cast<float>(p[0]) / 255.0f / a));
                    d[3] = a;
                }
            }
        }
        return img;
    }
    if (frame.Format() == PixelFormat::Rgba16FloatPremultiplied) {
        for (std::uint32_t y = 0; y < frame.Height(); ++y) {
            const std::byte* src = frame.Row(y);
            float* dst = img.Row(y);
            for (std::uint32_t x = 0; x < frame.Width(); ++x) {
                const std::byte* p = src + static_cast<std::size_t>(x) * 8u;
                float* d = dst + static_cast<std::size_t>(x) * 4u;
                float premul[4] = {LoadHalf(p), LoadHalf(p + 2), LoadHalf(p + 4), LoadHalf(p + 6)};
                for (float& v : premul) {
                    if (!std::isfinite(v)) {
                        v = 0.0f;
                    }
                }
                StoreUnpremul(d, premul);
            }
        }
        return img;
    }
    return {};
}

FloatImage DownscaleFloat(const FloatImage& src, std::uint32_t width, std::uint32_t height) {
    if (!src.Valid() || width == 0 || height == 0 || width > src.width || height > src.height) {
        return {};
    }
    if (width == src.width && height == src.height) {
        return Copy(src);
    }
    FloatImage dst = FloatImage::Create(width, height);
    if (!dst.Valid()) {
        return dst;
    }
    const double sx = static_cast<double>(src.width) / width;
    const double sy = static_cast<double>(src.height) / height;
    for (std::uint32_t y = 0; y < height; ++y) {
        const double fy0 = y * sy;
        const double fy1 = (y + 1) * sy;
        for (std::uint32_t x = 0; x < width; ++x) {
            const double fx0 = x * sx;
            const double fx1 = (x + 1) * sx;
            double acc[4] = {0, 0, 0, 0};
            double total = 0.0;
            const auto iy0 = static_cast<std::uint32_t>(fy0);
            const auto iy1 = std::min(src.height, static_cast<std::uint32_t>(std::ceil(fy1)));
            const auto ix0 = static_cast<std::uint32_t>(fx0);
            const auto ix1 = std::min(src.width, static_cast<std::uint32_t>(std::ceil(fx1)));
            for (std::uint32_t iy = iy0; iy < iy1; ++iy) {
                const double wy = std::min<double>(iy + 1, fy1) - std::max<double>(iy, fy0);
                if (wy <= 0.0) {
                    continue;
                }
                const float* row = src.Row(iy);
                for (std::uint32_t ix = ix0; ix < ix1; ++ix) {
                    const double wx = std::min<double>(ix + 1, fx1) - std::max<double>(ix, fx0);
                    if (wx <= 0.0) {
                        continue;
                    }
                    const double k = wx * wy;
                    const float* p = row + static_cast<std::size_t>(ix) * 4u;
                    acc[0] += static_cast<double>(p[0]) * p[3] * k;
                    acc[1] += static_cast<double>(p[1]) * p[3] * k;
                    acc[2] += static_cast<double>(p[2]) * p[3] * k;
                    acc[3] += static_cast<double>(p[3]) * k;
                    total += k;
                }
            }
            const float premul[4] = {static_cast<float>(acc[0] / total), static_cast<float>(acc[1] / total),
                                     static_cast<float>(acc[2] / total), static_cast<float>(acc[3] / total)};
            StoreUnpremul(dst.At(x, y), premul);
        }
    }
    return dst;
}

FloatImage ResizeFloat(const FloatImage& src, std::uint32_t width, std::uint32_t height,
                       const CancellationToken& cancel) {
    if (!src.Valid() || width == 0 || height == 0) {
        return {};
    }
    if (width == src.width && height == src.height) {
        return Copy(src);
    }
    if (width <= src.width && height <= src.height) {
        return DownscaleFloat(src, width, height);
    }
    FloatImage dst = FloatImage::Create(width, height);
    if (!dst.Valid()) {
        return dst;
    }
    const double scaleX = static_cast<double>(src.width) / width;
    const double scaleY = static_cast<double>(src.height) / height;
    const double maxX = std::max(0.5, static_cast<double>(src.width) - 0.5);
    const double maxY = std::max(0.5, static_cast<double>(src.height) - 0.5);
    for (std::uint32_t y = 0; y < height; ++y) {
        if ((y & 31u) == 0u && cancel.IsCancelled()) {
            return {};
        }
        const double fy = std::clamp((y + 0.5) * scaleY, 0.5, maxY);
        float* row = dst.Row(y);
        for (std::uint32_t x = 0; x < width; ++x) {
            const double fx = std::clamp((x + 0.5) * scaleX, 0.5, maxX);
            float premul[4] = {0, 0, 0, 0};
            SamplePremul(src, fx, fy, ResampleFilter::Mitchell, premul);
            StoreUnpremul(row + static_cast<std::size_t>(x) * 4u, premul);
        }
    }
    return dst;
}

// ---- geometry -------------------------------------------------------------------------------

FloatImage OrientFloat(const FloatImage& src, std::int32_t rotateQuarter, bool flipH, bool flipV) {
    if (!src.Valid()) {
        return {};
    }
    const std::int32_t q = ((rotateQuarter % 4) + 4) % 4;
    if (q == 0 && !flipH && !flipV) {
        return Copy(src);
    }
    const auto [ow, oh] = OrientedSize(src.width, src.height, q);
    FloatImage dst = FloatImage::Create(ow, oh);
    if (!dst.Valid()) {
        return dst;
    }
    for (std::uint32_t y = 0; y < oh; ++y) {
        float* row = dst.Row(y);
        for (std::uint32_t x = 0; x < ow; ++x) {
            const auto [sx, sy] = OrientedToSourcePixel(x, y, src.width, src.height, q, flipH, flipV);
            std::memcpy(row + static_cast<std::size_t>(x) * 4u, src.At(sx, sy), 4 * sizeof(float));
        }
    }
    return dst;
}

PixelRect CropToPixels(const NormRect& crop, std::uint32_t cw, std::uint32_t ch) noexcept {
    PixelRect r;
    if (cw == 0 || ch == 0) {
        return r;
    }
    const int x0 = std::clamp(RoundToInt(static_cast<double>(crop.x) * cw), 0, static_cast<int>(cw) - 1);
    const int y0 = std::clamp(RoundToInt(static_cast<double>(crop.y) * ch), 0, static_cast<int>(ch) - 1);
    const int x1 = std::clamp(RoundToInt(static_cast<double>(crop.x + crop.w) * cw), x0 + 1, static_cast<int>(cw));
    const int y1 = std::clamp(RoundToInt(static_cast<double>(crop.y + crop.h) * ch), y0 + 1, static_cast<int>(ch));
    r.x = x0;
    r.y = y0;
    r.width = static_cast<std::uint32_t>(x1 - x0);
    r.height = static_cast<std::uint32_t>(y1 - y0);
    return r;
}

FloatImage StraightenAndCrop(const FloatImage& src, float angleDeg, const NormRect& crop, ResampleFilter filter,
                             const CancellationToken& cancel) {
    if (!src.Valid()) {
        return {};
    }
    const PixelRect r = CropToPixels(crop, src.width, src.height);
    FloatImage dst = FloatImage::Create(r.width, r.height);
    if (!dst.Valid()) {
        return dst;
    }
    if (!std::isfinite(angleDeg) || std::fabs(angleDeg) < 1e-4f) {
        for (std::uint32_t y = 0; y < r.height; ++y) {
            std::memcpy(dst.Row(y), src.At(static_cast<std::uint32_t>(r.x), static_cast<std::uint32_t>(r.y) + y),
                        static_cast<std::size_t>(r.width) * 4u * sizeof(float));
        }
        return dst;
    }
    const double t = static_cast<double>(std::clamp(angleDeg, -kMaxStraightenDeg, kMaxStraightenDeg)) *
                     std::numbers::pi / 180.0;
    const double c = std::cos(t);
    const double s = std::sin(t);
    const double cx = src.width * 0.5;
    const double cy = src.height * 0.5;
    for (std::uint32_t y = 0; y < r.height; ++y) {
        if ((y % kCancelRowStride) == 0 && cancel.IsCancelled()) {
            return {};
        }
        float* row = dst.Row(y);
        const double qy = r.y + y + 0.5 - cy;
        for (std::uint32_t x = 0; x < r.width; ++x) {
            const double qx = r.x + x + 0.5 - cx;
            // Canvas -> picture: rotate back by -angle.
            const double px = c * qx + s * qy + cx;
            const double py = -s * qx + c * qy + cy;
            float premul[4];
            SamplePremul(src, px, py, filter, premul);
            StoreUnpremul(row + static_cast<std::size_t>(x) * 4u, premul);
        }
    }
    return dst;
}

// ---- colour ---------------------------------------------------------------------------------

void ApplyColorAdjust(FloatImage& img, const ColorAdjust& adj, float referenceWhite) {
    if (!img.Valid()) {
        return;
    }
    const float b = std::clamp(std::isfinite(adj.brightness) ? adj.brightness : 0.0f, -1.0f, 1.0f);
    const float k = std::exp2(std::clamp(std::isfinite(adj.contrast) ? adj.contrast : 0.0f, -1.0f, 1.0f));
    const float sat = 1.0f + std::clamp(std::isfinite(adj.saturation) ? adj.saturation : 0.0f, -1.0f, 1.0f);
    if (b == 0.0f && k == 1.0f && sat == 1.0f) {
        return;
    }
    const float gain = std::exp2(2.0f * b);
    const float pivot = 0.18f * (referenceWhite > 0.0f ? referenceWhite : 1.0f);
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    for (std::size_t i = 0; i < n; ++i) {
        float* p = img.pixels.data() + i * 4u;
        p[0] *= gain;
        p[1] *= gain;
        p[2] *= gain;
        float y = Luma(p);
        if (k != 1.0f && y > 0.0f) {
            const float y2 = pivot * std::pow(y / pivot, k);
            const float scale = y2 / y;
            p[0] *= scale;
            p[1] *= scale;
            p[2] *= scale;
            y = y2;
        }
        if (sat != 1.0f) {
            p[0] = y + (p[0] - y) * sat;
            p[1] = y + (p[1] - y) * sat;
            p[2] = y + (p[2] - y) * sat;
        }
    }
}

// ---- annotations ---------------------------------------------------------------------------------

void RasterizeAnnotation(FloatImage& img, const EditAnnotation& a, const AnnotationSpace& space,
                         float referenceWhite, const TextRasterizer* text) {
    if (!img.Valid() || a.points.empty() || space.canvasWidth <= 0.0 || space.canvasHeight <= 0.0) {
        return;
    }
    std::vector<Vec2> pts;
    pts.reserve(a.points.size());
    for (const EditPoint& p : a.points) {
        pts.push_back({p.x * space.canvasWidth - space.originX, p.y * space.canvasHeight - space.originY});
    }
    const double longEdge = space.LongEdge();
    const double width = std::max(1.0, static_cast<double>(a.size) * longEdge);
    float color[3];
    LinearColor(a.color, referenceWhite, color);
    const float alpha = static_cast<float>(a.color.a) / 255.0f;

    switch (a.type) {
        case AnnotationType::Brush: {
            double minX = pts[0].x, maxX = pts[0].x, minY = pts[0].y, maxY = pts[0].y;
            for (const Vec2& p : pts) {
                minX = std::min(minX, p.x);
                maxX = std::max(maxX, p.x);
                minY = std::min(minY, p.y);
                maxY = std::max(maxY, p.y);
            }
            const double r = width * 0.5 + 1.0;
            Mask m = MakeMask(img, minX - r, minY - r, maxX + r, maxY + r);
            if (!m.Empty()) {
                StrokePolyline(m, pts, width);
                CompositeSolid(img, m, color, alpha);
            }
            break;
        }
        case AnnotationType::Arrow: {
            if (pts.size() < 2) {
                break;
            }
            const Vec2 tail = pts[0];
            const Vec2 tip = pts[1];
            const Vec2 d = Sub(tip, tail);
            const double len = std::sqrt(Dot(d, d));
            const double headLen = std::min(std::max(width * 4.5, 6.0), std::max(len, 1.0));
            const double headHalf = headLen * 0.55;
            Mask m = MakeMask(img, std::min(tail.x, tip.x) - headLen - width, std::min(tail.y, tip.y) - headLen - width,
                              std::max(tail.x, tip.x) + headLen + width, std::max(tail.y, tip.y) + headLen + width);
            if (m.Empty()) {
                break;
            }
            if (len <= 1e-6) {
                StrokeSegment(m, tail, tail, width);
            } else {
                const Vec2 u{d.x / len, d.y / len};
                const Vec2 n{-u.y, u.x};
                const Vec2 base{tip.x - u.x * headLen, tip.y - u.y * headLen};
                // Shaft ends inside the head so the joint has no gap.
                const Vec2 shaftEnd{tip.x - u.x * headLen * 0.6, tip.y - u.y * headLen * 0.6};
                if (len > headLen * 0.6) {
                    StrokeSegment(m, tail, shaftEnd, width);
                }
                FillConvex(m, {tip, {base.x + n.x * headHalf, base.y + n.y * headHalf},
                               {base.x - n.x * headHalf, base.y - n.y * headHalf}});
            }
            CompositeSolid(img, m, color, alpha);
            break;
        }
        case AnnotationType::Rectangle:
        case AnnotationType::Ellipse: {
            if (pts.size() < 2) {
                break;
            }
            const double minX = std::min(pts[0].x, pts[1].x);
            const double maxX = std::max(pts[0].x, pts[1].x);
            const double minY = std::min(pts[0].y, pts[1].y);
            const double maxY = std::max(pts[0].y, pts[1].y);
            const double pad = width + 1.0;
            Mask m = MakeMask(img, minX - pad, minY - pad, maxX + pad, maxY + pad);
            if (m.Empty()) {
                break;
            }
            const Vec2 c{(minX + maxX) * 0.5, (minY + maxY) * 0.5};
            const Vec2 half{(maxX - minX) * 0.5, (maxY - minY) * 0.5};
            if (a.type == AnnotationType::Rectangle) {
                FillSdf(m, [&](Vec2 p) { return BoxSdf(p, c, half); }, !a.filled, width);
            } else {
                FillSdf(m, [&](Vec2 p) { return EllipseSdf(p, c, half); }, !a.filled, width);
            }
            CompositeSolid(img, m, color, alpha);
            break;
        }
        case AnnotationType::Text:
            RasterizeText(img, a, pts[0], longEdge, referenceWhite, text);
            break;
        case AnnotationType::Mosaic: {
            const Mask m = RegionMask(img, pts, a.strokeRegion, width);
            ApplyMosaic(img, m, static_cast<int>(std::lround(std::max(2.0, a.strength * longEdge))));
            break;
        }
        case AnnotationType::Blur: {
            const Mask m = RegionMask(img, pts, a.strokeRegion, width);
            ApplyBlur(img, m, static_cast<int>(std::lround(std::max(1.0, a.strength * longEdge))));
            break;
        }
    }
}

// ---- whole pipeline ----------------------------------------------------------------------------

EditRenderResult RenderEdit(const FloatImage& source, const EditState& stateIn, const EditRenderOptions& options) {
    EditRenderResult result;
    if (!source.Valid()) {
        return result;
    }
    EditState state = stateIn;
    SanitizeEditState(state);
    const CancellationToken& cancel = options.cancel;

    // 0. Preview: shrink the source so the cropped output fits the box.
    const FloatImage* src = &source;
    FloatImage scaled;
    if (options.maxOutputEdge > 0) {
        const auto [ow, oh] = OrientedSize(source.width, source.height, state.rotateQuarter);
        const double outEdge = std::max(static_cast<double>(state.crop.w) * ow, static_cast<double>(state.crop.h) * oh);
        const double scale = outEdge > 0.0 ? options.maxOutputEdge / outEdge : 1.0;
        if (scale < 1.0) {
            scaled = DownscaleFloat(source, RoundDim(source.width * scale), RoundDim(source.height * scale));
            if (!scaled.Valid()) {
                result.status = EditRenderStatus::OutOfMemory;
                return result;
            }
            src = &scaled;
        }
    }
    if (cancel.IsCancelled()) {
        result.status = EditRenderStatus::Cancelled;
        return result;
    }

    // 1. Geometry.
    FloatImage oriented;
    const FloatImage* canvasSrc = src;
    if ((state.rotateQuarter & 3) != 0 || state.flipH || state.flipV) {
        oriented = OrientFloat(*src, state.rotateQuarter, state.flipH, state.flipV);
        if (!oriented.Valid()) {
            result.status = EditRenderStatus::OutOfMemory;
            return result;
        }
        canvasSrc = &oriented;
        scaled = {};  // release early
    }
    const std::uint32_t canvasW = canvasSrc->width;
    const std::uint32_t canvasH = canvasSrc->height;
    FloatImage out = StraightenAndCrop(*canvasSrc, state.straightenDeg, state.crop, options.filter, cancel);
    if (!out.Valid()) {
        result.status = cancel.IsCancelled() ? EditRenderStatus::Cancelled : EditRenderStatus::OutOfMemory;
        return result;
    }
    oriented = {};
    scaled = {};
    if (cancel.IsCancelled()) {
        result.status = EditRenderStatus::Cancelled;
        return result;
    }

    // 2. Colour.
    ApplyColorAdjust(out, {state.brightness, state.contrast, state.saturation}, options.referenceWhite);

    // 3. Annotations.
    const PixelRect r = CropToPixels(state.crop, canvasW, canvasH);
    result.space.canvasWidth = canvasW;
    result.space.canvasHeight = canvasH;
    result.space.originX = r.x;
    result.space.originY = r.y;
    if (!options.skipAnnotations) {
        for (const EditAnnotation& a : state.annotations) {
            if (cancel.IsCancelled()) {
                result.status = EditRenderStatus::Cancelled;
                return result;
            }
            RasterizeAnnotation(out, a, result.space, options.referenceWhite, options.text);
        }
    }
    result.image = std::move(out);
    result.status = EditRenderStatus::Ok;
    return result;
}

// ---- conversions out ---------------------------------------------------------------------------

float MeasurePeakNits(const FloatImage& img) noexcept {
    if (!img.Valid()) {
        return 0.0f;
    }
    constexpr int kMinLog = -16;
    constexpr int kMaxLog = 10;
    constexpr int kBinsPerStop = 16;
    constexpr int kBins = (kMaxLog - kMinLog) * kBinsPerStop;
    std::array<std::uint64_t, kBins + 1> histogram{};
    std::uint64_t total = 0;
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    for (std::size_t i = 0; i < n; ++i) {
        const float* p = img.pixels.data() + i * 4u;
        if (!(p[3] > 0.0f)) {
            continue;
        }
        ++total;
        const float m = std::max({p[0], p[1], p[2]});
        if (!(m > 0.0f)) {
            ++histogram[0];
            continue;
        }
        int bin = static_cast<int>(std::floor((std::log2(m) - static_cast<float>(kMinLog)) * kBinsPerStop));
        bin = std::clamp(bin, 0, kBins);
        ++histogram[static_cast<std::size_t>(bin)];
    }
    if (total == 0) {
        return 0.0f;
    }
    const std::uint64_t target = total - total / 2000;
    std::uint64_t cumulative = 0;
    for (int bin = 0; bin <= kBins; ++bin) {
        cumulative += histogram[static_cast<std::size_t>(bin)];
        if (cumulative >= target) {
            return std::exp2(static_cast<float>(kMinLog) + static_cast<float>(bin + 1) / kBinsPerStop) *
                   kScRgbWhiteNits;
        }
    }
    return std::exp2(static_cast<float>(kMaxLog)) * kScRgbWhiteNits;
}

bool HasTransparency(const FloatImage& img) noexcept {
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    if (img.pixels.size() < n * 4u) {
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (img.pixels[i * 4u + 3u] < 1.0f) {
            return true;
        }
    }
    return false;
}

FrameBuffer ToScRgbFrame(const FloatImage& img) {
    if (!img.Valid()) {
        return {};
    }
    FrameBuffer frame = FrameBuffer::Allocate(img.width, img.height, PixelFormat::Rgba16FloatPremultiplied);
    if (!frame.Valid()) {
        return frame;
    }
    for (std::uint32_t y = 0; y < img.height; ++y) {
        const float* src = img.Row(y);
        std::byte* dst = frame.Row(y);
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const float* p = src + static_cast<std::size_t>(x) * 4u;
            std::byte* d = dst + static_cast<std::size_t>(x) * 8u;
            const float a = std::clamp(p[3], 0.0f, 1.0f);
            StoreHalf(d, p[0] * a);
            StoreHalf(d + 2, p[1] * a);
            StoreHalf(d + 4, p[2] * a);
            StoreHalf(d + 6, a);
        }
    }
    return frame;
}

void ToneMapToSdr(FloatImage& img, bool hdrContent, float contentPeakNits) {
    if (!img.Valid()) {
        return;
    }
    const float peak = contentPeakNits > 0.0f ? contentPeakNits : kHlgNominalPeakNits;
    const float scale = kScRgbWhiteNits / kHdrReferenceWhiteNits;
    const float white = std::max(peak / kHdrReferenceWhiteNits, 1.0f);
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    for (std::size_t i = 0; i < n; ++i) {
        float* p = img.pixels.data() + i * 4u;
        if (hdrContent) {
            const std::array<float, 3> c = ToneMap({p[0] * scale, p[1] * scale, p[2] * scale}, white);
            p[0] = c[0];
            p[1] = c[1];
            p[2] = c[2];
        } else {
            for (int c = 0; c < 3; ++c) {
                p[c] = std::isfinite(p[c]) ? std::clamp(p[c], 0.0f, 1.0f) : 0.0f;
            }
        }
        p[3] = std::clamp(p[3], 0.0f, 1.0f);
    }
}

void FlattenAlpha(FloatImage& img, float r, float g, float b) {
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    if (img.pixels.size() < n * 4u) {
        return;
    }
    const float bg[3] = {r, g, b};
    for (std::size_t i = 0; i < n; ++i) {
        float* p = img.pixels.data() + i * 4u;
        const float a = std::clamp(p[3], 0.0f, 1.0f);
        for (int c = 0; c < 3; ++c) {
            p[c] = p[c] * a + bg[c] * (1.0f - a);
        }
        p[3] = 1.0f;
    }
}

namespace {

struct SrgbEncoder {
    static constexpr int kSize = 8192;
    std::array<std::uint8_t, kSize + 1> table{};
    SrgbEncoder() {
        for (int i = 0; i <= kSize; ++i) {
            const float e = LinearToSrgb(static_cast<float>(i) / kSize);
            table[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>(std::lround(std::clamp(e, 0.0f, 1.0f) * 255.0f));
        }
    }
    std::uint8_t operator()(float v) const noexcept {
        if (!(v > 0.0f)) {
            return 0;
        }
        const int i = static_cast<int>(std::lround(std::min(v, 1.0f) * kSize));
        return table[static_cast<std::size_t>(i)];
    }
};

const SrgbEncoder& Encoder() {
    static const SrgbEncoder encoder;
    return encoder;
}

}  // namespace

FrameBuffer ToBgra8Frame(const FloatImage& img) {
    if (!img.Valid()) {
        return {};
    }
    FrameBuffer frame = FrameBuffer::Allocate(img.width, img.height, PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        return frame;
    }
    const SrgbEncoder& enc = Encoder();
    for (std::uint32_t y = 0; y < img.height; ++y) {
        const float* src = img.Row(y);
        auto* dst = reinterpret_cast<std::uint8_t*>(frame.Row(y));
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const float* p = src + static_cast<std::size_t>(x) * 4u;
            std::uint8_t* d = dst + static_cast<std::size_t>(x) * 4u;
            const float a = std::clamp(p[3], 0.0f, 1.0f);
            const auto pm = [&](float v) {
                return static_cast<std::uint8_t>(std::lround(static_cast<float>(enc(v)) * a));
            };
            d[0] = pm(p[2]);
            d[1] = pm(p[1]);
            d[2] = pm(p[0]);
            d[3] = static_cast<std::uint8_t>(std::lround(a * 255.0f));
        }
    }
    return frame;
}

std::vector<std::uint8_t> PackSrgb8(const FloatImage& img, bool withAlpha) {
    std::vector<std::uint8_t> out;
    if (!img.Valid()) {
        return out;
    }
    const std::size_t ch = withAlpha ? 4u : 3u;
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    out.resize(n * ch);
    const SrgbEncoder& enc = Encoder();
    for (std::size_t i = 0; i < n; ++i) {
        const float* p = img.pixels.data() + i * 4u;
        std::uint8_t* d = out.data() + i * ch;
        d[0] = enc(p[0]);
        d[1] = enc(p[1]);
        d[2] = enc(p[2]);
        if (withAlpha) {
            d[3] = static_cast<std::uint8_t>(std::lround(std::clamp(p[3], 0.0f, 1.0f) * 255.0f));
        }
    }
    return out;
}

std::vector<std::uint16_t> PackPq16Bt2020(const FloatImage& img, bool withAlpha) {
    std::vector<std::uint16_t> out;
    if (!img.Valid()) {
        return out;
    }
    // Linear BT.709 -> linear BT.2020 (ITU-R BT.2087).
    static constexpr float m[9] = {0.6274040f, 0.3292820f, 0.0433136f, 0.0690970f, 0.9195400f,
                                   0.0113612f, 0.0163916f, 0.0880132f, 0.8955950f};
    const std::size_t ch = withAlpha ? 4u : 3u;
    const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
    out.resize(n * ch);
    for (std::size_t i = 0; i < n; ++i) {
        const float* p = img.pixels.data() + i * 4u;
        std::uint16_t* d = out.data() + i * ch;
        for (std::size_t c = 0; c < 3; ++c) {
            float v = m[c * 3] * p[0] + m[c * 3 + 1] * p[1] + m[c * 3 + 2] * p[2];
            v = std::isfinite(v) ? std::clamp(v * kScRgbWhiteNits, 0.0f, kPqPeakNits) : 0.0f;
            d[c] = static_cast<std::uint16_t>(std::lround(std::clamp(NitsToPq(v), 0.0f, 1.0f) * 65535.0f));
        }
        if (withAlpha) {
            d[3] = static_cast<std::uint16_t>(std::lround(std::clamp(p[3], 0.0f, 1.0f) * 65535.0f));
        }
    }
    return out;
}

}  // namespace yaiv::core
