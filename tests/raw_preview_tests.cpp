// SPDX-License-Identifier: GPL-3.0-or-later
// RawPreviewExtractor on synthetic RAW containers (DNG / CR2 / NEF / ORF / RW2 /
// PEF / CR3 / RAF / X3F) plus out-of-bounds defence: truncation at every length,
// IFD loops, absurd counts and offsets, broken ISO BMFF boxes and a seeded
// mutation fuzz (run under ASan/UBSan in Debug).
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/raw_preview_extractor.h"

using namespace yaiv::core;

namespace {

using Bytes = std::vector<std::uint8_t>;

void Put16(Bytes& b, std::size_t at, std::uint16_t v, bool le) {
    if (b.size() < at + 2) {
        b.resize(at + 2);
    }
    b[at] = static_cast<std::uint8_t>(le ? v & 0xFF : v >> 8);
    b[at + 1] = static_cast<std::uint8_t>(le ? v >> 8 : v & 0xFF);
}

void Put32(Bytes& b, std::size_t at, std::uint32_t v, bool le) {
    if (b.size() < at + 4) {
        b.resize(at + 4);
    }
    for (int i = 0; i < 4; ++i) {
        const int shift = le ? 8 * i : 8 * (3 - i);
        b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v >> shift) & 0xFF);
    }
}

void Append16BE(Bytes& b, std::uint16_t v) {
    Put16(b, b.size(), v, false);
}

void Append32BE(Bytes& b, std::uint32_t v) {
    Put32(b, b.size(), v, false);
}

void AppendStr(Bytes& b, const char* s, std::size_t n) {
    b.insert(b.end(), reinterpret_cast<const std::uint8_t*>(s), reinterpret_cast<const std::uint8_t*>(s) + n);
}

// Minimal JPEG: SOI [APP1 Exif orientation] DQT-ish segment SOFn SOS <padding> EOI.
Bytes MakeJpeg(std::uint16_t w, std::uint16_t h, std::uint8_t sof = 0xC0, int exifOrientation = 0,
               std::size_t padding = 300, std::size_t app0Bytes = 0) {
    Bytes j = {0xFF, 0xD8};
    if (app0Bytes != 0) {
        j.push_back(0xFF);
        j.push_back(0xE0);
        Append16BE(j, static_cast<std::uint16_t>(2 + app0Bytes));
        j.insert(j.end(), app0Bytes, 0x20);
    }
    if (exifOrientation != 0) {
        Bytes tiff = {'I', 'I', 42, 0, 8, 0, 0, 0};
        Put16(tiff, 8, 1, true);                // 1 entry
        Put16(tiff, 10, 0x0112, true);          // Orientation
        Put16(tiff, 12, 3, true);               // SHORT
        Put32(tiff, 14, 1, true);               // count
        Put16(tiff, 18, static_cast<std::uint16_t>(exifOrientation), true);
        Put16(tiff, 20, 0, true);
        Put32(tiff, 22, 0, true);               // next IFD
        j.push_back(0xFF);
        j.push_back(0xE1);
        Append16BE(j, static_cast<std::uint16_t>(2 + 6 + tiff.size()));
        AppendStr(j, "Exif\0\0", 6);
        j.insert(j.end(), tiff.begin(), tiff.end());
    }
    j.insert(j.end(), {0xFF, 0xDB, 0x00, 0x04, 0x00, 0x00});
    j.push_back(0xFF);
    j.push_back(sof);
    Append16BE(j, 17);
    j.push_back(8);
    Append16BE(j, h);
    Append16BE(j, w);
    j.push_back(3);
    for (std::uint8_t c = 1; c <= 3; ++c) {
        j.insert(j.end(), {c, 0x11, 0x00});
    }
    j.insert(j.end(), {0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00});
    j.insert(j.end(), padding, 0x5A);
    j.insert(j.end(), {0xFF, 0xD9});
    return j;
}

struct Entry {
    std::uint16_t tag;
    std::uint16_t type;
    std::uint32_t count;
    std::uint32_t value;  // inline SHORT/LONG value or offset
};

class TiffWriter {
public:
    explicit TiffWriter(bool le, std::uint16_t magic = 42) : le_(le) {
        buf = {static_cast<std::uint8_t>(le ? 'I' : 'M'), static_cast<std::uint8_t>(le ? 'I' : 'M')};
        Put16(buf, 2, magic, le);
        Put32(buf, 4, 0, le);
    }
    Bytes buf;

    std::uint32_t Append(const Bytes& data) {
        if (buf.size() % 2 != 0) {
            buf.push_back(0);
        }
        const auto at = static_cast<std::uint32_t>(buf.size());
        buf.insert(buf.end(), data.begin(), data.end());
        return at;
    }

    std::uint32_t AppendLongs(const std::vector<std::uint32_t>& values) {
        Bytes data;
        for (std::uint32_t v : values) {
            Put32(data, data.size(), v, le_);
        }
        return Append(data);
    }

    // Writes an IFD; returns its offset. The next-IFD pointer is at offset + 2 + 12n.
    std::uint32_t WriteIfd(std::vector<Entry> entries, std::uint32_t next = 0) {
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.tag < b.tag; });
        if (buf.size() % 2 != 0) {
            buf.push_back(0);
        }
        const auto at = static_cast<std::uint32_t>(buf.size());
        Put16(buf, at, static_cast<std::uint16_t>(entries.size()), le_);
        std::size_t p = at + 2;
        for (const Entry& e : entries) {
            Put16(buf, p, e.tag, le_);
            Put16(buf, p + 2, e.type, le_);
            Put32(buf, p + 4, e.count, le_);
            if (e.type == 3 && e.count == 1) {
                Put16(buf, p + 8, static_cast<std::uint16_t>(e.value), le_);
                Put16(buf, p + 10, 0, le_);
            } else {
                Put32(buf, p + 8, e.value, le_);
            }
            p += 12;
        }
        Put32(buf, p, next, le_);
        return at;
    }

    void SetIfd0(std::uint32_t offset) { Put32(buf, 4, offset, le_); }
    void SetNext(std::uint32_t ifd, std::uint32_t next) {
        const std::uint32_t n = Get16At(ifd);
        Put32(buf, ifd + 2 + 12 * n, next, le_);
    }

private:
    std::uint32_t Get16At(std::uint32_t at) const {
        return le_ ? static_cast<std::uint32_t>(buf[at] | (buf[at + 1] << 8))
                   : static_cast<std::uint32_t>((buf[at] << 8) | buf[at + 1]);
    }
    bool le_;
};

RawPreviewScan Scan(const Bytes& b, const char* hint = "") {
    MemoryByteSource src(std::as_bytes(std::span<const std::uint8_t>(b)));
    return ScanRawPreviews(src, hint);
}

bool HasSize(const RawPreviewScan& s, std::uint32_t w, std::uint32_t h) {
    return std::any_of(s.candidates.begin(), s.candidates.end(),
                       [&](const RawPreviewCandidate& c) { return c.width == w && c.height == h; });
}

// ---------------------------------------------------------------- samples

Bytes MakeDng() {
    TiffWriter t(true);
    const Bytes thumb = MakeJpeg(160, 120);
    const Bytes preview = MakeJpeg(1600, 1067, 0xC2);
    const Bytes lossless = MakeJpeg(4000, 3000, 0xC3);  // raw sensor data: must be ignored
    const std::uint32_t thumbAt = t.Append(thumb);
    const std::uint32_t previewAt = t.Append(preview);
    const std::uint32_t rawAt = t.Append(lossless);
    const std::uint32_t sub1 = t.WriteIfd({{0x00FE, 4, 1, 1},
                                           {0x0103, 3, 1, 7},
                                           {0x0111, 4, 1, previewAt},
                                           {0x0117, 4, 1, static_cast<std::uint32_t>(preview.size())}});
    const std::uint32_t sub2 = t.WriteIfd({{0x00FE, 4, 1, 0},
                                           {0x0103, 3, 1, 7},
                                           {0x0111, 4, 1, rawAt},
                                           {0x0117, 4, 1, static_cast<std::uint32_t>(lossless.size())}});
    const std::uint32_t subArray = t.AppendLongs({sub1, sub2});
    const std::uint32_t ifd0 = t.WriteIfd({{0x00FE, 4, 1, 1},
                                           {0x0112, 3, 1, 6},
                                           {0x014A, 4, 2, subArray},
                                           {0x0201, 4, 1, thumbAt},
                                           {0x0202, 4, 1, static_cast<std::uint32_t>(thumb.size())},
                                           {0xC612, 1, 4, 0x00000401}});
    t.SetIfd0(ifd0);
    return t.buf;
}

Bytes MakeCr2BigEndian() {
    TiffWriter t(false);
    const Bytes big = MakeJpeg(2000, 1333);
    const Bytes thumb = MakeJpeg(160, 120);
    const std::uint32_t bigAt = t.Append(big);
    const std::uint32_t thumbAt = t.Append(thumb);
    const std::uint32_t ifd1 =
        t.WriteIfd({{0x0201, 4, 1, thumbAt}, {0x0202, 4, 1, static_cast<std::uint32_t>(thumb.size())}});
    const std::uint32_t ifd0 = t.WriteIfd({{0x0103, 3, 1, 6},
                                           {0x0111, 4, 1, bigAt},
                                           {0x0112, 3, 1, 8},
                                           {0x0117, 4, 1, static_cast<std::uint32_t>(big.size())}},
                                          ifd1);
    t.SetIfd0(ifd0);
    return t.buf;
}

Bytes MakeNef() {
    TiffWriter t(true);
    const Bytes big = MakeJpeg(4000, 2000);
    const Bytes small = MakeJpeg(640, 424);
    const std::uint32_t bigAt = t.Append(big);
    // Nikon maker note: "Nikon\0" + version + pad, nested TIFF at +10.
    Bytes mn;
    AppendStr(mn, "Nikon\0\x02\x10\0\0", 10);
    TiffWriter nested(true);
    const std::uint32_t smallRel = nested.Append(small);
    const std::uint32_t previewIfd =
        nested.WriteIfd({{0x0201, 4, 1, smallRel}, {0x0202, 4, 1, static_cast<std::uint32_t>(small.size())}});
    const std::uint32_t nikonIfd = nested.WriteIfd({{0x0011, 13, 1, previewIfd}});
    nested.SetIfd0(nikonIfd);
    mn.insert(mn.end(), nested.buf.begin(), nested.buf.end());
    const std::uint32_t mnAt = t.Append(mn);
    const std::uint32_t exif = t.WriteIfd({{0x927C, 7, static_cast<std::uint32_t>(mn.size()), mnAt}});
    const std::uint32_t sub =
        t.WriteIfd({{0x0201, 4, 1, bigAt}, {0x0202, 4, 1, static_cast<std::uint32_t>(big.size())}});
    const std::uint32_t ifd0 = t.WriteIfd({{0x0112, 3, 1, 1}, {0x014A, 4, 1, sub}, {0x8769, 4, 1, exif}});
    t.SetIfd0(ifd0);
    return t.buf;
}

Bytes MakeOrf() {
    TiffWriter t(true, 0x4F52);  // "IIRO"
    const Bytes jpeg = MakeJpeg(1280, 960);
    // Olympus maker note, offsets relative to its own start.
    Bytes mn;
    AppendStr(mn, "OLYMPUS\0II\x03\0", 12);
    // main IFD at +12 with one entry 0x2020 -> camera settings IFD at +40
    const std::uint32_t csRel = 40;
    Put16(mn, 12, 1, true);
    Put16(mn, 14, 0x2020, true);
    Put16(mn, 16, 13, true);
    Put32(mn, 18, 1, true);
    Put32(mn, 22, csRel, true);
    Put32(mn, 26, 0, true);
    mn.resize(csRel);
    const std::uint32_t jpegRel = csRel + 2 + 2 * 12 + 4;
    Put16(mn, csRel, 2, true);
    Put16(mn, csRel + 2, 0x0101, true);
    Put16(mn, csRel + 4, 4, true);
    Put32(mn, csRel + 6, 1, true);
    Put32(mn, csRel + 10, jpegRel, true);
    Put16(mn, csRel + 14, 0x0102, true);
    Put16(mn, csRel + 16, 4, true);
    Put32(mn, csRel + 18, 1, true);
    Put32(mn, csRel + 22, static_cast<std::uint32_t>(jpeg.size()), true);
    Put32(mn, csRel + 26, 0, true);
    mn.insert(mn.end(), jpeg.begin(), jpeg.end());
    const std::uint32_t mnAt = t.Append(mn);
    const std::uint32_t exif = t.WriteIfd({{0x927C, 7, static_cast<std::uint32_t>(mn.size()), mnAt}});
    const std::uint32_t ifd0 = t.WriteIfd({{0x0112, 3, 1, 3}, {0x8769, 4, 1, exif}});
    t.SetIfd0(ifd0);
    return t.buf;
}

Bytes MakeRw2() {
    TiffWriter t(true, 0x55);  // "IIU\0"
    const Bytes jpeg = MakeJpeg(1920, 1080);
    const std::uint32_t at = t.Append(jpeg);
    const std::uint32_t ifd0 = t.WriteIfd({{0x002E, 7, static_cast<std::uint32_t>(jpeg.size()), at}});
    t.SetIfd0(ifd0);
    return t.buf;
}

Bytes MakePef() {
    TiffWriter t(false);
    const Bytes jpeg = MakeJpeg(1024, 768);
    const std::uint32_t jpegAt = t.Append(jpeg);
    // Pentax maker note: "AOC\0MM" then an IFD; offsets relative to the TIFF header.
    Bytes mn;
    AppendStr(mn, "AOC\0MM", 6);
    const std::size_t ifdStart = mn.size();
    Put16(mn, ifdStart, 2, false);
    Put16(mn, ifdStart + 2, 0x0004, false);
    Put16(mn, ifdStart + 4, 4, false);
    Put32(mn, ifdStart + 6, 1, false);
    Put32(mn, ifdStart + 10, static_cast<std::uint32_t>(jpeg.size()), false);
    Put16(mn, ifdStart + 14, 0x0005, false);
    Put16(mn, ifdStart + 16, 4, false);
    Put32(mn, ifdStart + 18, 1, false);
    Put32(mn, ifdStart + 22, jpegAt, false);
    Put32(mn, ifdStart + 26, 0, false);
    const std::uint32_t mnAt = t.Append(mn);
    const std::uint32_t exif = t.WriteIfd({{0x927C, 7, static_cast<std::uint32_t>(mn.size()), mnAt}});
    const std::uint32_t ifd0 = t.WriteIfd({{0x8769, 4, 1, exif}});
    t.SetIfd0(ifd0);
    return t.buf;
}

void AppendBox(Bytes& out, const char* type, const Bytes& payload) {
    Append32BE(out, static_cast<std::uint32_t>(8 + payload.size()));
    AppendStr(out, type, 4);
    out.insert(out.end(), payload.begin(), payload.end());
}

Bytes Cr3JpegBox(std::uint16_t w, std::uint16_t h, bool prvw) {
    const Bytes jpeg = MakeJpeg(w, h);
    Bytes payload(16, 0);  // fields between the 8-byte box header and the JPEG at +24
    if (prvw) {
        Put16(payload, 4, 1, false);
        Put16(payload, 6, w, false);
        Put16(payload, 8, h, false);
        Put16(payload, 10, 1, false);
        Put32(payload, 12, static_cast<std::uint32_t>(jpeg.size()), false);  // at box +20
    } else {
        Put16(payload, 4, w, false);
        Put16(payload, 6, h, false);
        Put32(payload, 8, static_cast<std::uint32_t>(jpeg.size()), false);  // at box +16
    }
    payload.insert(payload.end(), jpeg.begin(), jpeg.end());
    Bytes box;
    AppendBox(box, prvw ? "PRVW" : "THMB", payload);
    return box;
}

Bytes MakeCr3() {
    static const std::uint8_t moovUuid[16] = {0x85, 0xc0, 0xb6, 0x87, 0x82, 0x0f, 0x11, 0xe0,
                                              0x81, 0x11, 0xf4, 0xce, 0x46, 0x2b, 0x6a, 0x48};
    static const std::uint8_t prvwUuid[16] = {0xea, 0xf4, 0x2b, 0x5e, 0x1c, 0x98, 0x4b, 0x88,
                                              0xb9, 0xfb, 0xb7, 0xdc, 0x40, 0x6e, 0x4d, 0x16};
    Bytes file;
    Bytes ftyp;
    AppendStr(ftyp, "crx ", 4);
    Append32BE(ftyp, 1);
    AppendStr(ftyp, "crx isom", 8);
    AppendBox(file, "ftyp", ftyp);

    TiffWriter cmt1(true);
    cmt1.SetIfd0(cmt1.WriteIfd({{0x0112, 3, 1, 3}}));

    Bytes canon(moovUuid, moovUuid + 16);
    AppendBox(canon, "CNCV", Bytes{'C', 'a', 'n', 'o', 'n'});
    AppendBox(canon, "CMT1", cmt1.buf);
    const Bytes thmb = Cr3JpegBox(160, 120, false);
    canon.insert(canon.end(), thmb.begin(), thmb.end());
    Bytes moov;
    AppendBox(moov, "uuid", canon);
    AppendBox(file, "moov", moov);

    Bytes preview(prvwUuid, prvwUuid + 16);
    preview.insert(preview.end(), 8, 0);
    const Bytes prvw = Cr3JpegBox(1620, 1080, true);
    preview.insert(preview.end(), prvw.begin(), prvw.end());
    AppendBox(file, "uuid", preview);
    AppendBox(file, "mdat", Bytes(64, 0x33));
    return file;
}

Bytes MakeRaf() {
    Bytes f;
    AppendStr(f, "FUJIFILMCCD-RAW 0201FF383501", 28);
    f.resize(0x100, 0);
    const Bytes jpeg = MakeJpeg(3000, 2000, 0xC0, 6);
    Put32(f, 0x54, 0x100, false);
    Put32(f, 0x58, static_cast<std::uint32_t>(jpeg.size()), false);
    f.insert(f.end(), jpeg.begin(), jpeg.end());
    f.insert(f.end(), 128, 0x44);  // "CFA" data
    return f;
}

// Invariants that must hold for ANY input.
bool Sane(const RawPreviewScan& s, std::uint64_t size) {
    for (const RawPreviewCandidate& c : s.candidates) {
        if (c.offset > size || c.length > size - c.offset || c.width == 0 || c.height == 0 || c.length < 2) {
            return false;
        }
    }
    return s.candidates.size() <= 32 && (s.status != RawPreviewStatus::Ok || !s.candidates.empty());
}

}  // namespace

// ------------------------------------------------------------------ formats

TEST_CASE("raw preview: DNG — SubIFD JPEG preview, thumbnail, lossless raw rejected, orientation") {
    const Bytes dng = MakeDng();
    const RawPreviewScan s = Scan(dng, "dng");
    REQUIRE(s.status == RawPreviewStatus::Ok);
    CHECK_EQ(s.format, std::string("DNG"));
    CHECK_EQ(s.containerOrientation, 6);
    REQUIRE(s.candidates.size() == 2u);
    CHECK_EQ(s.candidates[0].width, 1600u);
    CHECK_EQ(s.candidates[0].height, 1067u);
    CHECK(s.candidates[0].progressive);
    CHECK_EQ(s.candidates[1].width, 160u);
    CHECK(!HasSize(s, 4000, 3000));

    // Box selection in display orientation (6 swaps axes).
    CHECK_EQ(SelectRawPreview(s, 800, 600)->width, 1600u);
    CHECK_EQ(SelectRawPreview(s, 100, 150)->width, 160u);   // 120x160 upright covers it
    CHECK_EQ(SelectRawPreview(s, 150, 100)->width, 1600u);  // 120x160 does not
    CHECK_EQ(SelectRawPreview(s, 0, 0)->width, 1600u);
    CHECK_EQ(SelectRawPreview(s, 5000, 5000)->width, 1600u);  // none covers: largest

    MemoryByteSource src(std::as_bytes(std::span<const std::uint8_t>(dng)));
    const RawPreview p = ExtractRawPreview(src, "dng", 800, 600);
    REQUIRE(p.status == RawPreviewStatus::Ok);
    CHECK_EQ(p.orientation, 6);
    CHECK_EQ(p.width, 1600u);
    CHECK_EQ(p.largestWidth, 1600u);
    CHECK_EQ(p.candidateCount, 2u);
    const Bytes expected = MakeJpeg(1600, 1067, 0xC2);
    REQUIRE(p.jpeg.size() == expected.size());
    CHECK(std::memcmp(p.jpeg.data(), expected.data(), expected.size()) == 0);
}

TEST_CASE("raw preview: CR2 (big-endian) — strip JPEG + IFD1 thumbnail") {
    const RawPreviewScan s = Scan(MakeCr2BigEndian(), "CR2");
    REQUIRE(s.status == RawPreviewStatus::Ok);
    CHECK_EQ(s.format, std::string("CR2"));
    CHECK_EQ(s.containerOrientation, 8);
    CHECK(HasSize(s, 2000, 1333));
    CHECK(HasSize(s, 160, 120));
    CHECK_EQ(s.candidates.front().width, 2000u);
}

TEST_CASE("raw preview: NEF — SubIFD JpgFromRaw + Nikon maker note preview IFD") {
    const RawPreviewScan s = Scan(MakeNef(), "nef");
    REQUIRE(s.status == RawPreviewStatus::Ok);
    CHECK_EQ(s.format, std::string("NEF"));
    CHECK_EQ(s.containerOrientation, 1);
    CHECK(HasSize(s, 4000, 2000));
    CHECK(HasSize(s, 640, 424));
}

TEST_CASE("raw preview: ORF — Olympus maker note PreviewImageStart / Length") {
    const RawPreviewScan s = Scan(MakeOrf());
    REQUIRE(s.status == RawPreviewStatus::Ok);
    CHECK_EQ(s.format, std::string("ORF"));
    CHECK_EQ(s.containerOrientation, 3);
    CHECK(HasSize(s, 1280, 960));
}

TEST_CASE("raw preview: RW2 JpgFromRaw and PEF Pentax maker note") {
    const RawPreviewScan rw2 = Scan(MakeRw2());
    REQUIRE(rw2.status == RawPreviewStatus::Ok);
    CHECK_EQ(rw2.format, std::string("RW2"));
    CHECK(HasSize(rw2, 1920, 1080));

    const RawPreviewScan pef = Scan(MakePef(), "pef");
    REQUIRE(pef.status == RawPreviewStatus::Ok);
    CHECK_EQ(pef.format, std::string("PEF"));
    CHECK(HasSize(pef, 1024, 768));
}

TEST_CASE("raw preview: CR3 — PRVW + THMB boxes, CMT1 orientation") {
    const Bytes cr3 = MakeCr3();
    const RawPreviewScan s = Scan(cr3, "cr3");
    REQUIRE(s.status == RawPreviewStatus::Ok);
    CHECK_EQ(s.format, std::string("CR3"));
    CHECK_EQ(s.containerOrientation, 3);
    REQUIRE(s.candidates.size() == 2u);
    CHECK_EQ(s.candidates[0].width, 1620u);
    CHECK_EQ(s.candidates[0].height, 1080u);
    CHECK_EQ(s.candidates[1].width, 160u);
}

TEST_CASE("raw preview: RAF — header offsets, orientation from the embedded JPEG's EXIF") {
    const RawPreviewScan s = Scan(MakeRaf(), "raf");
    REQUIRE(s.status == RawPreviewStatus::Ok);
    CHECK_EQ(s.format, std::string("RAF"));
    CHECK_EQ(s.containerOrientation, 0);
    REQUIRE(s.candidates.size() == 1u);
    CHECK_EQ(s.candidates[0].jpegOrientation, 6);
    CHECK_EQ(s.EffectiveOrientation(s.candidates[0]), 6);
    CHECK_EQ(s.candidates[0].offset, 0x100u);
}

TEST_CASE("raw preview: X3F / Quattro JPEG formats, rotation and bounded sections") {
    for (const auto version : {0x00030000u, 0x00040000u}) {
        Bytes file(64);
        std::memcpy(file.data(), "FOVb", 4);
        Put32(file, 4, version, true);
        Put32(file, version == 0x00030000u ? 36 : 48, 90, true);
        struct Section {
            std::uint32_t offset;
            std::uint32_t length;
        };
        const auto appendImage = [&file](std::uint32_t type, std::uint32_t format, std::uint16_t w, std::uint16_t h) {
            const auto offset = static_cast<std::uint32_t>(file.size());
            file.resize(file.size() + 28);
            std::memcpy(file.data() + offset, "SECi", 4);
            Put32(file, offset + 8, type, true);
            Put32(file, offset + 12, format, true);
            const Bytes jpeg = MakeJpeg(w, h, 0xC0, 8);
            file.insert(file.end(), jpeg.begin(), jpeg.end());
            return Section{offset, static_cast<std::uint32_t>(file.size()) - offset};
        };
        const std::array sections{
            appendImage(2, 18, 900, 600),
            appendImage(2, 25, 450, 300),
            appendImage(1, 35, 2000, 1000),
        };
        const auto directory = static_cast<std::uint32_t>(file.size());
        AppendStr(file, "SECd", 4);
        Put32(file, directory + 4, version, true);
        Put32(file, directory + 8, static_cast<std::uint32_t>(sections.size()), true);
        for (const auto& section : sections) {
            const std::size_t entry = file.size();
            Put32(file, entry, section.offset, true);
            Put32(file, entry + 4, section.length, true);
            AppendStr(file, "IMAG", 4);
        }
        Put32(file, file.size(), directory, true);

        const RawPreviewScan scan = Scan(file);
        REQUIRE(scan.status == RawPreviewStatus::Ok);
        CHECK_EQ(scan.format, std::string("X3F"));
        REQUIRE(scan.candidates.size() == 2);
        CHECK_EQ(scan.EffectiveOrientation(scan.candidates.front()), 6);
        CHECK_EQ(scan.candidates.front().width, 900u);
        CHECK_EQ(SelectRawPreview(scan, 290, 440)->width, 450u);
        CHECK_EQ(SelectRawPreview(scan, 300, 450)->width, 450u);
        CHECK_EQ(SelectRawPreview(scan, 490, 700)->width, 900u);

        const auto canvas = version == 0x00030000u ? 28u : 40u;
        MemoryByteSource source(std::as_bytes(std::span<const std::uint8_t>(file)));
        CHECK(!ExtractRawPreview(source, "x3f").cameraFull);
        Put32(file, canvas, 5424, true);
        Put32(file, canvas + 4, 3616, true);
        CHECK(!ExtractRawPreview(source, "x3f").cameraFull);
        Put32(file, canvas, 900, true);
        Put32(file, canvas + 4, 600, true);
        CHECK(ExtractRawPreview(source, "x3f").cameraFull);
        CHECK(!ExtractRawPreview(source, "x3f", 290, 440).cameraFull);
        Bytes bad = file;
        Put32(bad, directory + 12 + 4, 0xFFFFFFFFu, true);
        CHECK_EQ(Scan(bad).candidates.size(), 1u);
        Put32(bad, directory + 8, 0xFFFFFFFFu, true);
        CHECK(Scan(bad).status == RawPreviewStatus::Corrupt);
        Put32(file, file.size() - 4, 0xFFFFFFF0u, true);
        CHECK(Scan(file).status == RawPreviewStatus::Corrupt);
    }
}

TEST_CASE("raw preview: non-RAW inputs are rejected cleanly") {
    CHECK(Scan(Bytes{}).status == RawPreviewStatus::NotRaw);
    CHECK(Scan(Bytes{'I', 'I', 42}).status == RawPreviewStatus::NotRaw);
    Bytes png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.resize(64, 0);
    CHECK(Scan(png).status == RawPreviewStatus::NotRaw);
    Bytes heic;
    AppendBox(heic, "ftyp", Bytes{'h', 'e', 'i', 'c', 0, 0, 0, 0});
    heic.resize(64, 0);
    CHECK(Scan(heic).status == RawPreviewStatus::NotRaw);
    // Valid TIFF without any JPEG: recognised, but no preview.
    TiffWriter t(true);
    t.SetIfd0(t.WriteIfd({{0x0100, 3, 1, 100}}));
    CHECK(Scan(t.buf).status == RawPreviewStatus::NoPreview);
    // Broken IFD0 offset: corrupt.
    TiffWriter broken(true);
    broken.buf.resize(64, 0);
    broken.SetIfd0(0x7FFFFFF0u);
    CHECK(Scan(broken.buf).status == RawPreviewStatus::Corrupt);
}

// ------------------------------------------------------------------ defence

TEST_CASE("raw preview: truncation at every length never reads out of bounds") {
    const std::vector<Bytes> samples = {MakeDng(), MakeCr2BigEndian(), MakeNef(), MakeOrf(),
                                        MakeRw2(), MakePef(),          MakeCr3(), MakeRaf()};
    bool ok = true;
    int scans = 0;
    for (const Bytes& full : samples) {
        for (std::size_t n = 0; n <= full.size(); n += (n < 600 ? 1 : 13)) {
            const Bytes prefix(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(n));
            ok = ok && Sane(Scan(prefix), prefix.size());
            ++scans;
        }
    }
    CHECK(ok);
    CHECK(scans > 3000);
}

TEST_CASE("raw preview: IFD loops, absurd counts and overflowing offsets") {
    // IFD0 -> next IFD = itself; SubIFD -> IFD0.
    TiffWriter loop(true);
    const Bytes jpeg = MakeJpeg(300, 200);
    const std::uint32_t at = loop.Append(jpeg);
    const std::uint32_t ifd0 = loop.WriteIfd({{0x0201, 4, 1, at},
                                              {0x0202, 4, 1, static_cast<std::uint32_t>(jpeg.size())},
                                              {0x014A, 4, 1, 0}});
    loop.SetIfd0(ifd0);
    loop.SetNext(ifd0, ifd0);
    Put32(loop.buf, ifd0 + 2 + 8, ifd0, true);  // entry 0 (SubIFDs, sorted first) -> IFD0
    const RawPreviewScan s = Scan(loop.buf);
    CHECK(s.status == RawPreviewStatus::Ok);
    CHECK_EQ(s.candidates.size(), 1u);

    // Entry count 0xFFFF and offsets / lengths that overflow 32 and 64 bits.
    TiffWriter evil(true);
    const std::uint32_t evilIfd = evil.WriteIfd({{0x0201, 4, 1, 0xFFFFFFF0u},
                                                 {0x0202, 4, 1, 0x100},
                                                 {0x0103, 3, 1, 7},
                                                 {0x0111, 4, 1, 8},
                                                 {0x0117, 4, 1, 0xFFFFFFFFu},
                                                 {0x014A, 4, 0x40000000u, 0xFFFFFFFFu},
                                                 {0x8769, 4, 1, 0xFFFFFFFEu},
                                                 {0x002E, 7, 0xFFFFFFFFu, 4}});
    evil.SetIfd0(evilIfd);
    const RawPreviewScan e = Scan(evil.buf);
    CHECK(e.status == RawPreviewStatus::NoPreview);
    CHECK(e.candidates.empty());
    Bytes huge = evil.buf;
    Put16(huge, evilIfd, 0xFFFF, true);
    CHECK(Scan(huge).status == RawPreviewStatus::Corrupt);

    // JPEG whose SOF lies beyond the declared length is not a candidate.
    TiffWriter shortJpeg(true);
    const Bytes j = MakeJpeg(800, 600, 0xC0, 0, 400, 200);  // SOF after a 200-byte APP0
    const std::uint32_t jAt = shortJpeg.Append(j);
    shortJpeg.SetIfd0(shortJpeg.WriteIfd({{0x0201, 4, 1, jAt}, {0x0202, 4, 1, 70}}));
    CHECK(Scan(shortJpeg.buf).status == RawPreviewStatus::NoPreview);
}

TEST_CASE("raw preview: broken CR3 boxes and RAF offsets") {
    Bytes cr3 = MakeCr3();
    // ftyp box size -> 0xFFFFFFFF (larger than the file): walk stops, no crash.
    Bytes a = cr3;
    Put32(a, 0, 0xFFFFFFFFu, false);
    CHECK(Sane(Scan(a), a.size()));
    // 64-bit largesize overflow.
    Bytes b = cr3;
    Put32(b, 24, 1, false);  // moov box: size == 1 -> largesize follows
    Put32(b, 32, 0xFFFFFFFFu, false);
    Put32(b, 36, 0xFFFFFFFFu, false);
    CHECK(Sane(Scan(b), b.size()));
    // Box smaller than its header.
    Bytes c = cr3;
    Put32(c, 24, 4, false);
    CHECK(Sane(Scan(c), c.size()));

    Bytes raf = MakeRaf();
    Put32(raf, 0x54, 0xFFFFFF00u, false);
    CHECK(Scan(raf).status == RawPreviewStatus::NoPreview);
    Bytes raf2 = MakeRaf();
    Put32(raf2, 0x58, 0xFFFFFFFFu, false);
    CHECK(Scan(raf2).status == RawPreviewStatus::NoPreview);
}

TEST_CASE("raw preview: seeded mutation fuzz keeps every invariant") {
    const std::vector<Bytes> samples = {MakeDng(), MakeCr2BigEndian(), MakeNef(), MakeOrf(),
                                        MakeRw2(), MakePef(),          MakeCr3(), MakeRaf()};
    std::mt19937 rng(20261205u);
    bool ok = true;
    for (int iter = 0; iter < 4000; ++iter) {
        Bytes b = samples[static_cast<std::size_t>(iter) % samples.size()];
        const int flips = 1 + static_cast<int>(rng() % 8);
        for (int k = 0; k < flips; ++k) {
            const std::size_t pos = rng() % b.size();
            switch (rng() % 3) {
                case 0: b[pos] = static_cast<std::uint8_t>(rng()); break;
                case 1: b[pos] = 0xFF; break;
                default: b[pos] = 0x00; break;
            }
        }
        if (rng() % 4 == 0) {
            b.resize(rng() % (b.size() + 1));
        }
        const RawPreviewScan s = Scan(b, "nef");
        ok = ok && Sane(s, b.size());
        if (s.status == RawPreviewStatus::Ok) {
            MemoryByteSource src(std::as_bytes(std::span<const std::uint8_t>(b)));
            const RawPreview p = ExtractRawPreview(src, "nef", 640, 480);
            ok = ok && p.status == RawPreviewStatus::Ok && p.jpeg.size() >= 2 &&
                 p.jpeg[0] == std::byte{0xFF} && p.jpeg[1] == std::byte{0xD8} && p.orientation >= 1 &&
                 p.orientation <= 8;
        }
    }
    CHECK(ok);
}

// ------------------------------------------------------------------ files

TEST_CASE("raw preview: file extraction (UTF-8 path) and missing files") {
    yaiv::test::ScopedTempDir dir("raw");
    const std::string path = dir.Utf8() + "/样张_0001.CR3";
    {
        const Bytes cr3 = MakeCr3();
        std::ofstream out(PathFromUtf8(path), std::ios::binary);
        out.write(reinterpret_cast<const char*>(cr3.data()), static_cast<std::streamsize>(cr3.size()));
    }
    const RawPreview p = ExtractRawPreviewFile(path, 1920, 1080);
    REQUIRE(p.status == RawPreviewStatus::Ok);
    CHECK_EQ(p.format, std::string("CR3"));
    CHECK_EQ(p.width, 1620u);
    CHECK_EQ(p.orientation, 3);
    CHECK(p.jpeg.size() > 300u);

    CHECK(ExtractRawPreviewFile(dir.Utf8() + "/missing.nef").status == RawPreviewStatus::NotFound);
    const std::string text = dir.Touch("notes.nef");
    CHECK(ExtractRawPreviewFile(text).status == RawPreviewStatus::NotRaw);
}

YAIV_TEST_MAIN()
