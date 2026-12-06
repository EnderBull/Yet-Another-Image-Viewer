// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/jpeg_metadata.h"

#include <algorithm>
#include <cstring>
#include <map>

namespace yaiv::core {

namespace {

constexpr char kExifId[] = "Exif\0";                       // + second NUL (6 bytes total)
constexpr char kXmpId[] = "http://ns.adobe.com/xap/1.0/";  // + NUL (29 bytes)
constexpr char kIccId[] = "ICC_PROFILE";                   // + NUL (12 bytes)
constexpr char kMpfId[] = "MPF";                           // + NUL (4 bytes)
constexpr char kIsoId[] = "urn:iso:std:iso:ts:21496:-1";   // + NUL (28 bytes)
constexpr int kMaxSegments = 8192;

std::uint16_t Be16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

struct TiffReader {
    const std::uint8_t* base;
    std::size_t size;
    bool le;

    bool In(std::size_t off, std::size_t n) const noexcept { return off <= size && n <= size - off; }
    std::uint16_t U16(std::size_t off) const noexcept {
        const std::uint8_t* p = base + off;
        return le ? static_cast<std::uint16_t>(p[0] | (p[1] << 8)) : static_cast<std::uint16_t>((p[0] << 8) | p[1]);
    }
    std::uint32_t U32(std::size_t off) const noexcept {
        const std::uint8_t* p = base + off;
        return le ? (static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                     (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24))
                  : ((static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
                     (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]));
    }
};

bool OpenTiff(const std::uint8_t* tiff, std::size_t size, TiffReader& r) noexcept {
    if (tiff == nullptr || size < 8) {
        return false;
    }
    if (tiff[0] == 'I' && tiff[1] == 'I') {
        r = {tiff, size, true};
    } else if (tiff[0] == 'M' && tiff[1] == 'M') {
        r = {tiff, size, false};
    } else {
        return false;
    }
    return r.U16(2) == 42;
}

bool IsSof(std::uint8_t m) noexcept {
    return m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
}

bool IsStandalone(std::uint8_t m) noexcept {
    return m == 0x01 || (m >= 0xD0 && m <= 0xD9);
}

void ParseMpf(const std::uint8_t* data, std::size_t size, std::size_t tiffStart, std::size_t tiffSize,
              JpegMetadata& out) {
    TiffReader r{};
    if (!OpenTiff(data + tiffStart, tiffSize, r)) {
        return;
    }
    const std::uint32_t ifd = r.U32(4);
    if (!r.In(ifd, 2)) {
        return;
    }
    const std::uint16_t count = r.U16(ifd);
    if (count > 256 || !r.In(ifd + 2, static_cast<std::size_t>(count) * 12)) {
        return;
    }
    std::uint32_t entryCount = 0;
    std::uint32_t entriesOffset = 0;
    std::uint32_t entriesBytes = 0;
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::size_t e = ifd + 2 + static_cast<std::size_t>(i) * 12;
        const std::uint16_t tag = r.U16(e);
        if (tag == 0xB001) {
            entryCount = r.U32(e + 8);
        } else if (tag == 0xB002) {
            entriesBytes = r.U32(e + 4);  // UNDEFINED, count = bytes
            entriesOffset = r.U32(e + 8);
        }
    }
    if (entriesBytes < 16 || !r.In(entriesOffset, entriesBytes)) {
        return;
    }
    std::uint32_t n = entriesBytes / 16;
    if (entryCount != 0) {
        n = std::min(n, entryCount);
    }
    n = std::min<std::uint32_t>(n, 64);
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::size_t e = entriesOffset + static_cast<std::size_t>(i) * 16;
        JpegMpfEntry entry;
        entry.attribute = r.U32(e);
        entry.size = r.U32(e + 4);
        const std::uint32_t rel = r.U32(e + 8);
        entry.dependent1 = r.U16(e + 12);
        entry.dependent2 = r.U16(e + 14);
        // The first image has offset 0 ("this image"); others are relative to
        // the MPF TIFF header.
        entry.offset = rel == 0 ? 0 : static_cast<std::uint64_t>(tiffStart) + rel;
        if (entry.offset > size) {
            continue;
        }
        out.mpf.push_back(entry);
    }
}

}  // namespace

int ParseTiffOrientation(const std::uint8_t* tiff, std::size_t size) noexcept {
    TiffReader r{};
    if (!OpenTiff(tiff, size, r)) {
        return 0;
    }
    const std::uint32_t ifd = r.U32(4);
    if (!r.In(ifd, 2)) {
        return 0;
    }
    const std::uint16_t count = r.U16(ifd);
    if (count > 1024 || !r.In(ifd + 2, static_cast<std::size_t>(count) * 12)) {
        return 0;
    }
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::size_t e = ifd + 2 + static_cast<std::size_t>(i) * 12;
        if (r.U16(e) == 0x0112 && r.U16(e + 2) == 3) {
            const std::uint16_t v = r.U16(e + 8);
            return v >= 1 && v <= 8 ? v : 0;
        }
    }
    return 0;
}

JpegMetadata ParseJpegMetadata(const std::uint8_t* data, std::size_t size) {
    JpegMetadata out;
    if (data == nullptr || size < 4 || data[0] != 0xFF || data[1] != 0xD8) {
        return out;
    }
    std::map<int, std::vector<std::uint8_t>> iccChunks;
    int iccCount = 0;
    bool haveSof = false;
    std::size_t pos = 2;
    for (int segments = 0; segments < kMaxSegments && pos + 2 <= size; ++segments) {
        if (data[pos] != 0xFF) {
            break;  // garbage between segments: stop, keep what we have
        }
        std::uint8_t marker = data[pos + 1];
        std::size_t mpos = pos + 1;
        while (marker == 0xFF && mpos + 1 < size) {  // fill bytes
            ++mpos;
            marker = data[mpos];
        }
        pos = mpos + 1;
        if (IsStandalone(marker)) {
            if (marker == 0xD9) {
                break;
            }
            continue;
        }
        if (pos + 2 > size) {
            break;
        }
        const std::size_t length = Be16(data + pos);
        if (length < 2 || length > size - pos) {
            break;
        }
        const std::uint8_t* body = data + pos + 2;
        const std::size_t bodySize = length - 2;
        if (marker == 0xDA) {
            out.scanOffset = mpos - 1;
            break;
        }
        if (IsSof(marker) && bodySize >= 6 && !haveSof) {
            haveSof = true;
            out.precision = body[0];
            out.height = Be16(body + 1);
            out.width = Be16(body + 3);
            out.components = body[5];
            out.progressive = marker == 0xC2 || marker == 0xC6 || marker == 0xCA || marker == 0xCE;
            out.lossless = marker == 0xC3 || marker == 0xC7 || marker == 0xCB || marker == 0xCF;
            out.arithmetic = marker >= 0xC9;
        } else if (marker == 0xE1) {
            if (bodySize >= 6 && std::memcmp(body, kExifId, 6) == 0 && out.orientation == 0) {
                out.orientation = ParseTiffOrientation(body + 6, bodySize - 6);
            } else if (bodySize >= sizeof(kXmpId) && std::memcmp(body, kXmpId, sizeof(kXmpId)) == 0 &&
                       out.xmp.empty()) {
                out.xmp.assign(reinterpret_cast<const char*>(body + sizeof(kXmpId)), bodySize - sizeof(kXmpId));
            }
        } else if (marker == 0xE2) {
            if (bodySize >= sizeof(kIccId) + 2 && std::memcmp(body, kIccId, sizeof(kIccId)) == 0) {
                const int seq = body[sizeof(kIccId)];
                const int count = body[sizeof(kIccId) + 1];
                if (seq >= 1 && count >= 1 && seq <= count) {
                    if (iccCount == 0) {
                        iccCount = count;
                    }
                    if (count == iccCount && iccChunks.find(seq) == iccChunks.end()) {
                        iccChunks.emplace(seq, std::vector<std::uint8_t>(body + sizeof(kIccId) + 2, body + bodySize));
                    }
                }
            } else if (bodySize >= sizeof(kMpfId) + 8 && std::memcmp(body, kMpfId, sizeof(kMpfId)) == 0 &&
                       out.mpf.empty()) {
                const std::size_t tiffStart = static_cast<std::size_t>(body - data) + sizeof(kMpfId);
                ParseMpf(data, size, tiffStart, bodySize - sizeof(kMpfId), out);
            } else if (bodySize >= sizeof(kIsoId) && std::memcmp(body, kIsoId, sizeof(kIsoId)) == 0 &&
                       out.iso21496.empty()) {
                out.iso21496.assign(body + sizeof(kIsoId), body + bodySize);
            }
        } else if (marker == 0xEE) {
            if (bodySize >= 12 && std::memcmp(body, "Adobe", 5) == 0) {
                out.hasAdobe = true;
                out.adobeTransform = body[11];
            }
        }
        pos += length;
    }
    if (iccCount > 0 && static_cast<int>(iccChunks.size()) == iccCount) {
        for (auto& [seq, chunk] : iccChunks) {
            out.icc.insert(out.icc.end(), chunk.begin(), chunk.end());
        }
    }
    out.valid = haveSof && out.width > 0 && out.height > 0;
    return out;
}

std::size_t FindJpegStreamEnd(const std::uint8_t* data, std::size_t size, std::size_t start) noexcept {
    if (data == nullptr || start > size || size - start < 4 || data[start] != 0xFF || data[start + 1] != 0xD8) {
        return 0;
    }
    std::size_t pos = start + 2;
    bool inScan = false;
    while (pos + 1 < size) {
        if (inScan) {
            // Entropy-coded data: skip until a marker that is not stuffing / RSTn.
            const std::uint8_t* p = static_cast<const std::uint8_t*>(std::memchr(data + pos, 0xFF, size - pos));
            if (p == nullptr) {
                return 0;
            }
            pos = static_cast<std::size_t>(p - data);
            if (pos + 1 >= size) {
                return 0;
            }
            const std::uint8_t next = data[pos + 1];
            if (next == 0x00 || next == 0xFF || (next >= 0xD0 && next <= 0xD7)) {
                pos += next == 0xFF ? 1 : 2;
                continue;
            }
            inScan = false;
            continue;  // re-read the marker below
        }
        if (data[pos] != 0xFF) {
            return 0;
        }
        std::uint8_t marker = data[pos + 1];
        while (marker == 0xFF && pos + 2 < size) {
            ++pos;
            marker = data[pos + 1];
        }
        pos += 2;
        if (marker == 0xD9) {
            return pos;
        }
        if (IsStandalone(marker)) {
            continue;
        }
        if (pos + 2 > size) {
            return 0;
        }
        const std::size_t length = Be16(data + pos);
        if (length < 2 || length > size - pos) {
            return 0;
        }
        pos += length;
        if (marker == 0xDA) {
            inScan = true;
        }
    }
    return 0;
}

}  // namespace yaiv::core
