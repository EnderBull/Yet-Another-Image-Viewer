// SPDX-License-Identifier: GPL-3.0-or-later
#include "extended_decoder.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <span>
#include <vector>
#include "codec_common.h"
#include "wic/wic_decoder.h"
#include "yaiv/core/extension_filter.h"

namespace yaiv::native::codecs {
namespace {
using namespace core;
using Bytes = std::span<const std::uint8_t>;

std::uint16_t Le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t Be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

bool FitsBudget(std::uint32_t w, std::uint32_t h) {
#ifdef YAIV_SHELL_EXTENDED
    constexpr auto maxPixels = 24ull << 20;
#else
    constexpr auto maxPixels = 128ull << 20;
#endif
    return w && h && w <= 65536 && h <= 65536 && std::uint64_t{w} * h <= maxPixels;
}

DecodeResult Finish(const PixelView& pixels, const char* name, const DecodeRequest& request) {
    if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
    DecodedImage image;
    image.formatName = name;
    auto status = PackInto(image, pixels, {}, pixels.type == SampleType::U16, false);
    if (status != DecodeStatus::Ok) return Fail(status, "cannot pack pixels");
    status = FinishFrame(image, 1, pixels.width, pixels.height, request);
    if (status != DecodeStatus::Ok || !ApplyFormatPolicy(image, request))
        return Fail(DecodeStatus::OutOfMemory, "cannot resize image");
    return {DecodeStatus::Ok, std::move(image), {}};
}

DecodeResult Corrupt() { return Fail(DecodeStatus::Corrupt, "invalid or truncated image"); }

// Netpbm's binary variants have a single separator after the last header
// token. Whitespace and '#' after it can be actual pixels.
class NetpbmReader {
public:
    explicit NetpbmReader(Bytes source) : bytes(source) {}
    DecodeResult Decode(const DecodeRequest& request) {
        if (bytes.size() < 4 || bytes[0] != 'P' || bytes[1] < '1' || bytes[1] > '6' ||
            (!Space(bytes[2]) && bytes[2] != '#')) return Corrupt();
        const int kind = bytes[1] - '0';
        const bool mono = kind == 1 || kind == 4;
        const bool ascii = kind <= 3;
        const std::size_t channels = (kind == 3 || kind == 6) ? 3 : 1;
        std::uint32_t width{}, height{}, top = 1;
        if (!Number(width) || !Number(height) || !FitsBudget(width, height) ||
            (!mono && (!Number(top) || !top || top > 65535))) return Corrupt();
        if (!ascii) {
            if (pos >= bytes.size() || !Space(bytes[pos])) return Corrupt();
            if (bytes[pos++] == '\r' && pos < bytes.size() && bytes[pos] == '\n') ++pos;
        }
        const auto cols = width * channels;
        const bool wide = top > 255;
        const auto stride = cols * (wide ? 2u : 1u);
        const auto row = kind == 4 ? (width + 7u) / 8u : ascii ? cols : stride;
        if (row * height > bytes.size() - pos) return Corrupt();
        std::vector<std::uint8_t> small;
        std::vector<std::uint16_t> large;
        const void* data = bytes.data() + pos;
        if (ascii || top != 255) {
            if (wide) large.resize(cols * height);
            else small.resize(cols * height);
            for (std::size_t y = 0; y < height; ++y) {
                if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
                for (std::size_t x = 0; x < cols; ++x) {
                    std::uint32_t v{};
                    if (kind == 1) {
                        Skip();
                        if (pos == bytes.size()) return Corrupt();
                        v = bytes[pos++] - '0';
                    } else if (ascii) {
                        if (!Number(v)) return Corrupt();
                    } else if (mono) {
                        v = (bytes[pos + x / 8] >> (7 - (x % 8))) & 1;
                    } else {
                        v = bytes[pos++];
                        if (wide) v = (v << 8) | bytes[pos++];
                    }
                    if (v > top) return Corrupt();
                    if (mono) v = 1 - v;
                    if (wide) large[y * cols + x] = static_cast<std::uint16_t>((v * 65535u + top / 2) / top);
                    else small[y * cols + x] = static_cast<std::uint8_t>((v * 255u + top / 2) / top);
                }
                if (kind == 4) pos += row;
            }
            data = wide ? static_cast<const void*>(large.data()) : small.data();
        }
        return Finish({data, stride, width, height, wide ? SampleType::U16 : SampleType::U8,
                       channels == 3 ? ColorModel::Rgb : ColorModel::Gray},
                      mono ? "PBM" : channels == 3 ? "PPM" : "PGM", request);
    }
private:
    static bool Space(std::uint8_t c) { return c == ' ' || (c >= 9 && c <= 13); }
    void Skip() {
        while (pos < bytes.size()) {
            if (Space(bytes[pos])) ++pos;
            else if (bytes[pos] == '#') {
                while (pos < bytes.size() && bytes[pos] != '\n' && bytes[pos] != '\r') ++pos;
            } else break;
        }
    }
    bool Number(std::uint32_t& n) {
        Skip();
        const auto* base = reinterpret_cast<const char*>(bytes.data());
        auto r = std::from_chars(base + pos, base + bytes.size(), n);
        pos = r.ptr - base;
        return r.ec == std::errc{} && (pos == bytes.size() || Space(bytes[pos]) || bytes[pos] == '#');
    }
    Bytes bytes;
    std::size_t pos = 2;
};

DecodeResult Qoi(Bytes b, const DecodeRequest& request) {
    if (b.size() < 23 || std::memcmp(b.data(), "qoif", 4) || (b[12] != 3 && b[12] != 4) || b[13] > 1 ||
        Be32(b.data() + b.size() - 8) != 0 || Be32(b.data() + b.size() - 4) != 1) return Corrupt();
    const auto w = Be32(&b[4]), h = Be32(&b[8]);
    const auto count = std::size_t{w} * h;
    const auto end = b.size() - 8;
    if (!FitsBudget(w, h) || (count + 61) / 62 > end - 14) return Corrupt();
    using Color = std::array<std::uint8_t, 4>;
    std::array<Color, 64> table{};
    Color px{0, 0, 0, 255};
    std::vector<Color> pixels(count);
    std::size_t pos = 14;
    for (std::size_t i = 0; i < count;) {
        if (pos == end) return Corrupt();
        if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
        auto op = b[pos++];
        unsigned run = 1;
        if (op >= 254) {
            const auto n = op == 254 ? 3u : 4u;
            if (end - pos < n) return Corrupt();
            std::memcpy(px.data(), b.data() + pos, n);
            pos += n;
        } else if (op < 64) px = table[op];
        else if (op < 128) {
            for (int c = 0; c < 3; ++c)
                px[c] = static_cast<std::uint8_t>(px[c] + ((op >> (4 - 2 * c)) & 3) - 2);
        } else if (op < 192) {
            if (pos == end) return Corrupt();
            const int dg = (op & 63) - 32, mix = b[pos++];
            px[0] = static_cast<std::uint8_t>(px[0] + dg + (mix >> 4) - 8);
            px[1] = static_cast<std::uint8_t>(px[1] + dg);
            px[2] = static_cast<std::uint8_t>(px[2] + dg + (mix & 15) - 8);
        } else run = (op & 63) + 1;
        if (run > count - i) return Corrupt();
        table[(3 * px[0] + 5 * px[1] + 7 * px[2] + 11 * px[3]) % 64] = px;
        std::fill_n(pixels.data() + i, run, px);
        i += run;
    }
    if (pos != end) return Corrupt();
    if (b[13] == 1) {
        std::array<std::uint8_t, 256> lut{};
        for (int i = 0; i < 256; ++i)
            lut[i] = static_cast<std::uint8_t>(LinearToSrgb(i / 255.0f) * 255.0f + 0.5f);
        for (auto& p : pixels) for (int i = 0; i < 3; ++i) p[i] = lut[p[i]];
    }
    return Finish({pixels.data(), w * 4u, w, h, SampleType::U8, ColorModel::Rgb, true}, "QOI", request);
}

DecodeResult Pcx(Bytes b, const DecodeRequest& request) {
    if (b.size() < 129 || b[0] != 10 || b[2] > 1) return Corrupt();
    const std::uint32_t w = Le16(&b[8]) + 1u - Le16(&b[4]), h = Le16(&b[10]) + 1u - Le16(&b[6]);
    const unsigned bits = b[3], planes = b[65], line = Le16(&b[66]);
    const bool rgb = bits == 8 && planes == 3;
    if (!FitsBudget(w, h) || !(bits == 1 || bits == 2 || bits == 4 || bits == 8) || !planes ||
        (!rgb && bits * planes > 4 && !(bits == 8 && planes == 1)) ||
        line < (w * bits + 7) / 8 || line > ((w * bits + 7) / 8 + 1024)) return Corrupt();
    const auto* palette = &b[16];
    if (bits == 8 && !rgb) {
        if (b.size() < 128 + 769 || b[b.size() - 769] != 12) return Corrupt();
        palette = b.data() + b.size() - 768;
        b = b.first(b.size() - 769);
    }
    std::vector<std::uint8_t> row(line * planes);
    if (row.size() * h > (b.size() - 128) * (b[2] ? 32u : 1u)) return Corrupt();
    std::vector<std::uint8_t> pixels(w * h * 3u);
    std::size_t pos = 128;
    for (unsigned y = 0; y < h; ++y) {
        if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
        for (std::size_t i = 0; i < row.size();) {
            if (pos == b.size()) return Corrupt();
            auto v = b[pos++];
            unsigned run = 1;
            if (b[2] && v >= 192) {
                run = v & 63;
                if (!run || run > row.size() - i || pos == b.size()) return Corrupt();
                v = b[pos++];
            }
            std::fill_n(row.data() + i, run, v);
            i += run;
        }
        auto* dst = pixels.data() + 3u * w * y;
        for (unsigned x = 0; x < w; ++x, dst += 3) {
            if (rgb) {
                for (unsigned c = 0; c < 3; ++c) dst[c] = row[c * line + x];
            } else {
                unsigned index = 0;
                for (unsigned p = 0; p < planes; ++p) {
                    const auto byte = row[p * line + x * bits / 8];
                    const auto part = (byte >> (8 - bits - x * bits % 8)) & ((1u << bits) - 1);
                    index |= part << (p * bits);
                }
                std::memcpy(dst, palette + 3 * index, 3);
            }
        }
    }
    return Finish({pixels.data(), w * 3u, w, h}, "PCX", request);
}

#ifndef YAIV_SHELL_EXTENDED
DecodeResult Cursor(std::vector<std::uint8_t>& b, const DecodeRequest& request) {
    if (b.size() < 22 || Le16(b.data()) || Le16(&b[2]) != 2) return Corrupt();
    const auto count = Le16(&b[4]);
    if (!count || count > 256 || b.size() < 6 + 16u * count) return Corrupt();
    // CUR uses the ICO directory layout with hotspot coordinates in place
    // of planes and depth. Only patch the memory copy for WIC.
    b[2] = 1;
    for (unsigned i = 0; i < count; ++i) {
        auto* entry = b.data() + 6 + 16 * i;
        std::uint32_t offset{}, size{};
        std::memcpy(&offset, entry + 12, 4);
        std::memcpy(&size, entry + 8, 4);
        if (offset < 6 + 16u * count || offset > b.size() || size < 16 || size > b.size() - offset)
            return Corrupt();
        entry[4] = 1;
        entry[5] = 0;
        entry[6] = b[offset] == 137 ? 32 : b[offset + 14];
        entry[7] = 0;
    }
    auto result = wic::DecodeMemory(b.data(), b.size(), request, 1);
    if (result.status == DecodeStatus::Ok) result.image.formatName = "CUR";
    return result;
}
#endif
}  // namespace

core::DecodeResult DecodePortableImage(Bytes data, std::string_view ext, const core::DecodeRequest& request) {
    if (ext == "qoi") return Qoi(data, request);
    if (ext == "pcx") return Pcx(data, request);
    return NetpbmReader(data).Decode(request);
}

#ifndef YAIV_SHELL_EXTENDED
core::DecodeResult ExtendedDecoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    const auto ext = core::ExtractExtension(path);
    auto file = ReadAll(path, ext == "cur" ? 32ull << 20 : 1ull << 30);
    if (file.status != core::DecodeStatus::Ok) return Fail(file.status, "cannot read image");
    if (ext == "cur") return Cursor(file.bytes, request);
    return DecodePortableImage(file.bytes, ext, request);
}
#endif

}  // namespace yaiv::native::codecs
