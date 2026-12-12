// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/exif_preserve.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace yaiv::core {

namespace {

constexpr std::uint16_t kTagOrientation = 0x0112;
constexpr std::uint16_t kTagExifIfd = 0x8769;
constexpr std::uint16_t kTagGpsIfd = 0x8825;
constexpr std::uint16_t kTagInteropIfd = 0xA005;
constexpr std::uint16_t kTagMakerNote = 0x927C;
constexpr std::uint16_t kTagPixelX = 0xA002;
constexpr std::uint16_t kTagPixelY = 0xA003;
constexpr std::uint16_t kMaxEntries = 1024;

class Tiff {
public:
    Tiff(std::uint8_t* d, std::size_t n) noexcept : d_(d), n_(n) {}

    bool Open() noexcept {
        if (n_ < 8) {
            return false;
        }
        if (d_[0] == 'I' && d_[1] == 'I') {
            little_ = true;
        } else if (d_[0] == 'M' && d_[1] == 'M') {
            little_ = false;
        } else {
            return false;
        }
        const std::uint16_t magic = U16(2);
        // 42 = TIFF; ORF uses "RO" / "SR", RW2 0x55.
        return magic == 42 || magic == 0x4F52 || magic == 0x5352 || magic == 0x0055;
    }
    bool Little() const noexcept { return little_; }
    bool In(std::size_t off, std::size_t len) const noexcept { return off <= n_ && len <= n_ - off; }
    std::uint16_t U16(std::size_t off) const noexcept {
        if (!In(off, 2)) return 0;
        return little_ ? static_cast<std::uint16_t>(d_[off] | (d_[off + 1] << 8))
                       : static_cast<std::uint16_t>((d_[off] << 8) | d_[off + 1]);
    }
    std::uint32_t U32(std::size_t off) const noexcept {
        if (!In(off, 4)) return 0;
        const std::uint32_t b0 = d_[off], b1 = d_[off + 1], b2 = d_[off + 2], b3 = d_[off + 3];
        return little_ ? (b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)) : ((b0 << 24) | (b1 << 16) | (b2 << 8) | b3);
    }
    void W16(std::size_t off, std::uint16_t v) noexcept {
        if (!In(off, 2)) return;
        if (little_) {
            d_[off] = static_cast<std::uint8_t>(v & 0xFF);
            d_[off + 1] = static_cast<std::uint8_t>(v >> 8);
        } else {
            d_[off] = static_cast<std::uint8_t>(v >> 8);
            d_[off + 1] = static_cast<std::uint8_t>(v & 0xFF);
        }
    }
    void W32(std::size_t off, std::uint32_t v) noexcept {
        if (!In(off, 4)) return;
        if (little_) {
            for (int i = 0; i < 4; ++i) d_[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
        } else {
            for (int i = 0; i < 4; ++i) d_[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (24 - 8 * i));
        }
    }
    // Offset of IFD0's entry count, or 0 when malformed.
    std::size_t Ifd0() const noexcept {
        const std::uint32_t off = U32(4);
        return ValidIfd(off) ? off : 0;
    }
    bool ValidIfd(std::size_t off) const noexcept {
        if (off < 8 || !In(off, 2)) {
            return false;
        }
        const std::uint16_t count = U16(off);
        return count <= kMaxEntries && In(off + 2, static_cast<std::size_t>(count) * 12 + 4);
    }
    // Entry offset of `tag` in the IFD at `ifd`, or 0.
    std::size_t Find(std::size_t ifd, std::uint16_t tag) const noexcept {
        const std::uint16_t count = U16(ifd);
        for (std::uint16_t i = 0; i < count; ++i) {
            const std::size_t e = ifd + 2 + static_cast<std::size_t>(i) * 12;
            if (U16(e) == tag) {
                return e;
            }
        }
        return 0;
    }
    const std::uint8_t* Data() const noexcept { return d_; }

private:
    std::uint8_t* d_;
    std::size_t n_;
    bool little_ = true;
};

std::size_t TypeSize(std::uint16_t type) noexcept {
    switch (type) {
        case 1: case 2: case 6: case 7: return 1;
        case 3: case 8: return 2;
        case 4: case 9: case 11: case 13: return 4;
        case 5: case 10: case 12: return 8;
        default: return 0;
    }
}

struct Entry {
    std::uint16_t tag = 0;
    std::uint16_t type = 0;
    std::uint32_t count = 0;
    std::vector<std::uint8_t> value;  // raw bytes in the source byte order
};

std::vector<Entry> ReadIfd(const Tiff& t, std::size_t ifd) {
    std::vector<Entry> entries;
    if (!t.ValidIfd(ifd)) {
        return entries;
    }
    const std::uint16_t count = t.U16(ifd);
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::size_t e = ifd + 2 + static_cast<std::size_t>(i) * 12;
        Entry entry;
        entry.tag = t.U16(e);
        entry.type = t.U16(e + 2);
        entry.count = t.U32(e + 4);
        const std::size_t unit = TypeSize(entry.type);
        if (unit == 0 || entry.count == 0 || entry.count > (1u << 20)) {
            continue;
        }
        const std::size_t bytes = unit * entry.count;
        const std::size_t at = bytes <= 4 ? e + 8 : t.U32(e + 8);
        if (!t.In(at, bytes)) {
            continue;
        }
        entry.value.assign(t.Data() + at, t.Data() + at + bytes);
        entries.push_back(std::move(entry));
    }
    return entries;
}

class Writer {
public:
    explicit Writer(bool little) : little_(little) {}
    std::vector<std::uint8_t> bytes;
    void U16(std::uint16_t v) {
        if (little_) {
            bytes.push_back(static_cast<std::uint8_t>(v & 0xFF));
            bytes.push_back(static_cast<std::uint8_t>(v >> 8));
        } else {
            bytes.push_back(static_cast<std::uint8_t>(v >> 8));
            bytes.push_back(static_cast<std::uint8_t>(v & 0xFF));
        }
    }
    void U32(std::uint32_t v) {
        if (little_) {
            U16(static_cast<std::uint16_t>(v & 0xFFFF));
            U16(static_cast<std::uint16_t>(v >> 16));
        } else {
            U16(static_cast<std::uint16_t>(v >> 16));
            U16(static_cast<std::uint16_t>(v & 0xFFFF));
        }
    }

private:
    bool little_;
};

std::size_t IfdSize(const std::vector<Entry>& entries) noexcept {
    std::size_t size = 2 + entries.size() * 12 + 4;
    for (const Entry& e : entries) {
        if (e.value.size() > 4) {
            size += (e.value.size() + 1) & ~static_cast<std::size_t>(1);
        }
    }
    return size;
}

// Writes one IFD at its final TIFF offset, including the out-of-line values.
void WriteIfd(Writer& w, const std::vector<Entry>& entries, std::size_t at) {
    std::size_t data = at + 2 + entries.size() * 12 + 4;
    w.U16(static_cast<std::uint16_t>(entries.size()));
    for (const Entry& e : entries) {
        w.U16(e.tag);
        w.U16(e.type);
        w.U32(e.count);
        if (e.value.size() <= 4) {
            std::uint8_t inline4[4] = {0, 0, 0, 0};
            std::memcpy(inline4, e.value.data(), e.value.size());
            w.bytes.insert(w.bytes.end(), inline4, inline4 + 4);
        } else {
            w.U32(static_cast<std::uint32_t>(data));
            data += (e.value.size() + 1) & ~static_cast<std::size_t>(1);
        }
    }
    w.U32(0);  // no next IFD
    for (const Entry& e : entries) {
        if (e.value.size() > 4) {
            w.bytes.insert(w.bytes.end(), e.value.begin(), e.value.end());
            if ((e.value.size() & 1) != 0) {
                w.bytes.push_back(0);
            }
        }
    }
}

Entry PointerEntry(std::uint16_t tag, bool little, std::uint32_t value) {
    Entry e;
    e.tag = tag;
    e.type = 4;
    e.count = 1;
    Writer w(little);
    w.U32(value);
    e.value = std::move(w.bytes);
    return e;
}

// IFD0 tags worth keeping from a TIFF / RAW file (no image structure).
bool KeepIfd0Tag(std::uint16_t tag) noexcept {
    switch (tag) {
        case 0x010E:  // ImageDescription
        case 0x010F:  // Make
        case 0x0110:  // Model
        case 0x0112:  // Orientation
        case 0x011A:  // XResolution
        case 0x011B:  // YResolution
        case 0x0128:  // ResolutionUnit
        case 0x0131:  // Software
        case 0x0132:  // DateTime
        case 0x013B:  // Artist
        case 0x8298:  // Copyright
            return true;
        default:
            return false;
    }
}

struct MetadataIfds {
    std::vector<Entry> base;
    std::vector<Entry> exif;
    std::vector<Entry> gps;
};

MetadataIfds ReadMetadataIfds(const Tiff& t, std::size_t ifd0) {
    MetadataIfds result;
    for (Entry& e : ReadIfd(t, ifd0)) {
        if ((e.tag == kTagExifIfd || e.tag == kTagGpsIfd) && (e.type == 4 || e.type == 13) && e.count == 1) {
            auto nested = ReadIfd(t, t.U32(t.Find(ifd0, e.tag) + 8));
            std::erase_if(nested, [](const Entry& x) {
                return x.type == 13 || x.tag == kTagMakerNote || x.tag == kTagInteropIfd;
            });
            (e.tag == kTagExifIfd ? result.exif : result.gps) = std::move(nested);
        } else if (KeepIfd0Tag(e.tag)) {
            result.base.push_back(std::move(e));
        }
    }
    return result;
}

bool WriteMetadataIfds(Writer& w, MetadataIfds& ifds, bool little, std::size_t ifd0At) {
    auto& [base, exif, gps] = ifds;
    if (!exif.empty()) {
        base.push_back(PointerEntry(kTagExifIfd, little, 0));
    }
    if (!gps.empty()) {
        base.push_back(PointerEntry(kTagGpsIfd, little, 0));
    }
    std::sort(base.begin(), base.end(), [](const Entry& a, const Entry& b) { return a.tag < b.tag; });
    const std::size_t exifAt = ifd0At + IfdSize(base);
    const std::size_t gpsAt = exifAt + (exif.empty() ? 0 : IfdSize(exif));
    const std::size_t end = gpsAt + (gps.empty() ? 0 : IfdSize(gps));
    if (end > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    for (Entry& e : base) {
        if (e.tag == kTagExifIfd) {
            e = PointerEntry(kTagExifIfd, little, static_cast<std::uint32_t>(exifAt));
        } else if (e.tag == kTagGpsIfd) {
            e = PointerEntry(kTagGpsIfd, little, static_cast<std::uint32_t>(gpsAt));
        }
    }
    WriteIfd(w, base, ifd0At);
    if (!exif.empty()) {
        WriteIfd(w, exif, exifAt);
    }
    if (!gps.empty()) {
        WriteIfd(w, gps, gpsAt);
    }
    return true;
}

std::vector<std::uint8_t> RebuildTiffExif(const std::uint8_t* data, std::size_t size) {
    Tiff t(const_cast<std::uint8_t*>(data), size);  // read-only use
    if (!t.Open() || t.Ifd0() == 0) {
        return {};
    }
    MetadataIfds ifds = ReadMetadataIfds(t, t.Ifd0());
    if (ifds.base.empty() && ifds.exif.empty() && ifds.gps.empty()) {
        return {};
    }
    const bool little = t.Little();
    Writer w(little);
    w.bytes.push_back(little ? 'I' : 'M');
    w.bytes.push_back(little ? 'I' : 'M');
    w.U16(42);
    w.U32(8);
    if (!WriteMetadataIfds(w, ifds, little, 8)) {
        return {};
    }
    return std::move(w.bytes);
}

std::uint32_t Be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}

std::uint32_t Le32(const std::uint8_t* p) noexcept {
    return p[0] | (static_cast<std::uint32_t>(p[1]) << 8) | (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::vector<std::uint8_t> StripExifPrefix(const std::uint8_t* p, std::size_t n) {
    if (n >= 6 && std::memcmp(p, "Exif\0\0", 6) == 0) {
        p += 6;
        n -= 6;
    }
    return std::vector<std::uint8_t>(p, p + n);
}

std::vector<std::uint8_t> FromJpeg(const std::uint8_t* d, std::size_t n) {
    std::size_t pos = 2;
    while (pos + 4 <= n) {
        if (d[pos] != 0xFF) {
            return {};
        }
        const std::uint8_t marker = d[pos + 1];
        if (marker == 0xFF) {
            ++pos;  // fill byte
            continue;
        }
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
            pos += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) {
            return {};
        }
        const std::size_t len = (static_cast<std::size_t>(d[pos + 2]) << 8) | d[pos + 3];
        if (len < 2 || pos + 2 + len > n) {
            return {};
        }
        const std::uint8_t* body = d + pos + 4;
        const std::size_t bodySize = len - 2;
        if (marker == 0xE1 && bodySize > 6 && std::memcmp(body, "Exif\0\0", 6) == 0) {
            return std::vector<std::uint8_t>(body + 6, body + bodySize);
        }
        pos += 2 + len;
    }
    return {};
}

std::vector<std::uint8_t> FromPng(const std::uint8_t* d, std::size_t n) {
    std::size_t pos = 8;
    while (pos + 12 <= n) {
        const std::uint32_t len = Be32(d + pos);
        const std::uint8_t* type = d + pos + 4;
        if (len > n - pos - 12) {
            return {};
        }
        if (std::memcmp(type, "eXIf", 4) == 0) {
            return StripExifPrefix(d + pos + 8, len);
        }
        if (std::memcmp(type, "IEND", 4) == 0) {
            return {};
        }
        pos += 12 + static_cast<std::size_t>(len);
    }
    return {};
}

std::vector<std::uint8_t> FromWebp(const std::uint8_t* d, std::size_t n) {
    std::size_t pos = 12;
    while (pos + 8 <= n) {
        const std::uint32_t len = Le32(d + pos + 4);
        if (len > n - pos - 8) {
            return {};
        }
        if (std::memcmp(d + pos, "EXIF", 4) == 0) {
            return StripExifPrefix(d + pos + 8, len);
        }
        pos += 8 + static_cast<std::size_t>(len) + (len & 1u);
    }
    return {};
}

}  // namespace

std::vector<std::uint8_t> ExtractExifTiff(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 8) {
        return {};
    }
    try {
        std::vector<std::uint8_t> tiff;
        if (data[0] == 0xFF && data[1] == 0xD8) {
            tiff = FromJpeg(data, size);
        } else if (size >= 8 && std::memcmp(data, "\x89PNG\r\n\x1A\n", 8) == 0) {
            tiff = FromPng(data, size);
        } else if (size >= 12 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WEBP", 4) == 0) {
            tiff = FromWebp(data, size);
        } else if ((data[0] == 'I' && data[1] == 'I') || (data[0] == 'M' && data[1] == 'M')) {
            tiff = RebuildTiffExif(data, size);
        }
        if (!IsValidExifTiff(tiff)) {
            return {};
        }
        return tiff;
    } catch (const std::bad_alloc&) {
        return {};
    }
}

bool IsValidExifTiff(const std::vector<std::uint8_t>& tiff) noexcept {
    Tiff t(const_cast<std::uint8_t*>(tiff.data()), tiff.size());
    return t.Open() && t.Ifd0() != 0;
}

int ReadExifOrientation(const std::vector<std::uint8_t>& tiff) noexcept {
    Tiff t(const_cast<std::uint8_t*>(tiff.data()), tiff.size());
    if (!t.Open()) {
        return 0;
    }
    const std::size_t ifd0 = t.Ifd0();
    if (ifd0 == 0) {
        return 0;
    }
    const std::size_t e = t.Find(ifd0, kTagOrientation);
    if (e == 0 || t.U16(e + 2) != 3) {
        return 0;
    }
    const int v = t.U16(e + 8);
    return v >= 1 && v <= 8 ? v : 0;
}

bool NormalizeExifOrientation(std::vector<std::uint8_t>& tiff) noexcept {
    Tiff t(tiff.data(), tiff.size());
    if (!t.Open()) {
        return false;
    }
    const std::size_t ifd0 = t.Ifd0();
    if (ifd0 == 0) {
        return false;
    }
    const std::size_t e = t.Find(ifd0, kTagOrientation);
    if (e != 0) {
        // Always SHORT x1 inline; repair odd encodings (LONG) as well.
        t.W16(e + 2, 3);
        t.W32(e + 4, 1);
        t.W32(e + 8, 0);
        t.W16(e + 8, 1);
    }
    return true;
}

bool UpdateExifPixelDimensions(std::vector<std::uint8_t>& tiff, std::uint32_t width, std::uint32_t height) noexcept {
    Tiff t(tiff.data(), tiff.size());
    if (!t.Open()) {
        return false;
    }
    const std::size_t ifd0 = t.Ifd0();
    if (ifd0 == 0) {
        return false;
    }
    const std::size_t ptr = t.Find(ifd0, kTagExifIfd);
    if (ptr == 0) {
        return true;
    }
    const std::size_t exif = t.U32(ptr + 8);
    if (!t.ValidIfd(exif)) {
        return false;
    }
    for (const auto& [tag, value] : {std::pair{kTagPixelX, width}, std::pair{kTagPixelY, height}}) {
        const std::size_t e = t.Find(exif, tag);
        if (e == 0) {
            continue;
        }
        // SHORT and LONG both live inline: widen to LONG so any size fits.
        t.W16(e + 2, 4);
        t.W32(e + 4, 1);
        t.W32(e + 8, value);
    }
    return true;
}

bool DropExifThumbnail(std::vector<std::uint8_t>& tiff) noexcept {
    // Unlinking IFD1 alone would leave the original thumbnail recoverable.
    // Rebuild even when the link is already zero (older exports), copying
    // only metadata and leaving out MakerNotes, IFD1 and orphaned bytes.
    try {
        tiff = RebuildTiffExif(tiff.data(), tiff.size());
        return !tiff.empty();
    } catch (const std::bad_alloc&) {
        tiff.clear();
        return false;
    }
}

std::vector<std::uint8_t> PrepareExifForExport(const std::uint8_t* data, std::size_t size, std::uint32_t width,
                                               std::uint32_t height, std::size_t maxBytes) {
    std::vector<std::uint8_t> tiff = ExtractExifTiff(data, size);
    // Limit input before walking nested IFDs. Repacking shared values can
    // also enlarge a block, so check the resulting APP1 payload separately.
    if (tiff.empty() || tiff.size() > maxBytes) {
        return {};
    }
    if (!DropExifThumbnail(tiff) || tiff.size() > maxBytes ||
        !NormalizeExifOrientation(tiff) || !UpdateExifPixelDimensions(tiff, width, height)) {
        return {};
    }
    return tiff;
}

bool AttachExifToTiff(std::vector<std::uint8_t>& encoded, std::vector<std::uint8_t> exif) {
    if (exif.empty()) {
        return true;
    }
    Tiff pixels(encoded.data(), encoded.size());
    Tiff metadata(exif.data(), exif.size());
    if (!pixels.Open() || !metadata.Open() || pixels.Little() != metadata.Little() ||
        pixels.Ifd0() == 0 || metadata.Ifd0() == 0) {
        return false;
    }
    MetadataIfds ifds = ReadMetadataIfds(metadata, metadata.Ifd0());
    for (Entry& e : ReadIfd(pixels, pixels.Ifd0())) {
        if (std::none_of(ifds.base.begin(), ifds.base.end(), [&](const Entry& entry) { return entry.tag == e.tag; })) {
            ifds.base.push_back(std::move(e));
        }
    }
    // Keep the encoded strips at their existing offsets. Point the TIFF header at
    // the new combined directory, with recalculated value and EXIF/GPS offsets.
    const std::size_t ifd0At = (encoded.size() + 1) & ~std::size_t{1};
    Writer appended(pixels.Little());
    if (!WriteMetadataIfds(appended, ifds, pixels.Little(), ifd0At)) {
        return false;
    }
    encoded.resize(ifd0At);
    encoded.insert(encoded.end(), appended.bytes.begin(), appended.bytes.end());
    Tiff combined(encoded.data(), encoded.size());
    combined.Open();
    combined.W32(4, static_cast<std::uint32_t>(ifd0At));
    return true;
}

}  // namespace yaiv::core
