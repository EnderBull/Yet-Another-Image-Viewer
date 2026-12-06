// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3A: PNG header / cICP HDR signalling, ICO directory (multi-size icons)
// and the animated WebP RIFF container.
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/utf8.h"
#include "yaiv/core/webp_container.h"

using namespace yaiv::core;

namespace {

using Bytes = std::vector<std::uint8_t>;

void Be32(Bytes& b, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) {
        b.push_back(static_cast<std::uint8_t>((v >> s) & 0xFF));
    }
}

void Le16(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v & 0xFF));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void Le24(Bytes& b, std::uint32_t v) {
    Le16(b, v & 0xFFFF);
    b.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
}

void Le32(Bytes& b, std::uint32_t v) {
    Le16(b, v & 0xFFFF);
    Le16(b, v >> 16);
}

void PngChunk(Bytes& b, const char* type, const Bytes& body) {
    Be32(b, static_cast<std::uint32_t>(body.size()));
    b.insert(b.end(), type, type + 4);
    b.insert(b.end(), body.begin(), body.end());
    Be32(b, 0);  // CRC is not validated by the probe
}

Bytes MakePng(std::uint32_t w, std::uint32_t h, std::uint8_t depth, std::uint8_t colorType, const Bytes* cicp,
              std::size_t paddingChunkBytes = 0) {
    Bytes b = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    Bytes ihdr;
    Be32(ihdr, w);
    Be32(ihdr, h);
    ihdr.insert(ihdr.end(), {depth, colorType, 0, 0, 0});
    PngChunk(b, "IHDR", ihdr);
    if (paddingChunkBytes != 0) {
        PngChunk(b, "zTXt", Bytes(paddingChunkBytes, 0x55));
    }
    if (cicp != nullptr) {
        PngChunk(b, "cICP", *cicp);
    }
    PngChunk(b, "IDAT", Bytes(10, 0));
    PngChunk(b, "IEND", {});
    return b;
}

void Chunk(Bytes& b, const char* fourcc, const Bytes& payload) {
    b.insert(b.end(), fourcc, fourcc + 4);
    Le32(b, static_cast<std::uint32_t>(payload.size()));
    b.insert(b.end(), payload.begin(), payload.end());
    if (payload.size() % 2 != 0) {
        b.push_back(0);
    }
}

Bytes Riff(const Bytes& chunks) {
    Bytes b = {'R', 'I', 'F', 'F'};
    Le32(b, static_cast<std::uint32_t>(chunks.size() + 4));
    b.insert(b.end(), {'W', 'E', 'B', 'P'});
    b.insert(b.end(), chunks.begin(), chunks.end());
    return b;
}

Bytes Anmf(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::uint32_t duration,
           std::uint8_t bits, const Bytes& subChunks) {
    Bytes p;
    Le24(p, x / 2);
    Le24(p, y / 2);
    Le24(p, w - 1);
    Le24(p, h - 1);
    Le24(p, duration);
    p.push_back(bits);
    p.insert(p.end(), subChunks.begin(), subChunks.end());
    return p;
}

std::string WriteFile(yaiv::test::ScopedTempDir& dir, const char* name, const Bytes& bytes) {
    const std::string path = dir.Touch(name);
    std::ofstream out(PathFromUtf8(path), std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return path;
}

}  // namespace

TEST_CASE("png: IHDR + cICP (PQ / HLG BT.2020) detection") {
    const Bytes pq = {9, 16, 0, 1};
    const Bytes png = MakePng(640, 480, 16, 6, &pq);
    const auto info = ParsePngHeader(png.data(), png.size());
    REQUIRE(info.has_value());
    CHECK_EQ(info->width, 640u);
    CHECK_EQ(info->height, 480u);
    CHECK_EQ(static_cast<int>(info->bitDepth), 16);
    CHECK_EQ(static_cast<int>(info->colorType), 6);
    REQUIRE(info->cicp.has_value());
    CHECK(TransferFromCicp(info->cicp->transferCharacteristics) == TransferFunction::Pq);
    CHECK(PrimariesFromCicp(info->cicp->colourPrimaries) == ColorPrimaries::Bt2020);
    CHECK(IsHdrCicp(*info->cicp));

    const Bytes hlg = {9, 18, 0, 1};
    const Bytes png2 = MakePng(8, 8, 16, 2, &hlg);
    const auto info2 = ParsePngHeader(png2.data(), png2.size());
    REQUIRE(info2.has_value() && info2->cicp.has_value());
    CHECK(TransferFromCicp(info2->cicp->transferCharacteristics) == TransferFunction::Hlg);

    const Bytes sdr = {1, 13, 0, 1};
    const Bytes png3 = MakePng(8, 8, 8, 6, &sdr);
    const auto info3 = ParsePngHeader(png3.data(), png3.size());
    REQUIRE(info3.has_value() && info3->cicp.has_value());
    CHECK(!IsHdrCicp(*info3->cicp));
    CHECK(TransferFromCicp(13) == TransferFunction::Srgb);
    CHECK(TransferFromCicp(8) == TransferFunction::Linear);
    CHECK(TransferFromCicp(99) == TransferFunction::Unknown);
    CHECK(PrimariesFromCicp(12) == ColorPrimaries::DisplayP3);
    CHECK(PrimariesFromCicp(1) == ColorPrimaries::Bt709);
    CHECK(PrimariesFromCicp(2) == ColorPrimaries::Unknown);

    const Bytes plain = MakePng(8, 8, 8, 2, nullptr);
    const auto info4 = ParsePngHeader(plain.data(), plain.size());
    REQUIRE(info4.has_value());
    CHECK(!info4->cicp.has_value());
}

TEST_CASE("png: rejects non-PNG / bad IHDR, tolerates truncation, file probe seeks") {
    const Bytes junk = {'G', 'I', 'F', '8', '9', 'a', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!ParsePngHeader(junk.data(), junk.size()).has_value());
    CHECK(!ParsePngHeader(nullptr, 100).has_value());
    const Bytes pq = {9, 16, 0, 1};
    Bytes png = MakePng(3, 2, 16, 6, &pq);
    CHECK(!ParsePngHeader(png.data(), 20).has_value());  // shorter than IHDR
    const auto truncated = ParsePngHeader(png.data(), 8 + 8 + 13 + 4 + 6);
    REQUIRE(truncated.has_value());
    CHECK_EQ(truncated->width, 3u);
    CHECK(!truncated->cicp.has_value());
    Bytes zeroSize = MakePng(0, 2, 8, 6, nullptr);
    CHECK(!ParsePngHeader(zeroSize.data(), zeroSize.size()).has_value());

    yaiv::test::ScopedTempDir dir("png-probe");
    // A 300 KB chunk before cICP: the file probe seeks over it.
    const std::string path = WriteFile(dir, "hdr.png", MakePng(100, 50, 16, 6, &pq, 300000));
    const auto probed = ProbePngFile(path);
    REQUIRE(probed.has_value());
    CHECK_EQ(probed->width, 100u);
    REQUIRE(probed->cicp.has_value());
    CHECK_EQ(static_cast<int>(probed->cicp->transferCharacteristics), 16);
    CHECK(!ProbePngFile(dir.Touch("empty.png")).has_value());
    CHECK(!ProbePngFile(dir.Utf8() + "/missing.png").has_value());
}

TEST_CASE("ico: directory sizes from PNG IHDR / BMP header, largest pick") {
    // 4 entries: 16x16 8bpp BMP, 32x32 32bpp BMP, 256x256 (dir 0) PNG RGBA8, 48x48 4bpp (colorCount only).
    const Bytes png256 = MakePng(256, 256, 8, 6, nullptr);
    auto bmp = [](std::int32_t w, std::int32_t h, std::uint16_t bits) {
        Bytes b;
        Le32(b, 40);
        Le32(b, static_cast<std::uint32_t>(w));
        Le32(b, static_cast<std::uint32_t>(h * 2));
        Le16(b, 1);
        Le16(b, bits);
        b.resize(40 + 16, 0);
        return b;
    };
    const Bytes bmp16 = bmp(16, 16, 8);
    const Bytes bmp32 = bmp(32, 32, 32);
    const Bytes bmp48 = bmp(48, 48, 0);
    const std::vector<const Bytes*> images = {&bmp16, &bmp32, &png256, &bmp48};
    const std::uint8_t dirW[] = {16, 32, 0, 48};
    const std::uint16_t dirBits[] = {8, 32, 0, 0};
    const std::uint8_t dirColors[] = {0, 0, 0, 16};

    Bytes ico;
    Le16(ico, 0);
    Le16(ico, 1);
    Le16(ico, static_cast<std::uint32_t>(images.size()));
    std::uint32_t offset = static_cast<std::uint32_t>(6 + 16 * images.size());
    for (std::size_t i = 0; i < images.size(); ++i) {
        ico.insert(ico.end(), {dirW[i], dirW[i], dirColors[i], 0});
        Le16(ico, 1);
        Le16(ico, dirBits[i]);
        Le32(ico, static_cast<std::uint32_t>(images[i]->size()));
        Le32(ico, offset);
        offset += static_cast<std::uint32_t>(images[i]->size());
    }
    for (const Bytes* img : images) {
        ico.insert(ico.end(), img->begin(), img->end());
    }

    const std::vector<SubImageInfo> entries = ParseIcoDirectory(ico.data(), ico.size());
    REQUIRE(entries.size() == 4);
    CHECK_EQ(entries[0].width, 16u);
    CHECK_EQ(entries[0].bitsPerPixel, 8u);
    CHECK_EQ(entries[1].height, 32u);
    CHECK_EQ(entries[1].bitsPerPixel, 32u);
    CHECK_EQ(entries[2].width, 256u);
    CHECK(entries[2].png);
    CHECK_EQ(entries[2].bitsPerPixel, 32u);
    CHECK_EQ(entries[3].width, 48u);
    CHECK_EQ(entries[3].bitsPerPixel, 4u);  // derived from the 16-colour palette
    CHECK_EQ(entries[3].index, 3u);
    CHECK_EQ(PickLargestSubImage(entries), static_cast<std::size_t>(2));

    yaiv::test::ScopedTempDir dir("ico");
    const std::string path = WriteFile(dir, "app.ico", ico);
    CHECK_EQ(ProbeIcoFile(path).size(), static_cast<std::size_t>(4));

    // Tie on area: higher bit depth wins; empty list -> 0.
    std::vector<SubImageInfo> tie = {{0, 32, 32, 8, false}, {1, 32, 32, 32, false}, {2, 16, 16, 32, false}};
    CHECK_EQ(PickLargestSubImage(tie), static_cast<std::size_t>(1));
    CHECK_EQ(PickLargestSubImage({}), static_cast<std::size_t>(0));

    // Not an icon / truncated directory.
    CHECK(ParseIcoDirectory(png256.data(), png256.size()).empty());
    CHECK(ParseIcoDirectory(ico.data(), 6 + 16).empty());
    Bytes bad = ico;
    bad[2] = 5;  // type
    CHECK(ParseIcoDirectory(bad.data(), bad.size()).empty());
    // Entry with an out-of-range offset still yields the directory size.
    Bytes dangling = ico;
    dangling[6 + 12] = 0xFF;
    dangling[6 + 13] = 0xFF;
    dangling[6 + 14] = 0xFF;
    const auto d = ParseIcoDirectory(dangling.data(), dangling.size());
    REQUIRE(d.size() == 4);
    CHECK_EQ(d[0].width, 16u);
}

TEST_CASE("webp: animated container (VP8X + ANIM + ANMF) and still re-wrap") {
    const Bytes alph = {0x00, 1, 2, 3, 4};
    const Bytes vp8 = {'x', 'x', 'x', 0x9D, 0x01, 0x2A, 10, 0, 8, 0};
    const Bytes vp8l = {0x2F, 0x09, 0xC0, 0x01, 0x10, 0xAA};  // 10 x 8, alpha flag
    Bytes frame0Sub;
    Chunk(frame0Sub, "ALPH", alph);
    Chunk(frame0Sub, "VP8 ", vp8);
    Bytes frame1Sub;
    Chunk(frame1Sub, "VP8L", vp8l);

    Bytes chunks;
    Bytes vp8x = {0x12, 0, 0, 0};  // animation + alpha
    Le24(vp8x, 100 - 1);
    Le24(vp8x, 80 - 1);
    Chunk(chunks, "VP8X", vp8x);
    Bytes anim;
    Le32(anim, 0xFF336699u);
    Le16(anim, 3);
    Chunk(chunks, "ANIM", anim);
    Chunk(chunks, "ANMF", Anmf(10, 20, 10, 8, 70, 0x00, frame0Sub));
    Chunk(chunks, "ANMF", Anmf(0, 0, 10, 8, 0, 0x03, frame1Sub));
    const Bytes file = Riff(chunks);

    const auto info = ParseWebPContainer(file.data(), file.size());
    REQUIRE(info.has_value());
    CHECK(info->animated);
    CHECK(info->hasAlpha);
    CHECK_EQ(info->canvasWidth, 100u);
    CHECK_EQ(info->canvasHeight, 80u);
    CHECK_EQ(info->loopCount, 3u);
    CHECK_EQ(info->backgroundBgra, 0xFF336699u);
    REQUIRE(info->frames.size() == 2);
    CHECK_EQ(info->frames[0].x, 10u);
    CHECK_EQ(info->frames[0].y, 20u);
    CHECK_EQ(info->frames[0].width, 10u);
    CHECK_EQ(info->frames[0].height, 8u);
    CHECK_EQ(info->frames[0].durationMs, 70u);
    CHECK(info->frames[0].blend);
    CHECK(!info->frames[0].disposeToBackground);
    CHECK(!info->frames[1].blend);
    CHECK(info->frames[1].disposeToBackground);

    // ALPH + VP8 -> extended still file with the alpha flag and frame size.
    const Bytes still0 = BuildStillWebP(file.data(), file.size(), info->frames[0]);
    REQUIRE(still0.size() > 30);
    CHECK(std::memcmp(still0.data(), "RIFF", 4) == 0);
    CHECK(std::memcmp(still0.data() + 12, "VP8X", 4) == 0);
    CHECK_EQ(static_cast<int>(still0[20]), 0x10);
    const auto stillInfo = ParseWebPContainer(still0.data(), still0.size());
    REQUIRE(stillInfo.has_value());
    CHECK(!stillInfo->animated);
    CHECK_EQ(stillInfo->canvasWidth, 10u);
    CHECK_EQ(stillInfo->canvasHeight, 8u);
    const std::uint32_t riffSize = still0[4] | (still0[5] << 8) | (still0[6] << 16) | (static_cast<std::uint32_t>(still0[7]) << 24);
    CHECK_EQ(static_cast<std::size_t>(riffSize) + 8, still0.size());

    // VP8L carries its own alpha: simple format.
    const Bytes still1 = BuildStillWebP(file.data(), file.size(), info->frames[1]);
    REQUIRE(still1.size() > 20);
    CHECK(std::memcmp(still1.data() + 12, "VP8L", 4) == 0);
    const auto still1Info = ParseWebPContainer(still1.data(), still1.size());
    REQUIRE(still1Info.has_value());
    CHECK_EQ(still1Info->canvasWidth, 10u);
    CHECK_EQ(still1Info->canvasHeight, 8u);
    CHECK(still1Info->hasAlpha);

    // Frame without bitstream / out of range.
    WebPFrameInfo broken = info->frames[0];
    broken.dataSize = 4;
    CHECK(BuildStillWebP(file.data(), file.size(), broken).empty());
    broken.dataOffset = file.size() + 10;
    CHECK(BuildStillWebP(file.data(), file.size(), broken).empty());
}

TEST_CASE("webp: malformed containers are rejected, still files parse") {
    const Bytes notRiff = {'R', 'I', 'F', 'X', 0, 0, 0, 0, 'W', 'E', 'B', 'P'};
    CHECK(!ParseWebPContainer(notRiff.data(), notRiff.size()).has_value());
    CHECK(!ParseWebPContainer(nullptr, 0).has_value());

    Bytes chunks;
    Bytes vp8x = {0x02, 0, 0, 0};
    Le24(vp8x, 9);
    Le24(vp8x, 9);
    Chunk(chunks, "VP8X", vp8x);
    Chunk(chunks, "ANMF", Bytes(8, 0));  // too small
    CHECK(!ParseWebPContainer(Riff(chunks).data(), Riff(chunks).size()).has_value());

    Bytes overflow;
    Chunk(overflow, "VP8X", vp8x);
    overflow.insert(overflow.end(), {'A', 'N', 'M', 'F', 0xFF, 0xFF, 0xFF, 0x7F});
    const Bytes ov = Riff(overflow);
    CHECK(!ParseWebPContainer(ov.data(), ov.size()).has_value());

    Bytes noFrames;
    Chunk(noFrames, "VP8X", vp8x);
    const Bytes nf = Riff(noFrames);
    CHECK(!ParseWebPContainer(nf.data(), nf.size()).has_value());  // animated without frames

    Bytes outside;
    Chunk(outside, "VP8X", vp8x);
    Bytes sub;
    Chunk(sub, "VP8L", {0x2F, 0, 0, 0, 0});
    Chunk(outside, "ANMF", Anmf(20, 0, 2, 2, 10, 0, sub));
    const Bytes os = Riff(outside);
    CHECK(!ParseWebPContainer(os.data(), os.size()).has_value());

    Bytes lossy;
    Chunk(lossy, "VP8 ", {0, 0, 0, 0x9D, 0x01, 0x2A, 0x40, 0x01, 0xF0, 0x00});
    const Bytes still = Riff(lossy);
    const auto s = ParseWebPContainer(still.data(), still.size());
    REQUIRE(s.has_value());
    CHECK(!s->animated);
    CHECK_EQ(s->canvasWidth, 320u);
    CHECK_EQ(s->canvasHeight, 240u);
}

YAIV_TEST_MAIN()
