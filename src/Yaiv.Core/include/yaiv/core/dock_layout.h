// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4 (decision Q4 / Q11): macOS Dock style pointer-following magnification
// of the bottom filmstrip, as pure layout math (unit tested, called per frame
// from the C# filmstrip through the C ABI).
//
// Rest layout (all values in DIPs, strip content coordinates):
//   item i:  left = padding + i * (itemSize + gap), width = itemSize
//
// Magnified layout:
//   scale_i  = 1 + (maxScale - 1) * engagement * w(|pointerX - restCenter_i| / radius)
//              w = cos^2 (default) or a truncated Gaussian: 1 at 0, monotone, 0 from 1 on
//   width_i  = itemSize * scale_i, gaps unchanged -> neighbours are pushed apart
//              and never overlap
//   shift    : the whole row is shifted so the point under the pointer keeps its
//              relative position inside its slot (the hovered item stays under
//              the pointer, both sides grow outwards). Continuous in pointerX,
//              engagement and maxScale (no jitter at slot boundaries).
//   clamp    : optionally keeps the magnified row inside [boundsMin, boundsMax]
//              when it fits (short strips), still continuous.
//
// Only the items within `radius` of the pointer scale, so a frame costs
// O(items in range + requested range) whatever the folder size.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace yaiv::core {

enum class DockFalloff : std::int32_t {
    Cosine = 0,    // cos^2(pi/2 * d): smooth, compact
    Gaussian = 1,  // exp(-k d^2), shifted / rescaled to reach exactly 0 at d = 1
};

struct DockParams {
    std::size_t count = 0;
    double itemSize = 56.0;
    double gap = 6.0;
    double padding = 10.0;
    double pointerX = 0.0;     // content coordinates
    double engagement = 0.0;   // 0 = at rest, 1 = fully magnified (animated by the caller)
    double maxScale = 1.6;     // clamped to [1, 4]
    double radius = 150.0;     // influence radius, clamped to >= itemSize / 2
    DockFalloff falloff = DockFalloff::Cosine;
    bool clampToBounds = false;
    double boundsMin = 0.0;
    double boundsMax = 0.0;
};

struct DockItem {
    double left = 0.0;
    double width = 0.0;
    double center = 0.0;
    double scale = 1.0;
};

struct DockLayoutInfo {
    double shift = 0.0;        // applied to every item
    double totalExtra = 0.0;   // sum of (width_i - itemSize)
    double restWidth = 0.0;    // 2 * padding + count * itemSize + (count - 1) * gap
    double left = 0.0;         // magnified row extent (first item left .. last item right)
    double right = 0.0;
    std::size_t influenceFirst = 0;  // [first, last) items with scale > 1
    std::size_t influenceLast = 0;
};

// Normalised distance (>= 0) -> weight in [0, 1].
double DockFalloffWeight(DockFalloff falloff, double normalizedDistance) noexcept;

// Rest-layout geometry.
inline double DockPitch(const DockParams& p) noexcept { return p.itemSize + p.gap; }
double DockRestLeft(const DockParams& p, std::size_t index) noexcept;
double DockRestWidth(const DockParams& p) noexcept;

// Scale of one item (no layout).
double DockItemScale(const DockParams& p, std::size_t index) noexcept;

// Lays out items [first, first + out.size()) (clipped to count) into `out`.
// Entries past the end of the list are left untouched.
DockLayoutInfo ComputeDockLayout(const DockParams& p, std::size_t first, std::span<DockItem> out);

}  // namespace yaiv::core
