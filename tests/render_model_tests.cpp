// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3A: renderer model — constant buffer construction and the CPU
// reference of the HLSL pixel shader (sampling choice, HDR / SDR output,
// transparency backgrounds, detail-layer priority).
#include <array>
#include <cmath>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/render_model.h"

using namespace yaiv::core;

namespace {

RenderInput BaseInput() {
    RenderInput in;
    in.targetWidth = 200;
    in.targetHeight = 100;
    in.scale = 1.0;
    in.offsetX = 50.0;
    in.offsetY = 10.0;
    in.imageWidth = 100.0;
    in.imageHeight = 80.0;
    RenderLayer& base = in.layers[0];
    base.present = true;
    base.textureWidth = 100;
    base.textureHeight = 80;
    base.imageRect = {0.0f, 0.0f, 100.0f, 80.0f};
    return in;
}

struct Call {
    int layer;
    float u;
    float v;
    bool nearest;
};

LayerSampler Constant(std::array<float, 4> texel, std::vector<Call>* calls = nullptr) {
    return [texel, calls](int layer, float u, float v, bool nearest) {
        if (calls != nullptr) {
            calls->push_back({layer, u, v, nearest});
        }
        return texel;
    };
}

}  // namespace

TEST_CASE("render model: output mode selection") {
    RenderInput in = BaseInput();
    CHECK(SelectOutputMode(in) == OutputMode::SdrPassthrough);
    in.hdrContent = true;
    CHECK(SelectOutputMode(in) == OutputMode::SdrToneMapped);  // SDR display
    in.display.hdrEnabled = true;
    CHECK(SelectOutputMode(in) == OutputMode::HdrDisplay);
    in.hdrOutputRequested = false;  // user "SDR" comparison
    CHECK(SelectOutputMode(in) == OutputMode::SdrToneMapped);
    in.hdrContent = false;
    CHECK(SelectOutputMode(in) == OutputMode::SdrPassthrough);
}

TEST_CASE("render model: clip masks pixels without rescaling the texture") {
    RenderInput in = BaseInput();
    in.imageClip = {30.0f, 25.0f, 40.0f, 25.0f};
    const auto constants = BuildRenderConstants(in);
    std::vector<Call> calls;
    const auto sample = Constant({1.0f, 0.0f, 0.0f, 1.0f}, &calls);
    ShadePixel(constants, 79.5f, 35.5f, sample);
    ShadePixel(constants, 80.5f, 34.5f, sample);
    ShadePixel(constants, 120.0f, 35.5f, sample);
    ShadePixel(constants, 80.5f, 60.0f, sample);
    CHECK(calls.empty());
    ShadePixel(constants, 80.5f, 35.5f, sample);
    CHECK(calls.size() == 1);
    CHECK_NEAR(calls.front().u, 0.305f, 1e-5);
    CHECK_NEAR(calls.front().v, 0.31875f, 1e-5);
}

TEST_CASE("render model: nearest-neighbour from 200 % (per layer texel scale)") {
    RenderInput in = BaseInput();
    in.scale = 1.99;
    CHECK(!LayerUsesNearest(in, 0));
    in.scale = 2.0;
    CHECK(LayerUsesNearest(in, 0));
    CHECK_NEAR(LayerMagnification(in, 0), 2.0, 1e-12);
    in.scale = 0.25;
    CHECK(!LayerUsesNearest(in, 0));
    // A half-size preview at 100 % is already magnified 2x.
    in.scale = 1.0;
    in.layers[0].textureWidth = 50;
    in.layers[0].textureHeight = 40;
    CHECK(LayerUsesNearest(in, 0));
    // Rasterised vector layers are always filtered.
    in.layers[0].vector = true;
    CHECK(!LayerUsesNearest(in, 0));
    in.layers[0].vector = false;
    in.nearestMagnification = 4.0f;
    CHECK(!LayerUsesNearest(in, 0));
    CHECK(!LayerUsesNearest(in, 5));
    CHECK_NEAR(LayerMagnification(in, 1), 0.0, 1e-12);  // no texture

    const RenderConstants c = BuildRenderConstants(BaseInput());
    CHECK_NEAR(c.layerParams[0][0], 1.0, 0);
    CHECK_NEAR(c.layerParams[0][1], 0.0, 0);
    CHECK_NEAR(c.layerParams[1][0], 0.0, 0);  // detail layer absent
    RenderInput zoomed = BaseInput();
    zoomed.scale = 3.0;
    CHECK_NEAR(BuildRenderConstants(zoomed).layerParams[0][1], 1.0, 0);
}

TEST_CASE("render model: constants for SDR / HDR displays") {
    RenderInput in = BaseInput();
    RenderConstants c = BuildRenderConstants(in);
    CHECK_NEAR(c.view[0], 1.0, 0);
    CHECK_NEAR(c.view[1], 50.0, 0);
    CHECK_NEAR(c.view[3], 1.0, 0);
    CHECK_NEAR(c.image[2], 0.01, 1e-7);
    CHECK_NEAR(c.tone[0], 0.0, 0);
    CHECK_NEAR(c.tone[1], 1.0, 0);
    CHECK_NEAR(c.tone[2], 1.0, 0);  // SDR display: scRGB 1.0 == white
    CHECK_NEAR(c.target[0], 200.0, 0);

    in.display.hdrEnabled = true;
    in.display.sdrWhiteNits = 240.0f;
    in.display.maxLuminanceNits = 600.0f;
    in.hdrContent = true;
    in.contentPeakNits = 4000.0f;
    c = BuildRenderConstants(in);
    CHECK_NEAR(c.tone[0], 1.0, 0);
    CHECK_NEAR(c.tone[1], 80.0 / 203.0, 1e-6);
    CHECK_NEAR(c.tone[2], 3.0, 1e-6);           // SDR white 240 nits == scRGB 3.0
    CHECK_NEAR(c.peaks[0], 4000.0 / 203.0, 1e-3);
    CHECK_NEAR(c.peaks[1], 600.0 / 240.0, 1e-6);

    in.display.maxLuminanceNits = 0.0f;  // unknown -> 1000 nits assumed
    in.contentPeakNits = 0.0f;
    c = BuildRenderConstants(in);
    CHECK_NEAR(c.peaks[0], 1000.0 / 203.0, 1e-4);
    CHECK_NEAR(c.peaks[1], 1000.0 / 240.0, 1e-4);

    RenderInput empty;
    const RenderConstants e = BuildRenderConstants(empty);
    CHECK_NEAR(e.view[3], 0.0, 0);
    CHECK_NEAR(e.image[2], 0.0, 0);
}

TEST_CASE("render model: background colours per mode and theme") {
    const auto lightChecker = BackgroundColorsSrgb(BackgroundMode::Checkerboard, false);
    const auto darkChecker = BackgroundColorsSrgb(BackgroundMode::Checkerboard, true);
    CHECK(lightChecker[0][0] > 0.8f);
    CHECK(darkChecker[0][0] < 0.3f);
    CHECK(std::fabs(lightChecker[0][0] - lightChecker[1][0]) < 0.1f);  // soft contrast
    CHECK(std::fabs(lightChecker[0][0] - lightChecker[1][0]) > 0.02f);
    CHECK_NEAR(BackgroundColorsSrgb(BackgroundMode::Black, true)[0][0], 0.0, 0);
    CHECK_NEAR(BackgroundColorsSrgb(BackgroundMode::White, true)[1][2], 1.0, 0);
    CHECK_NEAR(BackgroundColorsSrgb(BackgroundMode::DarkGray, false)[0][1], 0x33 / 255.0, 1e-6);
}

TEST_CASE("shade: outside the picture is transparent, opaque SDR on SDR / HDR displays") {
    RenderInput in = BaseInput();
    RenderConstants c = BuildRenderConstants(in);
    const auto white = Constant({1.0f, 1.0f, 1.0f, 1.0f});
    const auto outside = ShadePixel(c, 10.5f, 10.5f, white);
    CHECK_NEAR(outside[3], 0.0, 0);
    CHECK_NEAR(ShadePixel(c, 150.5f, 50.5f, white)[3], 0.0, 0);  // x == offset + width -> outside
    const auto inside = ShadePixel(c, 60.5f, 20.5f, white);
    CHECK_NEAR(inside[0], 1.0, 1e-6);
    CHECK_NEAR(inside[3], 1.0, 0);

    in.display.hdrEnabled = true;
    in.display.sdrWhiteNits = 240.0f;
    c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 60.5f, 20.5f, white)[1], 3.0, 1e-5);  // SDR white at system SDR level
    const auto mid = ShadePixel(c, 60.5f, 20.5f, Constant({0.5f, 0.5f, 0.5f, 1.0f}));
    CHECK_NEAR(mid[0], 0.2140411 * 3.0, 1e-4);

    RenderInput none;
    none.imageWidth = 10;
    none.imageHeight = 10;
    CHECK_NEAR(ShadePixel(BuildRenderConstants(none), 1.0f, 1.0f, white)[3], 0.0, 0);
}

TEST_CASE("shade: transparency backgrounds (checkerboard anchored to the picture, solids)") {
    RenderInput in = BaseInput();
    in.checkerSizePx = 8.0f;
    RenderConstants c = BuildRenderConstants(in);
    const auto clear = Constant({0.0f, 0.0f, 0.0f, 0.0f});
    const auto a = ShadePixel(c, 50.5f, 10.5f, clear);  // first cell at the picture origin
    const auto b = ShadePixel(c, 58.5f, 10.5f, clear);  // next cell
    const auto d = ShadePixel(c, 58.5f, 18.5f, clear);  // diagonal == first colour
    CHECK_NEAR(a[3], 1.0, 0);
    CHECK(std::fabs(a[0] - b[0]) > 0.01f);
    CHECK_NEAR(a[0], d[0], 1e-7);
    CHECK_NEAR(a[0], SrgbToLinear(0xF7 / 255.0f), 1e-6);

    in.background = BackgroundMode::Black;
    c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 70.5f, 30.5f, clear)[0], 0.0, 0);
    // 50 % white (premultiplied, sRGB encoded) over black -> 0.5 linear.
    const auto half = ShadePixel(c, 70.5f, 30.5f, Constant({0.5f, 0.5f, 0.5f, 0.5f}));
    CHECK_NEAR(half[0], 0.5, 1e-5);
    CHECK_NEAR(half[3], 1.0, 0);

    in.background = BackgroundMode::White;
    c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 70.5f, 30.5f, clear)[2], 1.0, 1e-6);
    in.background = BackgroundMode::DarkGray;
    in.display.hdrEnabled = true;
    in.display.sdrWhiteNits = 160.0f;
    c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 70.5f, 30.5f, clear)[1], SrgbToLinear(0x33 / 255.0f) * 2.0, 1e-5);
    in.background = BackgroundMode::Checkerboard;
    in.darkTheme = true;
    c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 50.5f, 10.5f, clear)[0], SrgbToLinear(0x3A / 255.0f) * 2.0, 1e-5);
}

TEST_CASE("shade: HDR content — HDR display keeps highlights, SDR tone maps") {
    RenderInput in = BaseInput();
    in.hdrContent = true;
    in.contentPeakNits = 1000.0f;
    in.layers[0].encoding = LayerEncoding::LinearHalf;
    in.display.hdrEnabled = true;
    in.display.sdrWhiteNits = 203.0f;
    in.display.maxLuminanceNits = 1000.0f;
    const auto nits1000 = Constant({12.5f, 12.5f, 12.5f, 1.0f});  // scRGB 1000 nits
    RenderConstants c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 60.5f, 20.5f, nits1000)[0], 12.5, 1e-3);  // exact (panel can show it)

    in.display.maxLuminanceNits = 400.0f;  // dimmer panel: roll off to its peak
    c = BuildRenderConstants(in);
    const auto rolled = ShadePixel(c, 60.5f, 20.5f, nits1000);
    CHECK_NEAR(rolled[0] * 80.0, 400.0, 1.0);
    const auto refWhite = ShadePixel(c, 60.5f, 20.5f, Constant({203.0f / 80.0f, 203.0f / 80.0f, 203.0f / 80.0f, 1.0f}));
    CHECK_NEAR(refWhite[0] * 80.0, 203.0, 0.5);  // diffuse white untouched

    in.hdrOutputRequested = false;  // one-click SDR comparison on the HDR display
    c = BuildRenderConstants(in);
    const auto sdrPeak = ShadePixel(c, 60.5f, 20.5f, nits1000);
    CHECK_NEAR(sdrPeak[0], 203.0 / 80.0, 1e-3);  // peak -> SDR white
    const auto sdrRef = ShadePixel(c, 60.5f, 20.5f, Constant({203.0f / 80.0f, 203.0f / 80.0f, 203.0f / 80.0f, 1.0f}));
    CHECK(sdrRef[0] > 0.85f * 203.0f / 80.0f);  // not grey

    in.display.hdrEnabled = false;  // SDR monitor
    in.hdrOutputRequested = true;
    c = BuildRenderConstants(in);
    const auto onSdr = ShadePixel(c, 60.5f, 20.5f, nits1000);
    CHECK_NEAR(onSdr[0], 1.0, 1e-4);
    const auto semi = ShadePixel(c, 60.5f, 20.5f, Constant({6.25f, 6.25f, 6.25f, 0.5f}));  // premultiplied
    CHECK(semi[0] > 0.5f && semi[0] <= 1.0f);

    // Low Windows SDR brightness slider (e.g. 120 nits) must NOT dim absolute HDR
    // content on an HDR monitor, while SDR comparison still targets sdrWhite.
    in.display.hdrEnabled = true;
    in.display.sdrWhiteNits = 120.0f;
    in.display.maxLuminanceNits = 1000.0f;
    in.hdrOutputRequested = true;
    c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 60.5f, 20.5f, nits1000)[0], 12.5, 1e-3);
    in.hdrOutputRequested = false;
    c = BuildRenderConstants(in);
    CHECK_NEAR(ShadePixel(c, 60.5f, 20.5f, nits1000)[0], 120.0 / 80.0, 1e-3);
}

TEST_CASE("shade: detail layer priority and texture coordinates") {
    RenderInput in = BaseInput();
    in.scale = 2.0;
    in.offsetX = 0.0;
    in.offsetY = 0.0;
    in.layers[1].present = true;
    in.layers[1].textureWidth = 100;
    in.layers[1].textureHeight = 100;
    in.layers[1].vector = true;
    in.layers[1].encoding = LayerEncoding::Srgb8;
    in.layers[1].imageRect = {20.0f, 10.0f, 50.0f, 50.0f};
    const RenderConstants c = BuildRenderConstants(in);
    CHECK_NEAR(c.layerParams[1][1], 0.0, 0);  // vector detail: filtered
    CHECK_NEAR(c.layerParams[0][1], 1.0, 0);  // base preview at 200 %: nearest

    std::vector<Call> calls;
    const auto s = Constant({1.0f, 1.0f, 1.0f, 1.0f}, &calls);
    ShadePixel(c, 2.0f * 45.0f, 2.0f * 35.0f, s);  // image (45, 35): inside the detail rect
    REQUIRE(calls.size() == 1);
    CHECK_EQ(calls[0].layer, 1);
    CHECK_NEAR(calls[0].u, 0.5, 1e-6);
    CHECK_NEAR(calls[0].v, 0.5, 1e-6);
    CHECK(!calls[0].nearest);
    calls.clear();
    ShadePixel(c, 2.0f * 10.0f, 2.0f * 70.0f, s);  // image (10, 70): base only
    REQUIRE(calls.size() == 1);
    CHECK_EQ(calls[0].layer, 0);
    CHECK_NEAR(calls[0].u, 0.1, 1e-6);
    CHECK_NEAR(calls[0].v, 70.0 / 80.0, 1e-6);
    CHECK(calls[0].nearest);

    RenderInput hidden = in;
    hidden.layers[1].visible = false;
    calls.clear();
    ShadePixel(BuildRenderConstants(hidden), 90.0f, 70.0f, s);
    REQUIRE(calls.size() == 1);
    CHECK_EQ(calls[0].layer, 0);
}

TEST_CASE("render model: frosted glass circles packing") {
    RenderInput in = BaseInput();
    in.frostedCircles[0] = {100.0f, 50.0f, 24.0f, 0.85f, 1.0f};
    in.frostedCircles[1] = {200.0f, 50.0f, 24.0f, 0.0f, 0.5f};  // zero opacity -> inactive
    const RenderConstants c = BuildRenderConstants(in);
    CHECK_NEAR(c.frostedCircles[0][0], 100.0, 1e-6);
    CHECK_NEAR(c.frostedCircles[0][2], 24.0, 1e-6);
    CHECK_NEAR(c.frostedCircles[0][3], 0.85, 1e-6);
    CHECK_NEAR(c.frostedHover[0], 1.0, 1e-6);
    CHECK_NEAR(c.frostedCircles[1][2], 0.0, 0.0);
    CHECK_NEAR(c.frostedHover[1], 0.0, 0.0);
}

TEST_CASE("render model: frosted glass panels and separate style packing") {
    RenderInput in = BaseInput();
    in.frostedPanels[0] = {10.0f, 20.0f, 270.0f, 520.0f, 12.0f, 0.9f};
    in.frostedPanels[1] = {50.0f, 50.0f, 92.0f, 92.0f, 40.0f, 1.0f};  // radius clamped to half-edge 21
    in.frostedPanels[2] = {0.0f, 0.0f, 100.0f, 100.0f, 10.0f, 0.0f}; // inactive
    in.frostedStyle = {0.42f, 1.35f, 0.65f, 2.5f, 0.75f, 2.4f};  // blur & brightness clamped to 2.0
    const RenderConstants c = BuildRenderConstants(in);
    CHECK_NEAR(c.frostedPanelsRect[0][0], 140.0, 1e-5);
    CHECK_NEAR(c.frostedPanelsRect[0][1], 270.0, 1e-5);
    CHECK_NEAR(c.frostedPanelsRect[0][2], 130.0, 1e-5);
    CHECK_NEAR(c.frostedPanelsRect[0][3], 250.0, 1e-5);
    CHECK_NEAR(c.frostedPanelsParam[0][0], 12.0, 1e-5);
    CHECK_NEAR(c.frostedPanelsParam[0][1], 0.9, 1e-5);
    CHECK_NEAR(c.frostedPanelsParam[1][0], 21.0, 1e-5);
    CHECK_NEAR(c.frostedPanelsRect[2][2], 0.0, 0.0);
    CHECK_NEAR(c.frostedStyle[0], 0.42, 1e-5);
    CHECK_NEAR(c.frostedStyle[1], 1.35, 1e-5);
    CHECK_NEAR(c.frostedStyle[2], 0.65, 1e-5);
    CHECK_NEAR(c.frostedStyle[3], 2.0, 1e-5);
    CHECK_NEAR(c.frostedBrightness[0], 0.75, 1e-5);
    CHECK_NEAR(c.frostedBrightness[1], 2.0, 1e-5);
}

TEST_CASE("astronomy grid keeps all nine source anchors aligned at physical pixel scale") {
    auto input = BaseInput();
    input.targetWidth = 36;
    input.targetHeight = 36;
    input.astroGridProgress = 1.0f;
    input.scale = 0.01;
    std::vector<Call> calls;
    const auto sampler = Constant({1, 1, 1, 1}, &calls);
    auto constants = BuildRenderConstants(input);
    const float x[] = {0.5f, 45.5f, 90.5f};
    const float y[] = {0.5f, 35.5f, 70.5f};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            ShadePixel(constants, col * 13.0f + 0.5f, row * 13.0f + 0.5f, sampler);
            REQUIRE(!calls.empty());
            CHECK(std::abs(calls.back().u * 100 - x[col]) < 1e-4);
            CHECK(std::abs(calls.back().v * 80 - y[row]) < 1e-4);
            CHECK(calls.back().nearest);
            ShadePixel(constants, col * 13.0f + 1.5f, row * 13.0f + 0.5f, sampler);
            CHECK(std::abs(calls.back().u * 100 - x[col] - 1) < 1e-4);
        }
    }
    calls.clear();
    ShadePixel(constants, 11.5f, 0.5f, sampler);
    CHECK(calls.empty());
    input.layers[0].textureWidth = 25;
    input.layers[0].textureHeight = 20;
    constants = BuildRenderConstants(input);
    ShadePixel(constants, 26.5f, 26.5f, sampler);
    REQUIRE(!calls.empty());
    CHECK(!calls.back().nearest);
    CHECK(std::abs(calls.back().u * 100 - x[2]) < 1e-4);
    CHECK(std::abs(calls.back().v * 80 - y[2]) < 1e-4);
}

TEST_CASE("astronomy transition moves all nine fixed source crops and fades the backdrop late") {
    auto input = BaseInput();
    input.targetWidth = 36;
    input.targetHeight = 36;
    input.scale = 0.25;
    input.offsetX = 5.0;
    input.offsetY = 8.0;
    const auto white = Constant({1, 1, 1, 1});
    const auto start = ShadePixel(BuildRenderConstants(input), 12, 14, white);
    input.astroGridProgress = 0.15f;
    const auto early = ShadePixel(BuildRenderConstants(input), 12, 14, white);
    CHECK_EQ(start[0], early[0]);

    input.astroGridProgress = 0.5f;
    const auto midway = BuildRenderConstants(input);
    const auto fading = ShadePixel(midway, 12, 14, white);
    CHECK(fading[0] < early[0]);
    CHECK(fading[3] > 0.0f);
    CHECK(std::abs(midway.astroColumns[3] - 0.625f) < 1e-6);
    std::vector<Call> calls;
    const auto sampler = Constant({1, 1, 1, 1}, &calls);
    const float cropX[] = {0.5f, 45.5f, 90.5f};
    const float cropY[] = {0.5f, 35.5f, 70.5f};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            ShadePixel(midway, midway.astroColumns[col] + 0.3125f, midway.astroRows[row] + 0.3125f, sampler);
            REQUIRE(!calls.empty());
            CHECK(std::abs(calls.back().u * 100.0f - cropX[col]) < 1e-4);
            CHECK(std::abs(calls.back().v * 80.0f - cropY[row]) < 1e-4);
            CHECK(!calls.back().nearest);
        }
    }
    CHECK_EQ(calls.size(), 9u);

    input.astroGridProgress = 0.97f;
    CHECK_EQ(ShadePixel(BuildRenderConstants(input), 12, 14, white)[3], 0.0f);
    input.astroGridProgress = 1.0f;
    CHECK_EQ(ShadePixel(BuildRenderConstants(input), 12, 14, white)[3], 0.0f);
}

YAIV_TEST_MAIN()
