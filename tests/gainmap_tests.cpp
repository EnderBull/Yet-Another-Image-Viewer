// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: JPEG marker metadata (EXIF / ICC / XMP / MPF / ISO 21496-1 / Adobe)
// and Ultra HDR gain map detection + composition.
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/gainmap.h"
#include "yaiv/core/jpeg_metadata.h"

using namespace yaiv::core;

namespace {

using Bytes = std::vector<std::uint8_t>;

void Be16(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}
void Be32(Bytes& b, std::uint32_t v) {
    Be16(b, v >> 16);
    Be16(b, v & 0xFFFF);
}
void Put(Bytes& b, const std::string& s, bool nul = false) {
    b.insert(b.end(), s.begin(), s.end());
    if (nul) {
        b.push_back(0);
    }
}

Bytes Segment(std::uint8_t marker, const Bytes& body) {
    Bytes s = {0xFF, marker};
    Be16(s, static_cast<std::uint32_t>(body.size() + 2));
    s.insert(s.end(), body.begin(), body.end());
    return s;
}

Bytes ExifOrientation(std::uint16_t o) {
    Bytes b;
    Put(b, "Exif");
    b.push_back(0);
    b.push_back(0);
    const Bytes tiff = {'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0,
                        static_cast<std::uint8_t>(o), 0, 0, 0, 0, 0, 0, 0};
    b.insert(b.end(), tiff.begin(), tiff.end());
    return b;
}

Bytes IccChunk(int seq, int count, const Bytes& data) {
    Bytes b;
    Put(b, "ICC_PROFILE", true);
    b.push_back(static_cast<std::uint8_t>(seq));
    b.push_back(static_cast<std::uint8_t>(count));
    b.insert(b.end(), data.begin(), data.end());
    return b;
}

Bytes Xmp(const std::string& packet) {
    Bytes b;
    Put(b, "http://ns.adobe.com/xap/1.0/", true);
    Put(b, packet);
    return b;
}

Bytes IsoBlock(const Bytes& payload) {
    Bytes b;
    Put(b, "urn:iso:std:iso:ts:21496:-1", true);
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}

// Marker-valid (not decodable) JPEG: SOI, segments, SOF, DHT, SOS, entropy, EOI.
Bytes MiniJpeg(const std::vector<Bytes>& segments, std::uint16_t w = 64, std::uint16_t h = 48,
               std::uint8_t sof = 0xC0, std::uint8_t components = 3) {
    Bytes j = {0xFF, 0xD8};
    for (const Bytes& s : segments) {
        j.insert(j.end(), s.begin(), s.end());
    }
    Bytes sofBody = {8};
    Be16(sofBody, h);
    Be16(sofBody, w);
    sofBody.push_back(components);
    for (std::uint8_t c = 0; c < components; ++c) {
        sofBody.insert(sofBody.end(), {static_cast<std::uint8_t>(c + 1), 0x11, 0});
    }
    const Bytes sofSeg = Segment(sof, sofBody);
    j.insert(j.end(), sofSeg.begin(), sofSeg.end());
    const Bytes dht = Segment(0xC4, Bytes(20, 0));
    j.insert(j.end(), dht.begin(), dht.end());
    const Bytes sos = Segment(0xDA, Bytes{1, 1, 0, 0, 63, 0});
    j.insert(j.end(), sos.begin(), sos.end());
    j.insert(j.end(), {0x12, 0xFF, 0x00, 0x34, 0xFF, 0xD0, 0x56, 0xFF, 0xFF, 0xD9});
    return j;
}

const std::string kGainmapXmp =
    R"(<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">)"
    R"(<rdf:Description xmlns:hdrgm="http://ns.adobe.com/hdr-gain-map/1.0/" hdrgm:Version="1.0")"
    R"( hdrgm:GainMapMin="0" hdrgm:GainMapMax="2" hdrgm:Gamma="1" hdrgm:OffsetSDR="0.015625")"
    R"( hdrgm:OffsetHDR="0.015625" hdrgm:HDRCapacityMin="0" hdrgm:HDRCapacityMax="2"/></rdf:RDF></x:xmpmeta>)";

std::string PrimaryXmp(std::size_t gainmapLength) {
    return R"(<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">)"
           R"(<rdf:Description xmlns:Container="http://ns.google.com/photos/1.0/container/")"
           R"( xmlns:Item="http://ns.google.com/photos/1.0/container/item/")"
           R"( xmlns:hdrgm="http://ns.adobe.com/hdr-gain-map/1.0/" hdrgm:Version="1.0">)"
           R"(<Container:Directory><rdf:Seq>)"
           R"(<rdf:li rdf:parseType="Resource"><Container:Item Item:Semantic="Primary" Item:Mime="image/jpeg"/></rdf:li>)"
           R"(<rdf:li rdf:parseType="Resource"><Container:Item Item:Semantic="GainMap" Item:Mime="image/jpeg" Item:Length=")" +
           std::to_string(gainmapLength) +
           R"("/></rdf:li></rdf:Seq></Container:Directory></rdf:Description></rdf:RDF></x:xmpmeta>)";
}

// MPF APP2 body with two entries; the second points `secondaryRel` bytes past
// the TIFF header of this block.
Bytes MpfBody(std::uint32_t primarySize, std::uint32_t secondarySize, std::uint32_t secondaryRel) {
    Bytes b;
    Put(b, "MPF", true);
    Bytes t = {'M', 'M', 0, 42, 0, 0, 0, 8};
    Be16(t, 3);
    Be16(t, 0xB000);
    Be16(t, 7);
    Be32(t, 4);
    Put(t, "0100");
    Be16(t, 0xB001);
    Be16(t, 4);
    Be32(t, 1);
    Be32(t, 2);
    Be16(t, 0xB002);
    Be16(t, 7);
    Be32(t, 32);
    Be32(t, 8 + 2 + 3 * 12 + 4);  // entries right after the IFD
    Be32(t, 0);                   // next IFD
    Be32(t, 0x030000);
    Be32(t, primarySize);
    Be32(t, 0);
    Be32(t, 0);
    Be32(t, 0);
    Be32(t, secondarySize);
    Be32(t, secondaryRel);
    Be32(t, 0);
    b.insert(b.end(), t.begin(), t.end());
    return b;
}

Bytes IsoPayload(bool common, bool multi, std::uint8_t extraFlags = 0) {
    Bytes b;
    Be16(b, 0);
    Be16(b, 0);
    b.push_back(static_cast<std::uint8_t>((multi ? 0x80 : 0) | (common ? 0x08 : 0) | extraFlags));
    const int channels = multi ? 3 : 1;
    if (common) {
        Be32(b, 4);   // denominator
        Be32(b, 0);   // base headroom 0
        Be32(b, 8);   // alternate headroom 2
        for (int c = 0; c < channels; ++c) {
            Be32(b, 0);                                    // min 0
            Be32(b, static_cast<std::uint32_t>(4 + 4 * c));  // max 1 + c
            Be32(b, 4);                                    // gamma 1
            Be32(b, 0);                                    // base offset 0
            Be32(b, 0);                                    // alternate offset 0
        }
    } else {
        Be32(b, 0);
        Be32(b, 1);
        Be32(b, 3);
        Be32(b, 2);  // alternate headroom 1.5
        for (int c = 0; c < channels; ++c) {
            Be32(b, static_cast<std::uint32_t>(-1));  // min -1/2
            Be32(b, 2);
            Be32(b, 5);  // max 5/2
            Be32(b, 2);
            Be32(b, 1);
            Be32(b, 1);  // gamma 1
            Be32(b, 1);
            Be32(b, 64);  // base offset 1/64
            Be32(b, 1);
            Be32(b, 32);  // alternate offset 1/32
        }
    }
    return b;
}

float Half(const FrameBuffer& f, std::uint32_t x, std::uint32_t y, int c) {
    return HalfToFloat(reinterpret_cast<const std::uint16_t*>(f.Row(y))[x * 4u + static_cast<std::uint32_t>(c)]);
}

PixelView Rgb8(const std::uint8_t* data, std::uint32_t w, std::uint32_t h) {
    PixelView v;
    v.data = data;
    v.width = w;
    v.height = h;
    v.type = SampleType::U8;
    v.model = ColorModel::Rgb;
    v.stride = static_cast<std::size_t>(w) * 3;
    return v;
}

}  // namespace

TEST_CASE("jpeg metadata: SOF, EXIF orientation, ICC chunks, XMP, Adobe, ISO, scan offset") {
    const Bytes iccA = {1, 2, 3, 4};
    const Bytes iccB = {5, 6};
    Bytes adobe;
    Put(adobe, "Adobe");
    adobe.insert(adobe.end(), {0, 100, 0, 0, 0, 0, 2});
    const Bytes jpeg = MiniJpeg({Segment(0xE0, Bytes{'J', 'F', 'I', 'F', 0}), Segment(0xE1, ExifOrientation(6)),
                                 Segment(0xE1, Xmp("<x:xmpmeta>hello</x:xmpmeta>")),
                                 Segment(0xE2, IccChunk(2, 2, iccB)), Segment(0xE2, IccChunk(1, 2, iccA)),
                                 Segment(0xE2, IsoBlock(Bytes{0, 0, 0, 0})), Segment(0xEE, adobe)},
                                640, 480, 0xC2, 4);
    const JpegMetadata m = ParseJpegMetadata(jpeg.data(), jpeg.size());
    CHECK(m.valid);
    CHECK_EQ(m.width, 640u);
    CHECK_EQ(m.height, 480u);
    CHECK_EQ(m.components, 4);
    CHECK_EQ(m.precision, 8);
    CHECK(m.progressive);
    CHECK(!m.lossless);
    CHECK_EQ(m.orientation, 6);
    CHECK(m.icc == (Bytes{1, 2, 3, 4, 5, 6}));
    CHECK(m.xmp == "<x:xmpmeta>hello</x:xmpmeta>");
    CHECK(m.iso21496 == (Bytes{0, 0, 0, 0}));
    CHECK(m.hasAdobe);
    CHECK_EQ(m.adobeTransform, 2);
    CHECK(JpegCmykIsInverted(m));
    CHECK(m.scanOffset > 0);
    CHECK_EQ(jpeg[m.scanOffset], 0xFF);
    CHECK_EQ(jpeg[m.scanOffset + 1], 0xDA);
    CHECK_EQ(FindJpegStreamEnd(jpeg.data(), jpeg.size()), jpeg.size());
    CHECK(!ParseIso21496Metadata(m.iso21496.data(), m.iso21496.size()).has_value());  // version-only block
}

TEST_CASE("jpeg metadata: incomplete ICC, garbage and truncation are harmless") {
    const Bytes jpeg = MiniJpeg({Segment(0xE2, IccChunk(1, 3, Bytes{1})), Segment(0xE2, IccChunk(3, 3, Bytes{3}))});
    const JpegMetadata m = ParseJpegMetadata(jpeg.data(), jpeg.size());
    CHECK(m.valid);
    CHECK(m.icc.empty());  // chunk 2 missing

    CHECK(!ParseJpegMetadata(nullptr, 0).valid);
    const Bytes notJpeg = {0x89, 'P', 'N', 'G'};
    CHECK(!ParseJpegMetadata(notJpeg.data(), notJpeg.size()).valid);
    CHECK_EQ(FindJpegStreamEnd(notJpeg.data(), notJpeg.size()), static_cast<std::size_t>(0));
    for (std::size_t cut = 0; cut < jpeg.size(); ++cut) {
        const JpegMetadata t = ParseJpegMetadata(jpeg.data(), cut);
        (void)t;
        CHECK(FindJpegStreamEnd(jpeg.data(), cut) == 0);
    }
    // Mutation fuzzing of the marker walk.
    std::uint32_t seed = 99;
    for (int i = 0; i < 4000; ++i) {
        Bytes m2 = jpeg;
        seed = seed * 1664525u + 1013904223u;
        m2[(seed >> 8) % m2.size()] = static_cast<std::uint8_t>(seed >> 3);
        seed = seed * 1664525u + 1013904223u;
        m2[(seed >> 8) % m2.size()] = static_cast<std::uint8_t>(seed >> 5);
        const JpegMetadata t = ParseJpegMetadata(m2.data(), m2.size());
        CHECK(t.icc.size() <= m2.size());
        CHECK(FindJpegStreamEnd(m2.data(), m2.size()) <= m2.size());
    }
    // EXIF block with a broken IFD offset.
    const Bytes tiff = {'I', 'I', 42, 0, 0xFF, 0xFF, 0, 0};
    CHECK_EQ(ParseTiffOrientation(tiff.data(), tiff.size()), 0);
}

TEST_CASE("hdrgm XMP: attributes, elements, rdf:Seq per channel, custom prefix, missing fields") {
    std::optional<GainmapMetadata> m = ParseHdrgmXmp(kGainmapXmp);
    REQUIRE(m.has_value());
    CHECK(m->flavor == GainmapFlavor::UltraHdrXmp);
    CHECK_NEAR(m->gainMapMax[0], 2.0, 1e-6);
    CHECK_NEAR(m->gainMapMax[2], 2.0, 1e-6);
    CHECK_NEAR(m->offsetSdr[1], 1.0 / 64.0, 1e-7);
    CHECK_NEAR(m->hdrCapacityMax, 2.0, 1e-6);
    CHECK(!m->baseIsHdr);
    CHECK(!m->multiChannel);

    const std::string elements =
        R"(<rdf:Description xmlns:g="http://ns.adobe.com/hdr-gain-map/1.0/"><g:Version>1.0</g:Version>)"
        R"(<g:GainMapMax><rdf:Seq><rdf:li>1.5</rdf:li><rdf:li>2.5</rdf:li><rdf:li>3.5</rdf:li></rdf:Seq></g:GainMapMax>)"
        R"(<g:GainMapMin>-0.5</g:GainMapMin><g:Gamma>2.0</g:Gamma><g:HDRCapacityMax>3.5</g:HDRCapacityMax>)"
        R"(<g:BaseRenditionIsHDR>False</g:BaseRenditionIsHDR></rdf:Description>)";
    m = ParseHdrgmXmp(elements);
    REQUIRE(m.has_value());
    CHECK(m->multiChannel);
    CHECK_NEAR(m->gainMapMax[1], 2.5, 1e-6);
    CHECK_NEAR(m->gainMapMax[2], 3.5, 1e-6);
    CHECK_NEAR(m->gainMapMin[2], -0.5, 1e-6);
    CHECK_NEAR(m->gamma[0], 2.0, 1e-6);

    CHECK(!ParseHdrgmXmp("").has_value());
    CHECK(!ParseHdrgmXmp(R"(<x hdrgm:GainMapMax="2" hdrgm:HDRCapacityMax="2"/>)").has_value());  // no Version
    CHECK(!ParseHdrgmXmp(R"(<x hdrgm:Version="1.0" hdrgm:HDRCapacityMax="2"/>)").has_value());   // no max
    CHECK(!ParseHdrgmXmp(R"(<x hdrgm:Version="1.0" hdrgm:GainMapMax="abc" hdrgm:HDRCapacityMax="2"/>)").has_value());
    CHECK(!ParseHdrgmXmp(R"(<x hdrgm:Version="1" hdrgm:GainMapMax="2" hdrgm:HDRCapacityMax="2" hdrgm:Gamma="0"/>)")
               .has_value());
    m = ParseHdrgmXmp(R"(<x hdrgm:Version="1" hdrgm:GainMapMax="2" hdrgm:HDRCapacityMax="2" hdrgm:BaseRenditionIsHDR="True"/>)");
    REQUIRE(m.has_value());
    CHECK(m->baseIsHdr);
    // Similar property names must not match (GainMapMaxX).
    CHECK(!ParseHdrgmXmp(R"(<x hdrgm:Version="1" hdrgm:GainMapMaxX="2" hdrgm:HDRCapacityMax="2"/>)").has_value());
}

TEST_CASE("ISO 21496-1 binary metadata: common / per-fraction denominators, channels, flags") {
    Bytes p = IsoPayload(true, false);
    std::optional<GainmapMetadata> m = ParseIso21496Metadata(p.data(), p.size());
    REQUIRE(m.has_value());
    CHECK(m->flavor == GainmapFlavor::Iso21496);
    CHECK_NEAR(m->hdrCapacityMax, 2.0, 1e-6);
    CHECK_NEAR(m->gainMapMax[0], 1.0, 1e-6);
    CHECK_NEAR(m->gainMapMax[2], 1.0, 1e-6);  // replicated
    CHECK_NEAR(m->offsetSdr[0], 0.0, 1e-6);

    p = IsoPayload(true, true);
    m = ParseIso21496Metadata(p.data(), p.size());
    REQUIRE(m.has_value());
    CHECK(m->multiChannel);
    CHECK_NEAR(m->gainMapMax[1], 2.0, 1e-6);
    CHECK_NEAR(m->gainMapMax[2], 3.0, 1e-6);

    p = IsoPayload(false, false);
    m = ParseIso21496Metadata(p.data(), p.size());
    REQUIRE(m.has_value());
    CHECK_NEAR(m->hdrCapacityMax, 1.5, 1e-6);
    CHECK_NEAR(m->gainMapMin[0], -0.5, 1e-6);
    CHECK_NEAR(m->gainMapMax[0], 2.5, 1e-6);
    CHECK_NEAR(m->offsetSdr[0], 1.0 / 64.0, 1e-7);
    CHECK_NEAR(m->offsetHdr[0], 1.0 / 32.0, 1e-7);

    p = IsoPayload(true, false, 0x04);
    m = ParseIso21496Metadata(p.data(), p.size());
    REQUIRE(m.has_value());
    CHECK(m->baseIsHdr);

    for (std::size_t cut = 0; cut < p.size(); ++cut) {
        CHECK(!ParseIso21496Metadata(p.data(), cut).has_value());
    }
    Bytes badVersion = IsoPayload(true, false);
    badVersion[1] = 1;
    CHECK(!ParseIso21496Metadata(badVersion.data(), badVersion.size()).has_value());
    Bytes zeroDen = IsoPayload(true, false);
    zeroDen[5] = zeroDen[6] = zeroDen[7] = zeroDen[8] = 0;
    CHECK(!ParseIso21496Metadata(zeroDen.data(), zeroDen.size()).has_value());
}

TEST_CASE("FindGainmap: MPF, GContainer directory, trailer fallback, Apple, plain JPEG") {
    const Bytes gainmap = MiniJpeg({Segment(0xE1, Xmp(kGainmapXmp))}, 16, 12, 0xC0, 1);
    // MPF must be the first segment so the TIFF header sits at offset 10.
    Bytes primary = MiniJpeg({Segment(0xE2, MpfBody(0, 0, 0)), Segment(0xE1, Xmp(PrimaryXmp(gainmap.size())))});
    const auto primarySize = static_cast<std::uint32_t>(primary.size());
    primary = MiniJpeg({Segment(0xE2, MpfBody(primarySize, static_cast<std::uint32_t>(gainmap.size()), primarySize - 10)),
                        Segment(0xE1, Xmp(PrimaryXmp(gainmap.size())))});
    REQUIRE(primary.size() == primarySize);
    Bytes file = primary;
    file.insert(file.end(), gainmap.begin(), gainmap.end());

    JpegMetadata pm = ParseJpegMetadata(file.data(), file.size());
    REQUIRE(pm.valid);
    REQUIRE(pm.mpf.size() == 2);
    CHECK_EQ(pm.mpf[1].offset, static_cast<std::uint64_t>(primarySize));
    CHECK(MayContainGainmap(pm));
    std::optional<GainmapSource> g = FindGainmap(file.data(), file.size(), pm);
    REQUIRE(g.has_value());
    CHECK_EQ(g->offset, static_cast<std::size_t>(primarySize));
    CHECK_EQ(g->length, gainmap.size());
    CHECK_EQ(g->image.width, 16u);
    CHECK_EQ(g->image.components, 1);
    CHECK_NEAR(g->metadata.gainMapMax[0], 2.0, 1e-6);

    // GContainer only (no MPF): the gain map item follows the primary EOI.
    Bytes gc = MiniJpeg({Segment(0xE1, Xmp(PrimaryXmp(gainmap.size())))});
    file = gc;
    file.insert(file.end(), gainmap.begin(), gainmap.end());
    pm = ParseJpegMetadata(file.data(), file.size());
    g = FindGainmap(file.data(), file.size(), pm);
    REQUIRE(g.has_value());
    CHECK_EQ(g->offset, gc.size());

    // hdrgm in the primary only and the gain map simply appended after EOI.
    const std::string hint = R"(<x xmlns:hdrgm="http://ns.adobe.com/hdr-gain-map/1.0/" hdrgm:Version="1.0"/>)";
    Bytes trailer = MiniJpeg({Segment(0xE1, Xmp(hint))});
    const std::size_t trailerPrimary = trailer.size();
    trailer.insert(trailer.end(), {0, 0, 0});
    trailer.insert(trailer.end(), gainmap.begin(), gainmap.end());
    pm = ParseJpegMetadata(trailer.data(), trailer.size());
    g = FindGainmap(trailer.data(), trailer.size(), pm);
    REQUIRE(g.has_value());
    CHECK_EQ(g->offset, trailerPrimary + 3);

    // ISO 21496-1 metadata inside the gain map wins over XMP.
    const Bytes isoGain = MiniJpeg({Segment(0xE2, IsoBlock(IsoPayload(true, true))), Segment(0xE1, Xmp(kGainmapXmp))},
                                   8, 8, 0xC0, 3);
    file = MiniJpeg({Segment(0xE2, IsoBlock(Bytes{0, 0, 0, 0}))});
    const std::size_t isoPrimary = file.size();
    file.insert(file.end(), isoGain.begin(), isoGain.end());
    pm = ParseJpegMetadata(file.data(), file.size());
    CHECK(MayContainGainmap(pm));
    g = FindGainmap(file.data(), file.size(), pm);
    REQUIRE(g.has_value());
    CHECK(g->metadata.flavor == GainmapFlavor::Iso21496);
    CHECK_EQ(g->offset, isoPrimary);

    // Backward direction (HDR base): not composed.
    const Bytes backGain = MiniJpeg({Segment(0xE2, IsoBlock(IsoPayload(true, false, 0x04)))}, 8, 8, 0xC0, 1);
    file = MiniJpeg({Segment(0xE2, IsoBlock(Bytes{0, 0, 0, 0}))});
    file.insert(file.end(), backGain.begin(), backGain.end());
    pm = ParseJpegMetadata(file.data(), file.size());
    CHECK(!FindGainmap(file.data(), file.size(), pm).has_value());

    // Apple: MPF secondary whose XMP names the aux hdrgainmap type.
    const std::string appleXmp =
        R"(<x xmlns:apdi="http://ns.apple.com/pixeldatainfo/1.0/" xmlns:HDRGainMap="http://ns.apple.com/HDRGainMap/1.0/")"
        R"( apdi:AuxiliaryImageType="urn:com:apple:photo:2020:aux:hdrgainmap" HDRGainMap:HDRGainMapVersion="65536")"
        R"( HDRGainMap:HDRGainMapHeadroom="2.5"/>)";
    const Bytes appleGain = MiniJpeg({Segment(0xE1, Xmp(appleXmp))}, 8, 8, 0xC0, 1);
    Bytes ap = MiniJpeg({Segment(0xE2, MpfBody(0, 0, 0))});
    const auto apSize = static_cast<std::uint32_t>(ap.size());
    ap = MiniJpeg({Segment(0xE2, MpfBody(apSize, static_cast<std::uint32_t>(appleGain.size()), apSize - 10))});
    ap.insert(ap.end(), appleGain.begin(), appleGain.end());
    pm = ParseJpegMetadata(ap.data(), ap.size());
    g = FindGainmap(ap.data(), ap.size(), pm);
    REQUIRE(g.has_value());
    CHECK(g->metadata.flavor == GainmapFlavor::Apple);
    CHECK_NEAR(g->metadata.appleHeadroom, 2.5, 1e-6);
    CHECK_NEAR(GainmapMaxBoost(g->metadata), 2.5, 1e-6);

    // Plain JPEG and MPF pointing outside the file.
    const Bytes plain = MiniJpeg({Segment(0xE0, Bytes{'J', 'F', 'I', 'F', 0})});
    pm = ParseJpegMetadata(plain.data(), plain.size());
    CHECK(!MayContainGainmap(pm));
    CHECK(!FindGainmap(plain.data(), plain.size(), pm).has_value());
    const Bytes bogus = MiniJpeg({Segment(0xE2, MpfBody(10, 5000, 1000000))});
    pm = ParseJpegMetadata(bogus.data(), bogus.size());
    CHECK(!FindGainmap(bogus.data(), bogus.size(), pm).has_value());
}

TEST_CASE("ComposeGainmapHdr: log-domain boost, offsets, SDR white at 203 nits") {
    GainmapMetadata m;
    m.gainMapMin = {0, 0, 0};
    m.gainMapMax = {2, 2, 2};  // up to 4x
    m.offsetSdr = {0, 0, 0};
    m.offsetHdr = {0, 0, 0};
    const std::uint8_t base[] = {255, 255, 255, 128, 128, 128};
    const std::uint8_t gains[] = {255, 0};
    GainmapImage gm{gains, 2, 2, 1, 1};
    PackResult r = ComposeGainmapHdr(Rgb8(base, 2, 1), PackOptions{}, gm, m);
    REQUIRE(r.frame.Valid());
    CHECK(r.frame.Format() == PixelFormat::Rgba16FloatPremultiplied);
    const float white = kHdrReferenceWhiteNits / kScRgbWhiteNits;
    CHECK_NEAR(Half(r.frame, 0, 0, 0), 4.0f * white, 0.01);
    CHECK_NEAR(Half(r.frame, 1, 0, 0), SrgbToLinear(128.0f / 255.0f) * white, 0.01);
    CHECK_NEAR(Half(r.frame, 0, 0, 3), 1.0, 1e-3);
    CHECK(r.contentPeakNits > 4.0f * 203.0f * 0.9f);
    CHECK_NEAR(GainmapMaxBoost(m), 4.0, 1e-5);

    // Offsets: (1 + 1/64) * 4 - 1/64.
    m.offsetSdr = {1.0f / 64, 1.0f / 64, 1.0f / 64};
    m.offsetHdr = {1.0f / 64, 1.0f / 64, 1.0f / 64};
    r = ComposeGainmapHdr(Rgb8(base, 2, 1), PackOptions{}, gm, m);
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(Half(r.frame, 0, 0, 0), ((1.0f + 1.0f / 64) * 4.0f - 1.0f / 64) * white, 0.02);

    // Weight 0 shows the SDR base (gain map ignored).
    GainmapComposeOptions o;
    o.weight = 0.0f;
    o.sdrWhiteScRgb = 1.0f;
    r = ComposeGainmapHdr(Rgb8(base, 2, 1), PackOptions{}, gm, m, o);
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(Half(r.frame, 0, 0, 0), 1.0, 2e-3);

    // Gamma 2: G = sqrt(g).
    m.gamma = {2, 2, 2};
    m.offsetSdr = m.offsetHdr = {0, 0, 0};
    const std::uint8_t mid[] = {64, 64};
    GainmapImage gmid{mid, 2, 2, 1, 1};
    o.weight = 1.0f;
    r = ComposeGainmapHdr(Rgb8(base, 2, 1), PackOptions{}, gmid, m, o);
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(Half(r.frame, 0, 0, 0), std::exp2(2.0f * std::sqrt(64.0f / 255.0f)), 0.02);
}

TEST_CASE("ComposeGainmapHdr: bilinear upsampling, 3-channel maps, Apple model, alpha, invalid input") {
    GainmapMetadata m;
    m.gainMapMax = {1, 2, 3};
    m.offsetSdr = m.offsetHdr = {0, 0, 0};
    std::vector<std::uint8_t> base(8 * 1 * 3, 255);
    const std::uint8_t ramp[] = {0, 255};
    GainmapImage gm{ramp, 2, 2, 1, 1};
    GainmapComposeOptions o;
    o.sdrWhiteScRgb = 1.0f;
    PackResult r = ComposeGainmapHdr(Rgb8(base.data(), 8, 1), PackOptions{}, gm, m, o);
    REQUIRE(r.frame.Valid());
    float prev = 0.0f;
    for (std::uint32_t x = 0; x < 8; ++x) {
        const float v = Half(r.frame, x, 0, 0);
        CHECK(v >= prev - 1e-3f);  // monotonic ramp
        prev = v;
    }
    CHECK_NEAR(Half(r.frame, 0, 0, 0), 1.0, 1e-3);
    CHECK_NEAR(Half(r.frame, 7, 0, 0), 2.0, 1e-2);

    const std::uint8_t rgbGain[] = {255, 255, 255};
    GainmapImage g3{rgbGain, 3, 1, 1, 3};
    m.multiChannel = true;
    r = ComposeGainmapHdr(Rgb8(base.data(), 1, 1), PackOptions{}, g3, m, o);
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(Half(r.frame, 0, 0, 0), 2.0, 1e-2);
    CHECK_NEAR(Half(r.frame, 0, 0, 1), 4.0, 2e-2);
    CHECK_NEAR(Half(r.frame, 0, 0, 2), 8.0, 4e-2);

    GainmapMetadata apple;
    apple.flavor = GainmapFlavor::Apple;
    apple.appleHeadroom = 3.0f;
    const std::uint8_t full[] = {255};
    GainmapImage ga{full, 1, 1, 1, 1};
    r = ComposeGainmapHdr(Rgb8(base.data(), 1, 1), PackOptions{}, ga, apple, o);
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(Half(r.frame, 0, 0, 0), 3.0, 1e-2);

    const std::uint8_t rgba[] = {255, 255, 255, 0};
    PixelView av = Rgb8(rgba, 1, 1);
    av.hasAlpha = true;
    av.stride = 4;
    r = ComposeGainmapHdr(av, PackOptions{}, ga, apple, o);
    REQUIRE(r.frame.Valid());
    CHECK(r.hasTransparency);
    CHECK_NEAR(Half(r.frame, 0, 0, 0), 0.0, 1e-6);

    const std::uint8_t precision[] = {0, 2, 1, 2}; // 512 and 513 collapse to the same 8-bit code
    const std::uint8_t whites[] = {255,255,255,255,255,255};
    GainmapImage ten{precision, 4, 2, 1, 2, 10};
    r = ComposeGainmapHdr(Rgb8(whites, 2, 1), PackOptions{}, ten, apple, o);
    REQUIRE(r.frame.Valid());
    CHECK(Half(r.frame, 1, 0, 0) > Half(r.frame, 0, 0, 0));

    GainmapImage bad{full, 0, 1, 1, 1};
    CHECK(!ComposeGainmapHdr(Rgb8(base.data(), 1, 1), PackOptions{}, bad, m, o).frame.Valid());
    GainmapImage badBpp{full, 2, 1, 1, 2};
    CHECK(!ComposeGainmapHdr(Rgb8(base.data(), 1, 1), PackOptions{}, badBpp, m, o).frame.Valid());
    CHECK(!ComposeGainmapHdr(PixelView{}, PackOptions{}, ga, m, o).frame.Valid());
}

YAIV_TEST_MAIN()
