// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4: macOS Dock style filmstrip magnification math — falloff shape,
// peak under the pointer, symmetric decay, neighbours pushed apart without
// overlap, continuity (no jitter across slot boundaries), engagement 0 = rest
// layout, clamping, partial ranges and degenerate input.
#include <cmath>
#include <cstdio>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/dock_layout.h"

using namespace yaiv::core;

namespace {

DockParams Base(std::size_t count, double pointer, double engagement = 1.0, double maxScale = 1.6) {
    DockParams p;
    p.count = count;
    p.itemSize = 56.0;
    p.gap = 6.0;
    p.padding = 10.0;
    p.pointerX = pointer;
    p.engagement = engagement;
    p.maxScale = maxScale;
    p.radius = 2.6 * (p.itemSize + p.gap);
    return p;
}

std::vector<DockItem> Layout(const DockParams& p, DockLayoutInfo* info = nullptr) {
    std::vector<DockItem> items(p.count);
    const DockLayoutInfo i = ComputeDockLayout(p, 0, items);
    if (info != nullptr) {
        *info = i;
    }
    return items;
}

double RestCenter(const DockParams& p, std::size_t i) {
    return DockRestLeft(p, i) + p.itemSize * 0.5;
}

}  // namespace

TEST_CASE("dock: falloff weights are 1 at the pointer, monotone, 0 from the radius on") {
    for (const DockFalloff f : {DockFalloff::Cosine, DockFalloff::Gaussian}) {
        CHECK_NEAR(DockFalloffWeight(f, 0.0), 1.0, 1e-12);
        CHECK_NEAR(DockFalloffWeight(f, 1.0), 0.0, 1e-12);
        CHECK_NEAR(DockFalloffWeight(f, 5.0), 0.0, 1e-12);
        CHECK_NEAR(DockFalloffWeight(f, 0.999999), 0.0, 1e-4);  // continuous at the edge
        double prev = 2.0;
        for (double d = 0.0; d < 1.0; d += 0.01) {
            const double w = DockFalloffWeight(f, d);
            CHECK(w <= prev + 1e-12);
            CHECK(w >= 0.0 && w <= 1.0);
            prev = w;
        }
    }
    CHECK_EQ(DockFalloffWeight(DockFalloff::Cosine, std::nan("")), 0.0);
}

TEST_CASE("dock: the hovered item reaches the maximum, neighbours decay symmetrically") {
    const DockParams p = Base(30, 0.0, 1.0, 2.4);
    DockParams centred = p;
    centred.pointerX = RestCenter(p, 15);
    const auto items = Layout(centred);
    CHECK_NEAR(items[15].scale, 2.4, 1e-9);
    for (int k = 1; k <= 3; ++k) {
        CHECK_NEAR(items[15 - k].scale, items[15 + k].scale, 1e-9);
        CHECK(items[15 + k].scale < items[15 + k - 1].scale);
    }
    CHECK_NEAR(items[0].scale, 1.0, 1e-12);
    CHECK_NEAR(items[29].scale, 1.0, 1e-12);
    // The hovered item stays centred under the pointer.
    CHECK_NEAR(items[15].center, centred.pointerX, 1e-9);
    CHECK_NEAR(DockItemScale(centred, 15), 2.4, 1e-9);
    CHECK_NEAR(DockItemScale(centred, 1000), 1.0, 1e-12);
}

TEST_CASE("dock: neighbours are pushed apart and never overlap, widths add up") {
    for (double x = -50.0; x < 1500.0; x += 3.7) {
        const DockParams p = Base(24, x, 1.0, 2.4);
        DockLayoutInfo info;
        const auto items = Layout(p, &info);
        double extra = 0.0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            CHECK(items[i].scale >= 1.0 - 1e-12);
            CHECK_NEAR(items[i].width, p.itemSize * items[i].scale, 1e-9);
            extra += items[i].width - p.itemSize;
            if (i + 1 < items.size()) {
                CHECK_NEAR(items[i + 1].left, items[i].left + items[i].width + p.gap, 1e-9);
            }
        }
        CHECK_NEAR(extra, info.totalExtra, 1e-6);
        CHECK_NEAR(info.left, items.front().left, 1e-9);
        CHECK_NEAR(info.right, items.back().left + items.back().width, 1e-9);
        // The row grows outwards on both sides of the rest layout.
        CHECK(info.left <= DockRestLeft(p, 0) + 1e-9);
        CHECK(info.right >= DockRestLeft(p, 23) + p.itemSize - 1e-9);
    }
}

TEST_CASE("dock: continuous in the pointer position (no jumps at slot boundaries)") {
    const DockParams p0 = Base(20, 0.0, 1.0, 2.4);
    const double pitch = p0.itemSize + p0.gap;
    std::vector<DockItem> prev;
    double maxJump = 0.0;
    const double step = 0.05;
    for (double x = -80.0; x < 20 * pitch + 80.0; x += step) {
        DockParams p = p0;
        p.pointerX = x;
        const auto items = Layout(p);
        if (!prev.empty()) {
            for (std::size_t i = 0; i < items.size(); ++i) {
                maxJump = std::max(maxJump, std::fabs(items[i].left - prev[i].left));
                maxJump = std::max(maxJump, std::fabs(items[i].width - prev[i].width));
            }
        }
        prev = items;
    }
    std::printf("    max per-step change for a %.2f DIP pointer move: %.4f DIP\n", step, maxJump);
    CHECK(maxJump < 0.25);
}

TEST_CASE("dock: engagement 0 is the rest layout; engagement and scale animate continuously") {
    const DockParams rest = Base(10, 200.0, 0.0);
    DockLayoutInfo info;
    const auto items = Layout(rest, &info);
    for (std::size_t i = 0; i < items.size(); ++i) {
        CHECK_NEAR(items[i].left, DockRestLeft(rest, i), 1e-12);
        CHECK_NEAR(items[i].scale, 1.0, 1e-12);
    }
    CHECK_NEAR(info.shift, 0.0, 1e-12);
    CHECK_NEAR(info.restWidth, 2 * 10.0 + 10 * 56.0 + 9 * 6.0, 1e-9);
    CHECK_EQ(info.influenceFirst, info.influenceLast);

    std::vector<DockItem> prev;
    for (double e = 0.0; e <= 1.0; e += 0.01) {
        const auto now = Layout(Base(10, 237.0, e, 2.4));
        if (!prev.empty()) {
            for (std::size_t i = 0; i < now.size(); ++i) {
                CHECK(std::fabs(now[i].left - prev[i].left) < 1.5);
            }
        }
        prev = now;
    }
    // maxScale 1 (feature off) behaves like engagement 0.
    const auto off = Layout(Base(10, 237.0, 1.0, 1.0));
    CHECK_NEAR(off[3].scale, 1.0, 1e-12);
}

TEST_CASE("dock: clamping keeps a short strip inside its bounds, partial ranges match the full layout") {
    DockParams p = Base(6, 0.0, 1.0, 2.4);
    p.pointerX = RestCenter(p, 0);  // first item: the row would spill to the left
    p.clampToBounds = true;
    p.boundsMin = 0.0;
    p.boundsMax = DockRestWidth(p) + 3.0 * p.itemSize;
    DockLayoutInfo info;
    const auto clamped = Layout(p, &info);
    CHECK(info.left >= p.boundsMin - 1e-9);
    CHECK(info.right <= p.boundsMax + 1e-9);
    p.pointerX = RestCenter(p, 5);
    Layout(p, &info);
    CHECK(info.right <= p.boundsMax + 1e-9);
    CHECK(info.left >= p.boundsMin - 1e-9);

    // Bounds too small for the magnified row: the pointer-stable layout is kept.
    p.boundsMax = 50.0;
    DockParams unclamped = p;
    unclamped.clampToBounds = false;
    const auto a = Layout(p);
    const auto b = Layout(unclamped);
    CHECK_NEAR(a[2].left, b[2].left, 1e-12);

    // Partial range [first, first + n) equals the slice of the full layout.
    DockParams big = Base(5000, 0.0, 1.0, 2.0);
    big.pointerX = RestCenter(big, 2500) + 13.0;
    const auto full = Layout(big);
    std::vector<DockItem> part(40);
    ComputeDockLayout(big, 2480, part);
    for (std::size_t j = 0; j < part.size(); ++j) {
        CHECK_NEAR(part[j].left, full[2480 + j].left, 1e-6);
        CHECK_NEAR(part[j].scale, full[2480 + j].scale, 1e-12);
    }
    std::vector<DockItem> tail(10);
    ComputeDockLayout(big, 4995, tail);  // only 5 valid entries
    CHECK_NEAR(tail[4].left, full[4999].left, 1e-6);
    CHECK_NEAR(tail[5].width, 0.0, 1e-12);  // untouched
}

TEST_CASE("dock: degenerate input is harmless") {
    std::vector<DockItem> none;
    DockLayoutInfo info = ComputeDockLayout(Base(0, 10.0), 0, none);
    CHECK_NEAR(info.totalExtra, 0.0, 1e-12);
    DockParams p = Base(3, std::nan(""), std::nan(""), std::nan(""));
    p.itemSize = -5.0;
    p.radius = 0.0;
    std::vector<DockItem> items(3);
    info = ComputeDockLayout(p, 0, items);
    for (const auto& it : items) {
        CHECK(std::isfinite(it.left) && std::isfinite(it.width) && it.scale >= 1.0);
    }
    DockParams huge = Base(3, 50.0, 1.0, 100.0);  // clamped to 4x
    std::vector<DockItem> h(3);
    ComputeDockLayout(huge, 0, h);
    CHECK(h[0].scale <= 4.0 + 1e-12);
    std::vector<DockItem> beyond(2);
    ComputeDockLayout(Base(3, 50.0), 10, beyond);
    CHECK_NEAR(beyond[0].width, 0.0, 1e-12);
}

YAIV_TEST_MAIN()
