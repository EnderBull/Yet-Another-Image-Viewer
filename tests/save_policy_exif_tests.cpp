// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q6): overwritable vs. export-only formats, EXIF extraction
// with Orientation -> 1 (both byte orders), TIFF / RAW EXIF re-serialisation
// and the zero-dependency BMP writer.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/bmp_encoder.h"
#include "yaiv/core/exif_preserve.h"
#include "yaiv/core/image_metadata.h"
#include "yaiv/core/jpeg_metadata.h"
#include "yaiv/core/save_policy.h"

using namespace yaiv::core;

namespace {

using Bytes = std::vector<std::uint8_t>;

class TiffBuilder {
public:
    explicit TiffBuilder(bool little) : little_(little) {}
    void U16(Bytes& b, std::uint32_t v) const {
        if (little_) {
            b.push_back(static_cast<std::uint8_t>(v & 0xFF));
            b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        } else {
            b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
            b.push_back(static_cast<std::uint8_t>(v & 0xFF));
        }
    }
    void U32(Bytes& b, std::uint32_t v) const {
        if (little_) {
            U16(b, v & 0xFFFF);
            U16(b, v >> 16);
        } else {
            U16(b, v >> 16);
            U16(b, v & 0xFFFF);
        }
    }
    void Entry(Bytes& b, std::uint16_t tag, std::uint16_t type, std::uint32_t count, std::uint32_t value) const {
        U16(b, tag);
        U16(b, type);
        U32(b, count);
        if (type == 3 && count == 1) {
            U16(b, value);
            U16(b, 0);
        } else {
            U32(b, value);
        }
    }
    // EXIF block: IFD0 {Orientation, ExifIFD}, Exif IFD {PixelX, PixelY (SHORT)}, IFD1 stub.
    Bytes Exif(std::uint16_t orientation) const {
        Bytes b;
        b.push_back(little_ ? 'I' : 'M');
        b.push_back(little_ ? 'I' : 'M');
        U16(b, 42);
        U32(b, 8);
        // IFD0 at 8: 2 entries -> 2 + 24 + 4 = 30 bytes -> Exif IFD at 38.
        U16(b, 2);
        Entry(b, 0x0112, 3, 1, orientation);
        Entry(b, 0x8769, 4, 1, 38);
        U32(b, 68);  // IFD1
        // Exif IFD at 38: 2 entries -> 30 bytes -> IFD1 at 68.
        U16(b, 2);
        Entry(b, 0xA002, 3, 1, 4000);
        Entry(b, 0xA003, 3, 1, 3000);
        U32(b, 0);
        // IFD1 at 68: one entry.
        U16(b, 1);
        Entry(b, 0x0103, 3, 1, 6);
        U32(b, 0);
        return b;
    }

private:
    bool little_;
};

std::uint32_t ReadU32(const Bytes& b, std::size_t off, bool little) {
    if (little) {
        return b[off] | (b[off + 1] << 8) | (b[off + 2] << 16) | (static_cast<std::uint32_t>(b[off + 3]) << 24);
    }
    return (static_cast<std::uint32_t>(b[off]) << 24) | (b[off + 1] << 16) | (b[off + 2] << 8) | b[off + 3];
}

Bytes Jpeg(const Bytes& app1Exif) {
    Bytes j = {0xFF, 0xD8, 0xFF, 0xE0, 0, 7, 'J', 'F', 'I', 'F', 0};
    if (!app1Exif.empty()) {
        const std::size_t len = app1Exif.size() + 8;
        j.insert(j.end(), {0xFF, 0xE1, static_cast<std::uint8_t>(len >> 8), static_cast<std::uint8_t>(len & 0xFF),
                           'E', 'x', 'i', 'f', 0, 0});
        j.insert(j.end(), app1Exif.begin(), app1Exif.end());
    }
    j.insert(j.end(), {0xFF, 0xDA, 0, 2, 0x12, 0x34, 0xFF, 0xD9});
    return j;
}

void Be32(Bytes& b, std::uint32_t v) {
    for (int i = 3; i >= 0; --i) {
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

Bytes Png(const Bytes& exif) {
    Bytes p = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    Be32(p, 13);
    p.insert(p.end(), {'I', 'H', 'D', 'R', 0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0, 0, 0, 0, 0});
    Be32(p, static_cast<std::uint32_t>(exif.size()));
    p.insert(p.end(), {'e', 'X', 'I', 'f'});
    p.insert(p.end(), exif.begin(), exif.end());
    p.insert(p.end(), {0, 0, 0, 0});
    Be32(p, 0);
    p.insert(p.end(), {'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82});
    return p;
}

Bytes Webp(const Bytes& exif, bool prefix) {
    Bytes payload;
    if (prefix) {
        payload = {'E', 'x', 'i', 'f', 0, 0};
    }
    payload.insert(payload.end(), exif.begin(), exif.end());
    Bytes w = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P', '8', 'X', 10, 0, 0, 0};
    w.insert(w.end(), {0x08, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    w.insert(w.end(), {'E', 'X', 'I', 'F'});
    const auto n = static_cast<std::uint32_t>(payload.size());
    w.insert(w.end(), {static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n >> 16),
                       static_cast<std::uint8_t>(n >> 24)});
    w.insert(w.end(), payload.begin(), payload.end());
    if ((n & 1) != 0) {
        w.push_back(0);
    }
    return w;
}

}  // namespace

TEST_CASE("Save policy: plain raster formats may be overwritten, professional sources are export-only") {
    for (const char* e : {"jpg", "JPEG", ".png", "webp", "bmp", "tif", "TIFF", "jfif"}) {
        CHECK(IsOverwritableExtension(e));
        CHECK(!IsProtectedSourceExtension(e));
    }
    for (const char* e : {"arw", "cr2", "CR3", "nef", "nrw", "fff", "gpr", "crw", "srf", "sr2", "mrw", "dcr",
                          "kdc", "erf", "tga", "targa", "dds", "pbm", "pgm", "ppm", "pnm", "pcx", "cur",
                          "qoi", "fit.gz", "fts.gz", "fits.gz", "svgz", "dng", "raf", "orf", "rw2", "pef", "srw", "x3f", "psd",
                          "ai", ".PDF", "eps", "emf", "wmf", "psb", "fits", "fit", "fts", "svg", "ico", "gif", "heic", "heif", "avif", "jxl", "jxr"}) {
        CHECK(!IsOverwritableExtension(e));
        CHECK(IsProtectedSourceExtension(e));
    }
    CHECK(IsRawExtension("nef"));
    CHECK(!IsRawExtension("psd"));
    CHECK(ClassifySourcePath("D:/照片/假期 2024/IMG_0001.JPG") == SourceSavePolicy::Overwritable);
    CHECK(ClassifySourcePath("D:\\照片\\IMG_0001.CR3") == SourceSavePolicy::ExportOnly);
    CHECK(ClassifySourcePath("/tmp/no-extension") == SourceSavePolicy::ExportOnly);  // unknown: safe default
    CHECK(ClassifySourcePath("/tmp/a.unknownfmt") == SourceSavePolicy::ExportOnly);
    CHECK(IsOverwritablePath("x.tiff"));
    CHECK(!IsOverwritablePath("x.psb"));

    CHECK(OverwriteFormatForPath("a.JPEG") == ExportFormat::Jpeg);
    CHECK(OverwriteFormatForPath("a.tif") == ExportFormat::Tiff);
    CHECK(!OverwriteFormatForPath("a.dng").has_value());
    CHECK(ExportFormatForPath("out.jxl") == ExportFormat::Jxl);
    CHECK(!ExportFormatForPath("out.txt").has_value());
    CHECK(ExportFormatExtension(ExportFormat::Webp) == "webp");
    CHECK(ExportFormatSupportsHdr(ExportFormat::Jpeg));
    CHECK(ExportFormatSupportsHdr(ExportFormat::Png));
    CHECK(!ExportFormatSupportsHdr(ExportFormat::Bmp));
    CHECK(!ExportFormatSupportsAlpha(ExportFormat::Jpeg, false));
    CHECK(ExportFormatSupportsAlpha(ExportFormat::Png, true));
    CHECK(!ExportFormatSupportsAlpha(ExportFormat::Webp, true));
    CHECK(ExportFormatIsLossy(ExportFormat::Webp));
    CHECK(!ExportFormatIsLossy(ExportFormat::Png));
    CHECK(IsValidExportFormat(6));
    CHECK(!IsValidExportFormat(7));
    CHECK(!IsValidExportFormat(-1));
    CHECK_EQ(SuggestEditedFileName("IMG_0001.CR3", ExportFormat::Jpeg), std::string("IMG_0001_edited.jpg"));
    CHECK_EQ(SuggestEditedFileName("D:\\相册\\照片.final.png", ExportFormat::Png), std::string("照片.final_edited.png"));
    CHECK_EQ(SuggestEditedFileName("", ExportFormat::Bmp), std::string("image_edited.bmp"));
}

TEST_CASE("PathsReferToSameFile: same file through different spellings, different files") {
    yaiv::test::ScopedTempDir dir("p5-same");
    const std::string a = dir.Touch("原图.jpg");
    const std::string b = dir.Touch("other.jpg");
    CHECK(PathsReferToSameFile(a, a));
    CHECK(PathsReferToSameFile(a, dir.Utf8() + "/./原图.jpg"));
    CHECK(!PathsReferToSameFile(a, b));
    CHECK(!PathsReferToSameFile(a, dir.Utf8() + "/missing.jpg"));
    CHECK(!PathsReferToSameFile("", a));
}

TEST_CASE("EXIF: raw block extraction from JPEG / PNG / WebP, Orientation -> 1 in both byte orders") {
    for (bool little : {true, false}) {
        const TiffBuilder tb(little);
        const Bytes exif = tb.Exif(6);
        const Bytes jpeg = Jpeg(exif);
        CHECK(ExtractExifTiff(jpeg.data(), jpeg.size()) == exif);  // byte for byte
        const Bytes png = Png(exif);
        CHECK(ExtractExifTiff(png.data(), png.size()) == exif);
        const Bytes webp = Webp(exif, false);
        CHECK(ExtractExifTiff(webp.data(), webp.size()) == exif);
        const Bytes webpPrefixed = Webp(exif, true);
        CHECK(ExtractExifTiff(webpPrefixed.data(), webpPrefixed.size()) == exif);

        Bytes t = exif;
        CHECK(IsValidExifTiff(t));
        CHECK_EQ(ReadExifOrientation(t), 6);
        CHECK_EQ(ParseTiffOrientation(t.data(), t.size()), 6);
        CHECK(NormalizeExifOrientation(t));
        CHECK_EQ(ReadExifOrientation(t), 1);
        CHECK_EQ(ParseTiffOrientation(t.data(), t.size()), 1);  // the decoder side agrees
        CHECK_EQ(t.size(), exif.size());                         // rewritten in place

        CHECK(UpdateExifPixelDimensions(t, 70000, 1234));
        // Exif IFD at 38: first entry PixelX now LONG = 70000.
        CHECK_EQ(ReadU32(t, 38 + 2 + 8, little), 70000u);
        CHECK_EQ(ReadU32(t, 38 + 2 + 12 + 8, little), 1234u);
        CHECK(DropExifThumbnail(t));
        CHECK_EQ(ReadU32(t, 8 + 2 + 24, little), 0u);

        const Bytes prepared = PrepareExifForExport(jpeg.data(), jpeg.size(), 640, 480);
        REQUIRE(!prepared.empty());
        CHECK_EQ(ReadExifOrientation(prepared), 1);
        CHECK_EQ(ReadU32(prepared, 38 + 2 + 8, little), 640u);
    }
    // No EXIF / garbage / truncated input never crashes.
    const Bytes plain = Jpeg({});
    CHECK(ExtractExifTiff(plain.data(), plain.size()).empty());
    const Bytes junk(64, 0xAB);
    CHECK(ExtractExifTiff(junk.data(), junk.size()).empty());
    Bytes truncated = Jpeg(TiffBuilder(true).Exif(3));
    truncated.resize(30);
    CHECK(ExtractExifTiff(truncated.data(), truncated.size()).empty());
    CHECK(ExtractExifTiff(nullptr, 0).empty());
    Bytes bad = {'I', 'I', 42, 0, 0xFF, 0xFF, 0, 0};
    CHECK(!NormalizeExifOrientation(bad));
    CHECK(PrepareExifForExport(plain.data(), plain.size(), 1, 1).empty());
    const Bytes big = Jpeg(TiffBuilder(true).Exif(1));
    CHECK(PrepareExifForExport(big.data(), big.size(), 1, 1, 16).empty());  // over the size limit
    // A block without an Orientation tag is valid and stays unchanged.
    Bytes noOrientation = {'I', 'I', 42, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const Bytes before = noOrientation;
    CHECK(NormalizeExifOrientation(noOrientation));
    CHECK(noOrientation == before);
}

TEST_CASE("EXIF: exports remove the thumbnail bytes, including already unlinked previews") {
    const Bytes thumbnail = Jpeg({});
    for (bool little : {true, false}) {
        const TiffBuilder tb(little);
        Bytes exif = tb.Exif(6);
        exif.resize(68);  // replace the IFD1 stub with a JPEG thumbnail
        tb.U16(exif, 3);
        tb.Entry(exif, 0x0103, 3, 1, 6);
        tb.Entry(exif, 0x0201, 4, 1, 110);
        tb.Entry(exif, 0x0202, 4, 1, static_cast<std::uint32_t>(thumbnail.size()));
        tb.U32(exif, 0);
        exif.insert(exif.end(), thumbnail.begin(), thumbnail.end());
        for (bool linked : {true, false}) {
            if (!linked) std::fill_n(exif.begin() + 34, 4, std::uint8_t{0});
            for (const Bytes& input : {Jpeg(exif), Png(exif), Webp(exif, true)}) {
                const Bytes out = PrepareExifForExport(input.data(), input.size(), 400, 600);
                REQUIRE(out.size() == 68);
                CHECK(std::search(out.begin(), out.end(), thumbnail.begin(), thumbnail.end()) == out.end());
                CHECK_EQ(ReadU32(out, 34, little), 0u);
                CHECK_EQ(ReadExifOrientation(out), 1);
                CHECK_EQ(ReadU32(out, 48, little), 400u);
                CHECK_EQ(ReadU32(out, 60, little), 600u);
            }
        }
    }
}

TEST_CASE("EXIF: TIFF / RAW sources are re-serialised (descriptive tags + Exif + GPS only)") {
    for (bool little : {true, false}) {
        const TiffBuilder tb(little);
        Bytes f;
        f.push_back(little ? 'I' : 'M');
        f.push_back(little ? 'I' : 'M');
        tb.U16(f, 42);
        tb.U32(f, 8);
        // IFD0 at 8 with 6 entries: 2 + 72 + 4 = 78 -> data area at 86.
        tb.U16(f, 6);
        tb.Entry(f, 0x0100, 4, 1, 6000);   // ImageWidth (image structure: dropped)
        tb.Entry(f, 0x010F, 2, 6, 86);     // Make "Canon\0"
        tb.Entry(f, 0x0111, 4, 1, 4096);   // StripOffsets (dropped)
        tb.Entry(f, 0x0112, 3, 1, 8);      // Orientation
        tb.Entry(f, 0x8769, 4, 1, 92);     // Exif IFD
        tb.Entry(f, 0x8825, 4, 1, 138);    // GPS IFD
        tb.U32(f, 0);
        f.insert(f.end(), {'C', 'a', 'n', 'o', 'n', 0});  // 86..91
        // Exif IFD at 92: 3 entries: 2 + 36 + 4 = 42 -> data at 134.
        tb.U16(f, 3);
        tb.Entry(f, 0x829A, 5, 1, 134);    // ExposureTime RATIONAL (8 bytes at 134 -> overlaps GPS? no: 134..141)
        tb.Entry(f, 0x927C, 7, 4, 0x01020304);  // MakerNote (dropped)
        tb.Entry(f, 0xA002, 4, 1, 6000);
        tb.U32(f, 0);
        // 134: rational 1/250 -> but GPS IFD must start after it: put GPS at 142 instead.
        tb.U32(f, 1);
        tb.U32(f, 250);
        // patch the GPS pointer to 142
        const std::size_t gpsEntry = 8 + 2 + 5 * 12 + 8;
        Bytes gpsPtr;
        tb.U32(gpsPtr, 142);
        std::copy(gpsPtr.begin(), gpsPtr.end(), f.begin() + static_cast<std::ptrdiff_t>(gpsEntry));
        // GPS IFD at 142: GPSVersionID BYTE[4].
        tb.U16(f, 1);
        tb.U16(f, 0x0000);
        tb.U16(f, 1);
        tb.U32(f, 4);
        f.insert(f.end(), {2, 3, 0, 0});
        tb.U32(f, 0);
        f.resize(5000, 0);  // pretend pixel data follows

        Bytes exif = ExtractExifTiff(f.data(), f.size());
        REQUIRE(!exif.empty());
        CHECK(IsValidExifTiff(exif));
        CHECK(exif.size() < 300);
        CHECK_EQ(ReadExifOrientation(exif), 8);
        const std::string text(exif.begin(), exif.end());
        CHECK(text.find("Canon") != std::string::npos);
        // Walk IFD0: Make, Orientation, ExifIFD, GPS — sorted, no ImageWidth / StripOffsets.
        const std::size_t ifd0 = ReadU32(exif, 4, little);
        const auto u16 = [&](std::size_t o) {
            return little ? static_cast<std::uint16_t>(exif[o] | (exif[o + 1] << 8))
                          : static_cast<std::uint16_t>((exif[o] << 8) | exif[o + 1]);
        };
        REQUIRE(u16(ifd0) == 4);
        CHECK_EQ(u16(ifd0 + 2), 0x010F);
        CHECK_EQ(u16(ifd0 + 2 + 12), 0x0112);
        CHECK_EQ(u16(ifd0 + 2 + 24), 0x8769);
        CHECK_EQ(u16(ifd0 + 2 + 36), 0x8825);
        const std::size_t exifIfd = ReadU32(exif, ifd0 + 2 + 24 + 8, little);
        REQUIRE(u16(exifIfd) == 2);  // MakerNote dropped
        CHECK_EQ(u16(exifIfd + 2), 0x829A);
        const std::size_t rational = ReadU32(exif, exifIfd + 2 + 8, little);
        CHECK_EQ(ReadU32(exif, rational, little), 1u);
        CHECK_EQ(ReadU32(exif, rational + 4, little), 250u);
        const std::size_t gps = ReadU32(exif, ifd0 + 2 + 36 + 8, little);
        CHECK_EQ(u16(gps), 1);
        CHECK_EQ(exif[gps + 2 + 8], 2);
        CHECK(NormalizeExifOrientation(exif));
        CHECK_EQ(ReadExifOrientation(exif), 1);
        CHECK(UpdateExifPixelDimensions(exif, 800, 600));
        CHECK_EQ(ReadU32(exif, exifIfd + 2 + 12 + 8, little), 800u);
    }
}

TEST_CASE("BMP writer: 24-bit bottom-up BGR with row padding, 32-bit BITMAPV4 with alpha") {
    // 3 x 2 RGB: row 0 red green blue, row 1 white black grey.
    const Bytes rgb = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255, 0, 0, 0, 128, 128, 128};
    const Bytes bmp = EncodeBmp(rgb.data(), 3, 2, 9, 3, false);
    REQUIRE(bmp.size() == 14 + 40 + 12 * 2);
    CHECK(bmp[0] == 'B' && bmp[1] == 'M');
    CHECK_EQ(ReadU32(bmp, 2, true), static_cast<std::uint32_t>(bmp.size()));
    CHECK_EQ(ReadU32(bmp, 10, true), 54u);
    CHECK_EQ(ReadU32(bmp, 14, true), 40u);
    CHECK_EQ(ReadU32(bmp, 18, true), 3u);
    CHECK_EQ(ReadU32(bmp, 22, true), 2u);  // positive height: bottom-up
    CHECK_EQ(bmp[28], 24);
    CHECK_EQ(ReadU32(bmp, 30, true), 0u);  // BI_RGB
    // First stored row = last picture row (white, black, grey) in BGR + 3 pad bytes.
    const Bytes row0(bmp.begin() + 54, bmp.begin() + 66);
    CHECK(row0 == Bytes({255, 255, 255, 0, 0, 0, 128, 128, 128, 0, 0, 0}));
    const Bytes row1(bmp.begin() + 66, bmp.begin() + 78);
    CHECK(row1 == Bytes({0, 0, 255, 0, 255, 0, 255, 0, 0, 0, 0, 0}));

    const Bytes rgba = {10, 20, 30, 40, 50, 60, 70, 80};
    const Bytes bmp32 = EncodeBmp(rgba.data(), 2, 1, 8, 4, true);
    REQUIRE(bmp32.size() == 14 + 108 + 8);
    CHECK_EQ(ReadU32(bmp32, 14, true), 108u);
    CHECK_EQ(bmp32[28], 32);
    CHECK_EQ(ReadU32(bmp32, 30, true), 3u);  // BI_BITFIELDS
    CHECK_EQ(ReadU32(bmp32, 54, true), 0x00FF0000u);
    CHECK_EQ(ReadU32(bmp32, 66, true), 0xFF000000u);
    CHECK(Bytes(bmp32.begin() + 122, bmp32.end()) == Bytes({30, 20, 10, 40, 70, 60, 50, 80}));
    // RGBA without alpha request -> 24-bit.
    CHECK_EQ(EncodeBmp(rgba.data(), 2, 1, 8, 4, false).size(), std::size_t{14 + 40 + 8});

    CHECK(EncodeBmp(nullptr, 1, 1, 3, 3, false).empty());
    CHECK(EncodeBmp(rgb.data(), 0, 1, 3, 3, false).empty());
    CHECK(EncodeBmp(rgb.data(), 3, 1, 8, 3, false).empty());  // stride too small
    CHECK(EncodeBmp(rgb.data(), 1, 1, 3, 2, false).empty());

    // Written file is readable back from disk (Unicode name).
    yaiv::test::ScopedTempDir dir("p5-bmp");
    const std::filesystem::path p = dir.Path() / yaiv::core::PathFromUtf8("导出.bmp");
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(bmp.data()),
                                              static_cast<std::streamsize>(bmp.size()));
    CHECK_EQ(std::filesystem::file_size(p), static_cast<std::uintmax_t>(bmp.size()));
}

YAIV_TEST_MAIN()
