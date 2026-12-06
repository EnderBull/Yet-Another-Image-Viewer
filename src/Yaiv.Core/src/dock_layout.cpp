// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/dock_layout.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace yaiv::core {
namespace {

constexpr double kGaussianK = 3.0;

struct Sanitized {
    std::size_t count;
    double size;
    double gap;
    double padding;
    double pitch;
    double x;
    double engagement;
    double maxScale;
    double radius;
    DockFalloff falloff;
};

double Finite(double v, double fallback) noexcept {
    return std::isfinite(v) ? v : fallback;
}

Sanitized Sanitize(const DockParams& p) noexcept {
    Sanitized s{};
    s.count = p.count;
    s.size = std::max(Finite(p.itemSize, 1.0), 1e-3);
    s.gap = std::max(Finite(p.gap, 0.0), 0.0);
    s.padding = Finite(p.padding, 0.0);
    s.pitch = s.size + s.gap;
    s.x = Finite(p.pointerX, 0.0);
    s.engagement = std::clamp(Finite(p.engagement, 0.0), 0.0, 1.0);
    s.maxScale = std::clamp(Finite(p.maxScale, 1.0), 1.0, 4.0);
    s.radius = std::max(Finite(p.radius, s.size), s.size * 0.5);
    s.falloff = p.falloff == DockFalloff::Gaussian ? DockFalloff::Gaussian : DockFalloff::Cosine;
    return s;
}

double RestCenter(const Sanitized& s, std::size_t i) noexcept {
    return s.padding + static_cast<double>(i) * s.pitch + s.size * 0.5;
}

double ScaleOf(const Sanitized& s, std::size_t i) noexcept {
    if (s.engagement <= 0.0 || s.maxScale <= 1.0) {
        return 1.0;
    }
    const double d = std::fabs(s.x - RestCenter(s, i)) / s.radius;
    return 1.0 + (s.maxScale - 1.0) * s.engagement * DockFalloffWeight(s.falloff, d);
}

// Items whose rest centre lies strictly within the radius: [first, last).
void InfluenceRange(const Sanitized& s, std::size_t& first, std::size_t& last) noexcept {
    first = last = 0;
    if (s.count == 0 || s.engagement <= 0.0 || s.maxScale <= 1.0) {
        return;
    }
    const double lo = (s.x - s.radius - s.padding - s.size * 0.5) / s.pitch;
    const double hi = (s.x + s.radius - s.padding - s.size * 0.5) / s.pitch;
    const double maxIndex = static_cast<double>(s.count - 1);
    if (hi < 0.0 || lo > maxIndex) {
        return;
    }
    first = static_cast<std::size_t>(std::clamp(std::ceil(lo), 0.0, maxIndex));
    last = static_cast<std::size_t>(std::clamp(std::floor(hi), 0.0, maxIndex)) + 1;
    if (last < first) {
        last = first;
    }
}

}  // namespace

double DockFalloffWeight(DockFalloff falloff, double d) noexcept {
    if (!(d < 1.0)) {
        return 0.0;  // also NaN
    }
    d = std::max(d, 0.0);
    if (falloff == DockFalloff::Gaussian) {
        const double floor = std::exp(-kGaussianK);
        return std::max((std::exp(-kGaussianK * d * d) - floor) / (1.0 - floor), 0.0);
    }
    const double c = std::cos(0.5 * std::numbers::pi * d);
    return c * c;
}

double DockRestLeft(const DockParams& p, std::size_t index) noexcept {
    const Sanitized s = Sanitize(p);
    return s.padding + static_cast<double>(index) * s.pitch;
}

double DockRestWidth(const DockParams& p) noexcept {
    const Sanitized s = Sanitize(p);
    if (s.count == 0) {
        return 2.0 * s.padding;
    }
    return 2.0 * s.padding + static_cast<double>(s.count) * s.size + static_cast<double>(s.count - 1) * s.gap;
}

double DockItemScale(const DockParams& p, std::size_t index) noexcept {
    const Sanitized s = Sanitize(p);
    return index < s.count ? ScaleOf(s, index) : 1.0;
}

DockLayoutInfo ComputeDockLayout(const DockParams& p, std::size_t first, std::span<DockItem> out) {
    const Sanitized s = Sanitize(p);
    DockLayoutInfo info;
    info.restWidth = DockRestWidth(p);
    if (s.count == 0) {
        info.left = info.right = s.padding;
        return info;
    }
    InfluenceRange(s, info.influenceFirst, info.influenceLast);

    // Extra width of the influenced items, and the prefix sum before item k.
    auto extraOf = [&](std::size_t i) { return s.size * (ScaleOf(s, i) - 1.0); };
    auto extraBefore = [&](std::size_t k) {
        double sum = 0.0;
        const std::size_t end = std::min(k, info.influenceLast);
        for (std::size_t i = info.influenceFirst; i < end; ++i) {
            sum += extraOf(i);
        }
        return sum;
    };
    info.totalExtra = extraBefore(s.count);

    // Where the pointer's rest position lands in the (unshifted) magnified row.
    const double rowStart = s.padding - s.gap * 0.5;
    const double rowEnd = s.padding + static_cast<double>(s.count) * s.pitch - s.gap * 0.5;
    double mapped = s.x;
    if (s.x >= rowEnd) {
        mapped = s.x + info.totalExtra;
    } else if (s.x > rowStart) {
        const double slot = std::floor((s.x - rowStart) / s.pitch);
        const auto k = static_cast<std::size_t>(std::clamp(slot, 0.0, static_cast<double>(s.count - 1)));
        const double slotStart = rowStart + static_cast<double>(k) * s.pitch;
        const double frac = std::clamp((s.x - slotStart) / s.pitch, 0.0, 1.0);
        const double magnifiedSlot = s.pitch + extraOf(k);
        mapped = slotStart + extraBefore(k) + frac * magnifiedSlot;
    }
    double shift = s.x - mapped;

    const double restContent = static_cast<double>(s.count) * s.size + static_cast<double>(s.count - 1) * s.gap;
    double left = s.padding + shift;
    double right = s.padding + restContent + info.totalExtra + shift;
    if (p.clampToBounds && std::isfinite(p.boundsMin) && std::isfinite(p.boundsMax) && p.boundsMax > p.boundsMin &&
        right - left <= p.boundsMax - p.boundsMin) {
        if (left < p.boundsMin) {
            shift += p.boundsMin - left;
        } else if (right > p.boundsMax) {
            shift -= right - p.boundsMax;
        }
        left = s.padding + shift;
        right = s.padding + restContent + info.totalExtra + shift;
    }
    info.shift = shift;
    info.left = left;
    info.right = right;

    if (first >= s.count) {
        return info;
    }
    const std::size_t n = std::min(out.size(), s.count - first);
    double x = s.padding + static_cast<double>(first) * s.pitch + extraBefore(first) + shift;
    for (std::size_t j = 0; j < n; ++j) {
        const std::size_t i = first + j;
        const double scale = (i >= info.influenceFirst && i < info.influenceLast) ? ScaleOf(s, i) : 1.0;
        DockItem& item = out[j];
        item.scale = scale;
        item.left = x;
        item.width = s.size * scale;
        item.center = x + item.width * 0.5;
        x += item.width + s.gap;
    }
    return info;
}

}  // namespace yaiv::core
