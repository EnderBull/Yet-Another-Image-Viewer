// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/thumb_blob.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace yaiv::core {
namespace {

constexpr std::uint8_t kOpIndex = 0x00;  // 00xxxxxx
constexpr std::uint8_t kOpDiff = 0x40;   // 01xxxxxx
constexpr std::uint8_t kOpLuma = 0x80;   // 10xxxxxx
constexpr std::uint8_t kOpRun = 0xC0;    // 11xxxxxx (run 1..62)
constexpr std::uint8_t kOpRgb = 0xFE;
constexpr std::uint8_t kOpRgba = 0xFF;
constexpr std::uint8_t kMask2 = 0xC0;
constexpr std::uint64_t kMaxPixels = 1ull << 26;  // 64 Mpx: far beyond any thumbnail

struct Px {
    std::uint8_t b = 0, g = 0, r = 0, a = 255;
    friend bool operator==(const Px&, const Px&) = default;
};

int HashOf(const Px& p) noexcept {
    return (p.r * 3 + p.g * 5 + p.b * 7 + p.a * 11) % 64;
}

void PutU32(std::uint8_t* p, std::uint32_t v) noexcept {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
std::uint32_t GetU32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

constexpr char kBlobMagic[4] = {'Y', 'T', 'B', '1'};

}  // namespace

std::vector<std::uint8_t> QoiEncodeBgra(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> out;
    const std::uint64_t count = static_cast<std::uint64_t>(width) * height;
    if (pixels == nullptr || count == 0 || count > kMaxPixels) {
        return out;
    }
    out.reserve(static_cast<std::size_t>(count) * 2);
    std::array<Px, 64> index{};
    for (Px& p : index) p = Px{0, 0, 0, 0};
    Px prev{};
    int run = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint8_t* s = pixels + i * 4;
        const Px px{s[0], s[1], s[2], s[3]};
        if (px == prev) {
            if (++run == 62) {
                out.push_back(static_cast<std::uint8_t>(kOpRun | (run - 1)));
                run = 0;
            }
            continue;
        }
        if (run > 0) {
            out.push_back(static_cast<std::uint8_t>(kOpRun | (run - 1)));
            run = 0;
        }
        const int h = HashOf(px);
        if (index[static_cast<std::size_t>(h)] == px) {
            out.push_back(static_cast<std::uint8_t>(kOpIndex | h));
        } else {
            index[static_cast<std::size_t>(h)] = px;
            if (px.a == prev.a) {
                const int dr = static_cast<std::int8_t>(static_cast<std::uint8_t>(px.r - prev.r));
                const int dg = static_cast<std::int8_t>(static_cast<std::uint8_t>(px.g - prev.g));
                const int db = static_cast<std::int8_t>(static_cast<std::uint8_t>(px.b - prev.b));
                const int drg = dr - dg;
                const int dbg = db - dg;
                if (dr >= -2 && dr <= 1 && dg >= -2 && dg <= 1 && db >= -2 && db <= 1) {
                    out.push_back(static_cast<std::uint8_t>(kOpDiff | ((dr + 2) << 4) | ((dg + 2) << 2) | (db + 2)));
                } else if (dg >= -32 && dg <= 31 && drg >= -8 && drg <= 7 && dbg >= -8 && dbg <= 7) {
                    out.push_back(static_cast<std::uint8_t>(kOpLuma | (dg + 32)));
                    out.push_back(static_cast<std::uint8_t>(((drg + 8) << 4) | (dbg + 8)));
                } else {
                    out.push_back(kOpRgb);
                    out.push_back(px.r);
                    out.push_back(px.g);
                    out.push_back(px.b);
                }
            } else {
                out.push_back(kOpRgba);
                out.push_back(px.r);
                out.push_back(px.g);
                out.push_back(px.b);
                out.push_back(px.a);
            }
        }
        prev = px;
    }
    if (run > 0) {
        out.push_back(static_cast<std::uint8_t>(kOpRun | (run - 1)));
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> QoiDecodeBgra(std::span<const std::uint8_t> data, std::uint32_t width,
                                                       std::uint32_t height) {
    const std::uint64_t count = static_cast<std::uint64_t>(width) * height;
    if (count == 0 || count > kMaxPixels) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out(static_cast<std::size_t>(count) * 4);
    std::array<Px, 64> index{};
    for (Px& p : index) p = Px{0, 0, 0, 0};
    Px px{};
    std::size_t pos = 0;
    int run = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        if (run > 0) {
            --run;
        } else {
            if (pos >= data.size()) {
                return std::nullopt;
            }
            const std::uint8_t op = data[pos++];
            if (op == kOpRgb) {
                if (pos + 3 > data.size()) return std::nullopt;
                px.r = data[pos];
                px.g = data[pos + 1];
                px.b = data[pos + 2];
                pos += 3;
            } else if (op == kOpRgba) {
                if (pos + 4 > data.size()) return std::nullopt;
                px.r = data[pos];
                px.g = data[pos + 1];
                px.b = data[pos + 2];
                px.a = data[pos + 3];
                pos += 4;
            } else if ((op & kMask2) == kOpIndex) {
                px = index[op & 0x3F];
            } else if ((op & kMask2) == kOpDiff) {
                px.r = static_cast<std::uint8_t>(px.r + ((op >> 4) & 3) - 2);
                px.g = static_cast<std::uint8_t>(px.g + ((op >> 2) & 3) - 2);
                px.b = static_cast<std::uint8_t>(px.b + (op & 3) - 2);
            } else if ((op & kMask2) == kOpLuma) {
                if (pos >= data.size()) return std::nullopt;
                const std::uint8_t b2 = data[pos++];
                const int dg = (op & 0x3F) - 32;
                px.r = static_cast<std::uint8_t>(px.r + dg - 8 + ((b2 >> 4) & 0x0F));
                px.g = static_cast<std::uint8_t>(px.g + dg);
                px.b = static_cast<std::uint8_t>(px.b + dg - 8 + (b2 & 0x0F));
            } else {  // run
                run = op & 0x3F;
            }
            index[static_cast<std::size_t>(HashOf(px))] = px;
        }
        std::uint8_t* d = out.data() + i * 4;
        d[0] = px.b;
        d[1] = px.g;
        d[2] = px.r;
        d[3] = px.a;
    }
    if (run != 0 || pos != data.size()) {
        return std::nullopt;  // trailing garbage / run longer than the image
    }
    return out;
}

std::vector<std::uint8_t> WriteThumbBlob(const ThumbBlobInfo& info, std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> blob(kThumbBlobHeaderSize + payload.size());
    std::uint8_t* p = blob.data();
    std::memcpy(p, kBlobMagic, 4);
    p[4] = static_cast<std::uint8_t>(info.codec);
    PutU32(p + 8, info.flags);
    PutU32(p + 12, info.width);
    PutU32(p + 16, info.height);
    PutU32(p + 20, info.sourceWidth);
    PutU32(p + 24, info.sourceHeight);
    PutU32(p + 28, static_cast<std::uint32_t>(info.exifOrientation));
    const std::size_t nameBytes = std::min<std::size_t>(info.formatName.size(), 15);
    std::memcpy(p + 32, info.formatName.data(), nameBytes);
    if (!payload.empty()) {
        std::memcpy(p + kThumbBlobHeaderSize, payload.data(), payload.size());
    }
    return blob;
}

std::optional<ThumbBlobInfo> ReadThumbBlob(std::span<const std::uint8_t> blob, std::span<const std::uint8_t>* payload) {
    if (blob.size() <= kThumbBlobHeaderSize || std::memcmp(blob.data(), kBlobMagic, 4) != 0) {
        return std::nullopt;
    }
    const std::uint8_t* p = blob.data();
    ThumbBlobInfo info;
    if (p[4] != static_cast<std::uint8_t>(ThumbCodec::Qoi) && p[4] != static_cast<std::uint8_t>(ThumbCodec::Jpeg)) {
        return std::nullopt;
    }
    info.codec = static_cast<ThumbCodec>(p[4]);
    info.flags = GetU32(p + 8);
    info.width = GetU32(p + 12);
    info.height = GetU32(p + 16);
    info.sourceWidth = GetU32(p + 20);
    info.sourceHeight = GetU32(p + 24);
    info.exifOrientation = static_cast<std::int32_t>(GetU32(p + 28));
    if (info.width == 0 || info.height == 0 || static_cast<std::uint64_t>(info.width) * info.height > kMaxPixels) {
        return std::nullopt;
    }
    std::size_t nameBytes = 0;
    while (nameBytes < 16 && p[32 + nameBytes] != 0) {
        ++nameBytes;
    }
    if (nameBytes == 16) {
        return std::nullopt;  // not NUL terminated
    }
    info.formatName.assign(reinterpret_cast<const char*>(p + 32), nameBytes);
    if (payload != nullptr) {
        *payload = blob.subspan(kThumbBlobHeaderSize);
    }
    return info;
}

bool IsOpaqueBgra(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height, std::size_t stride) noexcept {
    if (pixels == nullptr) {
        return false;
    }
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t* row = pixels + y * stride;
        for (std::uint32_t x = 0; x < width; ++x) {
            if (row[x * 4 + 3] != 255) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace yaiv::core
