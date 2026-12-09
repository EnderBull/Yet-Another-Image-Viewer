// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3A: GIF / WebP frame compositing (disposal methods 0-3, blend modes,
// clipping, random access through snapshots) and the playback state machine.
#include <array>
#include <cstring>
#include <random>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/animation.h"
#include "yaiv/core/color_transfer.h"

using namespace yaiv::core;

namespace {

using Px = std::array<std::uint8_t, 4>;  // B, G, R, A (premultiplied)

constexpr Px kRed = {0, 0, 255, 255};
constexpr Px kGreen = {0, 255, 0, 255};
constexpr Px kBlue = {255, 0, 0, 255};
constexpr Px kClear = {0, 0, 0, 0};

AnimationFrame Solid(std::uint32_t w, std::uint32_t h, std::int32_t left, std::int32_t top, Px colour,
                     DisposalMethod disposal = DisposalMethod::None, BlendMode blend = BlendMode::AlphaOver,
                     std::uint32_t delay = 100) {
    AnimationFrame f;
    f.pixels = FrameBuffer::Allocate(w, h, PixelFormat::Bgra8Premultiplied);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::memcpy(f.pixels.Row(y) + x * 4u, colour.data(), 4);
        }
    }
    f.left = left;
    f.top = top;
    f.disposal = disposal;
    f.blend = blend;
    f.delayMs = delay;
    return f;
}

void SetPixel(AnimationFrame& f, std::uint32_t x, std::uint32_t y, Px colour) {
    std::memcpy(f.pixels.Row(y) + x * 4u, colour.data(), 4);
}

Px At(const FrameBuffer* fb, std::uint32_t x, std::uint32_t y) {
    Px p{};
    std::memcpy(p.data(), fb->Row(y) + x * 4u, 4);
    return p;
}

AnimationData Canvas(std::uint32_t w, std::uint32_t h) {
    AnimationData d;
    d.canvasWidth = w;
    d.canvasHeight = h;
    d.totalPlays = 0;
    return d;
}

bool SameCanvas(const FrameBuffer* a, const FrameBuffer* b) {
    return a != nullptr && b != nullptr && a->SizeBytes() == b->SizeBytes() &&
           std::memcmp(a->Data(), b->Data(), a->SizeBytes()) == 0;
}

}  // namespace

TEST_CASE("compositor: disposal 0/1 keep, sub-rect offsets accumulate") {
    AnimationData d = Canvas(4, 4);
    d.frames.push_back(Solid(4, 4, 0, 0, kRed, DisposalMethod::Unspecified));
    d.frames.push_back(Solid(2, 2, 1, 1, kGreen, DisposalMethod::None));
    d.frames.push_back(Solid(1, 1, 0, 0, kBlue));
    GifCompositor c(d);
    REQUIRE(c.Valid());
    const FrameBuffer* f0 = c.Compose(0);
    REQUIRE(f0 != nullptr);
    CHECK(At(f0, 3, 3) == kRed);
    const FrameBuffer* f1 = c.Compose(1);
    CHECK(At(f1, 1, 1) == kGreen);
    CHECK(At(f1, 2, 2) == kGreen);
    CHECK(At(f1, 0, 0) == kRed);
    CHECK(At(f1, 3, 3) == kRed);
    const FrameBuffer* f2 = c.Compose(2);
    CHECK(At(f2, 0, 0) == kBlue);
    CHECK(At(f2, 1, 1) == kGreen);  // frame 1 (disposal none) persists
    CHECK_EQ(c.ComposedIndex(), static_cast<std::size_t>(2));
    CHECK(c.Compose(3) == nullptr);
}

TEST_CASE("compositor: disposal 2 restores the rect to transparent background") {
    AnimationData d = Canvas(4, 4);
    d.frames.push_back(Solid(4, 4, 0, 0, kRed, DisposalMethod::RestoreBackground));
    d.frames.push_back(Solid(1, 1, 0, 0, kGreen, DisposalMethod::RestoreBackground));
    d.frames.push_back(Solid(1, 1, 3, 3, kBlue));
    GifCompositor c(d);
    const FrameBuffer* f1 = c.Compose(1);
    REQUIRE(f1 != nullptr);
    CHECK(At(f1, 0, 0) == kGreen);
    CHECK(At(f1, 3, 3) == kClear);
    const FrameBuffer* f2 = c.Compose(2);
    CHECK(At(f2, 0, 0) == kClear);  // green rect disposed
    CHECK(At(f2, 3, 3) == kBlue);
}

TEST_CASE("compositor: HDR linear alpha retains highlights and restores the previous frame") {
    AnimationData data = Canvas(2, 1);
    data.hdr = true;
    const auto addFrame = [&data](std::int32_t left, float light, float alpha, DisposalMethod disposal) {
        AnimationFrame frame;
        frame.pixels = FrameBuffer::Allocate(1, 1, PixelFormat::Rgba16FloatPremultiplied);
        const std::uint16_t rgba[] = {FloatToHalf(light * alpha), 0, 0, FloatToHalf(alpha)};
        std::memcpy(frame.pixels.Data(), rgba, sizeof(rgba));
        frame.left = left;
        frame.disposal = disposal;
        data.frames.push_back(std::move(frame));
    };
    addFrame(0, 2.0f, 1.0f, DisposalMethod::None);
    addFrame(0, 8.0f, 0.5f, DisposalMethod::RestorePrevious);
    addFrame(1, 3.0f, 1.0f, DisposalMethod::RestoreBackground);
    addFrame(0, 0.0f, 0.0f, DisposalMethod::None);
    GifCompositor compositor(data);
    REQUIRE(compositor.Valid());
    const auto red = [&compositor](std::size_t frame, std::size_t x) {
        const auto* canvas = compositor.Compose(frame);
        std::uint16_t channel{};
        CHECK(canvas != nullptr);
        if (canvas != nullptr) {
            std::memcpy(&channel, canvas->Data() + x * 8u, sizeof(channel));
        }
        return HalfToFloat(channel);
    };
    CHECK_NEAR(red(1, 0), 5.0f, 0.001f);
    CHECK_NEAR(red(2, 0), 2.0f, 0.001f);
    CHECK_NEAR(red(3, 1), 0.0f, 0.001f);
    CHECK_NEAR(red(1, 0), 5.0f, 0.001f);
}

TEST_CASE("compositor: disposal 3 restores the previous canvas content") {
    AnimationData d = Canvas(4, 4);
    d.frames.push_back(Solid(4, 4, 0, 0, kRed, DisposalMethod::None));
    d.frames.push_back(Solid(2, 2, 0, 0, kGreen, DisposalMethod::RestorePrevious));
    d.frames.push_back(Solid(1, 1, 3, 3, kBlue, DisposalMethod::RestorePrevious));
    d.frames.push_back(Solid(1, 1, 2, 2, kGreen));
    GifCompositor c(d);
    const FrameBuffer* f1 = c.Compose(1);
    REQUIRE(f1 != nullptr);
    CHECK(At(f1, 1, 1) == kGreen);
    const FrameBuffer* f2 = c.Compose(2);
    CHECK(At(f2, 0, 0) == kRed);  // restored
    CHECK(At(f2, 1, 1) == kRed);
    CHECK(At(f2, 3, 3) == kBlue);
    const FrameBuffer* f3 = c.Compose(3);
    CHECK(At(f3, 3, 3) == kRed);  // blue restored to red
    CHECK(At(f3, 2, 2) == kGreen);

    // Disposal 3 on the first frame restores to the blank canvas.
    AnimationData e = Canvas(2, 2);
    e.frames.push_back(Solid(2, 2, 0, 0, kRed, DisposalMethod::RestorePrevious));
    e.frames.push_back(Solid(1, 1, 1, 1, kGreen));
    GifCompositor c2(e);
    const FrameBuffer* g1 = c2.Compose(1);
    REQUIRE(g1 != nullptr);
    CHECK(At(g1, 0, 0) == kClear);
    CHECK(At(g1, 1, 1) == kGreen);
}

TEST_CASE("compositor: GIF transparency, WebP alpha blend / replace, clipping") {
    AnimationData d = Canvas(4, 4);
    d.frames.push_back(Solid(4, 4, 0, 0, kRed));
    AnimationFrame holes = Solid(2, 1, 0, 0, kGreen);
    SetPixel(holes, 1, 0, kClear);  // GIF transparent index -> keeps canvas
    d.frames.push_back(std::move(holes));
    d.frames.push_back(Solid(1, 1, 2, 2, {0, 0, 128, 128}));  // 50 % red premultiplied over red
    d.frames.push_back(Solid(1, 1, 3, 0, {0, 64, 0, 128}));    // 50 % dark green over red
    d.frames.push_back(Solid(2, 2, 2, 2, kClear, DisposalMethod::None, BlendMode::Replace));
    d.frames.push_back(Solid(3, 3, -2, -2, kBlue));  // partly outside: only (0,0) visible
    d.frames.push_back(Solid(2, 2, 10, 10, kGreen)); // fully outside: no-op
    GifCompositor c(d);
    const FrameBuffer* f1 = c.Compose(1);
    REQUIRE(f1 != nullptr);
    CHECK(At(f1, 0, 0) == kGreen);
    CHECK(At(f1, 1, 0) == kRed);
    const FrameBuffer* f3 = c.Compose(3);
    CHECK(At(f3, 2, 2) == (Px{0, 0, 255, 255}));
    const Px blended = At(f3, 3, 0);
    CHECK_EQ(static_cast<int>(blended[1]), 64);
    CHECK_EQ(static_cast<int>(blended[2]), 127);  // 255 * (1 - 128/255)
    CHECK_EQ(static_cast<int>(blended[3]), 255);
    const FrameBuffer* f4 = c.Compose(4);
    CHECK(At(f4, 2, 2) == kClear);  // "do not blend" overwrites with transparency
    CHECK(At(f4, 3, 3) == kClear);
    const FrameBuffer* f6 = c.Compose(6);
    CHECK(At(f6, 0, 0) == kBlue);
    CHECK(At(f6, 1, 1) == kRed);
}

TEST_CASE("compositor: random access and backward steps match sequential composition") {
    std::mt19937 rng(1234);
    AnimationData d = Canvas(12, 9);
    for (int i = 0; i < 40; ++i) {
        const auto w = static_cast<std::uint32_t>(1 + rng() % 12);
        const auto h = static_cast<std::uint32_t>(1 + rng() % 9);
        const auto left = static_cast<std::int32_t>(rng() % 14) - 1;
        const auto top = static_cast<std::int32_t>(rng() % 11) - 1;
        const Px colour = {static_cast<std::uint8_t>(rng() % 256), static_cast<std::uint8_t>(rng() % 256),
                           static_cast<std::uint8_t>(rng() % 256), 255};
        AnimationFrame f = Solid(w, h, left, top, colour, static_cast<DisposalMethod>(rng() % 4),
                                 static_cast<BlendMode>(rng() % 2));
        if (rng() % 3 == 0) {
            SetPixel(f, 0, 0, kClear);
        }
        d.frames.push_back(std::move(f));
    }
    // Reference: a fresh compositor per frame, composed strictly in order.
    std::vector<std::vector<std::uint8_t>> expected;
    {
        GifCompositor ref(d, 0);
        for (std::size_t i = 0; i < d.frames.size(); ++i) {
            const FrameBuffer* fb = ref.Compose(i);
            REQUIRE(fb != nullptr);
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(fb->Data());
            expected.emplace_back(bytes, bytes + fb->SizeBytes());
        }
    }
    const auto matches = [&](const FrameBuffer* fb, std::size_t i) {
        return fb != nullptr && std::memcmp(fb->Data(), expected[i].data(), expected[i].size()) == 0;
    };
    for (std::size_t budget : {std::size_t{0}, std::size_t{12 * 9 * 4 * 5}, std::size_t{64} << 20}) {
        GifCompositor c(d, budget);
        int bad = 0;
        for (std::size_t i = d.frames.size(); i-- > 0;) {  // backwards
            bad += matches(c.Compose(i), i) ? 0 : 1;
        }
        for (int k = 0; k < 200; ++k) {  // random access
            const std::size_t i = rng() % d.frames.size();
            bad += matches(c.Compose(i), i) ? 0 : 1;
        }
        for (std::size_t i = 0; i < d.frames.size(); ++i) {  // forwards again
            bad += matches(c.Compose(i), i) ? 0 : 1;
        }
        CHECK_EQ(bad, 0);
    }
}

TEST_CASE("compositor: snapshots bound the replay cost of backward stepping") {
    AnimationData d = Canvas(8, 8);
    for (int i = 0; i < 64; ++i) {
        d.frames.push_back(Solid(1, 1, i % 8, i / 8, kGreen));
    }
    GifCompositor withSnapshots(d, 8 * 8 * 4 * 16);  // 16 snapshots
    GifCompositor without(d, 0);
    REQUIRE(withSnapshots.Compose(63) != nullptr);
    REQUIRE(without.Compose(63) != nullptr);
    CHECK(withSnapshots.SnapshotCount() > 0);
    CHECK(withSnapshots.SnapshotCount() <= 16);
    CHECK_EQ(without.SnapshotCount(), static_cast<std::size_t>(0));
    const std::size_t drawnBefore = withSnapshots.FramesDrawn();
    const std::size_t drawnBeforeNo = without.FramesDrawn();
    REQUIRE(withSnapshots.Compose(62) != nullptr);  // one step back
    REQUIRE(without.Compose(62) != nullptr);
    CHECK(withSnapshots.FramesDrawn() - drawnBefore <= withSnapshots.SnapshotInterval());
    CHECK_EQ(without.FramesDrawn() - drawnBeforeNo, static_cast<std::size_t>(63));  // replays 0..62
    CHECK(SameCanvas(withSnapshots.Compose(62), without.Compose(62)));
}

TEST_CASE("compositor: invalid input") {
    AnimationData empty = Canvas(4, 4);
    GifCompositor a(empty);
    CHECK(!a.Valid());
    CHECK(a.Compose(0) == nullptr);
    AnimationData zero = Canvas(0, 4);
    zero.frames.push_back(Solid(1, 1, 0, 0, kRed));
    GifCompositor b(zero);
    CHECK(!b.Valid());
    AnimationData d = Canvas(2, 2);
    d.frames.push_back(Solid(2, 2, 0, 0, kRed));
    d.frames.push_back(AnimationFrame{});  // frame without pixels: skipped, no crash
    GifCompositor c(d);
    const FrameBuffer* f = c.Compose(1);
    REQUIRE(f != nullptr);
    CHECK(At(f, 1, 1) == kRed);
}

TEST_CASE("player: delay clamping and loop counts") {
    AnimationPlayer p({0, 10, 19, 20, 50, 1000}, 0);
    CHECK_EQ(p.FrameDelay(0), 100u);
    CHECK_EQ(p.FrameDelay(1), 100u);
    CHECK_EQ(p.FrameDelay(2), 100u);
    CHECK_EQ(p.FrameDelay(3), 20u);
    CHECK_EQ(p.FrameDelay(4), 50u);
    CHECK_EQ(p.FrameDelay(5), 1000u);
    CHECK_EQ(p.FrameDelay(6), 0u);
    CHECK(p.Playing());  // auto play

    AnimationTiming custom;
    custom.minDelayMs = 11;
    custom.replacementDelayMs = 90;
    AnimationPlayer q({10, 11}, 0, custom);
    CHECK_EQ(q.FrameDelay(0), 90u);
    CHECK_EQ(q.FrameDelay(1), 11u);

    CHECK_EQ(GifTotalPlays(false, 0), 1u);
    CHECK_EQ(GifTotalPlays(true, 0), 0u);
    CHECK_EQ(GifTotalPlays(true, 2), 3u);
    CHECK_EQ(WebPTotalPlays(0), 0u);
    CHECK_EQ(WebPTotalPlays(3), 3u);
}

TEST_CASE("player: advance, wrap, finish on last frame, restart") {
    AnimationPlayer p({100, 100, 100}, 0);
    CHECK(!p.Advance(50));
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(0));
    CHECK(p.Advance(60));
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(1));
    CHECK(p.Advance(250));  // 1 -> 2 -> (play done) -> 0
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(0));
    CHECK_EQ(p.CompletedPlays(), 1u);
    CHECK_NEAR(p.ElapsedInFrameMs(), 60.0, 1e-9);
    CHECK(!p.Advance(-5));
    CHECK(!p.Advance(0));

    AnimationPlayer once({100, 100, 100}, 1);
    CHECK(once.Advance(299));
    CHECK_EQ(once.CurrentFrame(), static_cast<std::size_t>(2));
    CHECK(!once.Advance(5));  // end of the only play: stays on the last frame
    CHECK(once.Finished());
    CHECK(!once.Playing());
    CHECK_EQ(once.CurrentFrame(), static_cast<std::size_t>(2));
    CHECK(!once.Advance(1000));
    once.Play();  // restart from the beginning
    CHECK(once.Playing());
    CHECK(!once.Finished());
    CHECK_EQ(once.CurrentFrame(), static_cast<std::size_t>(0));
    CHECK_EQ(once.CompletedPlays(), 0u);

    AnimationPlayer twice({50, 50}, 2);
    twice.Advance(1000);  // catch-up is capped at 1 s; 2 plays need 200 ms
    CHECK(twice.Finished());
    CHECK_EQ(twice.CompletedPlays(), 2u);

    AnimationTiming capped;
    capped.maxCatchUpMs = 150;
    AnimationPlayer stall({100, 100, 100, 100}, 0, capped);
    stall.Advance(10000);  // UI stall: at most 150 ms worth of frames
    CHECK_EQ(stall.CurrentFrame(), static_cast<std::size_t>(1));
}

TEST_CASE("player: pause, toggle, single-frame stepping wraps and pauses") {
    AnimationPlayer p({100, 100, 100}, 0);
    p.Pause();
    CHECK(!p.Playing());
    CHECK(!p.Advance(500));
    p.TogglePlay();
    CHECK(p.Playing());
    CHECK(p.StepForward());
    CHECK(!p.Playing());  // stepping pauses
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(1));
    CHECK(p.StepForward());
    CHECK(p.StepForward());
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(0));  // wraps
    CHECK(p.StepBackward());
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(2));
    CHECK(p.StepBackward());
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(1));
    CHECK(p.Seek(2));
    CHECK(!p.Seek(2));
    CHECK(!p.Seek(3));
    p.TogglePlay();
    CHECK(p.Playing());
    CHECK(p.Advance(100));
    CHECK_EQ(p.CurrentFrame(), static_cast<std::size_t>(0));

    AnimationPlayer still({100}, 0);
    CHECK(!still.Playing());
    CHECK(!still.StepForward());
    CHECK(!still.StepBackward());
    still.Play();
    CHECK(!still.Playing());
    AnimationPlayer none;
    CHECK_EQ(none.FrameCount(), static_cast<std::size_t>(0));
    CHECK(!none.Advance(100));
}

TEST_CASE("buffered playback holds the current frame until its successor is ready") {
    AnimationPlayer player({33, 33, 33}, 1, {1, 100, 250});
    CHECK(!player.AdvancePrepared(300, false));
    CHECK_EQ(player.CurrentFrame(), 0u);
    CHECK(player.AdvancePrepared(1, true));
    CHECK_EQ(player.CurrentFrame(), 1u);
    CHECK(player.AdvancePrepared(100, true));
    CHECK_EQ(player.CurrentFrame(), 2u);
    CHECK(!player.AdvancePrepared(33, false));
    CHECK(player.Finished());
    CHECK_EQ(player.CompletedPlays(), 1u);
    player.Play();
    CHECK_EQ(player.CurrentFrame(), 0u);
    CHECK_EQ(player.CompletedPlays(), 0u);
}

YAIV_TEST_MAIN()
