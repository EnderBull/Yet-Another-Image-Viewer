// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: Photoshop PSD / PSB composite reader.
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/pixel_pack.h"
#include "yaiv/core/psd_decoder.h"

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
void Be64(Bytes& b, std::uint64_t v) {
    Be32(b, static_cast<std::uint32_t>(v >> 32));
    Be32(b, static_cast<std::uint32_t>(v));
}
void Len(Bytes& b, bool wide, std::uint64_t v) {
    if (wide) {
        Be64(b, v);
    } else {
        Be32(b, static_cast<std::uint32_t>(v));
    }
}

// Reference PackBits encoder (literal runs and repeats of up to 128).
Bytes PackBits(const Bytes& row) {
    Bytes out;
    std::size_t i = 0;
    while (i < row.size()) {
        std::size_t run = 1;
        while (i + run < row.size() && run < 128 && row[i + run] == row[i]) {
            ++run;
        }
        if (run >= 2) {
            out.push_back(static_cast<std::uint8_t>(static_cast<std::int8_t>(1 - static_cast<int>(run))));
            out.push_back(row[i]);
            i += run;
            continue;
        }
        std::size_t lit = 1;
        while (i + lit < row.size() && lit < 128 &&
               !(i + lit + 1 < row.size() && row[i + lit] == row[i + lit + 1])) {
            ++lit;
        }
        out.push_back(static_cast<std::uint8_t>(lit - 1));
        out.insert(out.end(), row.begin() + static_cast<std::ptrdiff_t>(i),
                   row.begin() + static_cast<std::ptrdiff_t>(i + lit));
        i += lit;
    }
    return out;
}

struct PsdSpec {
    std::uint16_t version = 1;
    std::uint16_t channels = 3;
    std::uint32_t width = 2;
    std::uint32_t height = 2;
    std::uint16_t depth = 8;
    std::uint16_t mode = 3;
    Bytes colorData;
    std::vector<std::pair<std::uint16_t, Bytes>> resources;
    std::optional<std::int16_t> layerCount;
    std::optional<std::int16_t> lr16Count;
    std::uint16_t compression = 0;
    std::vector<Bytes> planes;  // per channel: height rows of big-endian samples
};

std::size_t RowBytes(const PsdSpec& s) {
    return s.depth == 1 ? (s.width + 7) / 8 : static_cast<std::size_t>(s.width) * (s.depth / 8);
}

Bytes BuildPsd(const PsdSpec& s) {
    const bool wide = s.version == 2;
    Bytes b = {'8', 'B', 'P', 'S'};
    Be16(b, s.version);
    b.insert(b.end(), 6, 0);
    Be16(b, s.channels);
    Be32(b, s.height);
    Be32(b, s.width);
    Be16(b, s.depth);
    Be16(b, s.mode);
    Be32(b, static_cast<std::uint32_t>(s.colorData.size()));
    b.insert(b.end(), s.colorData.begin(), s.colorData.end());

    Bytes res;
    for (const auto& [id, data] : s.resources) {
        res.insert(res.end(), {'8', 'B', 'I', 'M'});
        Be16(res, id);
        res.push_back(0);  // empty Pascal name
        res.push_back(0);  // pad to even
        Be32(res, static_cast<std::uint32_t>(data.size()));
        res.insert(res.end(), data.begin(), data.end());
        if (data.size() % 2) {
            res.push_back(0);
        }
    }
    Be32(b, static_cast<std::uint32_t>(res.size()));
    b.insert(b.end(), res.begin(), res.end());

    Bytes lm;
    if (s.layerCount) {
        Len(lm, wide, 2);
        Be16(lm, static_cast<std::uint16_t>(*s.layerCount));
        Be32(lm, 0);  // global layer mask info
    } else if (s.lr16Count) {
        Len(lm, wide, 0);
        Be32(lm, 0);
        lm.insert(lm.end(), {'8', 'B', 'I', 'M', 'L', 'r', '1', '6'});
        Len(lm, wide, 4);
        Be16(lm, static_cast<std::uint16_t>(*s.lr16Count));
        Be16(lm, 0);
    }
    Len(b, wide, lm.size());
    b.insert(b.end(), lm.begin(), lm.end());

    Be16(b, s.compression);
    const std::size_t rowBytes = RowBytes(s);
    if (s.compression == 0) {
        for (const Bytes& p : s.planes) {
            b.insert(b.end(), p.begin(), p.end());
        }
    } else {
        std::vector<Bytes> packed;
        for (const Bytes& p : s.planes) {
            for (std::uint32_t y = 0; y < s.height; ++y) {
                Bytes row(p.begin() + static_cast<std::ptrdiff_t>(y * rowBytes),
                          p.begin() + static_cast<std::ptrdiff_t>((y + 1) * rowBytes));
                packed.push_back(PackBits(row));
            }
        }
        for (const Bytes& r : packed) {
            if (wide) {
                Be32(b, static_cast<std::uint32_t>(r.size()));
            } else {
                Be16(b, static_cast<std::uint32_t>(r.size()));
            }
        }
        for (const Bytes& r : packed) {
            b.insert(b.end(), r.begin(), r.end());
        }
    }
    return b;
}

Bytes Plane(std::uint32_t w, std::uint32_t h, std::uint8_t (*f)(std::uint32_t, std::uint32_t)) {
    Bytes p;
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            p.push_back(f(x, y));
        }
    }
    return p;
}

Bytes Fill(std::size_t n, std::uint8_t v) {
    return Bytes(n, v);
}

const std::uint8_t* Px(const PsdImage& img, std::uint32_t x, std::uint32_t y) {
    return img.pixels.data() + y * img.stride + x * img.View().Channels() * SampleBytes(img.type);
}

// Minimal TIFF block with Orientation = o (EXIF resource 0x0422).
Bytes ExifWithOrientation(std::uint16_t o) {
    Bytes t = {'M', 'M', 0, 42, 0, 0, 0, 8};
    Be16(t, 1);
    Be16(t, 0x0112);
    Be16(t, 3);
    Be32(t, 1);
    Be16(t, o);
    Be16(t, 0);
    Be32(t, 0);
    return t;
}

}  // namespace

TEST_CASE("PackBits: literals, repeats, no-op and hostile input") {
    const Bytes src = {0x02, 'a', 'b', 'c', 0xFE, 'z', 0x80, 0x00, 'q'};
    Bytes dst(7);
    CHECK_EQ(UnpackBits(src, dst), static_cast<std::size_t>(7));
    CHECK(dst == (Bytes{'a', 'b', 'c', 'z', 'z', 'z', 'q'}));
    // Overlong runs are clipped to the row; truncated literals stop safely.
    Bytes small(2);
    CHECK_EQ(UnpackBits(Bytes{0x81, 'x'}, small), static_cast<std::size_t>(2));
    CHECK_EQ(UnpackBits(Bytes{0x7F, 'a'}, small), static_cast<std::size_t>(1));
    CHECK_EQ(UnpackBits(Bytes{0xFF}, small), static_cast<std::size_t>(0));
    CHECK_EQ(UnpackBits(Bytes{}, small), static_cast<std::size_t>(0));
    // Round trip with the reference encoder.
    Bytes row;
    for (int i = 0; i < 1000; ++i) {
        row.push_back(static_cast<std::uint8_t>((i / 7) % 3 == 0 ? 9 : i * 31));
    }
    const Bytes packed = PackBits(row);
    Bytes back(row.size());
    CHECK_EQ(UnpackBits(packed, back), row.size());
    CHECK(back == row);
}

TEST_CASE("PSD: 8-bit RGB raw and RLE decode to the same pixels") {
    PsdSpec s;
    s.width = 3;
    s.height = 2;
    s.planes = {Plane(3, 2, [](std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>(10 * x + y); }),
                Fill(6, 128), Plane(3, 2, [](std::uint32_t x, std::uint32_t) { return static_cast<std::uint8_t>(255 - x); })};
    for (std::uint16_t compression : {std::uint16_t{0}, std::uint16_t{1}}) {
        s.compression = compression;
        const Bytes file = BuildPsd(s);
        const PsdImage img = DecodePsd(file);
        REQUIRE(img.status == PsdStatus::Ok);
        CHECK_EQ(img.width, 3u);
        CHECK_EQ(img.height, 2u);
        CHECK(img.model == ColorModel::Rgb);
        CHECK(img.type == SampleType::U8);
        CHECK(!img.hasAlpha);
        CHECK_EQ(Px(img, 2, 1)[0], 21);
        CHECK_EQ(Px(img, 2, 1)[1], 128);
        CHECK_EQ(Px(img, 2, 1)[2], 253);
        const PackResult packed = PackToBgra8(img.View());
        REQUIRE(packed.frame.Valid());
        CHECK_EQ(reinterpret_cast<const std::uint8_t*>(packed.frame.Row(1))[2 * 4 + 2], 21);
    }
}

TEST_CASE("PSB: version 2 with 64-bit section lengths and 32-bit RLE counts") {
    PsdSpec s;
    s.version = 2;
    s.width = 300;
    s.height = 2;
    s.compression = 1;
    s.layerCount = std::int16_t{-1};
    s.channels = 4;
    s.planes = {Fill(600, 1), Fill(600, 2), Fill(600, 3), Fill(600, 200)};
    const Bytes file = BuildPsd(s);
    const std::optional<PsdInfo> info = ParsePsdInfo(file);
    REQUIRE(info.has_value());
    CHECK_EQ(info->version, 2);
    CHECK(info->mergedTransparency);
    const PsdImage img = DecodePsd(file);
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.hasAlpha);
    CHECK_EQ(Px(img, 299, 1)[3], 200);
    CHECK_EQ(Px(img, 0, 0)[2], 3);
}

TEST_CASE("PSD: extra channels are transparency only with a negative layer count") {
    PsdSpec s;
    s.channels = 4;
    s.planes = {Fill(4, 10), Fill(4, 20), Fill(4, 30), Fill(4, 0)};
    s.layerCount = std::int16_t{0};  // flattened document: channel 4 is a saved selection
    PsdImage img = DecodePsd(BuildPsd(s));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(!img.hasAlpha);
    s.layerCount = std::nullopt;
    s.lr16Count = std::int16_t{-2};  // 16-bit style layers block with merged transparency
    img = DecodePsd(BuildPsd(s));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.hasAlpha);
    CHECK_EQ(Px(img, 1, 1)[3], 0);
    s.version = 2;
    img = DecodePsd(BuildPsd(s));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.hasAlpha);
}

TEST_CASE("PSD: 16-bit grey, 32-bit float RGB, 1-bit bitmap, duotone") {
    PsdSpec g;
    g.mode = 1;
    g.channels = 1;
    g.depth = 16;
    g.width = 2;
    g.height = 1;
    g.planes = {Bytes{0xFF, 0xFF, 0x12, 0x34}};
    PsdImage img = DecodePsd(BuildPsd(g));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.type == SampleType::U16);
    CHECK(img.model == ColorModel::Gray);
    std::uint16_t v = 0;
    std::memcpy(&v, Px(img, 1, 0), 2);
    CHECK_EQ(v, 0x1234);
    g.compression = 1;
    img = DecodePsd(BuildPsd(g));
    REQUIRE(img.status == PsdStatus::Ok);
    std::memcpy(&v, Px(img, 0, 0), 2);
    CHECK_EQ(v, 0xFFFF);

    PsdSpec f;
    f.depth = 32;
    f.width = 1;
    f.height = 1;
    auto beFloat = [](float x) {
        std::uint32_t bits;
        std::memcpy(&bits, &x, 4);
        Bytes b;
        Be32(b, bits);
        return b;
    };
    f.planes = {beFloat(4.0f), beFloat(0.5f), beFloat(NAN)};
    img = DecodePsd(BuildPsd(f));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.type == SampleType::F32);
    CHECK(img.transfer == TransferFunction::Linear);
    float fv[3];
    std::memcpy(fv, Px(img, 0, 0), sizeof(fv));
    CHECK_NEAR(fv[0], 4.0, 1e-6);
    CHECK_NEAR(fv[1], 0.5, 1e-6);
    CHECK_NEAR(fv[2], 0.0, 1e-6);  // NaN sanitised

    PsdSpec bm;
    bm.mode = 0;
    bm.depth = 1;
    bm.channels = 1;
    bm.width = 10;
    bm.height = 1;
    bm.planes = {Bytes{0x80, 0x40}};  // pixel 0 black, pixel 9 black
    img = DecodePsd(BuildPsd(bm));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK_EQ(Px(img, 0, 0)[0], 0);
    CHECK_EQ(Px(img, 1, 0)[0], 255);
    CHECK_EQ(Px(img, 9, 0)[0], 0);

    PsdSpec duo;
    duo.mode = 8;
    duo.channels = 1;
    duo.colorData = Fill(32, 7);
    duo.planes = {Fill(4, 99)};
    img = DecodePsd(BuildPsd(duo));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.model == ColorModel::Gray);
    CHECK_EQ(Px(img, 1, 1)[0], 99);
}

TEST_CASE("PSD: CMYK is stored inverted, Indexed palette + transparency, Lab") {
    PsdSpec c;
    c.mode = 4;
    c.channels = 5;
    c.layerCount = std::int16_t{-1};
    c.width = 1;
    c.height = 1;
    c.planes = {Bytes{255}, Bytes{255}, Bytes{255}, Bytes{0}, Bytes{255}};  // K = 100 % ink
    PsdImage img = DecodePsd(BuildPsd(c));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.model == ColorModel::Cmyk);
    CHECK(img.cmykInverted);
    CHECK(img.hasAlpha);
    PackResult packed = PackToBgra8(img.View());
    REQUIRE(packed.frame.Valid());
    CHECK_EQ(reinterpret_cast<const std::uint8_t*>(packed.frame.Row(0))[2], 0);  // black

    PsdSpec ix;
    ix.mode = 2;
    ix.channels = 1;
    ix.width = 3;
    ix.height = 1;
    ix.colorData = Bytes(768, 0);
    ix.colorData[5] = 250;         // R[5]
    ix.colorData[256 + 5] = 100;   // G[5]
    ix.colorData[512 + 5] = 10;    // B[5]
    ix.resources.push_back({std::uint16_t{0x0417}, Bytes{0, 7}});
    ix.planes = {Bytes{5, 7, 0}};
    img = DecodePsd(BuildPsd(ix));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.model == ColorModel::Rgb);
    CHECK(img.hasAlpha);
    CHECK_EQ(Px(img, 0, 0)[0], 250);
    CHECK_EQ(Px(img, 0, 0)[1], 100);
    CHECK_EQ(Px(img, 0, 0)[2], 10);
    CHECK_EQ(Px(img, 0, 0)[3], 255);
    CHECK_EQ(Px(img, 1, 0)[3], 0);  // transparent index
    ix.colorData.resize(100);
    CHECK(DecodePsd(BuildPsd(ix)).status == PsdStatus::Corrupt);  // palette missing

    PsdSpec lab;
    lab.mode = 9;
    lab.width = 2;
    lab.height = 1;
    lab.planes = {Bytes{255, 0}, Bytes{128, 128}, Bytes{128, 128}};  // L=100 white, L=0 black
    img = DecodePsd(BuildPsd(lab));
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.type == SampleType::F32);
    CHECK(img.transfer == TransferFunction::Linear);
    float w[3];
    std::memcpy(w, Px(img, 0, 0), sizeof(w));
    CHECK_NEAR(w[0], 1.0, 0.02);
    CHECK_NEAR(w[1], 1.0, 0.02);
    CHECK_NEAR(w[2], 1.0, 0.02);
    std::memcpy(w, Px(img, 1, 0), sizeof(w));
    CHECK_NEAR(w[1], 0.0, 0.01);
}

TEST_CASE("PSD: ICC, EXIF orientation and version info resources") {
    PsdSpec s;
    const Bytes icc = {'f', 'a', 'k', 'e', 'I', 'C', 'C'};
    s.resources.push_back({std::uint16_t{0x03ED}, Fill(16, 1)});  // resolution info (ignored)
    s.resources.push_back({std::uint16_t{0x040F}, icc});
    s.resources.push_back({std::uint16_t{0x0422}, ExifWithOrientation(6)});
    s.resources.push_back({std::uint16_t{0x0421}, Bytes{0, 0, 0, 1, 0, 0, 0}});  // hasRealMergedData = 0
    s.planes = {Fill(4, 1), Fill(4, 2), Fill(4, 3)};
    const PsdImage img = DecodePsd(BuildPsd(s));
    REQUIRE(img.status == PsdStatus::NoComposite);
    CHECK(img.info.icc == icc);
    CHECK_EQ(img.info.orientation, 6);
    CHECK(!img.info.hasRealMergedData);
    CHECK(!img.message.empty());
}

TEST_CASE("PSD: decimation keeps every n-th row and column") {
    PsdSpec s;
    s.mode = 1;
    s.channels = 1;
    s.width = 9;
    s.height = 5;
    s.compression = 1;
    s.planes = {Plane(9, 5, [](std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>(x + 10 * y); })};
    PsdDecodeOptions o;
    o.decimation = 4;
    const PsdImage img = DecodePsd(BuildPsd(s), o);
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK_EQ(img.width, 3u);
    CHECK_EQ(img.height, 2u);
    CHECK_EQ(Px(img, 2, 1)[0], 8 + 40);
}

TEST_CASE("PSD: rejects malformed, unsupported and oversized documents") {
    CHECK(DecodePsd(Bytes{}).status == PsdStatus::NotPsd);
    CHECK(DecodePsd(Bytes{'8', 'B', 'P', 'S', 0, 3}).status == PsdStatus::NotPsd);
    PsdSpec s;
    s.planes = {Fill(4, 1), Fill(4, 2), Fill(4, 3)};
    Bytes ok = BuildPsd(s);

    Bytes zip = ok;
    zip[38 + 1] = 2;  // compression field

#if defined(YAIV_HAVE_PSD_ZLIB)
    CHECK(DecodePsd(zip).status == PsdStatus::Corrupt);
#else
    CHECK(DecodePsd(zip).status == PsdStatus::Unsupported);
#endif

    PsdSpec multi = s;
    multi.mode = 7;
    CHECK(DecodePsd(BuildPsd(multi)).status == PsdStatus::NoComposite);

    Bytes truncated(ok.begin(), ok.end() - 3);
    CHECK(DecodePsd(truncated).status == PsdStatus::Corrupt);

    PsdSpec bad = s;
    bad.depth = 12;
    CHECK(DecodePsd(BuildPsd(bad)).status == PsdStatus::Corrupt);
    bad = s;
    bad.width = 30001;  // PSD limit
    CHECK(DecodePsd(BuildPsd(bad)).status == PsdStatus::Corrupt);
    bad = s;
    bad.channels = 2;  // RGB needs 3
    bad.planes.pop_back();
    CHECK(DecodePsd(BuildPsd(bad)).status == PsdStatus::Corrupt);

    PsdDecodeOptions tiny;
    tiny.maxOutputBytes = 8;
    CHECK(DecodePsd(ok, tiny).status == PsdStatus::TooLarge);

    // Header 26 + three empty section lengths = compression field at 38.
    constexpr std::size_t kCompressionAt = 38;
    PsdSpec rle = s;
    rle.compression = 1;
    Bytes broken = BuildPsd(rle);
    REQUIRE(broken[kCompressionAt + 1] == 1);
    broken[kCompressionAt + 2] = 0x7F;  // first RLE row count far past the file end
    broken[kCompressionAt + 3] = 0xFF;
    CHECK(DecodePsd(broken).status == PsdStatus::Corrupt);
    Bytes garbage = BuildPsd(rle);
    for (std::size_t i = kCompressionAt + 2 + 6 * 2; i < garbage.size(); ++i) {
        garbage[i] = 0x81;  // every row: "repeat next byte 128 times" -> clipped, never overflows
    }
    CHECK(DecodePsd(garbage).status == PsdStatus::Ok);

    std::int32_t cancel = 1;
    PsdDecodeOptions cancelled;
    cancelled.cancel = CancellationToken(&cancel);
    CHECK(DecodePsd(ok, cancelled).status == PsdStatus::Cancelled);
}

TEST_CASE("PSD: deterministic mutation fuzzing never reads out of bounds") {
    PsdSpec s;
    s.width = 17;
    s.height = 5;
    s.channels = 4;
    s.layerCount = std::int16_t{-1};
    s.compression = 1;
    s.resources.push_back({std::uint16_t{0x040F}, Fill(40, 3)});
    s.resources.push_back({std::uint16_t{0x0422}, ExifWithOrientation(3)});
    for (int c = 0; c < 4; ++c) {
        s.planes.push_back(Plane(17, 5, [](std::uint32_t x, std::uint32_t y) {
            return static_cast<std::uint8_t>((x * 7 + y * 3) & 0xF0);
        }));
    }
    const Bytes base = BuildPsd(s);
    std::uint32_t seed = 12345;
    auto rnd = [&seed]() {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    int ok = 0;
    for (int iter = 0; iter < 3000; ++iter) {
        Bytes m = base;
        const int edits = 1 + static_cast<int>(rnd() % 6);
        for (int e = 0; e < edits; ++e) {
            m[rnd() % m.size()] = static_cast<std::uint8_t>(rnd());
        }
        if (rnd() % 4 == 0) {
            m.resize(rnd() % m.size());
        }
        PsdDecodeOptions o;
        o.maxOutputBytes = 1u << 20;
        o.decimation = 1 + rnd() % 3;
        const PsdImage img = DecodePsd(m, o);
        if (img.status == PsdStatus::Ok) {
            ++ok;
            CHECK(img.View().Valid());
            CHECK(img.pixels.size() >= img.stride * img.height);
        }
    }
    CHECK(ok > 0);
}

TEST_CASE("PSD: streaming reader skips multi-megabyte layer section and decodes large RLE in parallel") {
    class CountingByteSource final : public IByteSource {
    public:
        explicit CountingByteSource(std::span<const std::uint8_t> d) noexcept : d_(d) {}
        std::uint64_t Size() const noexcept override { return d_.size(); }
        bool Read(std::uint64_t offset, void* dst, std::size_t n) override {
            if (offset > d_.size() || n > d_.size() - offset) {
                return false;
            }
            if (n > 0) {
                std::memcpy(dst, d_.data() + offset, n);
            }
            bytesRead += n;
            return true;
        }
        std::uint64_t bytesRead = 0;

    private:
        std::span<const std::uint8_t> d_;
    };

    // Build a valid PSB with a 4 MiB fake Layer & Mask payload (layerCount = -1).
    Bytes psb = {'8', 'B', 'P', 'S'};
    Be16(psb, 2);  // PSB version 2
    psb.insert(psb.end(), 6, 0);
    Be16(psb, 4);   // RGBA
    Be32(psb, 2);   // height
    Be32(psb, 3);   // width
    Be16(psb, 8);   // depth
    Be16(psb, 3);   // RGB
    Be32(psb, 0);   // colour mode
    Be32(psb, 0);   // resources
    constexpr std::uint64_t kLayerPayload = 4ull << 20;
    const std::uint64_t layerInfoLen = 2 + kLayerPayload;
    const std::uint64_t layerMaskLen = 8 + layerInfoLen + 4;
    Be64(psb, layerMaskLen);
    Be64(psb, layerInfoLen);
    Be16(psb, static_cast<std::uint16_t>(std::int16_t{-1}));
    psb.insert(psb.end(), static_cast<std::size_t>(kLayerPayload), 0xAB);
    Be32(psb, 0);   // global layer mask
    Be16(psb, 0);   // raw composite
    const Bytes pR = {10, 20, 30, 40, 50, 60};
    const Bytes pG = {1, 2, 3, 4, 5, 6};
    const Bytes pB = {100, 110, 120, 130, 140, 150};
    const Bytes pA = {255, 200, 150, 100, 50, 0};
    for (const Bytes* p : {&pR, &pG, &pB, &pA}) {
        psb.insert(psb.end(), p->begin(), p->end());
    }

    CountingByteSource counting(psb);
    const PsdImage img = DecodePsd(counting);
    REQUIRE(img.status == PsdStatus::Ok);
    CHECK(img.hasAlpha);
    CHECK_EQ(Px(img, 2, 1)[0], 60);
    CHECK_EQ(Px(img, 2, 1)[1], 6);
    CHECK_EQ(Px(img, 2, 1)[2], 150);
    CHECK_EQ(Px(img, 2, 1)[3], 0);
    // Must skip virtually the entire 4 MiB layer section (read < 1 KiB total).
    CHECK(counting.bytesRead < 1024);

    // Parallel multi-threaded RLE composite decode (> 2M pixels).
    PsdSpec big;
    big.version = 1;
    big.width = 2048;
    big.height = 1024;
    big.channels = 3;
    big.compression = 1;
    big.planes.resize(3);
    for (int c = 0; c < 3; ++c) {
        big.planes[static_cast<std::size_t>(c)].resize(static_cast<std::size_t>(big.width) * big.height);
        for (std::uint32_t y = 0; y < big.height; ++y) {
            const auto fill = static_cast<std::uint8_t>((y * 3 + static_cast<std::uint32_t>(c) * 41) & 0xFFu);
            std::memset(big.planes[static_cast<std::size_t>(c)].data() + static_cast<std::size_t>(y) * big.width, fill,
                        big.width);
        }
    }
    const Bytes bigFile = BuildPsd(big);
    const PsdImage decoded = DecodePsd(bigFile);
    REQUIRE(decoded.status == PsdStatus::Ok);
    CHECK_EQ(decoded.width, 2048u);
    CHECK_EQ(decoded.height, 1024u);
    for (std::uint32_t y : {0u, 255u, 256u, 511u, 512u, 768u, 1023u}) {
        const std::uint8_t* px = Px(decoded, 1337, y);
        CHECK_EQ(px[0], static_cast<std::uint8_t>((y * 3) & 0xFFu));
        CHECK_EQ(px[1], static_cast<std::uint8_t>((y * 3 + 41) & 0xFFu));
        CHECK_EQ(px[2], static_cast<std::uint8_t>((y * 3 + 82) & 0xFFu));
    }
}

YAIV_TEST_MAIN()
