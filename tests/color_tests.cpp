// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3A: transfer functions (sRGB / PQ / HLG), gamut, half floats, tone
// mapping and the CPU pixel conversions of the HDR pipeline.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/pixel_convert.h"
#include "yaiv/core/pixel_pack.h"

using namespace yaiv::core;

namespace {

void PutHalf4(FrameBuffer& fb, std::uint32_t x, std::uint32_t y, float r, float g, float b, float a) {
    const std::uint16_t h[4] = {FloatToHalf(r), FloatToHalf(g), FloatToHalf(b), FloatToHalf(a)};
    std::memcpy(fb.Row(y) + static_cast<std::size_t>(x) * 8u, h, sizeof(h));
}

std::array<float, 4> GetHalf4(const FrameBuffer& fb, std::uint32_t x, std::uint32_t y) {
    std::uint16_t h[4];
    std::memcpy(h, fb.Row(y) + static_cast<std::size_t>(x) * 8u, sizeof(h));
    return {HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2]), HalfToFloat(h[3])};
}

std::uint16_t Code16(float encoded) {
    return static_cast<std::uint16_t>(std::lround(std::clamp(encoded, 0.0f, 1.0f) * 65535.0f));
}

}  // namespace

TEST_CASE("color: sRGB EOTF / inverse, sign preserving, round trip") {
    CHECK_NEAR(SrgbToLinear(0.0f), 0.0, 1e-9);
    CHECK_NEAR(SrgbToLinear(1.0f), 1.0, 1e-6);
    CHECK_NEAR(SrgbToLinear(0.5f), 0.2140411, 1e-5);
    CHECK_NEAR(SrgbToLinear(0.04045f), 0.04045 / 12.92, 1e-7);
    CHECK_NEAR(LinearToSrgb(0.2140411f), 0.5, 1e-5);
    CHECK_NEAR(SrgbToLinear(-0.5f), -0.2140411, 1e-5);  // scRGB negative values
    CHECK(SrgbToLinear(1.5f) > 1.0f);                    // extended range
    for (int i = 0; i <= 1000; ++i) {
        const float v = static_cast<float>(i) / 1000.0f;
        CHECK_NEAR(LinearToSrgb(SrgbToLinear(v)), v, 2e-5);
    }
}

TEST_CASE("color: PQ (ST 2084) reference points and round trip") {
    CHECK_NEAR(PqToNits(0.0f), 0.0, 1e-6);
    CHECK_NEAR(PqToNits(1.0f), 10000.0, 0.5);
    CHECK_NEAR(NitsToPq(100.0f), 0.508078, 2e-4);
    CHECK_NEAR(NitsToPq(203.0f), 0.580690, 2e-4);  // BT.2408 reference white (58 %)
    CHECK_NEAR(NitsToPq(1000.0f), 0.751827, 2e-4);
    CHECK_NEAR(PqToNits(0.580690f), 203.0, 0.3);
    for (float nits : {0.1f, 1.0f, 10.0f, 80.0f, 400.0f, 4000.0f, 9999.0f}) {
        CHECK_NEAR(PqToNits(NitsToPq(nits)), nits, nits * 1e-3 + 1e-3);
    }
    CHECK_NEAR(PqToNits(-1.0f), 0.0, 1e-6);  // clamped
    CHECK_NEAR(PqToNits(2.0f), 10000.0, 0.5);
}

TEST_CASE("color: HLG OETF / inverse / OOTF (BT.2100, BT.2408 75 % = 203 nits)") {
    CHECK_NEAR(HlgOetf(0.0f), 0.0, 1e-7);
    CHECK_NEAR(HlgOetf(1.0f / 12.0f), 0.5, 1e-6);
    CHECK_NEAR(HlgOetf(1.0f), 1.0, 1e-5);
    for (int i = 0; i <= 100; ++i) {
        const float e = static_cast<float>(i) / 100.0f;
        CHECK_NEAR(HlgOetf(HlgInverseOetf(e)), e, 2e-5);
    }
    const std::array<float, 3> white = HlgOotf({1.0f, 1.0f, 1.0f});
    CHECK_NEAR(white[0], 1000.0, 0.5);
    CHECK_NEAR(white[2], 1000.0, 0.5);
    const float s = HlgInverseOetf(0.75f);
    const std::array<float, 3> ref = HlgOotf({s, s, s});
    CHECK_NEAR(ref[1], 203.0, 2.0);
    const std::array<float, 3> black = HlgOotf({0.0f, 0.0f, 0.0f});
    CHECK_NEAR(black[0], 0.0, 1e-9);
}

TEST_CASE("color: gamut matrices keep white, wide gamut goes negative in scRGB") {
    for (ColorPrimaries p : {ColorPrimaries::Bt2020, ColorPrimaries::DisplayP3, ColorPrimaries::Bt709}) {
        const std::array<float, 3> w = Apply(PrimariesToBt709(p), {1.0f, 1.0f, 1.0f});
        CHECK_NEAR(w[0], 1.0, 1e-4);
        CHECK_NEAR(w[1], 1.0, 1e-4);
        CHECK_NEAR(w[2], 1.0, 1e-4);
    }
    const std::array<float, 3> green2020 = Apply(PrimariesToBt709(ColorPrimaries::Bt2020), {0.0f, 1.0f, 0.0f});
    CHECK(green2020[0] < 0.0f);
    CHECK(green2020[1] > 1.0f);
    CHECK_NEAR(LuminanceBt709(1.0f, 1.0f, 1.0f), 1.0, 1e-6);
}

TEST_CASE("color: half float conversion is exact and correctly rounded") {
    CHECK_EQ(FloatToHalf(0.0f), static_cast<std::uint16_t>(0x0000));
    CHECK_EQ(FloatToHalf(-0.0f), static_cast<std::uint16_t>(0x8000));
    CHECK_EQ(FloatToHalf(1.0f), static_cast<std::uint16_t>(0x3C00));
    CHECK_EQ(FloatToHalf(0.5f), static_cast<std::uint16_t>(0x3800));
    CHECK_EQ(FloatToHalf(-2.0f), static_cast<std::uint16_t>(0xC000));
    CHECK_EQ(FloatToHalf(65504.0f), static_cast<std::uint16_t>(0x7BFF));
    CHECK_EQ(FloatToHalf(65519.0f), static_cast<std::uint16_t>(0x7BFF));
    CHECK_EQ(FloatToHalf(65520.0f), static_cast<std::uint16_t>(0x7C00));  // rounds to inf
    CHECK_EQ(FloatToHalf(std::numeric_limits<float>::infinity()), static_cast<std::uint16_t>(0x7C00));
    CHECK(std::isnan(HalfToFloat(FloatToHalf(std::numeric_limits<float>::quiet_NaN()))));
    CHECK_EQ(FloatToHalf(std::ldexp(1.0f, -14)), static_cast<std::uint16_t>(0x0400));  // smallest normal
    CHECK_EQ(FloatToHalf(std::ldexp(1.0f, -24)), static_cast<std::uint16_t>(0x0001));  // smallest subnormal
    CHECK_EQ(FloatToHalf(std::ldexp(1.0f, -25)), static_cast<std::uint16_t>(0x0000));  // tie -> even (0)
    CHECK_EQ(FloatToHalf(std::ldexp(1.5f, -25)), static_cast<std::uint16_t>(0x0001));
    CHECK_EQ(FloatToHalf(1e-9f), static_cast<std::uint16_t>(0x0000));
    // 1 + 2^-11 is exactly half way between 1.0 and the next half: ties to even (1.0).
    CHECK_EQ(FloatToHalf(1.0f + std::ldexp(1.0f, -11)), static_cast<std::uint16_t>(0x3C00));
    CHECK_EQ(FloatToHalf(1.0f + std::ldexp(3.0f, -11)), static_cast<std::uint16_t>(0x3C02));

    // Every finite half survives half -> float -> half.
    int mismatches = 0;
    for (std::uint32_t h = 0; h <= 0xFFFFu; ++h) {
        const auto half = static_cast<std::uint16_t>(h);
        if ((half & 0x7C00u) == 0x7C00u && (half & 0x03FFu) != 0) {
            continue;  // NaN payloads
        }
        if (FloatToHalf(HalfToFloat(half)) != half) {
            ++mismatches;
        }
    }
    CHECK_EQ(mismatches, 0);
    CHECK_NEAR(HalfToFloat(0x0001), std::ldexp(1.0, -24), 1e-12);
    CHECK_NEAR(HalfToFloat(0x3555), 0.333251953125, 1e-12);
}

TEST_CASE("tonemap: shoulder curve is identity below the knee and C1 continuous") {
    CHECK_NEAR(ShoulderCurve(0.0f, 5.0f), 0.0, 1e-9);
    CHECK_NEAR(ShoulderCurve(0.5f, 5.0f), 0.5, 1e-9);
    CHECK_NEAR(ShoulderCurve(kToneMapKnee, 5.0f), kToneMapKnee, 1e-7);
    CHECK_NEAR(ShoulderCurve(5.0f, 5.0f), 1.0, 1e-5);
    CHECK_NEAR(ShoulderCurve(50.0f, 5.0f), 1.0, 1e-6);  // clamps above the white point
    const float h = 1e-3f;
    const float slope = (ShoulderCurve(kToneMapKnee + h, 5.0f) - ShoulderCurve(kToneMapKnee, 5.0f)) / h;
    CHECK_NEAR(slope, 1.0, 5e-3);
    float last = -1.0f;
    bool monotonic = true;
    for (int i = 0; i <= 2000; ++i) {
        const float y = ShoulderCurve(static_cast<float>(i) * 0.005f, 8.0f);
        monotonic = monotonic && y >= last;
        last = y;
    }
    CHECK(monotonic);
    CHECK_NEAR(ShoulderCurve(2.0f, 1.0f), 1.0, 1e-9);  // white <= 1: hard clamp
    CHECK_NEAR(ShoulderCurve(-1.0f, 4.0f), 0.0, 1e-9);
}

TEST_CASE("tonemap: Reinhard-Jodie keeps mid tones, SDR white bright, peak at 1, hues") {
    const float white = 1000.0f / kHdrReferenceWhiteNits;
    const auto grey = ToneMap({0.5f, 0.5f, 0.5f}, white);
    CHECK_NEAR(grey[0], 0.5, 1e-6);  // untouched below the knee
    const auto colour = ToneMap({0.6f, 0.3f, 0.1f}, white);
    CHECK_NEAR(colour[0], 0.6, 1e-6);
    CHECK_NEAR(colour[1], 0.3, 1e-6);
    CHECK_NEAR(colour[2], 0.1, 1e-6);
    const auto ref = ToneMap({1.0f, 1.0f, 1.0f}, white);
    CHECK(ref[0] > 0.85f);  // reference white stays bright: no grey wash-out
    CHECK(ref[0] < 1.0f);
    const auto peak = ToneMap({white, white, white}, white);
    CHECK_NEAR(peak[0], 1.0, 1e-4);
    const auto hot = ToneMap({8.0f, 1.0f, 0.5f}, 10.0f);
    CHECK(hot[0] <= 1.0f && hot[1] <= 1.0f && hot[2] <= 1.0f);
    CHECK(hot[0] > hot[1] && hot[1] > hot[2]);  // ordering (hue family) preserved
    const auto negative = ToneMap({-1.0f, 0.2f, 0.2f}, white);
    CHECK_NEAR(negative[0], 0.0, 1e-9);
    const auto aces = ToneMap({1.0f, 1.0f, 1.0f}, white, ToneMapOperator::AcesFitted);
    CHECK(aces[0] > 0.6f && aces[0] < 0.75f);
    const auto acesHot = ToneMap({100.0f, 100.0f, 100.0f}, white, ToneMapOperator::AcesFitted);
    CHECK(acesHot[0] <= 1.0f && acesHot[0] > 0.98f);
}

TEST_CASE("tonemap: HDR display mapping only rolls off what the panel cannot show") {
    const auto pass = DisplayMap({3.0f, 2.0f, 1.0f}, 4.0f, 5.0f);
    CHECK_NEAR(pass[0], 3.0, 1e-6);
    const auto top = DisplayMap({10.0f, 10.0f, 10.0f}, 10.0f, 4.0f);
    CHECK_NEAR(top[0], 4.0, 1e-4);  // content peak lands exactly on the display peak
    const auto mid = DisplayMap({1.0f, 0.5f, 0.25f}, 10.0f, 4.0f);
    CHECK_NEAR(mid[0], 1.0, 1e-6);  // below the knee (0.75 * peak) unchanged
    const auto bright = DisplayMap({6.0f, 3.0f, 1.5f}, 10.0f, 4.0f);
    CHECK(bright[0] <= 4.0f);
    CHECK_NEAR(bright[1] / bright[0], 0.5, 1e-5);  // max-RGB scaling keeps the hue
}

TEST_CASE("convert: PQ / HLG / sRGB 16-bit -> scRGB half premultiplied") {
    FrameBuffer out = FrameBuffer::Allocate(4, 1, PixelFormat::Rgba16FloatPremultiplied);
    REQUIRE(out.Valid());
    const std::uint16_t pq203 = Code16(NitsToPq(203.0f));
    const std::uint16_t pq1000 = Code16(NitsToPq(1000.0f));
    std::vector<std::uint16_t> src = {
        pq203, pq203, pq203, 65535,    // reference white
        pq1000, pq1000, pq1000, 32768, // 1000 nits at 50 % alpha
        0, 0, 0, 65535,
        0, 65535, 0, 65535,            // BT.2020 pure green (max PQ)
    };
    REQUIRE(ConvertRgba16ToScRgb(src.data(), 4 * 8, TransferFunction::Pq, ColorPrimaries::Bt2020, out));
    auto p0 = GetHalf4(out, 0, 0);
    CHECK_NEAR(p0[0], 203.0 / 80.0, 0.01);
    CHECK_NEAR(p0[3], 1.0, 1e-3);
    auto p1 = GetHalf4(out, 1, 0);
    CHECK_NEAR(p1[3], 0.5, 1e-3);
    CHECK_NEAR(p1[0] / p1[3], 1000.0 / 80.0, 0.05);  // premultiplied
    auto p3 = GetHalf4(out, 3, 0);
    CHECK(p3[0] < 0.0f);  // out of BT.709 gamut: negative scRGB
    CHECK(p3[1] > 100.0f);

    const float hlgWhite = 0.75f;
    std::vector<std::uint16_t> hlg = {Code16(hlgWhite), Code16(hlgWhite), Code16(hlgWhite), 65535,
                                      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(ConvertRgba16ToScRgb(hlg.data(), 4 * 8, TransferFunction::Hlg, ColorPrimaries::Bt2020, out));
    CHECK_NEAR(GetHalf4(out, 0, 0)[1], 203.0 / 80.0, 0.04);
    CHECK_NEAR(GetHalf4(out, 1, 0)[3], 0.0, 1e-6);

    std::vector<std::uint16_t> srgb = {65535, 32768, 0, 65535, 0, 0, 0, 65535, 0, 0, 0, 65535, 0, 0, 0, 65535};
    REQUIRE(ConvertRgba16ToScRgb(srgb.data(), 4 * 8, TransferFunction::Srgb, ColorPrimaries::Bt709, out));
    auto s0 = GetHalf4(out, 0, 0);
    CHECK_NEAR(s0[0], 1.0, 1e-3);
    CHECK_NEAR(s0[1], 0.2140, 2e-3);

    // Format / stride mismatch is rejected.
    FrameBuffer wrong = FrameBuffer::Allocate(4, 1, PixelFormat::Bgra8Premultiplied);
    CHECK(!ConvertRgba16ToScRgb(srgb.data(), 32, TransferFunction::Srgb, ColorPrimaries::Bt709, wrong));
    CHECK(!ConvertRgba16ToScRgb(srgb.data(), 8, TransferFunction::Srgb, ColorPrimaries::Bt709, out));
    CHECK(!ConvertRgba16ToScRgb(nullptr, 32, TransferFunction::Srgb, ColorPrimaries::Bt709, out));
}

TEST_CASE("convert: robust content peak ignores isolated hot pixels") {
    FrameBuffer fb = FrameBuffer::Allocate(64, 64, PixelFormat::Rgba16FloatPremultiplied);
    REQUIRE(fb.Valid());
    for (std::uint32_t y = 0; y < 64; ++y) {
        for (std::uint32_t x = 0; x < 64; ++x) {
            const float v = x < 32 ? 1.0f : 12.5f;  // 80 nits / 1000 nits
            PutHalf4(fb, x, y, v, v * 0.5f, v * 0.25f, 1.0f);
        }
    }
    PutHalf4(fb, 0, 0, 500.0f, 500.0f, 500.0f, 1.0f);  // one 40 000 nit hot pixel
    const float peak = MeasureContentPeakNits(fb);
    CHECK(peak >= 1000.0f);
    CHECK(peak <= 1000.0f * std::exp2(1.0f / 16.0f) + 1.0f);
    FrameBuffer bgra = FrameBuffer::Allocate(2, 2, PixelFormat::Bgra8Premultiplied);
    CHECK_NEAR(MeasureContentPeakNits(bgra), 0.0, 1e-9);
    FrameBuffer clear = FrameBuffer::Allocate(2, 2, PixelFormat::Rgba16FloatPremultiplied);
    CHECK_NEAR(MeasureContentPeakNits(clear), 0.0, 1e-9);  // fully transparent
}

#if defined(_M_X64)
TEST_CASE("convert: sparse PQ export preserves the peak grid, edges and changing blocks") {
    constexpr std::uint32_t width = 1024, height = 131;
    auto src = FrameBuffer::Allocate(width, height, PixelFormat::Rgba16FloatPremultiplied);
    auto out = FrameBuffer::Allocate(width, height, PixelFormat::Bgra8Premultiplied);
    REQUIRE(src.Valid() && out.Valid());
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const auto edge = x < 2 || x >= width - kSparsePqBlock + 2;
            const float v = float((x * 13 + (edge ? y : y / 19)) % 67) / 4;
            PutHalf4(src, x, y, v, v / 5, 1 - v, 1);
        }
    }
    if (!ConvertOpaqueHdrPrefix(src, out, 8, 1000)) return; // AVX2 / F16C required.
    const auto write = [](const void* context, std::uint32_t y, std::uint16_t* row,
                          const float*, const Matrix3&, std::uint8_t* same) noexcept {
        const auto& image = *static_cast<const FrameBuffer*>(context);
        std::memcpy(row, image.Row(y), image.Stride());
        std::memset(same, y % 19 != 0, image.Width() / kSparsePqBlock - 1);
    };
    PackOptions options;
    options.transfer = TransferFunction::Pq;
    options.hdrPeakSamples = 2017;
    const auto peak = MeasureContentPeakNits(src, options.hdrPeakSamples);
    auto expected = ConvertToBgra8(src, ToBgra8Options{true, peak});
    REQUIRE(expected.Valid());
    SparsePqScratch scratch;
    REQUIRE(PackSparsePqToBgra8(out, options, &src, write, scratch));
    CHECK(std::memcmp(out.Data(), expected.Data(), out.SizeBytes()) == 0);
    const auto dense = [](const void*, std::uint32_t, std::uint16_t*, const float*,
                          const Matrix3&, std::uint8_t* same) noexcept {
        std::memset(same, 0, 1024 / kSparsePqBlock - 1);
    };
    CHECK(!PackSparsePqToBgra8(out, options, &src, dense, scratch));
}
#endif

TEST_CASE("convert: repeated colors and collisions in offline HDR export match normal conversion") {
    FrameBuffer fb = FrameBuffer::Allocate(259, 64, PixelFormat::Rgba16FloatPremultiplied);
    REQUIRE(fb.Valid());
    for (std::uint32_t y = 0; y < fb.Height(); ++y) {
        for (std::uint32_t x = 0; x < fb.Width(); ++x) {
            const float v = float(x / 3 + y * 83) / 512;
            const float a = y < 48 ? 1.0f : float(y % 5) * 0.25f;
            PutHalf4(fb, x, y, v * a, a * (v - 2), a * float(x % 37) / 6, a);
        }
    }
    ToBgra8Options options{true, 1000.0f};
    auto expected = ConvertToBgra8(fb, options);
    options.reuseColors = true;
    auto actual = ConvertToBgra8(fb, options);
    REQUIRE(expected.Valid() && actual.Valid());
    for (std::uint32_t y = 0; y < fb.Height(); ++y) {
        CHECK(std::memcmp(expected.Row(y), actual.Row(y), fb.Width() * 4) == 0);
    }
    auto* address = actual.Data();
    actual = ConvertToBgra8(fb, options, std::move(actual));
    REQUIRE(actual.Valid());
    CHECK(actual.Data() == address);
    CHECK(std::memcmp(expected.Data(), actual.Data(), actual.SizeBytes()) == 0);
}

TEST_CASE("convert: scRGB half -> BGRA8 SDR rendition (fallback path)") {
    FrameBuffer fb = FrameBuffer::Allocate(4, 1, PixelFormat::Rgba16FloatPremultiplied);
    REQUIRE(fb.Valid());
    PutHalf4(fb, 0, 0, 1.0f, 0.2140411f, 0.0f, 1.0f);
    PutHalf4(fb, 1, 0, 0.5f, 0.5f, 0.5f, 0.5f);  // white at 50 % alpha (premultiplied)
    PutHalf4(fb, 2, 0, 12.5f, 12.5f, 12.5f, 1.0f);
    PutHalf4(fb, 3, 0, 0.0f, 0.0f, 0.0f, 0.0f);
    FrameBuffer sdr = ConvertToBgra8(fb, {});
    REQUIRE(sdr.Valid());
    const auto* p = reinterpret_cast<const std::uint8_t*>(sdr.Data());
    CHECK_EQ(static_cast<int>(p[2]), 255);  // R
    CHECK_EQ(static_cast<int>(p[1]), 128);  // G (0.214 linear -> 0.5 sRGB)
    CHECK_EQ(static_cast<int>(p[0]), 0);
    CHECK_EQ(static_cast<int>(p[3]), 255);
    CHECK_EQ(static_cast<int>(p[4 + 3]), 128);
    CHECK_EQ(static_cast<int>(p[4 + 2]), 128);  // premultiplied 255 * 0.5
    CHECK_EQ(static_cast<int>(p[8 + 2]), 255);  // SDR: clipped
    CHECK_EQ(static_cast<int>(p[12 + 3]), 0);

    ToBgra8Options hdr;
    hdr.hdrContent = true;
    hdr.contentPeakNits = 1000.0f;
    FrameBuffer mapped = ConvertToBgra8(fb, hdr);
    REQUIRE(mapped.Valid());
    const auto* q = reinterpret_cast<const std::uint8_t*>(mapped.Data());
    CHECK_EQ(static_cast<int>(q[8 + 2]), 255);  // 1000 nits == content peak -> white
    CHECK(q[2] < 200);                          // 80 nits is well below reference white (203)
    CHECK(!ConvertToBgra8(FrameBuffer::Allocate(1, 1, PixelFormat::Bgra8Premultiplied), {}).Valid());
}

YAIV_TEST_MAIN()
