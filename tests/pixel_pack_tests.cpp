// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: shared pixel packing (BGRA8 / scRGB), resampling, container
// sniffing, new extension groups and image flags.
#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/icc_profile.h"
#include "yaiv/core/image_decoder.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/pixel_pack.h"

using namespace yaiv::core;

namespace {

const std::uint8_t* Px8(const FrameBuffer& f, std::uint32_t x, std::uint32_t y) {
    return reinterpret_cast<const std::uint8_t*>(f.Row(y)) + x * 4u;
}

float PxHalf(const FrameBuffer& f, std::uint32_t x, std::uint32_t y, int c) {
    const auto* p = reinterpret_cast<const std::uint16_t*>(f.Row(y)) + x * 4u;
    return HalfToFloat(p[c]);
}

using Bytes = std::vector<std::uint8_t>;

void Be32(Bytes& b, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) {
        b.push_back(static_cast<std::uint8_t>(v >> s));
    }
}
void S15(Bytes& b, double v) {
    Be32(b, static_cast<std::uint32_t>(static_cast<std::int32_t>(std::lround(v * 65536.0))));
}

Bytes XyzTag(double x, double y, double z) {
    Bytes t = {'X', 'Y', 'Z', ' ', 0, 0, 0, 0};
    S15(t, x);
    S15(t, y);
    S15(t, z);
    return t;
}

Bytes ParaSrgb() {
    Bytes t = {'p', 'a', 'r', 'a', 0, 0, 0, 0, 0, 3, 0, 0};
    for (double v : {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045}) {
        S15(t, v);
    }
    return t;
}

Bytes CurvGamma(double g) {
    Bytes t = {'c', 'u', 'r', 'v', 0, 0, 0, 0, 0, 0, 0, 1};
    const auto v = static_cast<std::uint16_t>(std::lround(g * 256.0));
    t.push_back(static_cast<std::uint8_t>(v >> 8));
    t.push_back(static_cast<std::uint8_t>(v));
    return t;
}

// Minimal ICC: header + tag table + tag data (each tag 4-byte aligned).
Bytes MakeIcc(const char* space, const std::vector<std::pair<const char*, Bytes>>& tags) {
    Bytes body;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> where;
    const std::size_t dataStart = 132 + tags.size() * 12;
    for (const auto& [sig, data] : tags) {
        while (body.size() % 4) {
            body.push_back(0);
        }
        where.emplace_back(static_cast<std::uint32_t>(dataStart + body.size()), static_cast<std::uint32_t>(data.size()));
        body.insert(body.end(), data.begin(), data.end());
    }
    Bytes icc(128, 0);
    std::memcpy(&icc[16], space, 4);
    std::memcpy(&icc[36], "acsp", 4);
    Be32(icc, static_cast<std::uint32_t>(tags.size()));
    for (std::size_t i = 0; i < tags.size(); ++i) {
        icc.insert(icc.end(), tags[i].first, tags[i].first + 4);
        Be32(icc, where[i].first);
        Be32(icc, where[i].second);
    }
    icc.insert(icc.end(), body.begin(), body.end());
    const auto total = static_cast<std::uint32_t>(icc.size());
    icc[0] = static_cast<std::uint8_t>(total >> 24);
    icc[1] = static_cast<std::uint8_t>(total >> 16);
    icc[2] = static_cast<std::uint8_t>(total >> 8);
    icc[3] = static_cast<std::uint8_t>(total);
    return icc;
}

Bytes RgbIcc(const double (&c)[9], const Bytes& trc) {
    return MakeIcc("RGB ", {{"rXYZ", XyzTag(c[0], c[1], c[2])},
                            {"gXYZ", XyzTag(c[3], c[4], c[5])},
                            {"bXYZ", XyzTag(c[6], c[7], c[8])},
                            {"rTRC", trc},
                            {"gTRC", trc},
                            {"bTRC", trc}});
}

PixelView View(const void* data, std::uint32_t w, std::uint32_t h, SampleType t, ColorModel m, bool alpha) {
    PixelView v;
    v.data = data;
    v.width = w;
    v.height = h;
    v.type = t;
    v.model = m;
    v.hasAlpha = alpha;
    v.stride = v.MinStride();
    return v;
}

}  // namespace

TEST_CASE("phase 3b: image flag, decode request defaults and extension groups") {
    CHECK_EQ(static_cast<std::uint32_t>(kImageFlagFits), 1u << 8);
    const DecodeRequest r;
    CHECK(!r.fitsLinear);
    CHECK(r.allowHdrPromotion);

    const ExtensionFilter modern = ExtensionFilter::ModernDefaults();
    for (const char* e : {"jxl", "avif", "heic", "heif", "hif"}) {
        CHECK(modern.ContainsExtension(e));
    }
    const ExtensionFilter fits = ExtensionFilter::FitsDefaults();
    CHECK(fits.Matches("C:/星空/M42.FITS"));
    CHECK(fits.Matches("/data/a.fit"));
    CHECK(fits.Matches("b.fts"));
    CHECK(fits.Matches("C:/星空/M13.FITS.FZ"));
    CHECK(!fits.Matches("c.fitz"));
    for (auto name : {"field.fit.gz", "m31.FiTs.GZ", "moon.fts.gz"}) CHECK(fits.Matches(name));
    for (auto name : {"other.gz", "notfits.gz", "a.tar.gz", "x.fits.gz.txt"}) CHECK(!fits.Matches(name));
    for (auto ext : {"nrw","fff","gpr","crw","srf","sr2","mrw","x3f","dcr","kdc","erf"})
        CHECK(ExtensionFilter::RawDefaults().ContainsExtension(ext));
    CHECK(ExtensionFilter::VectorDefaults().Matches("graph.SVGZ"));
    CHECK(ExtensionFilter::RawDefaults().Matches("C:/相机/Leica.RWL"));
    const ExtensionFilter ps = ExtensionFilter::PhotoshopDefaults();
    CHECK(ps.Matches("Poster.PSD"));
    CHECK(ps.Matches("huge.psb"));
    CHECK_EQ(modern.Extensions().size() + fits.Extensions().size() + ps.Extensions().size(), static_cast<std::size_t>(14));
    // The Phase 1 set is unchanged.
    CHECK(!ExtensionFilter::Phase1Defaults().ContainsExtension("jxl"));
}

TEST_CASE("container sniffing: magic numbers of every supported family") {
    const auto sniff = [](std::vector<std::uint8_t> b) { return SniffImageContainer(b.data(), b.size()); };
    CHECK(sniff({0xFF, 0xD8, 0xFF, 0xE0}) == ImageContainer::Jpeg);
    CHECK(sniff({0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'}) == ImageContainer::Png);
    CHECK(sniff({'G', 'I', 'F', '8', '9', 'a'}) == ImageContainer::Gif);
    CHECK(sniff({'B', 'M', 0, 0}) == ImageContainer::Bmp);
    CHECK(sniff({'I', 'I', 42, 0}) == ImageContainer::Tiff);
    CHECK(sniff({'M', 'M', 0, 42}) == ImageContainer::Tiff);
    CHECK(sniff({'I', 'I', 43, 0}) == ImageContainer::Tiff);  // BigTIFF
    CHECK(sniff({'I', 'I', 0xBC, 1}) == ImageContainer::JpegXr);
    CHECK(sniff({'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'}) == ImageContainer::WebP);
    CHECK(sniff({0xFF, 0x0A, 0x00}) == ImageContainer::JpegXl);
    CHECK(sniff({0, 0, 0, 0x0C, 'J', 'X', 'L', ' ', '\r', '\n', 0x87, '\n'}) == ImageContainer::JpegXl);
    CHECK(sniff({'8', 'B', 'P', 'S', 0, 1}) == ImageContainer::Psd);
    CHECK(sniff({'8', 'B', 'P', 'S', 0, 2}) == ImageContainer::Psb);
    CHECK(sniff({'8', 'B', 'P', 'S', 0, 3}) == ImageContainer::Unknown);
    std::vector<std::uint8_t> fitsHead(80, ' ');
    std::memcpy(fitsHead.data(), "SIMPLE  =                    T", 30);
    CHECK(sniff(fitsHead) == ImageContainer::Fits);
    CHECK(sniff({0, 0, 1, 0, 1, 0}) == ImageContainer::Ico);

    auto ftyp = [](const char* major, std::vector<const char*> compat) {
        std::vector<std::uint8_t> b;
        const auto size = static_cast<std::uint32_t>(16 + 4 * compat.size());
        b = {static_cast<std::uint8_t>(size >> 24), static_cast<std::uint8_t>(size >> 16),
             static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(size), 'f', 't', 'y', 'p'};
        b.insert(b.end(), major, major + 4);
        b.insert(b.end(), {0, 0, 0, 0});
        for (const char* c : compat) {
            b.insert(b.end(), c, c + 4);
        }
        return b;
    };
    CHECK(sniff(ftyp("avif", {"mif1", "miaf"})) == ImageContainer::Avif);
    CHECK(sniff(ftyp("mif1", {"mif1", "avif"})) == ImageContainer::Avif);
    CHECK(sniff(ftyp("heic", {"mif1"})) == ImageContainer::Heif);
    CHECK(sniff(ftyp("mif1", {"heic"})) == ImageContainer::Heif);
    CHECK(sniff(ftyp("isom", {"mp41"})) == ImageContainer::Unknown);
    CHECK(sniff({}) == ImageContainer::Unknown);
    CHECK(SniffImageContainer(nullptr, 10) == ImageContainer::Unknown);
    CHECK(std::string(ImageContainerName(ImageContainer::JpegXl)) == "JPEG XL");
    CHECK(std::string(ImageContainerName(ImageContainer::Unknown)).empty());

    yaiv::test::ScopedTempDir dir("sniff");
    const std::string path = PathToUtf8(dir.Path() / PathFromUtf8("星云 测试.psd"));
    {
        std::ofstream f(PathFromUtf8(path), std::ios::binary);
        f.write("8BPS\0\1", 6);
    }
    CHECK(ProbeImageContainer(path) == ImageContainer::Psd);
    CHECK(ProbeImageContainer(PathToUtf8(dir.Path() / "missing.psd")) == ImageContainer::Unknown);
}

TEST_CASE("PackToBgra8: 8-bit RGB / RGBA (premultiplied) / grey fast paths") {
    const std::uint8_t rgb[] = {255, 0, 0, 10, 20, 30};
    PackResult r = PackToBgra8(View(rgb, 2, 1, SampleType::U8, ColorModel::Rgb, false));
    REQUIRE(r.frame.Valid());
    CHECK(r.frame.Format() == PixelFormat::Bgra8Premultiplied);
    CHECK(!r.hasTransparency);
    CHECK_EQ(Px8(r.frame, 0, 0)[0], 0);
    CHECK_EQ(Px8(r.frame, 0, 0)[2], 255);
    CHECK_EQ(Px8(r.frame, 0, 0)[3], 255);
    CHECK_EQ(Px8(r.frame, 1, 0)[0], 30);
    CHECK_EQ(Px8(r.frame, 1, 0)[2], 10);

    const std::uint8_t rgba[] = {200, 100, 50, 128};
    r = PackToBgra8(View(rgba, 1, 1, SampleType::U8, ColorModel::Rgb, true));
    REQUIRE(r.frame.Valid());
    CHECK(r.hasTransparency);
    CHECK_EQ(Px8(r.frame, 0, 0)[2], (200 * 128 + 127) / 255);
    CHECK_EQ(Px8(r.frame, 0, 0)[0], (50 * 128 + 127) / 255);
    CHECK_EQ(Px8(r.frame, 0, 0)[3], 128);

    const std::uint8_t grey[] = {7, 250};
    r = PackToBgra8(View(grey, 2, 1, SampleType::U8, ColorModel::Gray, false));
    REQUIRE(r.frame.Valid());
    CHECK_EQ(Px8(r.frame, 1, 0)[0], 250);
    CHECK_EQ(Px8(r.frame, 1, 0)[1], 250);
    CHECK_EQ(Px8(r.frame, 1, 0)[2], 250);

    // Padded stride is honoured.
    const std::uint8_t padded[] = {1, 2, 3, 0xEE, 4, 5, 6, 0xEE};
    PixelView pv = View(padded, 1, 2, SampleType::U8, ColorModel::Rgb, false);
    pv.stride = 4;
    r = PackToBgra8(pv);
    REQUIRE(r.frame.Valid());
    CHECK_EQ(Px8(r.frame, 0, 1)[2], 4);
}

TEST_CASE("PackToBgra8: 16-bit rounding, CMYK naive (plain and inverted), linear float") {
    const std::uint16_t g16[] = {65535, 0, 32896};
    PackResult r = PackToBgra8(View(g16, 3, 1, SampleType::U16, ColorModel::Gray, false));
    REQUIRE(r.frame.Valid());
    CHECK_EQ(Px8(r.frame, 0, 0)[0], 255);
    CHECK_EQ(Px8(r.frame, 1, 0)[0], 0);
    CHECK_EQ(Px8(r.frame, 2, 0)[0], 128);

    // CMYK: no ink -> white, full K -> black, full C -> cyan.
    const std::uint8_t cmyk[] = {0, 0, 0, 0, 0, 0, 0, 255, 255, 0, 0, 0};
    r = PackToBgra8(View(cmyk, 3, 1, SampleType::U8, ColorModel::Cmyk, false));
    REQUIRE(r.frame.Valid());
    CHECK_EQ(Px8(r.frame, 0, 0)[2], 255);
    CHECK_EQ(Px8(r.frame, 1, 0)[2], 0);
    CHECK_EQ(Px8(r.frame, 2, 0)[2], 0);    // R
    CHECK_EQ(Px8(r.frame, 2, 0)[1], 255);  // G
    CHECK_EQ(Px8(r.frame, 2, 0)[0], 255);  // B
    PixelView inv = View(cmyk, 3, 1, SampleType::U8, ColorModel::Cmyk, false);
    inv.cmykInverted = true;  // 255 = no ink
    r = PackToBgra8(inv);
    REQUIRE(r.frame.Valid());
    CHECK_EQ(Px8(r.frame, 0, 0)[2], 0);  // 0,0,0,0 inverted = full ink everywhere

    // Linear float 0.5 -> sRGB 188 (0.7354).
    const float lin[] = {0.5f, 0.5f, 0.5f, 2.0f, -1.0f, NAN};
    r = PackToBgra8(View(lin, 2, 1, SampleType::F32, ColorModel::Rgb, false));
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(Px8(r.frame, 0, 0)[0], 188, 1);
    CHECK_EQ(Px8(r.frame, 1, 0)[2], 255);  // clipped
    CHECK_EQ(Px8(r.frame, 1, 0)[1], 0);
    CHECK_EQ(Px8(r.frame, 1, 0)[0], 0);    // NaN -> 0
}

TEST_CASE("PackToScRgb: sRGB, PQ, HLG, P3 primaries and premultiplied alpha") {
    const std::uint8_t white[] = {255, 255, 255, 255, 0, 0, 0, 0};
    PackResult r = PackToScRgb(View(white, 2, 1, SampleType::U8, ColorModel::Rgb, true));
    REQUIRE(r.frame.Valid());
    CHECK(r.frame.Format() == PixelFormat::Rgba16FloatPremultiplied);
    CHECK_NEAR(PxHalf(r.frame, 0, 0, 0), 1.0, 1e-3);
    CHECK_NEAR(PxHalf(r.frame, 0, 0, 3), 1.0, 1e-3);
    CHECK_NEAR(PxHalf(r.frame, 1, 0, 3), 0.0, 1e-6);
    CHECK(r.hasTransparency);

    // PQ full scale = 10000 nits = 125 scRGB.
    const std::uint16_t pq[] = {65535, 65535, 65535};
    PackOptions o;
    o.transfer = TransferFunction::Pq;
    o.primaries = ColorPrimaries::Bt2020;
    r = PackToScRgb(View(pq, 1, 1, SampleType::U16, ColorModel::Rgb, false), o);
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(PxHalf(r.frame, 0, 0, 1), 125.0, 0.2);
    CHECK(r.contentPeakNits > 9000.0f);

    // HLG peak white = 1000 nits = 12.5 scRGB.
    const std::uint16_t hlg[] = {65535, 65535, 65535};
    o.transfer = TransferFunction::Hlg;
    r = PackToScRgb(View(hlg, 1, 1, SampleType::U16, ColorModel::Rgb, false), o);
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(PxHalf(r.frame, 0, 0, 0), 12.5, 0.05);

    // Display P3 pure red lies outside BT.709: negative green / blue survive.
    const std::uint8_t p3red[] = {255, 0, 0};
    PackOptions p3;
    p3.primaries = ColorPrimaries::DisplayP3;
    r = PackToScRgb(View(p3red, 1, 1, SampleType::U8, ColorModel::Rgb, false), p3);
    REQUIRE(r.frame.Valid());
    CHECK(PxHalf(r.frame, 0, 0, 0) > 1.0f);
    CHECK(PxHalf(r.frame, 0, 0, 1) < 0.0f);
    CHECK(NeedsScRgb(TransferFunction::Srgb, ColorPrimaries::DisplayP3));
    CHECK(!NeedsScRgb(TransferFunction::Srgb, ColorPrimaries::Bt709));
    CHECK(NeedsScRgb(TransferFunction::Pq, ColorPrimaries::Bt709));

    // Linear float with an extended range keeps > 1 values.
    const float hdr[] = {4.0f, 0.25f, 0.0f, 0.5f};
    r = PackToScRgb(View(hdr, 1, 1, SampleType::F32, ColorModel::Rgb, true));
    REQUIRE(r.frame.Valid());
    CHECK_NEAR(PxHalf(r.frame, 0, 0, 0), 2.0, 1e-3);  // premultiplied by 0.5
    CHECK_NEAR(PxHalf(r.frame, 0, 0, 3), 0.5, 1e-3);

    // Premultiplied input is un-premultiplied before the transfer.
    const std::uint8_t pm[] = {64, 64, 64, 128};
    PixelView pmv = View(pm, 1, 1, SampleType::U8, ColorModel::Rgb, true);
    pmv.alphaPremultiplied = true;
    r = PackToScRgb(pmv);
    REQUIRE(r.frame.Valid());
    const float expected = SrgbToLinear(64.0f / 255.0f / (128.0f / 255.0f)) * (128.0f / 255.0f);
    CHECK_NEAR(PxHalf(r.frame, 0, 0, 0), expected, 2e-3);
}

TEST_CASE("16-bit PNG scanlines preserve PQ colour, alpha and peak when reusing a frame") {
    for (const bool alpha : {false, true}) {
        constexpr std::uint32_t width = 17, height = 5;
        const auto channels = alpha ? 4u : 3u;
        const auto stride = width * channels * 2 + 1;  // filter byte, unaligned rows
        Bytes native(stride * height), png(native.size());
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t i = 0; i < width * channels; ++i) {
                const auto offset = y * stride + 1 + 2 * i;
                const auto code = static_cast<std::uint16_t>((i * 1907 + y * 4721) & 65535u);
                std::memcpy(native.data() + offset, &code, 2);
                png[offset] = static_cast<std::uint8_t>(code >> 8);
                png[offset + 1] = static_cast<std::uint8_t>(code);
            }
        }
        PixelView view{native.data() + 1, stride, width, height, SampleType::U16, ColorModel::Rgb, alpha};
        for (auto samples : {0u, 65536u}) {
            PackOptions opt{TransferFunction::Pq, ColorPrimaries::Bt2020};
            opt.hdrPeakSamples = samples;
            view.data = native.data() + 1;
            auto expected = PackToScRgb(view, opt);
            REQUIRE(expected.frame.Valid());
            view.data = png.data() + 1;
            auto dest = FrameBuffer::Allocate(width, height, PixelFormat::Rgba16FloatPremultiplied);
            REQUIRE(dest.Valid());
            auto* original = dest.Data();
            std::memset(original, 0xcc, dest.SizeBytes());
            auto actual = PackToScRgb(view, opt, std::move(dest), std::endian::big);
            REQUIRE(actual.frame.Valid());
            CHECK(actual.frame.Data() == original);
            CHECK_EQ(actual.hasTransparency, alpha);
            CHECK_EQ(actual.contentPeakNits, expected.contentPeakNits);
            CHECK_EQ(std::memcmp(actual.frame.Data(), expected.frame.Data(), expected.frame.SizeBytes()), 0);
            if (alpha) {
                auto input = FrameBuffer::Allocate(width, height, PixelFormat::Rgba16FloatPremultiplied);
                REQUIRE(input.Valid());
                for (std::uint32_t y = 0; y < height; ++y) {
                    std::memcpy(input.Row(y), native.data() + y * stride + 1, input.Stride());
                }
                auto alias = view;
                alias.data = input.Data();
                alias.stride = input.Stride();
                auto converted = PackToScRgb(alias, opt, std::move(input));
                REQUIRE(converted.frame.Valid());
                CHECK(converted.frame.Data() == alias.data);
                CHECK_EQ(converted.contentPeakNits, expected.contentPeakNits);
                CHECK_EQ(std::memcmp(converted.frame.Data(), expected.frame.Data(), expected.frame.SizeBytes()), 0);
            }
            auto wrong = FrameBuffer::Allocate(height, width, PixelFormat::Bgra8Premultiplied);
            actual = PackToScRgb(view, opt, std::move(wrong), std::endian::big);
            REQUIRE(actual.frame.Valid());
            REQUIRE(actual.frame.SizeBytes() == expected.frame.SizeBytes());
            CHECK_EQ(actual.frame.Width(), width);
            CHECK_EQ(std::memcmp(actual.frame.Data(), expected.frame.Data(), expected.frame.SizeBytes()), 0);
        }
    }
}

TEST_CASE("PixelView validation and LinearRowReader") {
    PixelView v;
    CHECK(!v.Valid());
    const std::uint8_t px[] = {0, 0, 0};
    v = View(px, 1, 1, SampleType::U8, ColorModel::Rgb, false);
    CHECK(v.Valid());
    v.stride = 2;  // too small
    CHECK(!v.Valid());
    CHECK(!PackToBgra8(v).frame.Valid());
    CHECK(!PackToScRgb(v).frame.Valid());
    v = View(px, 1u << 29, 1, SampleType::U8, ColorModel::Rgb, false);
    CHECK(!v.Valid());

    const std::uint8_t rgba[] = {255, 128, 0, 255, 0, 0, 0, 0};
    const PixelView rv = View(rgba, 2, 1, SampleType::U8, ColorModel::Rgb, true);
    const LinearRowReader reader(rv, PackOptions{});
    float row[8];
    reader.ReadRow(0, row);
    CHECK_NEAR(row[0], 1.0, 1e-6);
    CHECK_NEAR(row[1], SrgbToLinear(128.0f / 255.0f), 1e-6);
    CHECK_NEAR(row[3], 1.0, 1e-6);
    CHECK_NEAR(row[7], 0.0, 1e-6);
}

TEST_CASE("FitWithin / ResampleArea / DownscaleToFit") {
    auto s = FitWithin(4000, 3000, 1000, 1000);
    CHECK_EQ(s.first, 1000u);
    CHECK_EQ(s.second, 750u);
    s = FitWithin(100, 50, 0, 0);
    CHECK_EQ(s.first, 100u);
    s = FitWithin(100, 50, 400, 400);  // never upscales
    CHECK_EQ(s.first, 100u);
    s = FitWithin(10000, 1, 100, 100);
    CHECK_EQ(s.first, 100u);
    CHECK_EQ(s.second, 1u);  // never 0

    FrameBuffer f = FrameBuffer::Allocate(4, 2, PixelFormat::Bgra8Premultiplied);
    REQUIRE(f.Valid());
    for (std::uint32_t y = 0; y < 2; ++y) {
        auto* row = reinterpret_cast<std::uint8_t*>(f.Row(y));
        for (std::uint32_t x = 0; x < 4; ++x) {
            const std::uint8_t v = x < 2 ? 0 : 200;
            row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = v;
            row[x * 4 + 3] = 255;
        }
    }
    FrameBuffer half = ResampleArea(f, 2, 1);
    REQUIRE(half.Valid());
    CHECK_EQ(Px8(half, 0, 0)[0], 0);
    CHECK_EQ(Px8(half, 1, 0)[0], 200);
    FrameBuffer one = ResampleArea(f, 1, 1);
    REQUIRE(one.Valid());
    CHECK_EQ(Px8(one, 0, 0)[0], 100);
    CHECK_EQ(Px8(one, 0, 0)[3], 255);
    FrameBuffer odd = ResampleArea(f, 3, 1);  // fractional coverage
    REQUIRE(odd.Valid());
    CHECK_EQ(Px8(odd, 1, 0)[0], 100);
    CHECK(!ResampleArea(f, 5, 1).Valid());  // upscale refused
    CHECK(!ResampleArea(f, 0, 1).Valid());

    FrameBuffer h = FrameBuffer::Allocate(2, 2, PixelFormat::Rgba16FloatPremultiplied);
    REQUIRE(h.Valid());
    for (std::uint32_t y = 0; y < 2; ++y) {
        auto* row = reinterpret_cast<std::uint16_t*>(h.Row(y));
        for (std::uint32_t i = 0; i < 8; ++i) {
            row[i] = FloatToHalf(y == 0 ? 8.0f : 0.0f);
        }
    }
    FrameBuffer h1 = ResampleArea(h, 1, 1);
    REQUIRE(h1.Valid());
    CHECK_NEAR(PxHalf(h1, 0, 0, 0), 4.0, 1e-3);

    CHECK(DownscaleToFit(f, 2, 2));
    CHECK_EQ(f.Width(), 2u);
    CHECK_EQ(f.Height(), 1u);
    CHECK(DownscaleToFit(f, 0, 0));  // no-op
    CHECK_EQ(f.Width(), 2u);
}

TEST_CASE("ICC inspection: sRGB / Display P3 / BT.2020 / Adobe RGB, grey, CMYK, malformed") {
    const double srgb[9] = {0.4361, 0.2225, 0.0139, 0.3851, 0.7169, 0.0971, 0.1431, 0.0606, 0.7141};
    const double p3[9] = {0.5151, 0.2412, -0.0011, 0.2920, 0.6922, 0.0419, 0.1571, 0.0666, 0.7841};
    const double bt2020[9] = {0.6734, 0.2790, -0.0019, 0.1656, 0.6753, 0.0300, 0.1251, 0.0456, 0.7970};
    const double adobe[9] = {0.6097, 0.3111, 0.0195, 0.2053, 0.6257, 0.0609, 0.1492, 0.0632, 0.7446};

    Bytes icc = RgbIcc(srgb, ParaSrgb());
    IccSummary s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.valid);
    CHECK(s.colorSpace == IccColorSpace::Rgb);
    CHECK(s.matrixShaper);
    CHECK(s.primaries == ColorPrimaries::Bt709);
    CHECK(s.transfer == TransferFunction::Srgb);
    CHECK(IccIsBuiltinEquivalent(s));
    CHECK(IccIsSrgbEquivalent(s));

    icc = RgbIcc(p3, ParaSrgb());
    s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.primaries == ColorPrimaries::DisplayP3);
    CHECK(IccIsBuiltinEquivalent(s));
    CHECK(!IccIsSrgbEquivalent(s));

    icc = RgbIcc(bt2020, CurvGamma(1.0));
    s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.primaries == ColorPrimaries::Bt2020);
    CHECK(s.transfer == TransferFunction::Linear);
    CHECK(IccIsBuiltinEquivalent(s));

    icc = RgbIcc(adobe, CurvGamma(2.19921875));
    s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.valid);
    CHECK(s.primaries == ColorPrimaries::Unknown);
    CHECK(!IccIsBuiltinEquivalent(s));  // goes through lcms2

    icc = RgbIcc(srgb, CurvGamma(1.8));  // sRGB primaries, Mac gamma: not equivalent
    s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.transfer == TransferFunction::Unknown);
    CHECK(!IccIsBuiltinEquivalent(s));

    // Sampled 'curv' table of the sRGB EOTF.
    Bytes table = {'c', 'u', 'r', 'v', 0, 0, 0, 0};
    Be32(table, 1024);
    for (int i = 0; i < 1024; ++i) {
        const auto v = static_cast<std::uint16_t>(std::lround(SrgbToLinear(static_cast<float>(i) / 1023.0f) * 65535.0f));
        table.push_back(static_cast<std::uint8_t>(v >> 8));
        table.push_back(static_cast<std::uint8_t>(v));
    }
    icc = RgbIcc(srgb, table);
    s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.transfer == TransferFunction::Srgb);

    icc = MakeIcc("GRAY", {{"kTRC", CurvGamma(2.2)}});
    s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.colorSpace == IccColorSpace::Gray);
    CHECK(IccIsSrgbEquivalent(s));

    icc = MakeIcc("CMYK", {{"A2B0", Bytes(32, 0)}});
    s = ParseIccProfile(icc.data(), icc.size());
    CHECK(s.valid);
    CHECK(s.colorSpace == IccColorSpace::Cmyk);
    CHECK(!IccIsBuiltinEquivalent(s));

    icc = RgbIcc(srgb, ParaSrgb());
    for (std::size_t cut = 0; cut < icc.size(); cut += 7) {
        const IccSummary t = ParseIccProfile(icc.data(), cut);
        CHECK(!t.valid || cut >= 132);
    }
    Bytes broken = icc;
    broken[132 + 4] = 0xFF;  // first tag offset far outside
    s = ParseIccProfile(broken.data(), broken.size());
    CHECK(!IccIsBuiltinEquivalent(s));
    CHECK(!ParseIccProfile(nullptr, 0).valid);
}

YAIV_TEST_MAIN()
