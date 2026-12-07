// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q14): Ultra HDR gain map ENCODING. Every result is read
// back with the existing decoder side (gainmap.h / jpeg_metadata.h): metadata
// parsers, MPF / GContainer discovery and ComposeGainmapHdr must rebuild the
// original HDR luminance.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/edit_pipeline.h"
#include "yaiv/core/exif_preserve.h"
#include "yaiv/core/gainmap.h"
#include "yaiv/core/gainmap_encode.h"
#include "yaiv/core/jpeg_metadata.h"
#include "yaiv/core/pixel_convert.h"

using namespace yaiv::core;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr float kWhite = kHdrReferenceWhiteNits / kScRgbWhiteNits;

void Be16(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v & 0xFF));
}

Bytes Segment(std::uint8_t marker, const Bytes& body) {
    Bytes s = {0xFF, marker};
    Be16(s, static_cast<std::uint32_t>(body.size() + 2));
    s.insert(s.end(), body.begin(), body.end());
    return s;
}

// Marker-valid (not decodable) JPEG stream like a JPEG encoder's output:
// SOI, APP0 JFIF, SOF, DHT, SOS, entropy bytes (with stuffing / RST), EOI.
Bytes EncoderLikeJpeg(std::uint16_t w, std::uint16_t h, std::uint8_t components) {
    Bytes j = {0xFF, 0xD8};
    const Bytes jfif = Segment(0xE0, Bytes{'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0});
    j.insert(j.end(), jfif.begin(), jfif.end());
    Bytes sof = {8};
    Be16(sof, h);
    Be16(sof, w);
    sof.push_back(components);
    for (std::uint8_t c = 0; c < components; ++c) {
        sof.insert(sof.end(), {static_cast<std::uint8_t>(c + 1), 0x11, 0});
    }
    const Bytes sofSeg = Segment(0xC0, sof);
    j.insert(j.end(), sofSeg.begin(), sofSeg.end());
    const Bytes dht = Segment(0xC4, Bytes(20, 0));
    j.insert(j.end(), dht.begin(), dht.end());
    const Bytes sos = Segment(0xDA, Bytes{1, 1, 0, 0, 63, 0});
    j.insert(j.end(), sos.begin(), sos.end());
    j.insert(j.end(), {0x12, 0xFF, 0x00, 0x34, 0xFF, 0xD0, 0x56, 0xFF, 0xFF, 0xD9});
    return j;
}

// Smooth HDR test picture: horizontal luminance ramp up to `peakNits`,
// coloured rows, a dark corner.
FloatImage HdrPicture(std::uint32_t w, std::uint32_t h, float peakNits) {
    FloatImage img = FloatImage::Create(w, h);
    const float peak = peakNits / kScRgbWhiteNits;
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const float t = static_cast<float>(x) / static_cast<float>(w - 1);
            const float lum = 0.02f * kWhite + t * t * (peak - 0.02f * kWhite);
            float* p = img.At(x, y);
            const float tint = static_cast<float>(y) / static_cast<float>(h - 1);
            p[0] = lum * (0.8f + 0.2f * tint);
            p[1] = lum;
            p[2] = lum * (1.0f - 0.3f * tint);
            p[3] = 1.0f;
        }
    }
    return img;
}

struct SdrBase {
    std::vector<std::uint8_t> rgb;
    PixelView view;
};

SdrBase MakeSdrBase(const FloatImage& hdr) {
    FloatImage sdr = hdr;
    ToneMapToSdr(sdr, true, MeasurePeakNits(hdr));
    SdrBase b;
    b.rgb = PackSrgb8(sdr, false);
    b.view.data = b.rgb.data();
    b.view.stride = static_cast<std::size_t>(hdr.width) * 3;
    b.view.width = hdr.width;
    b.view.height = hdr.height;
    b.view.type = SampleType::U8;
    b.view.model = ColorModel::Rgb;
    return b;
}

// Max relative luminance error of the composed HDR vs. the original.
double RoundTripError(const FloatImage& hdr, const SdrBase& base, const GainmapEncodeResult& gm) {
    GainmapImage img;
    img.data = gm.pixels.data();
    img.stride = static_cast<std::size_t>(gm.width) * gm.channels;
    img.width = gm.width;
    img.height = gm.height;
    img.bytesPerPixel = gm.channels;
    const PackResult composed = ComposeGainmapHdr(base.view, PackOptions{}, img, gm.metadata);
    if (!composed.frame.Valid()) {
        return 1e9;
    }
    const FloatImage back = FloatFromFrame(composed.frame);
    double worst = 0.0;
    for (std::uint32_t y = 0; y < hdr.height; ++y) {
        for (std::uint32_t x = 0; x < hdr.width; ++x) {
            const float* a = hdr.At(x, y);
            const float* b = back.At(x, y);
            const double la = LuminanceBt709(a[0], a[1], a[2]);
            const double lb = LuminanceBt709(b[0], b[1], b[2]);
            worst = std::max(worst, std::fabs(la - lb) / std::max(la, 0.05 * kWhite));
        }
    }
    return worst;
}

}  // namespace

TEST_CASE("ComputeGainmap: single-channel full-resolution map rebuilds the HDR luminance") {
    const FloatImage hdr = HdrPicture(64, 16, 1000.0f);
    const SdrBase base = MakeSdrBase(hdr);
    GainmapEncodeOptions options;
    options.downscale = 1;
    const GainmapEncodeResult gm = ComputeGainmap(hdr, base.rgb.data(), base.view.stride, 3, options);
    REQUIRE(gm.ok);
    CHECK_EQ(gm.width, 64u);
    CHECK_EQ(gm.height, 16u);
    CHECK_EQ(gm.channels, 1u);
    CHECK(!gm.metadata.multiChannel);
    CHECK(gm.metadata.gainMapMax[0] > 1.5f);  // the ramp needs > 2 stops of boost at the peak
    CHECK(gm.metadata.hdrCapacityMax >= gm.metadata.gainMapMax[0] - 1e-6f);
    CHECK(RoundTripError(hdr, base, gm) < 0.03);
    // The rebuilt peak matches the original peak (diffuse-white scale convention).
    GainmapImage img{gm.pixels.data(), gm.width, gm.width, gm.height, 1};
    const PackResult composed = ComposeGainmapHdr(base.view, PackOptions{}, img, gm.metadata);
    CHECK_NEAR(composed.contentPeakNits, MeasurePeakNits(hdr), MeasurePeakNits(hdr) * 0.06);
}

TEST_CASE("ComputeGainmap: three channels and a downscaled map") {
    const FloatImage hdr = HdrPicture(48, 20, 1600.0f);
    const SdrBase base = MakeSdrBase(hdr);
    GainmapEncodeOptions multi;
    multi.downscale = 1;
    multi.multiChannel = true;
    multi.gamma = 1.5f;
    const GainmapEncodeResult rgb = ComputeGainmap(hdr, base.rgb.data(), base.view.stride, 3, multi);
    REQUIRE(rgb.ok);
    CHECK_EQ(rgb.channels, 3u);
    CHECK(rgb.metadata.multiChannel);
    CHECK_NEAR(rgb.metadata.gamma[1], 1.5f, 0);
    CHECK(RoundTripError(hdr, base, rgb) < 0.04);  // gamma 1.5 spends fewer codes on small boosts

    GainmapEncodeOptions quarter;
    quarter.downscale = 4;
    const GainmapEncodeResult small = ComputeGainmap(hdr, base.rgb.data(), base.view.stride, 3, quarter);
    REQUIRE(small.ok);
    CHECK_EQ(small.width, 12u);
    CHECK_EQ(small.height, 5u);
    CHECK(RoundTripError(hdr, base, small) < 0.12);  // smooth picture: bilinear upsampling holds

    // A picture without HDR content still yields a valid (tiny) range.
    FloatImage flat = FloatImage::Create(4, 4);
    for (std::size_t i = 0; i < 16; ++i) {
        flat.pixels[i * 4 + 0] = flat.pixels[i * 4 + 1] = flat.pixels[i * 4 + 2] = 0.5f * kWhite;
        flat.pixels[i * 4 + 3] = 1.0f;
    }
    const SdrBase flatBase = MakeSdrBase(flat);
    const GainmapEncodeResult none = ComputeGainmap(flat, flatBase.rgb.data(), 12, 3, {});
    REQUIRE(none.ok);
    CHECK(none.metadata.gainMapMax[0] > none.metadata.gainMapMin[0]);
    CHECK(none.metadata.hdrCapacityMax > none.metadata.hdrCapacityMin);
    CHECK(!ComputeGainmap(flat, nullptr, 12, 3, {}).ok);
    CHECK(!ComputeGainmap(flat, flatBase.rgb.data(), 4, 3, {}).ok);
}

TEST_CASE("Gain map metadata: hdrgm XMP and ISO 21496-1 serialisations parse back") {
    GainmapMetadata m;
    m.gainMapMin = {-0.25f, -0.25f, -0.25f};
    m.gainMapMax = {3.3f, 3.3f, 3.3f};
    m.gamma = {1.0f, 1.0f, 1.0f};
    m.offsetSdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
    m.offsetHdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
    m.hdrCapacityMin = 0.0f;
    m.hdrCapacityMax = 3.3f;
    const std::optional<GainmapMetadata> x = ParseHdrgmXmp(BuildGainmapXmp(m));
    REQUIRE(x.has_value());
    CHECK_NEAR(x->gainMapMin[2], -0.25f, 1e-6);
    CHECK_NEAR(x->gainMapMax[0], 3.3f, 1e-6);
    CHECK_NEAR(x->hdrCapacityMax, 3.3f, 1e-6);
    CHECK_NEAR(x->offsetHdr[1], 1.0f / 64.0f, 1e-7);
    CHECK(!x->baseIsHdr);
    CHECK(!x->multiChannel);

    const Bytes iso = BuildIso21496Payload(m);
    const std::optional<GainmapMetadata> i = ParseIso21496Metadata(iso.data(), iso.size());
    REQUIRE(i.has_value());
    CHECK(i->flavor == GainmapFlavor::Iso21496);
    CHECK_NEAR(i->gainMapMin[0], -0.25f, 1e-6);
    CHECK_NEAR(i->gainMapMax[1], 3.3f, 1e-6);
    CHECK_NEAR(i->offsetSdr[2], 1.0f / 64.0f, 1e-7);
    CHECK_NEAR(i->hdrCapacityMax, 3.3f, 1e-6);
    CHECK(i->useBaseColorSpace);
    CHECK(!i->baseIsHdr);

    GainmapMetadata rgb = m;
    rgb.multiChannel = true;
    rgb.gainMapMax = {2.0f, 2.5f, 3.0f};
    rgb.gamma = {1.0f, 1.2f, 0.8f};
    const std::optional<GainmapMetadata> xr = ParseHdrgmXmp(BuildGainmapXmp(rgb));
    REQUIRE(xr.has_value());
    CHECK(xr->multiChannel);
    CHECK_NEAR(xr->gainMapMax[1], 2.5f, 1e-6);
    CHECK_NEAR(xr->gamma[2], 0.8f, 1e-6);
    const Bytes isoRgb = BuildIso21496Payload(rgb);
    const std::optional<GainmapMetadata> ir = ParseIso21496Metadata(isoRgb.data(), isoRgb.size());
    REQUIRE(ir.has_value());
    CHECK(ir->multiChannel);
    CHECK_NEAR(ir->gainMapMax[2], 3.0f, 1e-6);
    CHECK_NEAR(ir->gamma[1], 1.2f, 1e-6);
}

TEST_CASE("AssembleUltraHdrJpeg: MPF + GContainer + ISO container found by FindGainmap, EXIF kept") {
    const FloatImage hdr = HdrPicture(64, 16, 1000.0f);
    const SdrBase base = MakeSdrBase(hdr);
    const GainmapEncodeResult gm = ComputeGainmap(hdr, base.rgb.data(), base.view.stride, 3, {});
    REQUIRE(gm.ok);
    const Bytes primaryJpeg = EncoderLikeJpeg(64, 16, 3);
    const Bytes gainJpeg = EncoderLikeJpeg(static_cast<std::uint16_t>(gm.width), static_cast<std::uint16_t>(gm.height), 1);
    // EXIF with Orientation 6, normalised before embedding.
    Bytes exif = {'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(NormalizeExifOrientation(exif));
    const Bytes file = AssembleUltraHdrJpeg(primaryJpeg, gainJpeg, gm.metadata, exif);
    REQUIRE(!file.empty());

    const JpegMetadata primary = ParseJpegMetadata(file.data(), file.size());
    REQUIRE(primary.valid);
    CHECK_EQ(primary.width, 64u);
    CHECK_EQ(primary.orientation, 1);
    CHECK(MayContainGainmap(primary));
    REQUIRE(primary.mpf.size() == 2);
    const std::size_t primaryEnd = FindJpegStreamEnd(file.data(), file.size(), 0);
    CHECK_EQ(primary.mpf[0].size, static_cast<std::uint32_t>(primaryEnd));
    CHECK_EQ(primary.mpf[1].offset, static_cast<std::uint64_t>(primaryEnd));
    CHECK_EQ(primary.mpf[1].size, static_cast<std::uint32_t>(file.size() - primaryEnd));
    CHECK(primary.xmp.find("Item:Semantic=\"GainMap\"") != std::string::npos);
    CHECK(primary.xmp.find("Item:Length=\"" + std::to_string(file.size() - primaryEnd) + "\"") != std::string::npos);
    CHECK(primary.xmp.find("JFIF") == std::string::npos);

    const std::optional<GainmapSource> src = FindGainmap(file.data(), file.size(), primary);
    REQUIRE(src.has_value());
    CHECK_EQ(src->offset, primaryEnd);
    CHECK(src->metadata.flavor == GainmapFlavor::Iso21496);  // ISO block preferred
    CHECK_NEAR(src->metadata.gainMapMax[0], gm.metadata.gainMapMax[0], 1e-6);
    CHECK_NEAR(src->metadata.gainMapMin[0], gm.metadata.gainMapMin[0], 1e-6);
    CHECK_EQ(src->image.width, gm.width);
    CHECK_EQ(src->image.components, 1);
    const std::optional<GainmapMetadata> xmp = ParseHdrgmXmp(src->image.xmp);
    REQUIRE(xmp.has_value());
    CHECK_NEAR(xmp->hdrCapacityMax, gm.metadata.hdrCapacityMax, 1e-5);

    // Discovery without MPF: the GContainer directory alone still finds it.
    JpegMetadata noMpf = primary;
    noMpf.mpf.clear();
    const std::optional<GainmapSource> viaContainer = FindGainmap(file.data(), file.size(), noMpf);
    REQUIRE(viaContainer.has_value());
    CHECK_EQ(viaContainer->offset, primaryEnd);

    // Decoded pixels + parsed metadata rebuild the HDR picture.
    GainmapEncodeResult parsed = gm;
    parsed.metadata = src->metadata;
    CHECK(RoundTripError(hdr, base, parsed) < 0.05);
}

TEST_CASE("InsertJpegSegments: replaces APP0 / APP1, validates input") {
    const Bytes jpeg = EncoderLikeJpeg(8, 8, 3);
    const Bytes withExif = InsertJpegSegments(jpeg, {JpegSegment{0xE1, ExifSegmentBody({'M', 'M', 0, 42, 0, 0, 0, 8,
                                                                                      0, 0, 0, 0, 0, 0})}});
    REQUIRE(!withExif.empty());
    CHECK_EQ(withExif[2], 0xFF);
    CHECK_EQ(withExif[3], 0xE1);
    const JpegMetadata m = ParseJpegMetadata(withExif.data(), withExif.size());
    CHECK(m.valid);
    // JFIF APP0 is gone, the rest of the stream is intact.
    CHECK(std::search(withExif.begin(), withExif.end(), std::begin("JFIF"), std::end("JFIF") - 1) == withExif.end());
    CHECK_EQ(FindJpegStreamEnd(withExif.data(), withExif.size(), 0), withExif.size());
    CHECK(InsertJpegSegments(Bytes{1, 2, 3, 4}, {}).empty());
    CHECK(InsertJpegSegments(jpeg, {JpegSegment{0xE1, Bytes(70000, 0)}}).empty());
    CHECK(ExifSegmentBody({}).empty());
    CHECK(AssembleUltraHdrJpeg(Bytes{0, 1}, jpeg, GainmapMetadata{}).empty());
}

YAIV_TEST_MAIN()
