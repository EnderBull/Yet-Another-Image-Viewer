// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4: info drawer metadata — EXIF IFD parsing (both byte orders, GPS,
// pointers, bounds), display formatting, FITS header cards / summary, ICC
// 'desc' / 'mluc' names, the JPEG XL codestream header, and the container
// walkers (JPEG, TIFF, PNG, WebP, HEIF, CR3, RAF, PSD/PSB, FITS, JXL) built
// in memory — including a check that a huge PSD layer section is never read.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/exif_reader.h"
#include "yaiv/core/fits_metadata.h"
#include "yaiv/core/icc_profile.h"
#include "yaiv/core/image_metadata.h"

using namespace yaiv::core;

namespace {

using Bytes = std::vector<std::uint8_t>;

void PutBe16(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}
void PutBe32(Bytes& b, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) {
        b.push_back(static_cast<std::uint8_t>(v >> s));
    }
}
void PutLe32(Bytes& b, std::uint32_t v) {
    for (int s = 0; s <= 24; s += 8) {
        b.push_back(static_cast<std::uint8_t>(v >> s));
    }
}
void PutStr(Bytes& b, std::string_view s) {
    b.insert(b.end(), s.begin(), s.end());
}
void Append(Bytes& b, const Bytes& more) {
    b.insert(b.end(), more.begin(), more.end());
}

// ---- TIFF builder ---------------------------------------------------------------------

struct TEntry {
    std::uint16_t tag;
    std::uint16_t type;
    std::uint32_t count;
    Bytes data;      // raw value bytes in the block's byte order
    int ifdRef = -1;  // >= 0: LONG pointer to IFD #ifdRef
};

class TiffBuilder {
public:
    explicit TiffBuilder(bool little) : little_(little) {}

    int AddIfd() {
        ifds_.emplace_back();
        return static_cast<int>(ifds_.size()) - 1;
    }
    void Ascii(int ifd, std::uint16_t tag, std::string_view s) {
        Bytes d(s.begin(), s.end());
        d.push_back(0);
        ifds_[ifd].push_back({tag, 2, static_cast<std::uint32_t>(d.size()), d});
    }
    void Short(int ifd, std::uint16_t tag, std::vector<std::uint16_t> values) {
        Bytes d;
        for (auto v : values) {
            U16(d, v);
        }
        ifds_[ifd].push_back({tag, 3, static_cast<std::uint32_t>(values.size()), d});
    }
    void Long(int ifd, std::uint16_t tag, std::uint32_t v) {
        Bytes d;
        U32(d, v);
        ifds_[ifd].push_back({tag, 4, 1, d});
    }
    void Rational(int ifd, std::uint16_t tag, std::vector<std::pair<std::uint32_t, std::uint32_t>> values,
                  bool isSigned = false) {
        Bytes d;
        for (auto [n, den] : values) {
            U32(d, n);
            U32(d, den);
        }
        ifds_[ifd].push_back({tag, static_cast<std::uint16_t>(isSigned ? 10 : 5),
                              static_cast<std::uint32_t>(values.size()), d});
    }
    void Undefined(int ifd, std::uint16_t tag, const Bytes& d) {
        ifds_[ifd].push_back({tag, 7, static_cast<std::uint32_t>(d.size()), d});
    }
    void Pointer(int ifd, std::uint16_t tag, int target) {
        ifds_[ifd].push_back({tag, 4, 1, {}, target});
    }

    Bytes Build(std::uint16_t magic = 42) const {
        // Layout: header, IFDs back to back, then out-of-line values.
        std::vector<std::uint32_t> ifdOffset(ifds_.size());
        std::uint32_t pos = 8;
        for (std::size_t i = 0; i < ifds_.size(); ++i) {
            ifdOffset[i] = pos;
            pos += 2 + 12 * static_cast<std::uint32_t>(ifds_[i].size()) + 4;
        }
        Bytes out;
        PutStr(out, little_ ? "II" : "MM");
        U16(out, magic);
        U32(out, ifds_.empty() ? 0 : ifdOffset[0]);
        Bytes extra;
        for (std::size_t i = 0; i < ifds_.size(); ++i) {
            auto entries = ifds_[i];
            std::sort(entries.begin(), entries.end(), [](const TEntry& a, const TEntry& b) { return a.tag < b.tag; });
            U16(out, static_cast<std::uint16_t>(entries.size()));
            for (const TEntry& e : entries) {
                U16(out, e.tag);
                U16(out, e.type);
                U32(out, e.count);
                if (e.ifdRef >= 0) {
                    U32(out, ifdOffset[static_cast<std::size_t>(e.ifdRef)]);
                } else if (e.data.size() <= 4) {
                    Bytes v = e.data;
                    v.resize(4, 0);
                    Append(out, v);
                } else {
                    U32(out, pos + static_cast<std::uint32_t>(extra.size()));
                    Append(extra, e.data);
                    if (extra.size() & 1u) {
                        extra.push_back(0);
                    }
                }
            }
            U32(out, 0);
        }
        Append(out, extra);
        return out;
    }

private:
    void U16(Bytes& b, std::uint32_t v) const {
        if (little_) {
            b.push_back(static_cast<std::uint8_t>(v));
            b.push_back(static_cast<std::uint8_t>(v >> 8));
        } else {
            PutBe16(b, v);
        }
    }
    void U32(Bytes& b, std::uint32_t v) const {
        if (little_) {
            PutLe32(b, v);
        } else {
            PutBe32(b, v);
        }
    }

    bool little_;
    std::vector<std::vector<TEntry>> ifds_;
};

// Full camera EXIF: IFD0 -> Exif IFD + GPS IFD.
Bytes CameraExif(bool little) {
    TiffBuilder t(little);
    const int ifd0 = t.AddIfd();
    const int exif = t.AddIfd();
    const int gps = t.AddIfd();
    t.Ascii(ifd0, 0x010F, "Canon");
    t.Ascii(ifd0, 0x0110, "Canon EOS R5");
    t.Ascii(ifd0, 0x0131, "Firmware 1.8.1");
    t.Ascii(ifd0, 0x0132, "2024:05:02 08:00:00");
    t.Short(ifd0, 0x0112, {6});
    t.Pointer(ifd0, 0x8769, exif);
    t.Pointer(ifd0, 0x8825, gps);
    t.Rational(exif, 0x829A, {{1, 250}});
    t.Rational(exif, 0x829D, {{28, 10}});
    t.Short(exif, 0x8822, {3});
    t.Short(exif, 0x8827, {400});
    t.Ascii(exif, 0x9003, "2024:05:01 12:34:56");
    t.Ascii(exif, 0x9011, "+08:00");
    t.Rational(exif, 0x9204, {{static_cast<std::uint32_t>(-1), 3}}, true);
    t.Short(exif, 0x9207, {5});
    t.Short(exif, 0x9209, {16});
    t.Rational(exif, 0x920A, {{35, 1}});
    t.Short(exif, 0xA403, {0});
    t.Short(exif, 0xA405, {52});
    t.Ascii(exif, 0xA433, "Canon");
    t.Ascii(exif, 0xA434, "RF24-70mm F2.8 L IS USM");
    t.Ascii(gps, 1, "N");
    t.Rational(gps, 2, {{31, 1}, {13, 1}, {4950, 100}});
    t.Ascii(gps, 3, "W");
    t.Rational(gps, 4, {{121, 1}, {28, 1}, {2532, 100}});
    t.Short(gps, 5, {1});  // BYTE in the spec; a SHORT works the same for the reader
    t.Rational(gps, 6, {{123, 10}});
    return t.Build();
}

void CheckCamera(const ExifData& e) {
    CHECK(e.present);
    CHECK_EQ(e.make, std::string("Canon"));
    CHECK_EQ(e.model, std::string("Canon EOS R5"));
    CHECK_EQ(e.software, std::string("Firmware 1.8.1"));
    CHECK_EQ(e.dateTimeOriginal, std::string("2024:05:01 12:34:56"));
    CHECK_EQ(e.offsetTimeOriginal, std::string("+08:00"));
    CHECK_EQ(e.orientation, 6);
    REQUIRE(e.exposureTime && e.fNumber && e.iso && e.focalLength && e.focalLength35 && e.exposureBias);
    CHECK_NEAR(*e.exposureTime, 0.004, 1e-12);
    CHECK_NEAR(*e.fNumber, 2.8, 1e-12);
    CHECK_EQ(*e.iso, 400u);
    CHECK_NEAR(*e.focalLength, 35.0, 1e-12);
    CHECK_NEAR(*e.focalLength35, 52.0, 1e-12);
    CHECK_NEAR(*e.exposureBias, -1.0 / 3.0, 1e-9);
    CHECK(e.whiteBalance && *e.whiteBalance == 0);
    CHECK(e.meteringMode && *e.meteringMode == 5);
    CHECK(e.exposureProgram && *e.exposureProgram == 3);
    CHECK(e.flash && *e.flash == 16);
    CHECK_EQ(e.lensModel, std::string("RF24-70mm F2.8 L IS USM"));
    REQUIRE(e.gpsLatitude && e.gpsLongitude && e.gpsAltitude);
    CHECK_NEAR(*e.gpsLatitude, 31.0 + 13.0 / 60.0 + 49.5 / 3600.0, 1e-9);
    CHECK_NEAR(*e.gpsLongitude, -(121.0 + 28.0 / 60.0 + 25.32 / 3600.0), 1e-9);
    CHECK_NEAR(*e.gpsAltitude, -12.3, 1e-9);
}

std::map<std::string, std::string> Entries(const ImageMetadata& md) {
    std::map<std::string, std::string> m;
    for (auto& [k, v] : MetadataEntries(md)) {
        m[k] = v;
    }
    return m;
}

ImageMetadata ReadBytes(const Bytes& b, std::string_view ext = {}) {
    MemoryByteSource src(std::as_bytes(std::span<const std::uint8_t>(b.data(), b.size())));
    return ReadImageMetadata(src, ext);
}

// Minimal ICC v2 profile with a 'desc' textDescriptionType, or v4 'mluc'.
Bytes IccWithDescription(std::string_view name, bool mluc) {
    Bytes tag;
    if (!mluc) {
        PutStr(tag, "desc");
        PutBe32(tag, 0);
        PutBe32(tag, static_cast<std::uint32_t>(name.size() + 1));
        PutStr(tag, name);
        tag.push_back(0);
    } else {
        PutStr(tag, "mluc");
        PutBe32(tag, 0);
        PutBe32(tag, 2);   // records
        PutBe32(tag, 12);  // record size
        // record 0: de-DE, record 1: en-US (preferred)
        const std::u16string german = u"Profil";
        std::u16string english;
        for (const char c : name) {
            english.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
        }
        english += u"™";  // ™ -> 3-byte UTF-8
        const std::uint32_t base = 16 + 2 * 12;
        PutStr(tag, "de");
        PutStr(tag, "DE");
        PutBe32(tag, static_cast<std::uint32_t>(german.size() * 2));
        PutBe32(tag, base);
        PutStr(tag, "en");
        PutStr(tag, "US");
        PutBe32(tag, static_cast<std::uint32_t>(english.size() * 2));
        PutBe32(tag, base + static_cast<std::uint32_t>(german.size() * 2));
        for (const char16_t c : german) {
            PutBe16(tag, c);
        }
        for (const char16_t c : english) {
            PutBe16(tag, c);
        }
    }
    Bytes icc(128, 0);
    std::memcpy(icc.data() + 36, "acsp", 4);
    std::memcpy(icc.data() + 16, "RGB ", 4);
    PutBe32(icc, 1);  // tag count
    PutStr(icc, "desc");
    PutBe32(icc, 128 + 4 + 12);
    PutBe32(icc, static_cast<std::uint32_t>(tag.size()));
    Append(icc, tag);
    const auto size = static_cast<std::uint32_t>(icc.size());
    icc[0] = static_cast<std::uint8_t>(size >> 24);
    icc[1] = static_cast<std::uint8_t>(size >> 16);
    icc[2] = static_cast<std::uint8_t>(size >> 8);
    icc[3] = static_cast<std::uint8_t>(size);
    return icc;
}

Bytes JpegSegment(std::uint8_t marker, const Bytes& payload) {
    Bytes s{0xFF, marker};
    PutBe16(s, static_cast<std::uint32_t>(payload.size() + 2));
    Append(s, payload);
    return s;
}

Bytes MakeJpeg(const Bytes& exifTiff, const Bytes& icc, bool gainMapXmp, std::uint8_t precision = 8) {
    Bytes j{0xFF, 0xD8};
    Bytes app1;
    PutStr(app1, std::string_view("Exif\0\0", 6));
    Append(app1, exifTiff);
    Append(j, JpegSegment(0xE1, app1));
    if (gainMapXmp) {
        Bytes xmp;
        PutStr(xmp, std::string_view("http://ns.adobe.com/xap/1.0/\0", 29));
        PutStr(xmp, "<x:xmpmeta><rdf:Description hdrgm:Version=\"1.0\"/></x:xmpmeta>");
        Append(j, JpegSegment(0xE1, xmp));
    }
    if (!icc.empty()) {
        // Split into two chunks (sequence numbers 1, 2) to test reassembly.
        const std::size_t half = icc.size() / 2;
        for (int seq = 1; seq <= 2; ++seq) {
            Bytes app2;
            PutStr(app2, std::string_view("ICC_PROFILE\0", 12));
            app2.push_back(static_cast<std::uint8_t>(seq));
            app2.push_back(2);
            app2.insert(app2.end(), icc.begin() + (seq == 1 ? 0 : static_cast<std::ptrdiff_t>(half)),
                        seq == 1 ? icc.begin() + static_cast<std::ptrdiff_t>(half) : icc.end());
            Append(j, JpegSegment(0xE2, app2));
        }
    }
    Bytes sof{precision, 0, 16, 0, 16, 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1};
    Append(j, JpegSegment(0xC0, sof));
    Append(j, JpegSegment(0xDA, Bytes{1, 1, 0, 0, 63, 0}));
    j.push_back(0x12);
    j.push_back(0xFF);
    j.push_back(0xD9);
    return j;
}

Bytes Box(std::string_view type, const Bytes& payload) {
    Bytes b;
    PutBe32(b, static_cast<std::uint32_t>(payload.size() + 8));
    PutStr(b, type);
    Append(b, payload);
    return b;
}

Bytes FullBox(std::string_view type, std::uint8_t version, const Bytes& payload) {
    Bytes p{version, 0, 0, 0};
    Append(p, payload);
    return Box(type, p);
}

// LSB-first bit writer for JPEG XL headers.
class BitWriter {
public:
    void Bits(std::uint32_t v, int n) {
        for (int i = 0; i < n; ++i) {
            if ((bit_ & 7) == 0) {
                bytes_.push_back(0);
            }
            if ((v >> i) & 1u) {
                bytes_.back() |= static_cast<std::uint8_t>(1u << (bit_ & 7));
            }
            ++bit_;
        }
    }
    void Bool(bool b) { Bits(b ? 1 : 0, 1); }
    // U32 with an explicit selector and its extra bits.
    void U32(std::uint32_t selector, std::uint32_t extra, int extraBits) {
        Bits(selector, 2);
        Bits(extra, extraBits);
    }
    const Bytes& Data() const { return bytes_; }

private:
    Bytes bytes_;
    std::size_t bit_ = 0;
};

// 64x48, 16-bit, one default alpha channel, BT.2100 primaries + PQ, intensity 1000 nits.
Bytes JxlCodestream() {
    BitWriter w;
    // SizeHeader: small, ysize (48/8)-1 = 5, ratio 0, xsize (64/8)-1 = 7
    w.Bool(true);
    w.Bits(5, 5);
    w.Bits(0, 3);
    w.Bits(7, 5);
    // ImageMetadata
    w.Bool(false);  // all_default
    w.Bool(true);   // extra_fields
    w.Bits(0, 3);   // orientation
    w.Bool(false);  // intrinsic size
    w.Bool(false);  // preview
    w.Bool(false);  // animation
    w.Bool(false);  // float_sample
    w.U32(3, 15, 6);  // bits = 1 + 15 = 16
    w.Bool(true);     // modular_16_bit
    w.U32(1, 0, 0);   // one extra channel
    w.Bool(true);     // d_alpha
    w.Bool(false);    // xyb_encoded
    // ColorEncoding
    w.Bool(false);   // all_default
    w.Bool(false);   // want_icc
    w.U32(0, 0, 0);  // colour space RGB
    w.U32(1, 0, 0);  // white point D65
    w.U32(2, 7, 4);  // primaries 2 + 7 = 9 (BT.2100)
    w.Bool(false);   // have_gamma
    w.U32(2, 14, 4); // transfer 2 + 14 = 16 (PQ)
    w.U32(0, 0, 0);  // rendering intent
    // ToneMapping
    w.Bool(false);
    w.Bits(FloatToHalf(1000.0f), 16);
    w.Bits(FloatToHalf(0.0f), 16);
    w.Bool(false);
    w.Bits(0, 16);
    Bytes out{0xFF, 0x0A};
    Append(out, w.Data());
    out.resize(out.size() + 16, 0);
    return out;
}

std::string FitsCardText(std::string_view key, std::string_view value) {
    std::string card(key);
    card.resize(8, ' ');
    card += "= ";
    card += value;
    card.resize(80, ' ');
    return card;
}

std::string FitsHeaderText(const std::vector<std::string>& cards) {
    std::string h;
    for (const auto& c : cards) {
        h += c;
    }
    std::string end = "END";
    end.resize(80, ' ');
    h += end;
    h.resize((h.size() + 2879) / 2880 * 2880, ' ');
    return h;
}

class CountingSource final : public IByteSource {
public:
    explicit CountingSource(const Bytes& b) : inner_(std::as_bytes(std::span<const std::uint8_t>(b.data(), b.size()))) {}
    std::uint64_t Size() const noexcept override { return inner_.Size(); }
    bool Read(std::uint64_t offset, void* dst, std::size_t n) override {
        bytesRead += n;
        return inner_.Read(offset, dst, n);
    }
    std::uint64_t bytesRead = 0;

private:
    MemoryByteSource inner_;
};

}  // namespace

// ------------------------------------------------------------------------ EXIF --

TEST_CASE("exif: little and big endian blocks, Exif + GPS IFDs") {
    for (const bool little : {true, false}) {
        const Bytes tiff = CameraExif(little);
        CheckCamera(ParseExifBlock(tiff.data(), tiff.size()));
        Bytes withPrefix;
        PutStr(withPrefix, std::string_view("Exif\0\0", 6));
        Append(withPrefix, tiff);
        CheckCamera(ParseExifBlock(withPrefix.data(), withPrefix.size()));
    }
}

TEST_CASE("exif: DateTime is only a fallback, ISOSpeed fallback, truncated / hostile blocks are safe") {
    TiffBuilder t(true);
    const int ifd0 = t.AddIfd();
    const int exif = t.AddIfd();
    t.Ascii(ifd0, 0x0132, "2020:01:02 03:04:05");
    t.Pointer(ifd0, 0x8769, exif);
    t.Long(exif, 0x8833, 12800);
    Bytes tiff = t.Build();
    ExifData e = ParseExifBlock(tiff.data(), tiff.size());
    CHECK_EQ(e.dateTimeOriginal, std::string("2020:01:02 03:04:05"));
    CHECK(e.iso && *e.iso == 12800u);

    // Every truncation point must be harmless (never reads outside the block).
    const Bytes full = CameraExif(false);
    for (std::size_t n = 0; n < full.size(); ++n) {
        (void)ParseExifBlock(full.data(), n);
    }
    // IFD0 pointing to itself through the Exif pointer, absurd counts.
    TiffBuilder loop(true);
    const int a = loop.AddIfd();
    loop.Pointer(a, 0x8769, a);
    loop.Ascii(a, 0x010F, "Loop");
    Bytes looped = loop.Build();
    CHECK_EQ(ParseExifBlock(looped.data(), looped.size()).make, std::string("Loop"));
    Bytes garbage(64, 0xFF);
    garbage[0] = 'I';
    garbage[1] = 'I';
    garbage[2] = 42;
    garbage[3] = 0;
    CHECK(!ParseExifBlock(garbage.data(), garbage.size()).present);
    CHECK(!ParseExifBlock(nullptr, 10).present);
}

TEST_CASE("exif: ORF / RW2 magics and the first-IFD kind used by CR3") {
    TiffBuilder t(true);
    const int ifd0 = t.AddIfd();
    t.Ascii(ifd0, 0x010F, "OLYMPUS");
    for (const std::uint16_t magic : {std::uint16_t{0x4F52}, std::uint16_t{0x55}}) {
        Bytes b = t.Build(magic);
        CHECK_EQ(ParseExifBlock(b.data(), b.size()).make, std::string("OLYMPUS"));
    }
    TiffBuilder gps(false);
    const int g = gps.AddIfd();
    gps.Ascii(g, 1, "S");
    gps.Rational(g, 2, {{10, 1}, {30, 1}, {0, 1}});
    gps.Ascii(g, 3, "E");
    gps.Rational(g, 4, {{20, 1}, {0, 1}, {0, 1}});
    Bytes gb = gps.Build();
    MemoryByteSource src(std::as_bytes(std::span<const std::uint8_t>(gb.data(), gb.size())));
    ExifData e;
    REQUIRE(ParseExifTiff(src, 0, gb.size(), e, ExifIfdKind::Gps));
    REQUIRE(e.gpsLatitude && e.gpsLongitude);
    CHECK_NEAR(*e.gpsLatitude, -10.5, 1e-12);
    CHECK_NEAR(*e.gpsLongitude, 20.0, 1e-12);
}

TEST_CASE("exif: display formatting") {
    CHECK_EQ(FormatExposureTime(1.0 / 250.0), std::string("1/250 s"));
    CHECK_EQ(FormatExposureTime(1.0 / 3.0), std::string("1/3 s"));
    CHECK_EQ(FormatExposureTime(0.5), std::string("1/2 s"));
    CHECK_EQ(FormatExposureTime(0.8), std::string("0.8 s"));
    CHECK_EQ(FormatExposureTime(2.5), std::string("2.5 s"));
    CHECK_EQ(FormatExposureTime(15.0), std::string("15 s"));
    CHECK_EQ(FormatExposureTime(30.02), std::string("30 s"));
    CHECK_EQ(FormatExposureTime(0.0), std::string());
    CHECK_EQ(FormatFNumber(2.8), std::string("f/2.8"));
    CHECK_EQ(FormatFNumber(8.0), std::string("f/8"));
    CHECK_EQ(FormatFocalLength(35.0), std::string("35 mm"));
    CHECK_EQ(FormatFocalLength(4.26), std::string("4.3 mm"));
    CHECK_EQ(FormatExposureBias(1.0 / 3.0), std::string("+0.3 EV"));
    CHECK_EQ(FormatExposureBias(-1.0), std::string("-1 EV"));
    CHECK_EQ(FormatExposureBias(0.0), std::string("0 EV"));
    CHECK_EQ(FormatExposureBias(-0.02), std::string("0 EV"));
    CHECK_EQ(FormatGpsCoordinate(31.2304161, true), std::string("31.230416\xC2\xB0 N"));
    CHECK_EQ(FormatGpsCoordinate(-121.5, false), std::string("121.500000\xC2\xB0 W"));
    CHECK_EQ(FormatExifDateTime("2024:05:01 12:34:56"), std::string("2024-05-01 12:34:56"));
    CHECK_EQ(FormatExifDateTime("  someday "), std::string("someday"));
    CHECK_EQ(FormatTrimmedDecimal(2.50, 2), std::string("2.5"));
    CHECK_EQ(FormatTrimmedDecimal(-0.001, 1), std::string("0"));
    CHECK_EQ(std::string(ExifMeteringToken(5)), std::string("pattern"));
    CHECK_EQ(std::string(ExifExposureProgramToken(3)), std::string("aperture"));
    CHECK_EQ(std::string(ExifFlashToken(0x19)), std::string("fired"));
    CHECK_EQ(std::string(ExifWhiteBalanceToken(1)), std::string("manual"));
}

// ------------------------------------------------------------------------ FITS --

TEST_CASE("fits: card parsing (strings, quotes, logicals, numbers, HIERARCH, comments)") {
    auto c = ParseFitsCard(FitsCardText("OBJECT", "'M42 Orion''s Nebula  ' / target"));
    REQUIRE(c);
    CHECK_EQ(c->keyword, std::string("OBJECT"));
    CHECK_EQ(c->value, std::string("M42 Orion's Nebula"));
    CHECK_EQ(c->comment, std::string("target"));
    CHECK(c->isString);
    c = ParseFitsCard(FitsCardText("EXPTIME", "  3.000000000000E+02 / [s]"));
    REQUIRE(c);
    CHECK_EQ(c->value, std::string("3.000000000000E+02"));
    CHECK(!c->isString);
    CHECK(!ParseFitsCard("COMMENT this is a comment"));
    CHECK(!ParseFitsCard("HISTORY created"));
    CHECK(!ParseFitsCard(std::string(80, ' ')));
    c = ParseFitsCard("HIERARCH ESO DET CHIP TEMP = 173.5 / K");
    REQUIRE(c);
    CHECK_EQ(c->keyword, std::string("ESO DET CHIP TEMP"));
    CHECK_EQ(c->value, std::string("173.5"));
    c = ParseFitsCard("END");
    REQUIRE(c);
    CHECK_EQ(c->keyword, std::string("END"));
}

TEST_CASE("fits: header summary of an astrophotography frame") {
    const std::string text = FitsHeaderText({
        FitsCardText("SIMPLE", "T"), FitsCardText("BITPIX", "16"), FitsCardText("NAXIS", "2"),
        FitsCardText("NAXIS1", "6248"), FitsCardText("NAXIS2", "4176"), FitsCardText("OBJECT", "'M 31'"),
        FitsCardText("TELESCOP", "'RedCat 51'"), FitsCardText("INSTRUME", "'ZWO ASI2600MC Pro'"),
        FitsCardText("EXPOSURE", "300.0"), FitsCardText("FILTER", "'L-eXtreme'"), FitsCardText("GAIN", "100"),
        FitsCardText("OFFSET", "50"), FitsCardText("CCD-TEMP", "-9.96"), FitsCardText("SET-TEMP", "-10."),
        FitsCardText("DATE-OBS", "'2024-01-15T21:03:07.123'"), FitsCardText("BAYERPAT", "'rggb    '"),
        FitsCardText("XBINNING", "1"), FitsCardText("YBINNING", "1"), FitsCardText("FOCALLEN", "250.0"),
        FitsCardText("RA", "10.684708"), FitsCardText("DEC", "41.2691667"),
    });
    const FitsHeader h = ParseFitsHeader(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    REQUIRE(h.valid);
    const FitsSummary s = SummarizeFits(h);
    CHECK_EQ(s.object, std::string("M 31"));
    CHECK_EQ(s.telescope, std::string("RedCat 51"));
    CHECK_EQ(s.instrument, std::string("ZWO ASI2600MC Pro"));
    CHECK_EQ(s.exposure, std::string("300 s"));
    CHECK_EQ(s.filter, std::string("L-eXtreme"));
    CHECK_EQ(s.gain, std::string("100"));
    CHECK_EQ(s.offset, std::string("50"));
    CHECK_EQ(s.ccdTemperature, std::string("-10.0 \xC2\xB0" "C"));
    CHECK_EQ(s.setTemperature, std::string("-10.0 \xC2\xB0" "C"));
    CHECK_EQ(s.dateObs, std::string("2024-01-15 21:03:07.123"));
    CHECK_EQ(s.bayerPattern, std::string("RGGB"));
    CHECK_EQ(s.bitpix, std::string("16"));
    CHECK_EQ(s.bitsPerSample, 16);
    CHECK(!s.floatingPoint);
    CHECK_EQ(s.dimensions, std::string("6248 \xC3\x97 4176"));
    CHECK_EQ(s.binning, std::string("1 \xC3\x97 1"));
    CHECK_EQ(s.focalLength, std::string("250 mm"));
    CHECK_EQ(s.rightAscension, std::string("00h 42m 44.3s"));
    CHECK_EQ(s.declination, std::string("+41\xC2\xB0 16\xE2\x80\xB2 09\xE2\x80\xB3"));
}

TEST_CASE("fits: sexagesimal text, extension header merge, invalid files") {
    CHECK_EQ(FormatSexagesimal("05 35 17.3", true), std::string("05h 35m 17.3s"));
    CHECK_EQ(FormatSexagesimal("-05:23:28", false), std::string("-05\xC2\xB0 23\xE2\x80\xB2 28\xE2\x80\xB3"));
    CHECK_EQ(FormatSexagesimal("n/a", false), std::string("n/a"));
    CHECK_EQ(FormatRightAscension(359.99999), std::string("00h 00m 00.0s"));
    CHECK_EQ(FormatDeclination(100.0), std::string());

    // Primary without data + tile-compressed image extension (ZBITPIX / ZNAXISn).
    std::string text = FitsHeaderText({FitsCardText("SIMPLE", "T"), FitsCardText("BITPIX", "8"),
                                       FitsCardText("NAXIS", "0"), FitsCardText("OBJECT", "'NGC 7000'")});
    text += FitsHeaderText({FitsCardText("XTENSION", "'BINTABLE'"), FitsCardText("BITPIX", "8"),
                            FitsCardText("NAXIS", "2"), FitsCardText("NAXIS1", "8"), FitsCardText("NAXIS2", "100"),
                            FitsCardText("ZIMAGE", "T"), FitsCardText("ZBITPIX", "-32"), FitsCardText("ZNAXIS", "3"),
                            FitsCardText("ZNAXIS1", "3000"), FitsCardText("ZNAXIS2", "2000"),
                            FitsCardText("ZNAXIS3", "3"), FitsCardText("OBJECT", "'ignored'")});
    const FitsHeader h = ParseFitsHeader(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    REQUIRE(h.valid);
    const FitsSummary s = SummarizeFits(h);
    CHECK_EQ(s.object, std::string("NGC 7000"));
    CHECK_EQ(s.bitpix, std::string("-32"));
    CHECK(s.floatingPoint);
    CHECK_EQ(s.dimensions, std::string("3000 \xC3\x97 2000 \xC3\x97 3"));

    const std::string bad = FitsHeaderText({FitsCardText("SIMPLE", "F")});
    CHECK(!ParseFitsHeader(reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()).valid);
    std::string noEnd(2880, ' ');
    std::memcpy(noEnd.data(), FitsCardText("SIMPLE", "T").data(), 80);
    CHECK(!ParseFitsHeader(reinterpret_cast<const std::uint8_t*>(noEnd.data()), noEnd.size(), 1).valid);
}

// ------------------------------------------------------------------------- ICC --

TEST_CASE("icc: profile names from v2 'desc' and v4 'mluc' (English record, UTF-16 -> UTF-8)") {
    const Bytes v2 = IccWithDescription("Adobe RGB (1998)", false);
    CHECK_EQ(IccProfileDescription(v2.data(), v2.size()), std::string("Adobe RGB (1998)"));
    const Bytes v4 = IccWithDescription("Display P3", true);
    CHECK_EQ(IccProfileDescription(v4.data(), v4.size()), std::string("Display P3\xE2\x84\xA2"));
    for (std::size_t n = 0; n < v4.size(); ++n) {
        (void)IccProfileDescription(v4.data(), n);  // truncation is harmless
    }
    CHECK_EQ(IccProfileDescription(nullptr, 0), std::string());
}

// ------------------------------------------------------------------- JPEG XL --

TEST_CASE("jxl: codestream header (bit depth, alpha, BT.2100 PQ, intensity target)") {
    const Bytes cs = JxlCodestream();
    const auto info = ParseJxlCodestreamHeader(cs.data(), cs.size());
    REQUIRE(info);
    CHECK_EQ(info->width, 64u);
    CHECK_EQ(info->height, 48u);
    CHECK_EQ(info->bitsPerSample, 16u);
    CHECK(!info->floatSamples);
    CHECK(info->hasAlpha);
    CHECK_EQ(info->primaries, 9u);
    CHECK_EQ(info->transfer, 16u);
    CHECK_NEAR(info->intensityTargetNits, 1000.0, 0.5);

    // all_default image metadata = 8-bit sRGB
    BitWriter w;
    w.Bool(true);
    w.Bits(0, 5);
    w.Bits(1, 3);
    w.Bool(true);
    Bytes simple{0xFF, 0x0A};
    Append(simple, w.Data());
    const auto d = ParseJxlCodestreamHeader(simple.data(), simple.size());
    REQUIRE(d);
    CHECK_EQ(d->bitsPerSample, 8u);
    CHECK_EQ(d->transfer, 13u);
    CHECK_EQ(d->width, 8u);

    CHECK(!ParseJxlCodestreamHeader(cs.data(), 4));  // ends before the colour encoding
    const Bytes notJxl{0xFF, 0xD8, 0xFF};
    CHECK(!ParseJxlCodestreamHeader(notJxl.data(), notJxl.size()));
}

// ---------------------------------------------------------------- containers --

TEST_CASE("metadata: JPEG with Exif, split ICC and an Ultra HDR XMP") {
    const Bytes jpeg = MakeJpeg(CameraExif(true), IccWithDescription("Display P3", false), true);
    const ImageMetadata md = ReadBytes(jpeg, "jpg");
    CHECK(md.container == ImageContainer::Jpeg);
    CheckCamera(md.exif);
    CHECK_EQ(md.color.iccDescription, std::string("Display P3"));
    CHECK(md.color.gainMap);
    CHECK_EQ(md.color.bitsPerSample, 8u);
    auto m = Entries(md);
    CHECK_EQ(m["container"], std::string("JPEG"));
    CHECK_EQ(m["color.profile"], std::string("Display P3"));
    CHECK_EQ(m["color.bit_depth"], std::string("8"));
    CHECK_EQ(m["hdr.kind"], std::string("gainmap"));
    CHECK_EQ(m["exif.exposure"], std::string("1/250 s"));
    CHECK_EQ(m["exif.fnumber"], std::string("f/2.8"));
    CHECK_EQ(m["exif.iso"], std::string("400"));
    CHECK_EQ(m["exif.focal"], std::string("35 mm"));
    CHECK_EQ(m["exif.focal35"], std::string("52 mm"));
    CHECK_EQ(m["exif.bias"], std::string("-0.3 EV"));
    CHECK_EQ(m["exif.lens"], std::string("Canon RF24-70mm F2.8 L IS USM"));
    CHECK_EQ(m["exif.datetime"], std::string("2024-05-01 12:34:56 (UTC+08:00)"));
    CHECK_EQ(m["exif.wb"], std::string("auto"));
    CHECK_EQ(m["exif.metering"], std::string("pattern"));
    CHECK_EQ(m["exif.flash"], std::string("off"));
    CHECK(m["exif.gps"].find("31.230417") != std::string::npos);
    CHECK_EQ(m["exif.altitude"], std::string("-12.3 m"));
    // Serialisation: one "key\tvalue" per line, no stray separators.
    const std::string text = SerializeMetadata(md);
    CHECK(text.find("exif.make\tCanon\n") != std::string::npos);
    CHECK_EQ(std::count(text.begin(), text.end(), '\n'), static_cast<std::ptrdiff_t>(m.size()));

    // Truncating the file anywhere never crashes.
    for (std::size_t n = 0; n < jpeg.size(); n += 7) {
        (void)ReadBytes(Bytes(jpeg.begin(), jpeg.begin() + static_cast<std::ptrdiff_t>(n)), "jpg");
    }
}

TEST_CASE("metadata: TIFF (ICC tag, 16-bit) and DNG / ORF as RAW") {
    TiffBuilder t(true);
    const int ifd0 = t.AddIfd();
    t.Short(ifd0, 0x0102, {16, 16, 16});
    t.Short(ifd0, 0x0153, {1, 1, 1});
    t.Ascii(ifd0, 0x010F, "NIKON CORPORATION");
    t.Undefined(ifd0, 0x8773, IccWithDescription("ProPhoto RGB", false));
    const Bytes tiff = t.Build();
    ImageMetadata md = ReadBytes(tiff, "tif");
    CHECK(md.container == ImageContainer::Tiff);
    CHECK_EQ(md.color.bitsPerSample, 16u);
    CHECK_EQ(md.color.iccDescription, std::string("ProPhoto RGB"));
    CHECK_EQ(md.exif.make, std::string("NIKON CORPORATION"));
    CHECK(!md.raw);

    md = ReadBytes(tiff, "NEF");
    CHECK(md.raw);
    CHECK_EQ(md.containerName, std::string("NEF"));
    CHECK_EQ(md.color.bitsPerSample, 0u);  // IFD0 of a RAW is a thumbnail
    auto m = Entries(md);
    CHECK_EQ(m["raw"], std::string("1"));
    CHECK(m.count("color.bit_depth") == 0);

    const Bytes orf = t.Build(0x4F52);
    md = ReadBytes(orf, "orf");
    CHECK(md.raw);
    CHECK_EQ(md.exif.make, std::string("NIKON CORPORATION"));
}

TEST_CASE("metadata: PNG (IHDR depth, cICP PQ, eXIf, iCCP name) and WebP (EXIF, ICCP)") {
    Bytes png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    auto chunk = [&](std::string_view type, const Bytes& data) {
        PutBe32(png, static_cast<std::uint32_t>(data.size()));
        PutStr(png, type);
        Append(png, data);
        PutBe32(png, 0);  // CRC (not checked)
    };
    Bytes ihdr;
    PutBe32(ihdr, 640);
    PutBe32(ihdr, 480);
    ihdr.push_back(16);
    ihdr.push_back(2);
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk("IHDR", ihdr);
    chunk("cICP", Bytes{9, 16, 0, 1});
    Bytes iccp;
    PutStr(iccp, std::string_view("Rec2100 PQ\0", 11));
    iccp.push_back(0);
    iccp.push_back(0x78);
    chunk("iCCP", iccp);
    chunk("IDAT", Bytes(32, 0));
    chunk("eXIf", CameraExif(false));
    chunk("IEND", {});
    ImageMetadata md = ReadBytes(png, "png");
    CHECK_EQ(md.color.bitsPerSample, 16u);
    CHECK_EQ(md.color.space, std::string("bt2020"));
    CHECK_EQ(md.color.transfer, std::string("pq"));
    CHECK_EQ(md.color.iccDescription, std::string("Rec2100 PQ"));
    CheckCamera(md.exif);
    const auto pngEntries = Entries(md);
    CHECK_EQ(pngEntries.at("hdr.kind"), std::string("pq"));

    Bytes webpBody;
    PutStr(webpBody, "WEBP");
    auto webpChunk = [&](std::string_view type, const Bytes& data) {
        PutStr(webpBody, type);
        PutLe32(webpBody, static_cast<std::uint32_t>(data.size()));
        Append(webpBody, data);
        if (data.size() & 1u) {
            webpBody.push_back(0);
        }
    };
    webpChunk("VP8X", Bytes(10, 0));
    webpChunk("ICCP", IccWithDescription("sRGB IEC61966-2.1", false));
    Bytes exif;
    PutStr(exif, std::string_view("Exif\0\0", 6));
    Append(exif, CameraExif(true));
    webpChunk("EXIF", exif);
    Bytes webp;
    PutStr(webp, "RIFF");
    PutLe32(webp, static_cast<std::uint32_t>(webpBody.size()));
    Append(webp, webpBody);
    md = ReadBytes(webp, "webp");
    CHECK(md.container == ImageContainer::WebP);
    CHECK_EQ(md.color.iccDescription, std::string("sRGB IEC61966-2.1"));
    CheckCamera(md.exif);
}

TEST_CASE("metadata: HEIF item properties (nclx HLG, pixi 10-bit, Apple gain map) and the Exif item") {
    const Bytes exifTiff = CameraExif(false);
    Bytes exifItem;
    PutBe32(exifItem, 6);
    PutStr(exifItem, std::string_view("Exif\0\0", 6));
    Append(exifItem, exifTiff);

    Bytes infeExif;
    PutBe16(infeExif, 2);  // item id
    PutBe16(infeExif, 0);
    PutStr(infeExif, "Exif");
    infeExif.push_back(0);
    Bytes infeHvc;
    PutBe16(infeHvc, 1);
    PutBe16(infeHvc, 0);
    PutStr(infeHvc, "hvc1");
    infeHvc.push_back(0);
    Bytes iinfPayload;
    PutBe16(iinfPayload, 2);
    Append(iinfPayload, FullBox("infe", 2, infeHvc));
    Append(iinfPayload, FullBox("infe", 2, infeExif));
    const Bytes iinf = FullBox("iinf", 0, iinfPayload);

    Bytes nclx;
    PutStr(nclx, "nclx");
    PutBe16(nclx, 9);
    PutBe16(nclx, 18);
    PutBe16(nclx, 9);
    nclx.push_back(0x80);
    Bytes pixi{3, 10, 10, 10};
    Bytes auxc;
    PutStr(auxc, "urn:com:apple:photo:2020:aux:hdrgainmap");
    auxc.push_back(0);
    Bytes ipco;
    Append(ipco, Box("colr", nclx));
    Append(ipco, FullBox("pixi", 0, pixi));
    Append(ipco, FullBox("auxC", 0, auxc));
    const Bytes iprp = Box("iprp", Box("ipco", ipco));

    // iloc v0: offset_size 4, length_size 4, base_offset_size 0; offset patched below.
    auto makeIloc = [&](std::uint32_t exifOffset) {
        Bytes p{0x44, 0x00};
        PutBe16(p, 1);
        PutBe16(p, 2);  // item id
        PutBe16(p, 0);  // data ref
        PutBe16(p, 1);  // extents
        PutBe32(p, exifOffset);
        PutBe32(p, static_cast<std::uint32_t>(exifItem.size()));
        return FullBox("iloc", 0, p);
    };
    Bytes ftyp;
    PutStr(ftyp, "heic");
    PutBe32(ftyp, 0);
    PutStr(ftyp, "mif1heic");
    const Bytes ftypBox = Box("ftyp", ftyp);
    Bytes metaPayload;
    Append(metaPayload, iinf);
    Append(metaPayload, makeIloc(0));
    Append(metaPayload, iprp);
    const std::size_t metaSize = FullBox("meta", 0, metaPayload).size();
    const auto exifOffset = static_cast<std::uint32_t>(ftypBox.size() + metaSize + 8);
    metaPayload.clear();
    Append(metaPayload, iinf);
    Append(metaPayload, makeIloc(exifOffset));
    Append(metaPayload, iprp);
    Bytes heif = ftypBox;
    Append(heif, FullBox("meta", 0, metaPayload));
    Append(heif, Box("mdat", exifItem));

    const ImageMetadata md = ReadBytes(heif, "heic");
    CHECK(md.container == ImageContainer::Heif);
    CHECK_EQ(md.color.space, std::string("bt2020"));
    CHECK_EQ(md.color.transfer, std::string("hlg"));
    CHECK_EQ(md.color.bitsPerSample, 10u);
    CHECK(md.color.gainMap);
    CheckCamera(md.exif);
}

TEST_CASE("metadata: CR3 CMT boxes and RAF embedded JPEG") {
    TiffBuilder ifd0(true);
    const int a = ifd0.AddIfd();
    ifd0.Ascii(a, 0x010F, "Canon");
    ifd0.Ascii(a, 0x0110, "Canon EOS R6");
    TiffBuilder exif(true);
    const int b = exif.AddIfd();
    exif.Rational(b, 0x829A, {{1, 1000}});
    exif.Short(b, 0x8827, {3200});
    static constexpr std::uint8_t kUuid[16] = {0x85, 0xc0, 0xb6, 0x87, 0x82, 0x0f, 0x11, 0xe0,
                                               0x81, 0x11, 0xf4, 0xce, 0x46, 0x2b, 0x6a, 0x48};
    const Bytes uuid(std::begin(kUuid), std::end(kUuid));
    Bytes uuidPayload = uuid;
    Append(uuidPayload, Box("CMT1", ifd0.Build()));
    Append(uuidPayload, Box("CMT2", exif.Build()));
    Bytes ftyp;
    PutStr(ftyp, "crx ");
    PutBe32(ftyp, 1);
    PutStr(ftyp, "crx isom");
    Bytes cr3 = Box("ftyp", ftyp);
    Append(cr3, Box("moov", Box("uuid", uuidPayload)));
    ImageMetadata md = ReadBytes(cr3, "cr3");
    CHECK(md.raw);
    CHECK_EQ(md.containerName, std::string("CR3"));
    CHECK_EQ(md.exif.model, std::string("Canon EOS R6"));
    REQUIRE(md.exif.exposureTime && md.exif.iso);
    CHECK_NEAR(*md.exif.exposureTime, 0.001, 1e-12);
    CHECK_EQ(*md.exif.iso, 3200u);

    Bytes raf;
    PutStr(raf, "FUJIFILMCCD-RAW 0201FF383501");
    raf.resize(84, 0);
    PutBe32(raf, 100);
    PutBe32(raf, 0);
    raf.resize(100, 0);
    Append(raf, MakeJpeg(CameraExif(false), {}, false));
    md = ReadBytes(raf, "raf");
    CHECK(md.raw);
    CHECK_EQ(md.containerName, std::string("RAF"));
    CheckCamera(md.exif);
}

TEST_CASE("metadata: PSB resources (ICC + Exif) without reading the layer section") {
    Bytes psd;
    PutStr(psd, "8BPS");
    PutBe16(psd, 2);  // PSB
    psd.resize(psd.size() + 6, 0);
    PutBe16(psd, 3);
    PutBe32(psd, 4000);
    PutBe32(psd, 6000);
    PutBe16(psd, 16);
    PutBe16(psd, 3);
    PutBe32(psd, 0);  // colour mode data
    Bytes resources;
    auto resource = [&](std::uint16_t id, const Bytes& data) {
        PutStr(resources, "8BIM");
        PutBe16(resources, id);
        resources.push_back(0);  // empty Pascal name
        resources.push_back(0);  // pad to even
        PutBe32(resources, static_cast<std::uint32_t>(data.size()));
        Append(resources, data);
        if (data.size() & 1u) {
            resources.push_back(0);
        }
    };
    resource(0x03ED, Bytes(16, 0));
    resource(0x040F, IccWithDescription("Adobe RGB (1998)", false));
    resource(0x0422, CameraExif(false));
    PutBe32(psd, static_cast<std::uint32_t>(resources.size()));
    Append(psd, resources);
    const std::size_t headerBytes = psd.size();
    psd.resize(psd.size() + (4u << 20), 0x5A);  // 4 MiB "layer section" that must never be read

    CountingSource src(psd);
    const ImageMetadata md = ReadImageMetadata(src, "psb");
    CHECK(md.container == ImageContainer::Psb);
    CHECK_EQ(md.color.bitsPerSample, 16u);
    CHECK_EQ(md.color.iccDescription, std::string("Adobe RGB (1998)"));
    CheckCamera(md.exif);
    CHECK(src.bytesRead < headerBytes + 4096);
}

TEST_CASE("metadata: FITS and JPEG XL (naked codestream and container with an Exif box)") {
    const std::string fits = FitsHeaderText({FitsCardText("SIMPLE", "T"), FitsCardText("BITPIX", "-32"),
                                             FitsCardText("NAXIS", "2"), FitsCardText("NAXIS1", "100"),
                                             FitsCardText("NAXIS2", "50"), FitsCardText("OBJECT", "'M42'"),
                                             FitsCardText("EXPTIME", "120")}) +
                             std::string(2880, '\0');
    ImageMetadata md = ReadBytes(Bytes(fits.begin(), fits.end()), "fits");
    CHECK(md.container == ImageContainer::Fits);
    auto m = Entries(md);
    CHECK_EQ(m["fits.object"], std::string("M42"));
    CHECK_EQ(m["fits.exposure"], std::string("120 s"));
    CHECK_EQ(m["fits.bitpix"], std::string("-32"));
    CHECK_EQ(m["color.bit_depth"], std::string("32f"));
    CHECK_EQ(m["color.space"], std::string("linear"));

    md = ReadBytes(JxlCodestream(), "jxl");
    CHECK(md.container == ImageContainer::JpegXl);
    m = Entries(md);
    CHECK_EQ(m["color.bit_depth"], std::string("16"));
    CHECK_EQ(m["color.space"], std::string("bt2020"));
    CHECK_EQ(m["color.transfer"], std::string("pq"));
    CHECK_EQ(m["hdr.kind"], std::string("pq"));
    CHECK_EQ(m["hdr.intensity_nits"], std::string("1000"));

    Bytes container;
    Append(container, Box("JXL ", Bytes{0x0D, 0x0A, 0x87, 0x0A}));
    Bytes ftyp;
    PutStr(ftyp, "jxl ");
    PutBe32(ftyp, 0);
    PutStr(ftyp, "jxl ");
    Append(container, Box("ftyp", ftyp));
    Bytes exif;
    PutBe32(exif, 0);
    Append(exif, CameraExif(true));
    Append(container, Box("Exif", exif));
    Append(container, Box("jxlc", JxlCodestream()));
    md = ReadBytes(container, "jxl");
    CHECK(md.container == ImageContainer::JpegXl);
    CheckCamera(md.exif);
    CHECK_EQ(md.color.bitsPerSample, 16u);
}

TEST_CASE("metadata: files on disk, unknown and empty inputs") {
    yaiv::test::ScopedTempDir dir("meta");
    const Bytes jpeg = MakeJpeg(CameraExif(true), {}, false, 12);
    const std::string path = dir.Utf8() + "/\xE7\x85\xA7\xE7\x89\x87.JPG";  // 照片.JPG
    {
        std::ofstream f(PathFromUtf8(path), std::ios::binary);
        f.write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
    }
    const ImageMetadata md = ReadImageMetadataFile(path);
    CheckCamera(md.exif);
    CHECK_EQ(md.color.bitsPerSample, 12u);
    CHECK(ReadImageMetadataFile(dir.Utf8() + "/missing.jpg").containerName.empty());
    CHECK(MetadataEntries(ReadBytes(Bytes{})).empty());
    CHECK(MetadataEntries(ReadBytes(Bytes(100, 0x42))).empty());
    CHECK(IsRawExtension("cr3"));
    CHECK(IsRawExtension("dng"));
    CHECK(!IsRawExtension("jpg"));
}

YAIV_TEST_MAIN()
