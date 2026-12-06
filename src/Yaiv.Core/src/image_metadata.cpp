// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/image_metadata.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <span>

#include "yaiv/core/color_transfer.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/icc_profile.h"
#include "yaiv/core/utf8.h"

namespace yaiv::core {
namespace {

constexpr std::size_t kMaxIccBytes = 8u << 20;
constexpr std::size_t kMaxXmpScan = 256u << 10;
constexpr int kMaxJpegSegments = 512;
constexpr int kMaxPngChunks = 8192;
constexpr int kMaxBoxes = 4096;
constexpr int kMaxBoxDepth = 6;
constexpr std::size_t kJxlHeaderBytes = 16u << 10;

const std::array<std::uint8_t, 16> kCanonUuid = {0x85, 0xc0, 0xb6, 0x87, 0x82, 0x0f, 0x11, 0xe0,
                                                  0x81, 0x11, 0xf4, 0xce, 0x46, 0x2b, 0x6a, 0x48};

std::uint16_t Be16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}
std::uint32_t Be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}
std::uint64_t Be64(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint64_t>(Be32(p)) << 32) | Be32(p + 4);
}
std::uint32_t Le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

bool ReadAt(IByteSource& src, std::uint64_t offset, void* dst, std::size_t n) {
    return offset <= src.Size() && n <= src.Size() - offset && src.Read(offset, dst, n);
}

std::optional<std::vector<std::uint8_t>> ReadBlock(IByteSource& src, std::uint64_t offset, std::uint64_t length,
                                                   std::size_t cap) {
    if (length == 0 || length > cap || offset > src.Size() || length > src.Size() - offset) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    if (!src.Read(offset, bytes.data(), bytes.size())) {
        return std::nullopt;
    }
    return bytes;
}

void DescribeIcc(ColorInfo& color, const std::vector<std::uint8_t>& icc) {
    color.iccEmbedded = true;
    if (color.iccDescription.empty()) {
        color.iccDescription = IccProfileDescription(icc.data(), icc.size());
    }
}

bool Contains(std::span<const std::uint8_t> hay, std::string_view needle) {
    if (needle.empty() || hay.size() < needle.size()) {
        return false;
    }
    const auto* begin = reinterpret_cast<const char*>(hay.data());
    return std::string_view(begin, hay.size()).find(needle) != std::string_view::npos;
}

void ApplyCicp(ColorInfo& color, const CicpInfo& cicp) {
    color.cicp = cicp;
    switch (cicp.colourPrimaries) {
        case 1: color.space = "srgb"; break;
        case 9: color.space = "bt2020"; break;
        case 11: color.space = "dci-p3"; break;
        case 12: color.space = "display-p3"; break;
        default: break;
    }
    switch (cicp.transferCharacteristics) {
        case 1: case 6: case 14: case 15: color.transfer = "bt709"; break;
        case 4: color.transfer = "gamma2.2"; break;
        case 8: color.transfer = "linear"; break;
        case 13: color.transfer = "srgb"; break;
        case 16: color.transfer = "pq"; break;
        case 18: color.transfer = "hlg"; break;
        default: break;
    }
}

// ---- JPEG ---------------------------------------------------------------------------

void WalkJpeg(IByteSource& src, std::uint64_t base, ImageMetadata& md) {
    std::uint8_t soi[2];
    if (!ReadAt(src, base, soi, 2) || soi[0] != 0xFF || soi[1] != 0xD8) {
        return;
    }
    std::map<int, std::vector<std::uint8_t>> iccChunks;
    int iccTotal = 0;
    std::size_t iccBytes = 0;
    bool exifDone = false;
    std::uint64_t pos = base + 2;
    for (int segment = 0; segment < kMaxJpegSegments; ++segment) {
        std::uint8_t m[2];
        if (!ReadAt(src, pos, m, 2) || m[0] != 0xFF) {
            break;
        }
        std::uint8_t marker = m[1];
        while (marker == 0xFF) {  // fill bytes
            ++pos;
            if (!ReadAt(src, pos + 1, &marker, 1)) {
                return;
            }
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            pos += 2;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            break;
        }
        std::uint8_t lenBytes[2];
        if (!ReadAt(src, pos + 2, lenBytes, 2)) {
            break;
        }
        const std::uint16_t len = Be16(lenBytes);
        if (len < 2) {
            break;
        }
        const std::uint64_t payload = pos + 4;
        const std::uint64_t payloadLen = len - 2u;
        std::array<std::uint8_t, 32> head{};
        const std::size_t headLen = static_cast<std::size_t>(std::min<std::uint64_t>(payloadLen, head.size()));
        if (headLen > 0 && !ReadAt(src, payload, head.data(), headLen)) {
            break;
        }
        const std::string_view headView(reinterpret_cast<const char*>(head.data()), headLen);
        if (marker == 0xE1) {
            if (!exifDone && headLen >= 6 && std::memcmp(head.data(), "Exif\0\0", 6) == 0) {
                exifDone = ParseExifTiff(src, payload + 6, payloadLen - 6, md.exif);
            } else if (headView.starts_with("http://ns.adobe.com/xap/1.0/")) {
                if (auto xmp = ReadBlock(src, payload, std::min<std::uint64_t>(payloadLen, kMaxXmpScan), kMaxXmpScan)) {
                    if (Contains(*xmp, "hdrgm:")) {
                        md.color.gainMap = true;
                    }
                }
            }
        } else if (marker == 0xE2) {
            if (headLen >= 14 && std::memcmp(head.data(), "ICC_PROFILE\0", 12) == 0) {
                const int seq = head[12];
                const int total = head[13];
                if (seq >= 1 && total >= 1 && seq <= total && iccBytes + (payloadLen - 14) <= kMaxIccBytes) {
                    if (auto chunk = ReadBlock(src, payload + 14, payloadLen - 14, kMaxIccBytes)) {
                        iccBytes += chunk->size();
                        iccTotal = std::max(iccTotal, total);
                        iccChunks.emplace(seq, std::move(*chunk));
                    }
                }
            } else if (headView.starts_with("urn:iso:std:iso:ts:21496:-1")) {
                md.color.gainMap = true;
            }
        } else if ((marker >= 0xC0 && marker <= 0xCF) && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            if (headLen >= 1 && md.color.bitsPerSample == 0) {
                md.color.bitsPerSample = head[0];
            }
        }
        pos = payload + payloadLen;
    }
    if (iccTotal > 0 && static_cast<int>(iccChunks.size()) == iccTotal) {
        std::vector<std::uint8_t> icc;
        for (auto& [seq, chunk] : iccChunks) {
            icc.insert(icc.end(), chunk.begin(), chunk.end());
        }
        DescribeIcc(md.color, icc);
    }
}

// ---- TIFF family -----------------------------------------------------------------------

void WalkTiff(IByteSource& src, ImageMetadata& md) {
    ParseExifTiff(src, 0, src.Size(), md.exif);
    if (!md.raw) {
        md.color.bitsPerSample = md.exif.bitsPerSample;
        md.color.floatSamples = md.exif.sampleFormat == 3;
    }
    if (md.exif.iccOffset != 0) {
        if (auto icc = ReadBlock(src, md.exif.iccOffset, md.exif.iccLength, kMaxIccBytes)) {
            DescribeIcc(md.color, *icc);
        }
    }
}

// ---- PNG ------------------------------------------------------------------------------

bool GenericIccName(std::string_view name) {
    const std::string lower = AsciiToLower(name);
    return lower.empty() || lower == "icc" || lower == "icc profile" || lower == "icc_profile" ||
           lower == "embedded profile" || lower == "photoshop icc profile" || lower == "profile";
}

void WalkPng(IByteSource& src, ImageMetadata& md) {
    std::uint64_t pos = 8;
    for (int i = 0; i < kMaxPngChunks; ++i) {
        std::uint8_t h[8];
        if (!ReadAt(src, pos, h, 8)) {
            break;
        }
        const std::uint32_t len = Be32(h);
        const std::string_view type(reinterpret_cast<const char*>(h + 4), 4);
        const std::uint64_t data = pos + 8;
        if (type == "IHDR" && len >= 13) {
            std::uint8_t ihdr[13];
            if (ReadAt(src, data, ihdr, 13)) {
                md.color.bitsPerSample = ihdr[8];
            }
        } else if (type == "cICP" && len >= 4) {
            std::uint8_t c[4];
            if (ReadAt(src, data, c, 4)) {
                CicpInfo cicp;
                cicp.colourPrimaries = c[0];
                cicp.transferCharacteristics = c[1];
                cicp.matrixCoefficients = c[2];
                cicp.fullRange = c[3];
                ApplyCicp(md.color, cicp);
            }
        } else if (type == "sRGB") {
            if (md.color.space.empty()) {
                md.color.space = "srgb";
                md.color.transfer = "srgb";
            }
        } else if (type == "iCCP" && len > 2) {
            std::array<char, 80> name{};
            const std::size_t n = std::min<std::size_t>(len, name.size());
            if (ReadAt(src, data, name.data(), n)) {
                std::size_t nameLen = 0;
                while (nameLen < n && name[nameLen] != '\0') {
                    ++nameLen;
                }
                const std::string profileName(name.data(), nameLen);
                md.color.iccEmbedded = true;
                if (!GenericIccName(profileName) && md.color.iccDescription.empty()) {
                    md.color.iccDescription = profileName;
                }
            }
        } else if (type == "eXIf" && len >= 8) {
            std::uint8_t sig[6];
            std::uint64_t off = data;
            std::uint64_t n = len;
            if (ReadAt(src, data, sig, 6) && std::memcmp(sig, "Exif\0\0", 6) == 0) {
                off += 6;
                n -= 6;
            }
            ParseExifTiff(src, off, n, md.exif);
        } else if (type == "IEND") {
            break;
        }
        pos = data + static_cast<std::uint64_t>(len) + 4;  // + CRC
    }
}

// ---- WebP -----------------------------------------------------------------------------

void WalkWebp(IByteSource& src, ImageMetadata& md) {
    std::uint8_t riff[12];
    if (!ReadAt(src, 0, riff, 12)) {
        return;
    }
    const std::uint64_t end = std::min<std::uint64_t>(src.Size(), static_cast<std::uint64_t>(Le32(riff + 4)) + 8);
    std::uint64_t pos = 12;
    md.color.bitsPerSample = 8;
    for (int i = 0; i < kMaxBoxes && pos + 8 <= end; ++i) {
        std::uint8_t h[8];
        if (!ReadAt(src, pos, h, 8)) {
            break;
        }
        const std::string_view type(reinterpret_cast<const char*>(h), 4);
        const std::uint32_t size = Le32(h + 4);
        const std::uint64_t data = pos + 8;
        if (type == "ICCP") {
            if (auto icc = ReadBlock(src, data, size, kMaxIccBytes)) {
                DescribeIcc(md.color, *icc);
            }
        } else if (type == "EXIF" && size >= 8) {
            std::uint8_t sig[6];
            std::uint64_t off = data;
            std::uint64_t n = size;
            if (ReadAt(src, data, sig, 6) && std::memcmp(sig, "Exif\0\0", 6) == 0) {
                off += 6;
                n -= 6;
            }
            ParseExifTiff(src, off, n, md.exif);
        }
        pos = data + size + (size & 1u);
    }
}

// ---- ISO BMFF (HEIF / AVIF / CR3 / JPEG XL container) -------------------------------------

struct Box {
    std::string type;
    std::uint64_t payload = 0;  // after the header (and largesize / uuid usertype not included)
    std::uint64_t size = 0;     // payload bytes
    std::array<std::uint8_t, 16> uuid{};
};

std::vector<Box> ListBoxes(IByteSource& src, std::uint64_t begin, std::uint64_t end) {
    std::vector<Box> boxes;
    std::uint64_t pos = begin;
    end = std::min(end, src.Size());
    for (int i = 0; i < kMaxBoxes && pos + 8 <= end; ++i) {
        std::uint8_t h[16];
        if (!ReadAt(src, pos, h, 8)) {
            break;
        }
        std::uint64_t size = Be32(h);
        std::uint64_t header = 8;
        if (size == 1) {
            if (!ReadAt(src, pos + 8, h + 8, 8)) {
                break;
            }
            size = Be64(h + 8);
            header = 16;
        } else if (size == 0) {
            size = end - pos;
        }
        if (size < header || size > end - pos) {
            break;
        }
        Box b;
        b.type.assign(reinterpret_cast<const char*>(h + 4), 4);
        b.payload = pos + header;
        b.size = size - header;
        if (b.type == "uuid") {
            if (b.size < 16 || !ReadAt(src, b.payload, b.uuid.data(), 16)) {
                break;
            }
            b.payload += 16;
            b.size -= 16;
        }
        boxes.push_back(b);
        pos += size;
    }
    return boxes;
}

const Box* FindBox(const std::vector<Box>& boxes, std::string_view type) {
    for (const Box& b : boxes) {
        if (b.type == type) {
            return &b;
        }
    }
    return nullptr;
}

struct IlocExtent {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    int method = 0;
};

class SpanReader {
public:
    explicit SpanReader(std::span<const std::uint8_t> d) : d_(d) {}
    bool Has(std::size_t n) const noexcept { return n <= d_.size() - pos_; }
    std::uint64_t U(int bytes) {
        if (bytes == 0) {
            return 0;
        }
        if (bytes < 0 || bytes > 8 || !Has(static_cast<std::size_t>(bytes))) {
            ok_ = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) {
            v = (v << 8) | d_[pos_++];
        }
        return v;
    }
    void Skip(std::size_t n) {
        if (!Has(n)) {
            ok_ = false;
            pos_ = d_.size();
            return;
        }
        pos_ += n;
    }
    bool Ok() const noexcept { return ok_; }
    std::size_t Pos() const noexcept { return pos_; }

private:
    std::span<const std::uint8_t> d_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

std::optional<IlocExtent> FindIlocExtent(const std::vector<std::uint8_t>& iloc, std::uint32_t itemId) {
    SpanReader r(iloc);
    const auto version = static_cast<int>(r.U(1));
    r.Skip(3);
    const auto sizes = static_cast<std::uint8_t>(r.U(1));
    const auto sizes2 = static_cast<std::uint8_t>(r.U(1));
    const int offsetSize = sizes >> 4;
    const int lengthSize = sizes & 0x0F;
    const int baseOffsetSize = sizes2 >> 4;
    const int indexSize = (version == 1 || version == 2) ? (sizes2 & 0x0F) : 0;
    const std::uint64_t count = version < 2 ? r.U(2) : r.U(4);
    for (std::uint64_t i = 0; i < count && r.Ok() && i < 65536; ++i) {
        const std::uint64_t id = version < 2 ? r.U(2) : r.U(4);
        int method = 0;
        if (version == 1 || version == 2) {
            method = static_cast<int>(r.U(2) & 0x0F);
        }
        r.U(2);  // data_reference_index
        const std::uint64_t baseOffset = r.U(baseOffsetSize);
        const std::uint64_t extents = r.U(2);
        std::optional<IlocExtent> first;
        for (std::uint64_t e = 0; e < extents && r.Ok() && e < 4096; ++e) {
            r.U(indexSize);
            const std::uint64_t off = r.U(offsetSize);
            const std::uint64_t len = r.U(lengthSize);
            if (!first) {
                first = IlocExtent{baseOffset + off, len, method};
            }
        }
        if (id == itemId && r.Ok()) {
            return first;
        }
    }
    return std::nullopt;
}

void WalkHeifMeta(IByteSource& src, const Box& meta, ImageMetadata& md) {
    if (meta.size < 4) {
        return;
    }
    const std::vector<Box> children = ListBoxes(src, meta.payload + 4, meta.payload + meta.size);
    std::optional<std::uint32_t> exifItem;
    if (const Box* iinf = FindBox(children, "iinf"); iinf != nullptr && iinf->size >= 6) {
        std::uint8_t v = 0;
        ReadAt(src, iinf->payload, &v, 1);
        const std::uint64_t entriesStart = iinf->payload + 4 + (v == 0 ? 2 : 4);
        for (const Box& infe : ListBoxes(src, entriesStart, iinf->payload + iinf->size)) {
            if (infe.type != "infe" || infe.size < 12) {
                continue;
            }
            std::uint8_t b[16]{};
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(infe.size, sizeof b));
            if (!ReadAt(src, infe.payload, b, n)) {
                continue;
            }
            const int version = b[0];
            if (version < 2) {
                continue;
            }
            std::uint32_t id = 0;
            std::size_t typeAt = 0;
            if (version == 2) {
                id = Be16(b + 4);
                typeAt = 8;
            } else {
                id = Be32(b + 4);
                typeAt = 10;
            }
            if (typeAt + 4 > n) {
                continue;
            }
            const std::string_view type(reinterpret_cast<const char*>(b + typeAt), 4);
            if (type == "Exif" && !exifItem) {
                exifItem = id;
            } else if (type == "tmap") {
                md.color.gainMap = true;
            }
        }
    }
    if (const Box* iprp = FindBox(children, "iprp")) {
        const std::vector<Box> props = ListBoxes(src, iprp->payload, iprp->payload + iprp->size);
        if (const Box* ipco = FindBox(props, "ipco")) {
            bool nclxSeen = false;
            bool iccSeen = false;
            for (const Box& p : ListBoxes(src, ipco->payload, ipco->payload + ipco->size)) {
                if (p.type == "colr" && p.size >= 4) {
                    char kind[4];
                    if (!ReadAt(src, p.payload, kind, 4)) {
                        continue;
                    }
                    const std::string_view k(kind, 4);
                    if (k == "nclx" && p.size >= 11 && !nclxSeen) {
                        std::uint8_t c[7];
                        if (ReadAt(src, p.payload + 4, c, 7)) {
                            CicpInfo cicp;
                            cicp.colourPrimaries = static_cast<std::uint8_t>(Be16(c));
                            cicp.transferCharacteristics = static_cast<std::uint8_t>(Be16(c + 2));
                            cicp.matrixCoefficients = static_cast<std::uint8_t>(Be16(c + 4));
                            cicp.fullRange = static_cast<std::uint8_t>(c[6] >> 7);
                            ApplyCicp(md.color, cicp);
                            nclxSeen = true;
                        }
                    } else if ((k == "prof" || k == "rICC") && !iccSeen) {
                        if (auto icc = ReadBlock(src, p.payload + 4, p.size - 4, kMaxIccBytes)) {
                            DescribeIcc(md.color, *icc);
                            iccSeen = true;
                        }
                    }
                } else if (p.type == "pixi" && p.size >= 6 && md.color.bitsPerSample == 0) {
                    std::uint8_t b[6];
                    if (ReadAt(src, p.payload, b, 6) && b[4] >= 1) {
                        md.color.bitsPerSample = b[5];
                    }
                } else if (p.type == "auxC" && p.size > 4) {
                    if (auto aux = ReadBlock(src, p.payload + 4, std::min<std::uint64_t>(p.size - 4, 256), 256)) {
                        if (Contains(*aux, "hdrgainmap") || Contains(*aux, "gainmap")) {
                            md.color.gainMap = true;
                        }
                    }
                }
            }
        }
    }
    if (exifItem) {
        if (const Box* ilocBox = FindBox(children, "iloc")) {
            if (auto iloc = ReadBlock(src, ilocBox->payload, ilocBox->size, 4u << 20)) {
                if (auto extent = FindIlocExtent(*iloc, *exifItem); extent && extent->length > 4) {
                    std::uint64_t at = extent->offset;
                    bool valid = extent->method == 0;
                    if (extent->method == 1) {
                        if (const Box* idat = FindBox(children, "idat")) {
                            at = idat->payload + extent->offset;
                            valid = extent->offset + extent->length <= idat->size;
                        }
                    }
                    std::uint8_t off[4];
                    if (valid && ReadAt(src, at, off, 4)) {
                        const std::uint64_t tiffOffset = Be32(off);
                        if (tiffOffset + 4 < extent->length) {
                            ParseExifTiff(src, at + 4 + tiffOffset, extent->length - 4 - tiffOffset, md.exif);
                        }
                    }
                }
            }
        }
    }
}

void WalkCanonCr3(IByteSource& src, const Box& moov, ImageMetadata& md) {
    for (const Box& b : ListBoxes(src, moov.payload, moov.payload + moov.size)) {
        if (b.type != "uuid" || b.uuid != kCanonUuid) {
            continue;
        }
        for (const Box& c : ListBoxes(src, b.payload, b.payload + b.size)) {
            if (c.type == "CMT1") {
                ParseExifTiff(src, c.payload, c.size, md.exif, ExifIfdKind::Primary);
            } else if (c.type == "CMT2") {
                ParseExifTiff(src, c.payload, c.size, md.exif, ExifIfdKind::Exif);
            } else if (c.type == "CMT4") {
                ParseExifTiff(src, c.payload, c.size, md.exif, ExifIfdKind::Gps);
            }
        }
        return;
    }
}

void ApplyJxlHeader(ColorInfo& color, const JxlHeaderInfo& jxl) {
    color.bitsPerSample = jxl.bitsPerSample;
    color.floatSamples = jxl.floatSamples;
    if (jxl.intensityTargetNits > 255.5f) {
        color.intensityTargetNits = jxl.intensityTargetNits;
    }
    if (jxl.wantIcc) {
        color.iccEmbedded = true;
        return;
    }
    if (jxl.colorSpace == 1) {
        color.space = "grey";
    } else {
        switch (jxl.primaries) {
            case 1: color.space = "srgb"; break;
            case 9: color.space = "bt2020"; break;
            case 11: color.space = jxl.whitePoint == 11 ? "dci-p3" : "display-p3"; break;
            case 2: color.space = "custom"; break;
            default: break;
        }
    }
    switch (jxl.transfer) {
        case 0: color.transfer = "gamma" + FormatTrimmedDecimal(jxl.gamma > 0.0 ? 1.0 / jxl.gamma : 0.0, 2); break;
        case 1: color.transfer = "bt709"; break;
        case 8: color.transfer = "linear"; break;
        case 13: color.transfer = "srgb"; break;
        case 16: color.transfer = "pq"; break;
        case 17: color.transfer = "dci"; break;
        case 18: color.transfer = "hlg"; break;
        default: break;
    }
}

void ReadJxlCodestream(IByteSource& src, std::uint64_t offset, std::uint64_t available, ImageMetadata& md) {
    const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(available, kJxlHeaderBytes));
    if (auto bytes = ReadBlock(src, offset, n, kJxlHeaderBytes)) {
        if (auto jxl = ParseJxlCodestreamHeader(bytes->data(), bytes->size())) {
            ApplyJxlHeader(md.color, *jxl);
        }
    }
}

void WalkBmff(IByteSource& src, ImageMetadata& md) {
    const std::vector<Box> top = ListBoxes(src, 0, src.Size());
    for (const Box& b : top) {
        if (b.type == "meta") {
            WalkHeifMeta(src, b, md);
        } else if (b.type == "moov") {
            WalkCanonCr3(src, b, md);
        } else if (b.type == "Exif" && b.size > 8) {
            std::uint8_t off[4];
            if (ReadAt(src, b.payload, off, 4)) {
                const std::uint64_t tiffOffset = Be32(off);
                if (tiffOffset + 4 < b.size) {
                    ParseExifTiff(src, b.payload + 4 + tiffOffset, b.size - 4 - tiffOffset, md.exif);
                }
            }
        } else if (b.type == "jxlc") {
            ReadJxlCodestream(src, b.payload, b.size, md);
        } else if (b.type == "jxlp" && b.size > 4 && md.color.bitsPerSample == 0) {
            ReadJxlCodestream(src, b.payload + 4, b.size - 4, md);
        }
    }
}

// ---- PSD / PSB -------------------------------------------------------------------------

void WalkPsd(IByteSource& src, ImageMetadata& md) {
    std::uint8_t h[26];
    if (!ReadAt(src, 0, h, sizeof h)) {
        return;
    }
    md.color.bitsPerSample = Be16(h + 22);
    md.color.floatSamples = md.color.bitsPerSample == 32;
    std::uint8_t len[4];
    std::uint64_t pos = 26;
    if (!ReadAt(src, pos, len, 4)) {
        return;
    }
    pos += 4 + static_cast<std::uint64_t>(Be32(len));  // colour mode data
    if (!ReadAt(src, pos, len, 4)) {
        return;
    }
    const std::uint64_t end = std::min<std::uint64_t>(pos + 4 + Be32(len), src.Size());
    pos += 4;
    for (int i = 0; i < 4096 && pos + 12 <= end; ++i) {
        std::uint8_t r[7];
        if (!ReadAt(src, pos, r, 7)) {
            break;
        }
        if (std::memcmp(r, "8BIM", 4) != 0 && std::memcmp(r, "MeSa", 4) != 0) {
            break;
        }
        const std::uint16_t id = Be16(r + 4);
        std::uint64_t namePadded = 1u + r[6];
        namePadded += namePadded & 1u;
        const std::uint64_t sizeAt = pos + 6 + namePadded;
        std::uint8_t s[4];
        if (!ReadAt(src, sizeAt, s, 4)) {
            break;
        }
        const std::uint64_t size = Be32(s);
        const std::uint64_t data = sizeAt + 4;
        if (size > end - std::min(end, data)) {
            break;
        }
        if (id == 0x040F) {
            if (auto icc = ReadBlock(src, data, size, kMaxIccBytes)) {
                DescribeIcc(md.color, *icc);
            }
        } else if (id == 0x0422 && size >= 8) {
            ParseExifTiff(src, data, size, md.exif);
        }
        pos = data + size + (size & 1u);
    }
}

// ---- FITS ------------------------------------------------------------------------------

void WalkFits(IByteSource& src, ImageMetadata& md) {
    md.fits = ReadFitsHeader(src);
    const FitsSummary s = SummarizeFits(md.fits);
    md.color.bitsPerSample = static_cast<std::uint32_t>(s.bitsPerSample);
    md.color.floatSamples = s.floatingPoint;
    md.color.space = "linear";
}

// ---- RAF ---------------------------------------------------------------------------------

bool WalkRaf(IByteSource& src, ImageMetadata& md) {
    std::uint8_t h[92];
    if (!ReadAt(src, 0, h, sizeof h) || std::memcmp(h, "FUJIFILMCCD-RAW ", 16) != 0) {
        return false;
    }
    const std::uint64_t jpeg = Be32(h + 84);
    WalkJpeg(src, jpeg, md);
    md.containerName = "RAF";
    return true;
}

bool IsBmff(const std::uint8_t* head, std::size_t n) {
    return n >= 12 && std::memcmp(head + 4, "ftyp", 4) == 0;
}

std::string Sanitize(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        const auto u = static_cast<unsigned char>(c);
        out.push_back(u < 0x20 || u == 0x7F ? ' ' : c);
    }
    const auto first = out.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
}

}  // namespace

// ---- JPEG XL codestream header ---------------------------------------------------------

namespace {

class BitReader {
public:
    BitReader(const std::uint8_t* d, std::size_t n) : d_(d), n_(n) {}
    std::uint32_t Bits(int count) {
        std::uint32_t v = 0;
        for (int i = 0; i < count; ++i) {
            if (pos_ >= n_ * 8) {
                ok_ = false;
                return 0;
            }
            const std::uint32_t bit = (d_[pos_ >> 3] >> (pos_ & 7)) & 1u;
            v |= bit << i;
            ++pos_;
        }
        return v;
    }
    bool Bool() { return Bits(1) != 0; }
    bool Ok() const noexcept { return ok_; }

    struct Dist {
        std::uint32_t offset;
        int bits;
    };
    std::uint32_t U32(Dist d0, Dist d1, Dist d2, Dist d3) {
        const Dist d[4] = {d0, d1, d2, d3};
        const Dist& c = d[Bits(2)];
        return c.offset + Bits(c.bits);
    }
    std::uint32_t Enum() { return U32({0, 0}, {1, 0}, {2, 4}, {18, 6}); }
    float F16() { return HalfToFloat(static_cast<std::uint16_t>(Bits(16))); }

private:
    const std::uint8_t* d_;
    std::size_t n_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

using D = BitReader::Dist;

void SkipSizeHeader(BitReader& r, std::uint32_t* width, std::uint32_t* height) {
    const bool small = r.Bool();
    std::uint32_t ysize = 0;
    if (small) {
        ysize = (r.Bits(5) + 1) * 8;
    } else {
        ysize = r.U32({1, 9}, {1, 13}, {1, 18}, {1, 30});
    }
    const std::uint32_t ratio = r.Bits(3);
    std::uint32_t xsize = 0;
    if (ratio == 0) {
        xsize = small ? (r.Bits(5) + 1) * 8 : r.U32({1, 9}, {1, 13}, {1, 18}, {1, 30});
    } else {
        static constexpr std::uint32_t num[8] = {0, 1, 12, 4, 3, 16, 5, 2};
        static constexpr std::uint32_t den[8] = {1, 1, 10, 3, 2, 9, 4, 1};
        xsize = static_cast<std::uint32_t>(static_cast<std::uint64_t>(ysize) * num[ratio] / den[ratio]);
    }
    if (width != nullptr) {
        *width = xsize;
    }
    if (height != nullptr) {
        *height = ysize;
    }
}

void ReadBitDepth(BitReader& r, std::uint32_t& bits, bool& isFloat) {
    isFloat = r.Bool();
    if (!isFloat) {
        bits = r.U32({8, 0}, {10, 0}, {12, 0}, {1, 6});
    } else {
        bits = r.U32({32, 0}, {16, 0}, {24, 0}, {1, 6});
        r.Bits(4);  // exponent bits - 1
    }
}

void SkipCustomXy(BitReader& r) {
    for (int i = 0; i < 2; ++i) {
        r.U32({0, 19}, {524288, 19}, {1048576, 20}, {2097152, 21});
    }
}

}  // namespace

std::optional<JxlHeaderInfo> ParseJxlCodestreamHeader(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 3 || data[0] != 0xFF || data[1] != 0x0A) {
        return std::nullopt;
    }
    BitReader r(data + 2, size - 2);
    JxlHeaderInfo info;
    SkipSizeHeader(r, &info.width, &info.height);
    const bool allDefault = r.Bool();
    if (allDefault) {
        return r.Ok() ? std::optional<JxlHeaderInfo>(info) : std::nullopt;
    }
    const bool extraFields = r.Bool();
    if (extraFields) {
        r.Bits(3);  // orientation - 1
        if (r.Bool()) {
            SkipSizeHeader(r, nullptr, nullptr);  // intrinsic size
        }
        if (r.Bool()) {  // preview
            const bool div8 = r.Bool();
            if (div8) {
                r.U32({16, 0}, {32, 0}, {1, 5}, {33, 9});
            } else {
                r.U32({1, 6}, {65, 8}, {321, 10}, {1345, 12});
            }
            if (r.Bits(3) == 0) {
                if (div8) {
                    r.U32({16, 0}, {32, 0}, {1, 5}, {33, 9});
                } else {
                    r.U32({1, 6}, {65, 8}, {321, 10}, {1345, 12});
                }
            }
        }
        if (r.Bool()) {  // animation
            r.U32({100, 0}, {1000, 0}, {1, 10}, {1, 30});
            r.U32({1, 0}, {1001, 0}, {1, 8}, {1, 10});
            r.U32({0, 0}, {0, 3}, {0, 16}, {0, 32});
            r.Bool();
        }
    }
    ReadBitDepth(r, info.bitsPerSample, info.floatSamples);
    r.Bool();  // modular_16_bit_buffer_sufficient
    info.extraChannels = r.U32({0, 0}, {1, 0}, {2, 4}, {1, 12});
    if (info.extraChannels > 256) {
        return std::nullopt;
    }
    for (std::uint32_t i = 0; i < info.extraChannels && r.Ok(); ++i) {
        const bool defaultAlpha = r.Bool();
        if (defaultAlpha) {
            info.hasAlpha = true;
            continue;
        }
        const std::uint32_t type = r.Enum();
        std::uint32_t bits = 0;
        bool isFloat = false;
        ReadBitDepth(r, bits, isFloat);
        r.U32({0, 0}, {3, 0}, {4, 0}, {1, 3});  // dim_shift
        const std::uint32_t nameLen = r.U32({0, 0}, {0, 4}, {16, 5}, {48, 10});
        for (std::uint32_t c = 0; c < nameLen && r.Ok(); ++c) {
            r.Bits(8);
        }
        if (type == 0) {  // alpha
            info.hasAlpha = true;
            r.Bool();     // alpha_associated
        } else if (type == 2) {  // spot colour
            for (int c = 0; c < 4; ++c) {
                r.Bits(16);
            }
        } else if (type == 5) {  // CFA
            r.U32({1, 0}, {0, 2}, {3, 4}, {19, 8});
        }
    }
    info.xybEncoded = r.Bool();
    // ColorEncoding
    if (!r.Bool()) {
        info.wantIcc = r.Bool();
        info.colorSpace = r.Enum();
        if (!info.wantIcc) {
            if (info.colorSpace != 2) {
                info.whitePoint = r.Enum();
                if (info.whitePoint == 2) {
                    SkipCustomXy(r);
                }
            }
            if (info.colorSpace != 1 && info.colorSpace != 2) {
                info.primaries = r.Enum();
                if (info.primaries == 2) {
                    SkipCustomXy(r);
                    SkipCustomXy(r);
                    SkipCustomXy(r);
                }
            }
            if (r.Bool()) {  // have_gamma
                info.transfer = 0;
                info.gamma = static_cast<double>(r.Bits(24)) / 10000000.0;
            } else {
                info.transfer = r.Enum();
            }
            r.Enum();  // rendering intent
        }
    }
    if (extraFields) {
        // ToneMapping
        if (!r.Bool()) {
            const float intensity = r.F16();
            if (std::isfinite(intensity) && intensity > 0.0f) {
                info.intensityTargetNits = intensity;
            }
        }
    }
    if (!r.Ok()) {
        return std::nullopt;
    }
    return info;
}

// ---- entry points --------------------------------------------------------------------------

bool IsRawExtension(std::string_view ext) noexcept {
    static constexpr std::string_view kRaw[] = {"3fr", "ari", "arw", "bay", "cap", "cr2", "cr3", "crw", "dcr",
                                                "dcs", "dng", "drf", "eip", "erf", "fff", "iiq", "k25", "kdc",
                                                "mdc", "mef", "mos", "mrw", "nef", "nrw", "orf", "pef", "ptx",
                                                "raf", "raw", "rw2", "rwl", "rwz", "sr2", "srf", "srw", "x3f"};
    return std::find(std::begin(kRaw), std::end(kRaw), ext) != std::end(kRaw);
}

ImageMetadata ReadImageMetadata(IByteSource& source, std::string_view extensionHint) {
    ImageMetadata md;
    std::array<std::uint8_t, kSniffBytes> head{};
    const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(source.Size(), head.size()));
    if (n == 0 || !source.Read(0, head.data(), n)) {
        return md;
    }
    const std::string ext = AsciiToLower(extensionHint);
    md.raw = IsRawExtension(ext);
    md.container = SniffImageContainer(head.data(), n);
    md.containerName = ImageContainerName(md.container);

    if (md.raw) {
        std::string upper = ext;
        for (char& c : upper) {
            c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c);
        }
        md.containerName = upper;
    }

    if (WalkRaf(source, md)) {
        md.raw = true;
    } else if (IsBmff(head.data(), n) && md.container != ImageContainer::JpegXl) {
        WalkBmff(source, md);
        if (std::memcmp(head.data() + 8, "crx ", 4) == 0) {
            md.raw = true;
            md.containerName = "CR3";
        }
    } else {
        switch (md.container) {
            case ImageContainer::Jpeg: WalkJpeg(source, 0, md); break;
            case ImageContainer::Png: WalkPng(source, md); break;
            case ImageContainer::WebP: WalkWebp(source, md); break;
            case ImageContainer::Tiff: WalkTiff(source, md); break;
            case ImageContainer::Psd:
            case ImageContainer::Psb: WalkPsd(source, md); break;
            case ImageContainer::Fits: WalkFits(source, md); break;
            case ImageContainer::JpegXl:
                if (n >= 2 && head[0] == 0xFF && head[1] == 0x0A) {
                    ReadJxlCodestream(source, 0, source.Size(), md);
                } else {
                    WalkBmff(source, md);
                }
                break;
            case ImageContainer::Avif:
            case ImageContainer::Heif: WalkBmff(source, md); break;
            default:
                // ORF ("IIRO" / "IIRS") and RW2 ("IIU\0") are TIFF structures with
                // a private magic that the sniffer does not list.
                if (n >= 4 && ((head[0] == 'I' && head[1] == 'I') || (head[0] == 'M' && head[1] == 'M'))) {
                    WalkTiff(source, md);
                }
                break;
        }
    }
    if (md.raw) {
        md.color.bitsPerSample = 0;  // IFD0 describes a thumbnail, not the sensor data
        md.color.floatSamples = false;
    }
    return md;
}

ImageMetadata ReadImageMetadataFile(std::string_view utf8Path) {
    FileByteSource source(utf8Path);
    if (!source.IsOpen()) {
        return {};
    }
    std::string_view name = FileNamePart(utf8Path);
    const auto dot = name.rfind('.');
    const std::string_view ext = dot == std::string_view::npos ? std::string_view{} : name.substr(dot + 1);
    return ReadImageMetadata(source, ext);
}

std::vector<std::pair<std::string, std::string>> MetadataEntries(const ImageMetadata& md) {
    std::vector<std::pair<std::string, std::string>> out;
    auto add = [&](const char* key, std::string value) {
        value = Sanitize(value);
        if (!value.empty()) {
            out.emplace_back(key, std::move(value));
        }
    };
    add("container", md.containerName);
    if (md.raw) {
        add("raw", "1");
    }

    const ColorInfo& c = md.color;
    add("color.profile", c.iccDescription);
    if (c.iccEmbedded) {
        add("color.icc", "1");
    }
    add("color.space", c.space);
    add("color.transfer", c.transfer);
    if (c.bitsPerSample > 0 && c.bitsPerSample <= 64) {
        add("color.bit_depth", std::to_string(c.bitsPerSample) + (c.floatSamples ? "f" : ""));
    }
    if (c.gainMap) {
        add("hdr.kind", "gainmap");
    } else if (c.transfer == "pq" || c.transfer == "hlg") {
        add("hdr.kind", c.transfer);
    }
    if (c.intensityTargetNits > 0.0f) {
        add("hdr.intensity_nits", FormatTrimmedDecimal(c.intensityTargetNits, 0));
    }

    const ExifData& e = md.exif;
    if (e.present) {
        add("exif.make", e.make);
        add("exif.model", e.model);
        std::string lens = e.lensModel;
        if (!lens.empty() && !e.lensMake.empty() && lens.find(e.lensMake) == std::string::npos) {
            lens = e.lensMake + " " + lens;
        }
        add("exif.lens", lens);
        std::string when = FormatExifDateTime(e.dateTimeOriginal);
        if (!when.empty() && !e.offsetTimeOriginal.empty()) {
            when += " (UTC" + e.offsetTimeOriginal + ")";
        }
        add("exif.datetime", when);
        if (e.exposureTime) add("exif.exposure", FormatExposureTime(*e.exposureTime));
        if (e.fNumber) add("exif.fnumber", FormatFNumber(*e.fNumber));
        if (e.iso) add("exif.iso", std::to_string(*e.iso));
        if (e.focalLength) add("exif.focal", FormatFocalLength(*e.focalLength));
        if (e.focalLength35) add("exif.focal35", FormatFocalLength(*e.focalLength35));
        if (e.exposureBias) add("exif.bias", FormatExposureBias(*e.exposureBias));
        if (e.whiteBalance) add("exif.wb", ExifWhiteBalanceToken(*e.whiteBalance));
        if (e.meteringMode) add("exif.metering", ExifMeteringToken(*e.meteringMode));
        if (e.exposureProgram) add("exif.program", ExifExposureProgramToken(*e.exposureProgram));
        if (e.flash) add("exif.flash", ExifFlashToken(*e.flash));
        if (e.gpsLatitude && e.gpsLongitude) {
            add("exif.gps", FormatGpsCoordinate(*e.gpsLatitude, true) + ", " + FormatGpsCoordinate(*e.gpsLongitude, false));
            add("exif.gps_lat", FormatTrimmedDecimal(*e.gpsLatitude, 7));
            add("exif.gps_lon", FormatTrimmedDecimal(*e.gpsLongitude, 7));
        }
        if (e.gpsAltitude) add("exif.altitude", FormatTrimmedDecimal(*e.gpsAltitude, 1) + " m");
        add("exif.software", e.software);
    }

    if (md.fits.valid) {
        const FitsSummary f = SummarizeFits(md.fits);
        add("fits.object", f.object);
        add("fits.telescope", f.telescope);
        add("fits.instrument", f.instrument);
        add("fits.exposure", f.exposure);
        add("fits.filter", f.filter);
        add("fits.gain", f.gain);
        add("fits.offset", f.offset);
        add("fits.ccd_temp", f.ccdTemperature);
        add("fits.set_temp", f.setTemperature);
        add("fits.date_obs", f.dateObs);
        add("fits.bayer", f.bayerPattern);
        add("fits.bitpix", f.bitpix);
        add("fits.size", f.dimensions);
        add("fits.binning", f.binning);
        add("fits.focal", f.focalLength);
        add("fits.ra", f.rightAscension);
        add("fits.dec", f.declination);
    }
    return out;
}

std::string SerializeMetadata(const ImageMetadata& md) {
    std::string text;
    for (const auto& [key, value] : MetadataEntries(md)) {
        text += key;
        text.push_back('\t');
        text += value;  // already sanitised: no tab / newline inside
        text.push_back('\n');
    }
    return text;
}

}  // namespace yaiv::core
