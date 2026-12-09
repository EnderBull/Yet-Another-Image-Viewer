// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: FITS Auto-STF / MTF, statistics, Bayer handling and the render pipeline.
#include <cmath>
#include <cstdint>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/fits_stretch.h"

using namespace yaiv::core;

namespace {

const std::uint8_t* Px(const FrameBuffer& f, std::uint32_t x, std::uint32_t y) {
    return reinterpret_cast<const std::uint8_t*>(f.Row(y)) + x * 4u;
}

// Deterministic pseudo-random values in [0,1).
struct Lcg {
    std::uint32_t s = 7;
    float Next() {
        s = s * 1664525u + 1013904223u;
        return static_cast<float>(s >> 8) / 16777216.0f;
    }
};

// CFA mosaic of a constant colour (r, g, b) under `pattern`.
FitsPlanes Mosaic(std::uint32_t w, std::uint32_t h, BayerPattern pattern, float r, float g, float b) {
    FitsPlanes p;
    p.width = w;
    p.height = h;
    p.channels = 1;
    p.data.resize(static_cast<std::size_t>(w) * h);
    const float rgb[3] = {r, g, b};
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            p.data[static_cast<std::size_t>(y) * w + x] = rgb[BayerColorAt(pattern, x, y)];
        }
    }
    return p;
}

}  // namespace

TEST_CASE("Bayer keywords: case, blanks, quotes, offsets, colour lookup, ROWORDER") {
    CHECK(ParseBayerPattern("RGGB") == BayerPattern::Rggb);
    CHECK(ParseBayerPattern(" rggb  ") == BayerPattern::Rggb);
    CHECK(ParseBayerPattern("'BGGR    '") == BayerPattern::Bggr);
    CHECK(ParseBayerPattern("grbg") == BayerPattern::Grbg);
    CHECK(ParseBayerPattern("\"GbRg\"") == BayerPattern::Gbrg);
    CHECK(ParseBayerPattern("") == BayerPattern::None);
    CHECK(ParseBayerPattern("RGB") == BayerPattern::None);
    CHECK(ParseBayerPattern("RGGBX") == BayerPattern::None);

    CHECK(ShiftBayerPattern(BayerPattern::Rggb, 1, 0) == BayerPattern::Grbg);
    CHECK(ShiftBayerPattern(BayerPattern::Rggb, 0, 1) == BayerPattern::Gbrg);
    CHECK(ShiftBayerPattern(BayerPattern::Rggb, 1, 1) == BayerPattern::Bggr);
    CHECK(ShiftBayerPattern(BayerPattern::Rggb, 2, 4) == BayerPattern::Rggb);
    CHECK(ShiftBayerPattern(BayerPattern::Gbrg, -1, 0) == BayerPattern::Bggr);
    CHECK(ShiftBayerPattern(BayerPattern::None, 1, 1) == BayerPattern::None);

    CHECK_EQ(BayerColorAt(BayerPattern::Rggb, 0, 0), 0);
    CHECK_EQ(BayerColorAt(BayerPattern::Rggb, 1, 0), 1);
    CHECK_EQ(BayerColorAt(BayerPattern::Rggb, 1, 1), 2);
    CHECK_EQ(BayerColorAt(BayerPattern::Bggr, 2, 2), 2);
    CHECK_EQ(BayerColorAt(BayerPattern::Grbg, 1, 0), 0);

    CHECK(FitsRowsBottomUp(""));
    CHECK(FitsRowsBottomUp("'BOTTOM-UP'"));
    CHECK(!FitsRowsBottomUp("'TOP-DOWN'"));
    CHECK(!FitsRowsBottomUp(" top-down "));
}

TEST_CASE("MTF: fixed points, monotonicity and midtones balance") {
    for (float m : {0.01f, 0.1f, 0.25f, 0.5f, 0.8f}) {
        CHECK_NEAR(Mtf(m, 0.0f), 0.0, 1e-7);
        CHECK_NEAR(Mtf(m, 1.0f), 1.0, 1e-7);
        CHECK_NEAR(Mtf(m, m), 0.5, 1e-5);
        float prev = 0.0f;
        for (int i = 1; i <= 100; ++i) {
            const float v = Mtf(m, static_cast<float>(i) / 100.0f);
            CHECK(v >= prev);
            prev = v;
        }
    }
    CHECK_NEAR(Mtf(0.5f, 0.3f), 0.3, 1e-7);
    CHECK_NEAR(Mtf(0.25f, -1.0f), 0.0, 1e-7);
    CHECK_NEAR(Mtf(0.25f, 5.0f), 1.0, 1e-7);
    CHECK_NEAR(Mtf(0.25f, NAN), 0.0, 1e-7);
}

TEST_CASE("channel statistics: median, MAD, NaN skipping, sampling") {
    const std::vector<float> v = {1, 2, 3, 4, 100, NAN, INFINITY};
    const ChannelStats s = ComputeChannelStats(v.data(), v.size());
    CHECK_EQ(s.samples, static_cast<std::size_t>(5));
    CHECK_NEAR(s.median, 3.0, 1e-6);
    CHECK_NEAR(s.mad, 1.0, 1e-6);
    CHECK_NEAR(s.minimum, 1.0, 1e-6);
    CHECK_NEAR(s.maximum, 100.0, 1e-6);
    CHECK_EQ(ComputeChannelStats(nullptr, 3).samples, static_cast<std::size_t>(0));

    std::vector<float> big(1000000);
    Lcg rng;
    for (float& x : big) {
        x = 0.1f + 0.01f * rng.Next();
    }
    const ChannelStats sampled = ComputeChannelStats(big.data(), big.size(), 10000);
    CHECK(sampled.samples <= 10001);
    CHECK_NEAR(sampled.median, 0.105, 0.001);
    CHECK_NEAR(sampled.mad, 0.0025, 0.0005);
}

TEST_CASE("Auto-STF puts the background median on the target") {
    ChannelStats s;
    s.median = 0.08f;
    s.mad = 0.004f;
    const StfParams p = ComputeAutoStf(s);
    CHECK_NEAR(p.shadows, 0.08 - 2.8 * 1.4826 * 0.004, 1e-5);
    CHECK(p.midtones > 0.0f && p.midtones < 0.5f);
    CHECK_NEAR(p.highlights, 1.0, 1e-7);
    CHECK_NEAR(ApplyStf(p, s.median), kStfTargetBackground, 1e-4);
    CHECK_NEAR(ApplyStf(p, 0.0f), 0.0, 1e-7);
    CHECK_NEAR(ApplyStf(p, 1.0f), 1.0, 1e-7);
    // Degenerate statistics never produce NaN or an inverted transfer.
    ChannelStats flat;
    flat.median = 0.5f;
    const StfParams q = ComputeAutoStf(flat);
    CHECK(q.shadows <= 0.5f);
    CHECK(std::isfinite(ApplyStf(q, 0.7f)));
    ChannelStats black;
    const StfParams z = ComputeAutoStf(black);
    CHECK(std::isfinite(ApplyStf(z, 0.5f)));
}

TEST_CASE("Malvar-He-Cutler debayer reproduces constant colours for all four patterns") {
    for (BayerPattern p : {BayerPattern::Rggb, BayerPattern::Bggr, BayerPattern::Grbg, BayerPattern::Gbrg}) {
        const FitsPlanes cfa = Mosaic(12, 10, p, 0.8f, 0.5f, 0.2f);
        FitsPlanes rgb;
        REQUIRE(DebayerMalvar(cfa, p, rgb));
        CHECK_EQ(rgb.channels, 3u);
        CHECK_EQ(rgb.width, 12u);
        const std::size_t plane = rgb.PlaneSize();
        // Exact for constant colours everywhere (mirror borders keep CFA parity).
        for (std::size_t i = 0; i < plane; ++i) {
            CHECK_NEAR(rgb.data[i], 0.8, 1e-5);
            CHECK_NEAR(rgb.data[plane + i], 0.5, 1e-5);
            CHECK_NEAR(rgb.data[2 * plane + i], 0.2, 1e-5);
        }
    }
    FitsPlanes rgb;
    const FitsPlanes tiny = Mosaic(2, 2, BayerPattern::Rggb, 1.0f, 0.5f, 0.25f);
    REQUIRE(DebayerMalvar(tiny, BayerPattern::Rggb, rgb));
    CHECK_NEAR(rgb.data[0], 1.0, 1e-5);
    CHECK(!DebayerMalvar(tiny, BayerPattern::None, rgb));
    FitsPlanes bad;
    CHECK(!DebayerMalvar(bad, BayerPattern::Rggb, rgb));
}

TEST_CASE("superpixel debayer and box binning") {
    const FitsPlanes cfa = Mosaic(5, 4, BayerPattern::Gbrg, 0.9f, 0.4f, 0.1f);
    FitsPlanes rgb;
    REQUIRE(DebayerSuperpixel(cfa, BayerPattern::Gbrg, rgb));
    CHECK_EQ(rgb.width, 2u);
    CHECK_EQ(rgb.height, 2u);
    CHECK_NEAR(rgb.data[0], 0.9, 1e-6);
    CHECK_NEAR(rgb.data[4], 0.4, 1e-6);
    CHECK_NEAR(rgb.data[8], 0.1, 1e-6);

    FitsPlanes src;
    src.width = 4;
    src.height = 2;
    src.channels = 1;
    src.data = {1, 3, 10, 20, 5, 7, 30, 40};
    FitsPlanes binned;
    REQUIRE(BinPlanes(src, 2, binned));
    CHECK_EQ(binned.width, 2u);
    CHECK_EQ(binned.height, 1u);
    CHECK_NEAR(binned.data[0], 4.0, 1e-6);
    CHECK_NEAR(binned.data[1], 25.0, 1e-6);
    CHECK(!BinPlanes(src, 1, binned));
}

TEST_CASE("RenderFits linear: [0,1] data as is, integer data by min..max, bottom-up flip") {
    FitsPlanes p;
    p.width = 2;
    p.height = 2;
    p.channels = 1;
    p.data = {0.0f, 0.5f, 1.0f, 0.25f};  // stored rows: y0 = bottom
    FitsRenderOptions o;
    o.linear = true;
    FitsRenderResult r = RenderFits(std::move(p), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    CHECK_EQ(r.frame.Width(), 2u);
    CHECK_NEAR(r.normalizationLow, 0.0, 1e-7);
    CHECK_NEAR(r.normalizationHigh, 1.0, 1e-7);
    CHECK_EQ(Px(r.frame, 0, 0)[0], 255);  // displayed top row = stored row 1
    CHECK_EQ(Px(r.frame, 1, 0)[0], 64);
    CHECK_EQ(Px(r.frame, 1, 1)[0], 128);
    CHECK_EQ(Px(r.frame, 0, 0)[3], 255);

    FitsPlanes ints;
    ints.width = 3;
    ints.height = 1;
    ints.channels = 1;
    ints.data = {1000.0f, 2000.0f, 3000.0f};
    o.bottomUp = false;
    r = RenderFits(std::move(ints), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    CHECK_EQ(Px(r.frame, 0, 0)[0], 0);
    CHECK_EQ(Px(r.frame, 1, 0)[0], 128);
    CHECK_EQ(Px(r.frame, 2, 0)[0], 255);
    CHECK_NEAR(r.normalizationLow, 1000.0, 1e-3);

    FitsPlanes nan;
    nan.width = 2;
    nan.height = 1;
    nan.channels = 1;
    nan.data = {NAN, 0.5f};
    r = RenderFits(std::move(nan), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    CHECK_EQ(Px(r.frame, 0, 0)[0], 0);
}

TEST_CASE("RenderFits Auto-STF lifts a faint background to ~25 % grey") {
    FitsPlanes p;
    p.width = 256;
    p.height = 128;
    p.channels = 1;
    p.data.resize(p.PlaneSize());
    Lcg rng;
    for (float& v : p.data) {
        v = 1000.0f + 40.0f * rng.Next();  // sky background, 16-bit style values
    }
    p.data[5] = 65535.0f;  // one saturated star
    FitsRenderOptions o;
    FitsRenderResult r = RenderFits(std::move(p), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    CHECK(r.linked);
    CHECK_EQ(r.stfChannels, 1u);
    double sum = 0.0;
    for (std::uint32_t y = 0; y < r.frame.Height(); ++y) {
        for (std::uint32_t x = 0; x < r.frame.Width(); ++x) {
            sum += Px(r.frame, x, y)[0];
        }
    }
    const double mean = sum / (r.frame.Width() * r.frame.Height()) / 255.0;
    CHECK(mean > 0.15 && mean < 0.4);  // linear display would be ~0.0
}

TEST_CASE("RenderFits: Bayer data is debayered (unlinked), RGB planes linked, preview box") {
    FitsPlanes cfa = Mosaic(64, 32, BayerPattern::Rggb, 3000.0f, 9000.0f, 2000.0f);
    Lcg rng;
    for (float& v : cfa.data) {
        v += 100.0f * rng.Next();
    }
    FitsRenderOptions o;
    o.bayer = BayerPattern::Rggb;
    o.bottomUp = false;
    FitsRenderResult r = RenderFits(std::move(cfa), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    CHECK(r.debayered);
    CHECK(!r.linked);
    CHECK_EQ(r.stfChannels, 3u);
    CHECK_EQ(r.sourceWidth, 64u);
    // Unlinked STF neutralises the strong green cast of raw OSC data.
    const std::uint8_t* c = Px(r.frame, 20, 10);
    CHECK(std::abs(static_cast<int>(c[1]) - static_cast<int>(c[2])) < 60);

    FitsPlanes cfa2 = Mosaic(64, 32, BayerPattern::Rggb, 3000.0f, 9000.0f, 2000.0f);
    o.linear = true;
    r = RenderFits(std::move(cfa2), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    const std::uint8_t* lin = Px(r.frame, 20, 10);
    CHECK(lin[1] > lin[2]);  // linear keeps the natural (green heavy) balance
    CHECK(lin[1] > lin[0]);

    FitsPlanes cfa3 = Mosaic(400, 200, BayerPattern::Rggb, 0.3f, 0.6f, 0.1f);
    o.linear = false;
    o.fastPreview = true;
    o.maxWidth = 50;
    o.maxHeight = 50;
    r = RenderFits(std::move(cfa3), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    CHECK_EQ(r.frame.Width(), 50u);
    CHECK_EQ(r.frame.Height(), 25u);
    CHECK_EQ(r.sourceWidth, 400u);
    CHECK_EQ(r.sourceHeight, 200u);

    FitsPlanes rgb;
    rgb.width = 4;
    rgb.height = 4;
    rgb.channels = 3;
    rgb.data.assign(48, 0.0f);
    for (std::size_t i = 0; i < rgb.data.size(); ++i) {
        rgb.data[i] = 0.1f + 0.001f * static_cast<float>(i % 7);
    }
    o = FitsRenderOptions{};
    r = RenderFits(std::move(rgb), o);
    REQUIRE(r.status == FitsRenderStatus::Ok);
    CHECK(!r.debayered);
    CHECK(r.linked);
}

TEST_CASE("RenderFits preserves the original linear range when the decoder bins pixels") {
    FitsPlanes preview{2, 1, 1, {250.0f, 500.0f}};
    FitsRenderOptions options;
    options.linear = true;
    options.originalRange = {0.0f, 1000.0f};
    const auto result = RenderFits(std::move(preview), options);
    REQUIRE(result.status == FitsRenderStatus::Ok);
    CHECK_EQ(result.normalizationLow, 0.0f);
    CHECK_EQ(result.normalizationHigh, 1000.0f);
    CHECK_EQ(Px(result.frame, 0, 0)[0], 64);
    CHECK_EQ(Px(result.frame, 1, 0)[0], 128);
}

TEST_CASE("RenderFits: invalid input and cancellation") {
    FitsRenderOptions o;
    CHECK(RenderFits(FitsPlanes{}, o).status == FitsRenderStatus::Invalid);
    FitsPlanes wrong;
    wrong.width = 2;
    wrong.height = 2;
    wrong.channels = 2;
    wrong.data.assign(8, 0.0f);
    CHECK(RenderFits(std::move(wrong), o).status == FitsRenderStatus::Invalid);
    FitsPlanes shortData;
    shortData.width = 4;
    shortData.height = 4;
    shortData.channels = 1;
    shortData.data.assign(3, 0.0f);
    CHECK(RenderFits(std::move(shortData), o).status == FitsRenderStatus::Invalid);

    std::int32_t flag = 1;
    o.cancel = CancellationToken(&flag);
    FitsPlanes p = Mosaic(8, 8, BayerPattern::Rggb, 1, 2, 3);
    o.bayer = BayerPattern::Rggb;
    CHECK(RenderFits(std::move(p), o).status == FitsRenderStatus::Cancelled);
}

YAIV_TEST_MAIN()
