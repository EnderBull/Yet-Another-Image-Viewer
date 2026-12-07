// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5: edit model geometry + full-precision linear float edit pipeline
// (decisions Q13 / Q14): lossless quarter turns / mirrors, straighten + crop,
// HDR-preserving colour, mosaic / blur, SDF annotations, text compositing,
// HDR -> SDR tone mapping and the output packers.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string_view>

#include "test_harness.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/edit_model.h"
#include "yaiv/core/edit_pipeline.h"
#include "yaiv/core/pixel_convert.h"

using namespace yaiv::core;

namespace {

constexpr float kHdrWhite = kHdrReferenceWhiteNits / kScRgbWhiteNits;

// Every pixel encodes its own coordinates: R = x, G = y, B = constant.
FloatImage Coords(std::uint32_t w, std::uint32_t h, float b = 0.5f) {
    FloatImage img = FloatImage::Create(w, h);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            float* p = img.At(x, y);
            p[0] = static_cast<float>(x);
            p[1] = static_cast<float>(y);
            p[2] = b;
            p[3] = 1.0f;
        }
    }
    return img;
}

FloatImage Solid(std::uint32_t w, std::uint32_t h, float r, float g, float b, float a = 1.0f) {
    FloatImage img = FloatImage::Create(w, h);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
        img.pixels[i * 4 + 0] = r;
        img.pixels[i * 4 + 1] = g;
        img.pixels[i * 4 + 2] = b;
        img.pixels[i * 4 + 3] = a;
    }
    return img;
}

// Clockwise visible quarter turn of an image (reference implementation).
FloatImage RotateCw(const FloatImage& s) {
    FloatImage d = FloatImage::Create(s.height, s.width);
    for (std::uint32_t y = 0; y < s.height; ++y) {
        for (std::uint32_t x = 0; x < s.width; ++x) {
            std::copy_n(s.At(x, y), 4, d.At(s.height - 1 - y, x));
        }
    }
    return d;
}

FloatImage MirrorX(const FloatImage& s) {
    FloatImage d = FloatImage::Create(s.width, s.height);
    for (std::uint32_t y = 0; y < s.height; ++y) {
        for (std::uint32_t x = 0; x < s.width; ++x) {
            std::copy_n(s.At(x, y), 4, d.At(s.width - 1 - x, y));
        }
    }
    return d;
}

float MaxDiff(const FloatImage& a, const FloatImage& b) {
    if (a.width != b.width || a.height != b.height) {
        return 1e9f;
    }
    float m = 0.0f;
    for (std::size_t i = 0; i < a.pixels.size(); ++i) {
        m = std::max(m, std::fabs(a.pixels[i] - b.pixels[i]));
    }
    return m;
}

EditRenderOptions Exact() {
    EditRenderOptions o;
    o.filter = ResampleFilter::Bilinear;
    return o;
}

EditAnnotation Shape(AnnotationType type, std::initializer_list<EditPoint> pts, float size = 0.02f) {
    EditAnnotation a;
    a.type = type;
    a.points = pts;
    a.size = size;
    a.color = {255, 255, 255, 255};
    return a;
}

}  // namespace

// ---- edit model -----------------------------------------------------------------

TEST_CASE("OrientedToSourcePixel / OrientFloat: quarter turns and mirrors are lossless reorders") {
    const FloatImage src = Coords(3, 2);
    // 90 CW: oriented is 2 x 3; oriented (0,0) shows source (0, H-1).
    FloatImage o = OrientFloat(src, 1, false, false);
    REQUIRE(o.width == 2 && o.height == 3);
    CHECK_EQ(o.At(0, 0)[0], 0.0f);
    CHECK_EQ(o.At(0, 0)[1], 1.0f);
    CHECK(MaxDiff(o, RotateCw(src)) == 0.0f);
    CHECK(MaxDiff(OrientFloat(src, 2, false, false), RotateCw(RotateCw(src))) == 0.0f);
    CHECK(MaxDiff(OrientFloat(src, 3, false, false), RotateCw(RotateCw(RotateCw(src)))) == 0.0f);
    CHECK(MaxDiff(OrientFloat(src, 0, true, false), MirrorX(src)) == 0.0f);
    // Order: rotate first, then mirror.
    CHECK(MaxDiff(OrientFloat(src, 1, true, false), MirrorX(RotateCw(src))) == 0.0f);
    CHECK(MaxDiff(OrientFloat(src, 4, false, false), src) == 0.0f);
    const auto [w, h] = OrientedSize(4000, 3000, 3);
    CHECK_EQ(w, 3000u);
    CHECK_EQ(h, 4000u);
}

TEST_CASE("RotateQuarterTurn / Flip: state edits equal the visible operation on the result") {
    const FloatImage src = Coords(6, 4);
    EditState s;
    s.crop = {0.25f, 0.0f, 0.5f, 0.5f};  // whole pixels in every orientation
    s.rotateQuarter = 1;
    s.flipV = true;
    const EditRenderResult before = RenderEdit(src, s, Exact());
    REQUIRE(before.status == EditRenderStatus::Ok);

    EditState r = s;
    RotateQuarterTurn(r, +1);
    const EditRenderResult rotated = RenderEdit(src, r, Exact());
    REQUIRE(rotated.status == EditRenderStatus::Ok);
    CHECK(MaxDiff(rotated.image, RotateCw(before.image)) == 0.0f);

    EditState f = s;
    FlipHorizontal(f);
    const EditRenderResult mirrored = RenderEdit(src, f, Exact());
    REQUIRE(mirrored.status == EditRenderStatus::Ok);
    CHECK(MaxDiff(mirrored.image, MirrorX(before.image)) == 0.0f);

    // Four turns (and CW + CCW) restore the state, annotations included.
    EditState a = s;
    a.annotations.push_back(Shape(AnnotationType::Arrow, {{0.1f, 0.2f}, {0.7f, 0.9f}}));
    EditState round = a;
    for (int i = 0; i < 4; ++i) {
        RotateQuarterTurn(round, +1);
    }
    CHECK_EQ(round.rotateQuarter, a.rotateQuarter);
    CHECK(round.flipH == a.flipH && round.flipV == a.flipV);
    CHECK_NEAR(round.crop.x, a.crop.x, 1e-6);
    CHECK_NEAR(round.crop.h, a.crop.h, 1e-6);
    CHECK_NEAR(round.annotations[0].points[1].x, 0.7f, 1e-6);
    RotateQuarterTurn(round, +1);
    RotateQuarterTurn(round, -1);
    CHECK_NEAR(round.annotations[0].points[0].y, 0.2f, 1e-6);

    // A mirror negates the straighten angle; the rendered result is still the mirror.
    EditState st;
    st.straightenDeg = 7.0f;
    st.crop = MaxInscribedCrop(6, 4, 7.0f);
    const EditRenderResult tilted = RenderEdit(Coords(6, 4, 1.0f), st, Exact());
    EditState stf = st;
    FlipHorizontal(stf);
    CHECK_NEAR(stf.straightenDeg, -7.0f, 0);
    const EditRenderResult tiltedMirror = RenderEdit(Coords(6, 4, 1.0f), stf, Exact());
    CHECK(MaxDiff(tiltedMirror.image, MirrorX(tilted.image)) < 1e-4f);

    EditState reset = a;
    reset.straightenDeg = 3.0f;
    ResetGeometry(reset);
    CHECK(!reset.HasGeometry());
    CHECK_EQ(reset.annotations.size(), std::size_t{1});
}

TEST_CASE("MaxInscribedCrop: largest rotated crop without transparent corners, aspect presets") {
    const NormRect full = MaxInscribedCrop(4000, 3000, 0.0f);
    CHECK(full == NormRect{});
    for (float angle : {1.0f, -5.0f, 12.5f, 30.0f, -45.0f}) {
        const NormRect r = MaxInscribedCrop(4000, 3000, angle);
        CHECK(CropInsideRotatedImage(r, 4000, 3000, angle, 0.01f));
        CHECK_NEAR(r.w * 4000.0 / (r.h * 3000.0), 4000.0 / 3000.0, 1e-3);
        NormRect bigger = r;
        bigger.x -= 0.002f;
        bigger.w += 0.004f;
        bigger.y -= 0.002f;
        bigger.h += 0.004f;
        CHECK(!CropInsideRotatedImage(bigger, 4000, 3000, angle, 0.01f));
    }
    // Aspect presets: 16:9 on a landscape picture, 4:3 becomes 3:4 on portrait.
    const NormRect wide = MaxInscribedCrop(4000, 3000, 0.0f, CropAspectRatio(CropAspect::R16x9, 4000, 3000));
    CHECK_NEAR(wide.w, 1.0f, 1e-6);
    CHECK_NEAR(wide.w * 4000.0 / (wide.h * 3000.0), 16.0 / 9.0, 1e-3);
    CHECK_NEAR(CropAspectRatio(CropAspect::R4x3, 3000, 4000), 0.75f, 1e-6);
    CHECK_NEAR(CropAspectRatio(CropAspect::Original, 3000, 4000), 0.75f, 1e-6);
    CHECK_EQ(CropAspectRatio(CropAspect::Free, 3000, 4000), 0.0f);
    const NormRect sq = ApplyCropAspect(NormRect{}, CropAspect::Square, 4000, 3000, 10.0f);
    CHECK_NEAR(sq.w * 4000.0, sq.h * 3000.0, 1.0);
    CHECK(CropInsideRotatedImage(sq, 4000, 3000, 10.0f, 0.01f));
    // Inset keeps resampling kernels inside the picture.
    const NormRect inset = MaxInscribedCrop(400, 300, 8.0f, 0.0f, 2.0f);
    CHECK(inset.w < MaxInscribedCrop(400, 300, 8.0f).w);
}

TEST_CASE("SanitizeEditState clamps every field") {
    EditState s;
    s.rotateQuarter = -1;
    s.straightenDeg = 90.0f;
    s.crop = {0.9f, -1.0f, 0.5f, 2.0f};
    s.brightness = 3.0f;
    s.saturation = std::nanf("");
    s.aspect = static_cast<CropAspect>(42);
    SanitizeEditState(s);
    CHECK_EQ(s.rotateQuarter, 3);
    CHECK_EQ(s.straightenDeg, kMaxStraightenDeg);
    CHECK_NEAR(s.crop.x + s.crop.w, 1.0f, 1e-6);
    CHECK_EQ(s.crop.h, 1.0f);
    CHECK_EQ(s.crop.y, 0.0f);
    CHECK_EQ(s.brightness, 1.0f);
    CHECK_EQ(s.saturation, 0.0f);
    CHECK(s.aspect == CropAspect::Free);
}

// ---- geometry pipeline ------------------------------------------------------------

TEST_CASE("StraightenAndCrop: unrotated crop is an exact copy, rotation keeps the picture opaque") {
    const FloatImage src = Coords(40, 30);
    const FloatImage cut = StraightenAndCrop(src, 0.0f, {0.25f, 0.5f, 0.5f, 0.5f});
    REQUIRE(cut.width == 20 && cut.height == 15);
    CHECK_EQ(cut.At(0, 0)[0], 10.0f);
    CHECK_EQ(cut.At(0, 0)[1], 15.0f);
    CHECK_EQ(cut.At(19, 14)[0], 29.0f);

    // A tilted picture cut with the (inset) inscribed crop has no transparent
    // pixel and its centre still shows the picture centre.
    const FloatImage solid = Solid(200, 120, 2.0f, 1.0f, 0.5f);
    for (ResampleFilter f : {ResampleFilter::Bilinear, ResampleFilter::Mitchell}) {
        const FloatImage tilt = StraightenAndCrop(solid, 9.0f, MaxInscribedCrop(200, 120, 9.0f, 0.0f, 2.0f), f);
        REQUIRE(tilt.Valid());
        float minA = 1.0f;
        float maxR = 0.0f;
        for (std::size_t i = 0; i < static_cast<std::size_t>(tilt.width) * tilt.height; ++i) {
            minA = std::min(minA, tilt.pixels[i * 4 + 3]);
            maxR = std::max(maxR, std::fabs(tilt.pixels[i * 4 + 0] - 2.0f));
        }
        CHECK(minA > 0.999f);
        CHECK(maxR < 1e-3f);  // HDR value 2.0 kept exactly (no clipping, no ringing on flat areas)
    }
    // Uncropped tilt: the corners are transparent, the border is anti-aliased.
    const FloatImage corners = StraightenAndCrop(solid, 20.0f, NormRect{}, ResampleFilter::Bilinear);
    CHECK_EQ(corners.At(0, 0)[3], 0.0f);
    CHECK_NEAR(corners.At(100, 60)[3], 1.0f, 1e-6);
    bool partial = false;
    for (std::uint32_t x = 0; x < corners.width; ++x) {
        const float a = corners.At(x, 10)[3];
        partial = partial || (a > 0.05f && a < 0.95f);
    }
    CHECK(partial);
}

TEST_CASE("RenderEdit: preview box, cancellation and annotation mapping through the crop") {
    const FloatImage src = Solid(1000, 500, 0.2f, 0.2f, 0.2f);
    EditState s;
    s.crop = {0.5f, 0.0f, 0.5f, 1.0f};  // right half: 500 x 500
    EditRenderOptions preview = Exact();
    preview.maxOutputEdge = 100;
    const EditRenderResult small = RenderEdit(src, s, preview);
    REQUIRE(small.status == EditRenderStatus::Ok);
    CHECK_EQ(small.image.width, 100u);
    CHECK_EQ(small.image.height, 100u);

    std::int32_t flag = 1;
    EditRenderOptions cancelled = Exact();
    cancelled.cancel = CancellationToken(&flag);
    CHECK(RenderEdit(src, s, cancelled).status == EditRenderStatus::Cancelled);
    CHECK(RenderEdit(FloatImage{}, s, Exact()).status == EditRenderStatus::InvalidArgument);

    // A dot at canvas (0.75, 0.5) is the centre of the cropped output.
    s.annotations.push_back(Shape(AnnotationType::Brush, {{0.75f, 0.5f}}, 0.01f));
    const EditRenderResult full = RenderEdit(src, s, Exact());
    REQUIRE(full.status == EditRenderStatus::Ok);
    CHECK_EQ(full.image.width, 500u);
    CHECK_NEAR(full.image.At(250, 250)[0], 1.0f, 1e-5);  // white at SDR reference
    CHECK_NEAR(full.image.At(10, 10)[0], 0.2f, 1e-6);
    CHECK_NEAR(full.space.originX, 500.0, 0);
}

// ---- colour -------------------------------------------------------------------------

TEST_CASE("ApplyColorAdjust keeps HDR highlights above 1.0 and alpha untouched") {
    FloatImage img = Solid(2, 1, 6.0f, 3.0f, 1.5f, 0.5f);  // HDR highlight, half transparent
    img.At(1, 0)[0] = img.At(1, 0)[1] = img.At(1, 0)[2] = 0.18f * kHdrWhite;  // mid grey
    ApplyColorAdjust(img, {0.5f, 0.0f, 0.0f}, kHdrWhite);
    CHECK_NEAR(img.At(0, 0)[0], 12.0f, 1e-4);  // +1 stop, not clipped
    CHECK_EQ(img.At(0, 0)[3], 0.5f);

    FloatImage c = Solid(2, 1, 8.0f, 8.0f, 8.0f);
    c.At(1, 0)[0] = c.At(1, 0)[1] = c.At(1, 0)[2] = 0.18f * kHdrWhite;
    ApplyColorAdjust(c, {0.0f, 1.0f, 0.0f}, kHdrWhite);
    CHECK(c.At(0, 0)[0] > 8.0f);                              // more contrast: highlights go up
    CHECK_NEAR(c.At(1, 0)[0], 0.18f * kHdrWhite, 1e-5);       // pivot fixed

    FloatImage s = Solid(1, 1, 4.0f, 2.0f, 1.0f);
    const float lum = LuminanceBt709(4.0f, 2.0f, 1.0f);
    ApplyColorAdjust(s, {0.0f, 0.0f, -1.0f}, kHdrWhite);
    CHECK_NEAR(s.At(0, 0)[0], lum, 1e-5);
    CHECK_NEAR(s.At(0, 0)[2], lum, 1e-5);
    FloatImage s2 = Solid(1, 1, 4.0f, 2.0f, 1.0f);
    ApplyColorAdjust(s2, {0.0f, 0.0f, 0.5f}, kHdrWhite);
    CHECK_NEAR(LuminanceBt709(s2.At(0, 0)[0], s2.At(0, 0)[1], s2.At(0, 0)[2]), lum, 1e-4);  // luma kept
    CHECK(s2.At(0, 0)[0] > 4.0f);

    FloatImage same = Solid(1, 1, 0.3f, 0.2f, 0.1f);
    ApplyColorAdjust(same, {}, 1.0f);
    CHECK_EQ(same.At(0, 0)[0], 0.3f);
}

// ---- mosaic / blur ------------------------------------------------------------------

TEST_CASE("Mosaic and blur annotations act inside their region only, in full precision") {
    FloatImage img = Coords(64, 32);
    for (float& v : img.pixels) {
        v = std::fabs(v);
    }
    const FloatImage original = img;
    AnnotationSpace space{64.0, 32.0, 0.0, 0.0};
    EditAnnotation mosaic = Shape(AnnotationType::Mosaic, {{0.0f, 0.0f}, {0.5f, 0.5f}});
    mosaic.strength = 8.0f / 64.0f;  // 8 px blocks
    RasterizeAnnotation(img, mosaic, space, 1.0f, nullptr);
    // Block (0..8, 0..8) is uniform and equals the block mean (x mean 3.5).
    CHECK_NEAR(img.At(0, 0)[0], 3.5f, 1e-4);
    CHECK_NEAR(img.At(7, 7)[0], 3.5f, 1e-4);
    CHECK_NEAR(img.At(7, 7)[1], 3.5f, 1e-4);
    CHECK_NEAR(img.At(8, 0)[0], 11.5f, 1e-4);  // next block
    CHECK_EQ(img.At(40, 20)[0], original.At(40, 20)[0]);  // outside untouched

    FloatImage hdr = Solid(64, 64, 0.0f, 0.0f, 0.0f);
    hdr.At(32, 32)[0] = 1000.0f;  // HDR impulse
    EditAnnotation blur = Shape(AnnotationType::Blur, {{0.25f, 0.25f}, {0.75f, 0.75f}});
    blur.strength = 3.0f / 64.0f;
    RasterizeAnnotation(hdr, blur, {64.0, 64.0, 0.0, 0.0}, 1.0f, nullptr);
    CHECK(hdr.At(32, 32)[0] < 1000.0f);
    CHECK(hdr.At(32, 32)[0] > 1.0f);  // still HDR after the blur
    CHECK(hdr.At(35, 32)[0] > 0.0f);  // spread
    double energy = 0.0;
    for (std::uint32_t y = 0; y < 64; ++y) {
        for (std::uint32_t x = 0; x < 64; ++x) {
            energy += hdr.At(x, y)[0];
        }
    }
    CHECK_NEAR(energy, 1000.0, 1.0);  // box passes conserve energy inside the region
    CHECK_EQ(hdr.At(5, 5)[0], 0.0f);

    // Stroke-shaped region: only pixels near the stroke change.
    FloatImage line = Solid(64, 64, 0.0f, 0.0f, 0.0f);
    line.At(32, 32)[0] = 100.0f;  // on the stroke
    line.At(32, 10)[0] = 100.0f;  // far from it
    EditAnnotation strokeBlur = Shape(AnnotationType::Blur, {{0.1f, 0.5f}, {0.9f, 0.5f}}, 6.0f / 64.0f);
    strokeBlur.strokeRegion = true;
    strokeBlur.strength = 2.0f / 64.0f;
    RasterizeAnnotation(line, strokeBlur, {64.0, 64.0, 0.0, 0.0}, 1.0f, nullptr);
    CHECK(line.At(32, 32)[0] < 100.0f);
    CHECK(line.At(33, 32)[0] > 0.0f);
    CHECK_EQ(line.At(32, 10)[0], 100.0f);
    // Mosaic on a stroke region touches whole blocks along the stroke only.
    FloatImage grid = Coords(64, 64);
    EditAnnotation strokeMosaic = Shape(AnnotationType::Mosaic, {{0.0f, 0.5f}, {1.0f, 0.5f}}, 2.0f / 64.0f);
    strokeMosaic.strokeRegion = true;
    strokeMosaic.strength = 4.0f / 64.0f;
    RasterizeAnnotation(grid, strokeMosaic, {64.0, 64.0, 0.0, 0.0}, 1.0f, nullptr);
    CHECK_NEAR(grid.At(1, 32)[0], 1.5f, 1e-4);  // block mean of x 0..3
    CHECK_EQ(grid.At(1, 5)[0], 1.0f);
}

// ---- SDF shapes -----------------------------------------------------------------------

TEST_CASE("SDF annotations: anti-aliased strokes, arrow head, rectangle / ellipse outlines and fills") {
    const AnnotationSpace space{100.0, 100.0, 0.0, 0.0};
    FloatImage img = Solid(100, 100, 0.0f, 0.0f, 0.0f);
    RasterizeAnnotation(img, Shape(AnnotationType::Brush, {{0.1f, 0.5f}, {0.9f, 0.5f}}, 0.055f), space, 1.0f, nullptr);
    CHECK_NEAR(img.At(50, 50)[0], 1.0f, 1e-6);  // centre of the 5.5 px stroke
    CHECK_EQ(img.At(50, 40)[0], 0.0f);           // far away
    const float edge = img.At(50, 52)[0];        // 2.5 px from the centre line: partly covered
    const float edge2 = img.At(50, 53)[0];
    CHECK((edge > 0.0f && edge <= 1.0f) || (edge2 > 0.0f && edge2 < 1.0f));
    bool aa = false;
    for (std::uint32_t y = 45; y < 56; ++y) {
        const float v = img.At(50, y)[0];
        aa = aa || (v > 0.05f && v < 0.95f);
    }
    CHECK(aa);  // anti-aliased edge (sRGB colour composited in linear light)

    FloatImage arrow = Solid(100, 100, 0.0f, 0.0f, 0.0f);
    RasterizeAnnotation(arrow, Shape(AnnotationType::Arrow, {{0.1f, 0.5f}, {0.9f, 0.5f}}, 0.02f), space, 1.0f,
                        nullptr);
    CHECK(arrow.At(85, 50)[0] > 0.9f);  // inside the head
    CHECK(arrow.At(83, 47)[0] > 0.5f);  // head is wider than the 2 px shaft
    CHECK_EQ(arrow.At(60, 47)[0], 0.0f);
    CHECK_EQ(arrow.At(30, 45)[0], 0.0f);

    FloatImage rect = Solid(100, 100, 0.0f, 0.0f, 0.0f);
    RasterizeAnnotation(rect, Shape(AnnotationType::Rectangle, {{0.2f, 0.2f}, {0.8f, 0.8f}}, 0.04f), space, 1.0f,
                        nullptr);
    CHECK(rect.At(20, 50)[0] > 0.9f);   // on the left edge
    CHECK_EQ(rect.At(50, 50)[0], 0.0f);  // hollow
    EditAnnotation filled = Shape(AnnotationType::Rectangle, {{0.2f, 0.2f}, {0.8f, 0.8f}});
    filled.filled = true;
    RasterizeAnnotation(rect, filled, space, 1.0f, nullptr);
    CHECK_NEAR(rect.At(50, 50)[0], 1.0f, 1e-6);

    FloatImage ell = Solid(100, 100, 0.0f, 0.0f, 0.0f);
    RasterizeAnnotation(ell, Shape(AnnotationType::Ellipse, {{0.1f, 0.3f}, {0.9f, 0.7f}}, 0.04f), space, 1.0f,
                        nullptr);
    CHECK(ell.At(10, 50)[0] > 0.9f);     // left vertex
    CHECK(ell.At(50, 30)[0] > 0.9f);     // top vertex
    CHECK_EQ(ell.At(50, 50)[0], 0.0f);   // hollow centre
    CHECK_EQ(ell.At(12, 32)[0], 0.0f);   // outside near the bounding box corner

    // Colours are sRGB, composited in linear light at the reference white:
    // white on an HDR picture is diffuse white (203 nits), not the HDR peak.
    FloatImage hdr = Solid(20, 20, 5.0f, 5.0f, 5.0f);
    EditAnnotation grey = Shape(AnnotationType::Brush, {{0.5f, 0.5f}}, 0.3f);
    grey.color = {128, 128, 128, 255};
    RasterizeAnnotation(hdr, grey, {20.0, 20.0, 0.0, 0.0}, kHdrWhite, nullptr);
    CHECK_NEAR(hdr.At(10, 10)[0], SrgbToLinear(128.0f / 255.0f) * kHdrWhite, 1e-5);
    EditAnnotation half = Shape(AnnotationType::Brush, {{0.5f, 0.5f}}, 0.3f);
    half.color = {255, 255, 255, 128};
    FloatImage black = Solid(20, 20, 0.0f, 0.0f, 0.0f);
    RasterizeAnnotation(black, half, {20.0, 20.0, 0.0, 0.0}, 1.0f, nullptr);
    CHECK_NEAR(black.At(10, 10)[0], 128.0f / 255.0f, 1e-5);  // alpha blend in linear light
}

TEST_CASE("Text annotations go through the rasteriser callback (outline / background box)") {
    int calls = 0;
    float seenPx = 0.0f;
    const TextRasterizer fake = [&](std::string_view utf8, float fontPx, TextMask& out) {
        ++calls;
        seenPx = fontPx;
        CHECK(utf8 == "盯帧 Text");
        out.width = 10;
        out.height = 6;
        out.alpha.assign(60, 0);
        for (std::uint32_t y = 1; y < 5; ++y) {
            for (std::uint32_t x = 2; x < 8; ++x) {
                out.alpha[y * 10 + x] = 255;
            }
        }
        return true;
    };
    EditAnnotation t;
    t.type = AnnotationType::Text;
    t.points = {{0.2f, 0.2f}};
    t.text = "盯帧 Text";
    t.fontSize = 0.1f;
    t.color = {255, 0, 0, 255};
    FloatImage img = Solid(100, 100, 0.0f, 0.0f, 1.0f);
    RasterizeAnnotation(img, t, {100.0, 100.0, 0.0, 0.0}, 1.0f, &fake);
    CHECK_EQ(calls, 1);
    CHECK_NEAR(seenPx, 10.0f, 1e-5);  // fraction of the long edge
    CHECK_NEAR(img.At(23, 22)[0], 1.0f, 1e-6);
    CHECK_NEAR(img.At(23, 22)[2], 0.0f, 1e-6);
    CHECK_EQ(img.At(20, 20)[0], 0.0f);  // transparent part of the mask

    // Outline: dilated contrasting edge right next to the glyphs.
    t.textOutline = true;
    FloatImage o = Solid(100, 100, 0.0f, 0.0f, 1.0f);
    RasterizeAnnotation(o, t, {100.0, 100.0, 0.0, 0.0}, 1.0f, &fake);
    CHECK(o.At(21, 22)[0] > 0.5f);  // white outline (red is dark) left of the glyph
    // Background box around the text.
    t.textOutline = false;
    t.textBackground = true;
    t.backgroundColor = {0, 255, 0, 255};
    FloatImage bg = Solid(100, 100, 0.0f, 0.0f, 1.0f);
    RasterizeAnnotation(bg, t, {100.0, 100.0, 0.0, 0.0}, 1.0f, &fake);
    CHECK_NEAR(bg.At(20, 20)[1], 1.0f, 1e-6);
    CHECK_NEAR(bg.At(23, 22)[0], 1.0f, 1e-6);  // text over the box
    // Mask origin: glyph overhang padding keeps the anchor on the layout box corner.
    const TextRasterizer padded = [](std::string_view, float, TextMask& out) {
        out.width = 6;
        out.height = 4;
        out.originX = 2;
        out.originY = 1;
        out.alpha.assign(24, 0);
        out.alpha[1 * 6 + 2] = 255;  // the anchor pixel itself
        return true;
    };
    t.textBackground = false;
    FloatImage origin = Solid(100, 100, 0.0f, 0.0f, 1.0f);
    RasterizeAnnotation(origin, t, {100.0, 100.0, 0.0, 0.0}, 1.0f, &padded);
    CHECK_NEAR(origin.At(20, 20)[0], 1.0f, 1e-6);
    CHECK_EQ(origin.At(18, 19)[0], 0.0f);
    // No rasteriser: text is skipped silently.
    FloatImage none = Solid(10, 10, 0.0f, 0.0f, 0.0f);
    RasterizeAnnotation(none, t, {10.0, 10.0, 0.0, 0.0}, 1.0f, nullptr);
    CHECK_EQ(none.At(2, 2)[0], 0.0f);
}

// ---- outputs ------------------------------------------------------------------------------

TEST_CASE("HDR -> SDR tone mapping: mid tones kept (no grey veil), highlights rolled off (no clipping)") {
    // scRGB: 0.18 diffuse grey, diffuse white, 600 nits and the 1000 nit peak.
    FloatImage img = FloatImage::Create(5, 1);
    const float values[5] = {0.0f, 0.18f * kHdrWhite, kHdrWhite, 600.0f / 80.0f, 1000.0f / 80.0f};
    for (std::uint32_t x = 0; x < 5; ++x) {
        img.At(x, 0)[0] = img.At(x, 0)[1] = img.At(x, 0)[2] = values[x];
        img.At(x, 0)[3] = 1.0f;
    }
    CHECK_NEAR(MeasurePeakNits(img), 1000.0f, 1000.0f * 0.05f);
    ToneMapToSdr(img, true, 1000.0f);
    CHECK_EQ(img.At(0, 0)[0], 0.0f);                // black stays black
    CHECK_NEAR(img.At(1, 0)[0], 0.18f, 1e-5);        // mid grey unchanged (below the knee)
    CHECK(img.At(2, 0)[0] > 0.75f && img.At(2, 0)[0] < 1.0f);
    CHECK(img.At(3, 0)[0] > img.At(2, 0)[0]);        // monotonic
    CHECK(img.At(4, 0)[0] > img.At(3, 0)[0]);
    CHECK(img.At(4, 0)[0] <= 1.0f);
    CHECK(img.At(4, 0)[0] > 0.97f);                  // the peak reaches (nearly) white

    FloatImage sdr = Solid(1, 1, 1.5f, -0.2f, 0.5f);
    ToneMapToSdr(sdr, false, 0.0f);
    CHECK_EQ(sdr.At(0, 0)[0], 1.0f);
    CHECK_EQ(sdr.At(0, 0)[1], 0.0f);
    CHECK_EQ(sdr.At(0, 0)[2], 0.5f);
}

TEST_CASE("Frame conversions: BGRA8 / RGBA16F in, scRGB / BGRA8 / sRGB8 / PQ16 out") {
    FrameBuffer bgra = FrameBuffer::Allocate(2, 1, PixelFormat::Bgra8Premultiplied);
    auto* p = reinterpret_cast<std::uint8_t*>(bgra.Data());
    p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255;          // opaque red
    p[4] = 64; p[5] = 64; p[6] = 64; p[7] = 128;          // half transparent grey (encoded premultiplied)
    const FloatImage f = FloatFromFrame(bgra);
    REQUIRE(f.Valid());
    CHECK_NEAR(f.At(0, 0)[0], 1.0f, 1e-6);
    CHECK_NEAR(f.At(1, 0)[3], 128.0f / 255.0f, 1e-6);
    CHECK_NEAR(f.At(1, 0)[0], SrgbToLinear(64.0f / 128.0f), 2e-3);
    const FrameBuffer back = ToBgra8Frame(f);
    const auto* q = reinterpret_cast<const std::uint8_t*>(back.Data());
    CHECK_EQ(q[2], 255);
    CHECK(std::abs(static_cast<int>(q[4]) - 64) <= 1);
    CHECK_EQ(q[7], 128);

    FloatImage hdr = Solid(1, 1, 12.5f, kHdrWhite, 0.0f, 0.5f);
    const FrameBuffer half = ToScRgbFrame(hdr);
    REQUIRE(half.Format() == PixelFormat::Rgba16FloatPremultiplied);
    CHECK_NEAR(MeasureContentPeakNits(half), 1000.0f, 60.0f);
    const FloatImage again = FloatFromFrame(half);
    CHECK_NEAR(again.At(0, 0)[0], 12.5f, 0.02f);
    CHECK_NEAR(again.At(0, 0)[3], 0.5f, 1e-3);

    const std::vector<std::uint8_t> rgb = PackSrgb8(Solid(1, 1, 0.214f, 1.0f, 0.0f, 0.25f), false);
    REQUIRE(rgb.size() == 3);
    CHECK(std::abs(static_cast<int>(rgb[0]) - 128) <= 1);
    CHECK_EQ(rgb[1], 255);
    const std::vector<std::uint8_t> rgba = PackSrgb8(Solid(1, 1, 0.0f, 0.0f, 0.0f, 0.25f), true);
    CHECK_EQ(rgba.size(), std::size_t{4});
    CHECK_EQ(rgba[3], 64);

    // PQ: 203 nit white -> ~58 % signal, 10000 nits -> full scale; grey stays grey in BT.2020.
    const std::vector<std::uint16_t> pq = PackPq16Bt2020(Solid(1, 1, kHdrWhite, kHdrWhite, kHdrWhite), false);
    REQUIRE(pq.size() == 3);
    CHECK_NEAR(pq[0] / 65535.0, NitsToPq(203.0f), 1e-4);
    CHECK_NEAR(pq[0] / 65535.0, 0.58, 0.01);
    CHECK(std::abs(static_cast<int>(pq[0]) - static_cast<int>(pq[2])) <= 2);
    const std::vector<std::uint16_t> peak = PackPq16Bt2020(Solid(1, 1, 125.0f, 125.0f, 125.0f, 1.0f), true);
    CHECK(peak[0] >= 65534);
    CHECK_EQ(peak[3], 65535);

    FloatImage alpha = Solid(1, 1, 0.0f, 0.0f, 0.0f, 0.25f);
    CHECK(HasTransparency(alpha));
    FlattenAlpha(alpha, 1.0f, 1.0f, 1.0f);
    CHECK_NEAR(alpha.At(0, 0)[0], 0.75f, 1e-6);
    CHECK(!HasTransparency(alpha));
    CHECK(DownscaleFloat(Coords(8, 8), 4, 4).At(0, 0)[0] == 0.5f);
}

TEST_CASE("Text annotation: custom outline colour, outline width and background lightness/opacity") {
    TextRasterizer fake = [](std::string_view, float, TextMask& out) {
        out.width = 4;
        out.height = 4;
        out.originX = 0;
        out.originY = 0;
        out.alpha.assign(16, 255);
        return true;
    };
    FloatImage out = Solid(40, 40, 0.2f, 0.2f, 0.2f);
    EditAnnotation a;
    a.type = AnnotationType::Text;
    a.points = {{0.5f, 0.5f}};
    a.text = "A";
    a.fontSize = 0.25f;          // fontPx = 10
    a.color = {255, 255, 255, 255};
    a.textOutline = true;
    a.textOutlineWidth = 0.20f;  // r = 2 px
    a.outlineColor = {0, 0, 255, 255};  // blue outline
    a.textBackground = true;
    a.backgroundColor = {255, 255, 255, 128};  // white 50% translucent background

    RasterizeAnnotation(out, a, {40.0, 40.0, 0.0, 0.0}, 1.0f, &fake);
    // Inside glyph (20,20): white text
    CHECK(out.At(20, 20)[0] > 0.95f && out.At(20, 20)[2] > 0.95f);
    // 2 px outside glyph (18,20): custom blue outline dominates red channel
    CHECK(out.At(18, 20)[2] > out.At(18, 20)[0] + 0.5f);

    // Background lightness & opacity: white 50% translucent box lightens base 0.2 -> ~0.6
    FloatImage outBg = Solid(40, 40, 0.2f, 0.2f, 0.2f);
    a.textOutline = false;
    RasterizeAnnotation(outBg, a, {40.0, 40.0, 0.0, 0.0}, 1.0f, &fake);
    CHECK_NEAR(outBg.At(19, 21)[0], 0.2f * (1.0f - 128.0f / 255.0f) + 1.0f * (128.0f / 255.0f), 0.05f);
}

YAIV_TEST_MAIN()
