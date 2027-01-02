// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/raw_preview_extractor.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <new>
#include <optional>
#include <system_error>

#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/utf8.h"

namespace yaiv::core {

namespace {

constexpr std::uint64_t kMinPreviewBytes = 64;
constexpr std::uint64_t kMaxPreviewBytes = 256ull * 1024ull * 1024ull;
constexpr int kMaxIfds = 128;          // total IFDs visited per file
constexpr int kMaxDepth = 6;           // nesting (SubIFD / EXIF / maker note)
constexpr std::uint32_t kMaxEntries = 1024;
constexpr std::size_t kMaxCandidates = 32;
constexpr std::uint32_t kMaxSubIfds = 16;
constexpr int kMaxBoxes = 4096;
constexpr int kMaxJpegMarkers = 512;

// Canon CR3 UUIDs (moov/uuid with CMT*/THMB, top-level uuid with PRVW).
constexpr std::array<std::uint8_t, 16> kCanonMoovUuid = {0x85, 0xc0, 0xb6, 0x87, 0x82, 0x0f, 0x11, 0xe0,
                                                         0x81, 0x11, 0xf4, 0xce, 0x46, 0x2b, 0x6a, 0x48};
constexpr std::array<std::uint8_t, 16> kCanonPreviewUuid = {0xea, 0xf4, 0x2b, 0x5e, 0x1c, 0x98, 0x4b, 0x88,
                                                            0xb9, 0xfb, 0xb7, 0xdc, 0x40, 0x6e, 0x4d, 0x16};

bool RangeOk(std::uint64_t size, std::uint64_t offset, std::uint64_t length) noexcept {
    return offset <= size && length <= size - offset;
}

bool AddOk(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (a > UINT64_MAX - b) {
        return false;
    }
    out = a + b;
    return true;
}

std::uint16_t Get16(const std::uint8_t* p, bool le) noexcept {
    return le ? static_cast<std::uint16_t>(p[0] | (p[1] << 8)) : static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint32_t Get32(const std::uint8_t* p, bool le) noexcept {
    if (le) {
        return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
               (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    }
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::uint64_t Get64BE(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint64_t>(Get32(p, false)) << 32) | Get32(p + 4, false);
}

std::string AsciiUpper(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return out;
}

enum class IfdKind {
    Standard,                // IFD0 chain, SubIFDs, Nikon preview IFD
    Exif,                    // EXIF IFD (maker note lives here)
    OlympusMain,             // Olympus / OM System maker note IFD
    OlympusCameraSettings,   // 0x2020 sub-IFD: PreviewImageStart / Length
    PentaxMain,              // Pentax maker note: PreviewImageLength / Start
    NikonMain,               // Nikon maker note: PreviewIFD (0x0011)
};

struct IfdEntry {
    std::uint16_t tag = 0;
    std::uint16_t type = 0;
    std::uint32_t count = 0;
    std::array<std::uint8_t, 4> value{};
};

class Scanner {
public:
    explicit Scanner(IByteSource& source) : src_(source), size_(source.Size()) {}

    RawPreviewScan Run(std::string_view extensionHint) {
        std::array<std::uint8_t, 16> header{};
        if (size_ < header.size() || !src_.Read(0, header.data(), header.size())) {
            scan_.status = RawPreviewStatus::NotRaw;
            return std::move(scan_);
        }
        const std::string hint = AsciiUpper(extensionHint);
        bool recognised = true;
        if (std::memcmp(header.data(), "FUJIFILMCCD-RAW ", 16) == 0) {
            scan_.format = "RAF";
            ParseRaf();
        } else if (std::memcmp(header.data(), "FOVb", 4) == 0) {
            scan_.format = "X3F";
            ParseX3f(Get32(header.data() + 4, true));
        } else if (std::memcmp(header.data() + 4, "ftyp", 4) == 0) {
            if (std::memcmp(header.data() + 8, "crx ", 4) == 0) {
                scan_.format = "CR3";
                WalkBoxes(0, size_, 0);
            } else {
                recognised = false;  // HEIF / MP4 / AVIF: not a RAW
            }
        } else if (const auto magic = TiffMagic(header.data())) {
            ParseTiffRoot(header.data());
            if (dng_) {
                scan_.format = hint == "GPR" ? "GPR" : "DNG";
            } else if (!hint.empty()) {
                scan_.format = hint;
            } else if (*magic == 0x55) {
                scan_.format = "RW2";
            } else if (*magic == 0x4F52 || *magic == 0x5352) {
                scan_.format = "ORF";
            } else {
                scan_.format = "TIFF";
            }
        } else {
            recognised = false;
        }

        if (!recognised) {
            scan_.status = RawPreviewStatus::NotRaw;
            scan_.candidates.clear();
            return std::move(scan_);
        }
        std::stable_sort(scan_.candidates.begin(), scan_.candidates.end(),
                         [](const RawPreviewCandidate& a, const RawPreviewCandidate& b) {
                             const std::uint64_t areaA = static_cast<std::uint64_t>(a.width) * a.height;
                             const std::uint64_t areaB = static_cast<std::uint64_t>(b.width) * b.height;
                             return areaA != areaB ? areaA > areaB : a.length > b.length;
                         });
        if (!scan_.candidates.empty()) {
            scan_.status = RawPreviewStatus::Ok;
        } else {
            scan_.status = structureOk_ ? RawPreviewStatus::NoPreview : RawPreviewStatus::Corrupt;
        }
        return std::move(scan_);
    }

private:
    // ---------------------------------------------------------------- TIFF

    static std::optional<std::uint16_t> TiffMagic(const std::uint8_t* h) noexcept {
        bool le = false;
        if (h[0] == 'I' && h[1] == 'I') {
            le = true;
        } else if (!(h[0] == 'M' && h[1] == 'M')) {
            return std::nullopt;
        }
        const std::uint16_t magic = Get16(h + 2, le);
        // 42 = TIFF/DNG/NEF/CR2/ARW/PEF/SRW, "RO"/"RS" = ORF, 0x55 = RW2
        if (magic == 42 || magic == 0x4F52 || magic == 0x5352 || magic == 0x55) {
            return magic;
        }
        return std::nullopt;
    }

    void ParseTiffRoot(const std::uint8_t* header) {
        const bool le = header[0] == 'I';
        std::uint64_t offset = Get32(header + 4, le);
        for (int i = 0; offset != 0 && i < kMaxIfds; ++i) {
            std::uint64_t next = 0;
            if (!ParseIfd(0, le, offset, 0, IfdKind::Standard, &next, i == 0)) {
                break;
            }
            if (i == 0) {
                structureOk_ = true;
            }
            offset = next;
        }
    }

    // Parses a TIFF header at `base` (maker notes with their own header).
    void ParseNestedTiff(std::uint64_t base, IfdKind kind, int depth) {
        std::array<std::uint8_t, 8> h{};
        if (!RangeOk(size_, base, h.size()) || !src_.Read(base, h.data(), h.size())) {
            return;
        }
        const bool le = h[0] == 'I' && h[1] == 'I';
        if (!le && !(h[0] == 'M' && h[1] == 'M')) {
            return;
        }
        if (Get16(h.data() + 2, le) != 42) {
            return;
        }
        ParseIfd(base, le, Get32(h.data() + 4, le), depth, kind, nullptr, false);
    }

    static std::uint32_t ElementSize(std::uint16_t type) noexcept {
        switch (type) {
            case 1:   // BYTE
            case 2:   // ASCII
            case 6:   // SBYTE
            case 7:   // UNDEFINED
                return 1;
            case 3:   // SHORT
            case 8:   // SSHORT
                return 2;
            case 4:   // LONG
            case 9:   // SLONG
            case 13:  // IFD
                return 4;
            default:
                return 0;
        }
    }

    // Element `index` of an entry as an unsigned integer (inline or out of line).
    std::optional<std::uint32_t> Element(const IfdEntry& e, std::uint64_t base, bool le, std::uint32_t index) {
        const std::uint32_t elem = ElementSize(e.type);
        if (elem == 0 || elem == 1 || index >= e.count) {
            return std::nullopt;
        }
        const std::uint64_t total = static_cast<std::uint64_t>(e.count) * elem;
        std::array<std::uint8_t, 4> buf{};
        if (total <= 4) {
            std::memcpy(buf.data(), e.value.data() + static_cast<std::size_t>(index) * elem, elem);
        } else {
            std::uint64_t at = 0;
            if (!AddOk(base, Get32(e.value.data(), le), at) ||
                !AddOk(at, static_cast<std::uint64_t>(index) * elem, at) || !RangeOk(size_, at, elem) ||
                !src_.Read(at, buf.data(), elem)) {
                return std::nullopt;
            }
        }
        return elem == 2 ? std::uint32_t{Get16(buf.data(), le)} : Get32(buf.data(), le);
    }

    // Offset of out-of-line data (count * size > 4); nullopt when inline.
    static std::optional<std::uint32_t> DataOffset(const IfdEntry& e, bool le) noexcept {
        const std::uint32_t elem = ElementSize(e.type);
        if (elem == 0 || static_cast<std::uint64_t>(e.count) * elem <= 4) {
            return std::nullopt;
        }
        return Get32(e.value.data(), le);
    }

    bool ParseIfd(std::uint64_t base, bool le, std::uint64_t relOffset, int depth, IfdKind kind,
                  std::uint64_t* nextOut, bool isRootIfd0) {
        std::uint64_t at = 0;
        if (depth > kMaxDepth || relOffset == 0 || !AddOk(base, relOffset, at) || !RangeOk(size_, at, 2)) {
            return false;
        }
        if (std::find(visited_.begin(), visited_.end(), at) != visited_.end() || ifdBudget_ <= 0) {
            return false;  // loop or too many IFDs
        }
        --ifdBudget_;
        visited_.push_back(at);

        std::array<std::uint8_t, 2> countBytes{};
        if (!src_.Read(at, countBytes.data(), 2)) {
            return false;
        }
        const std::uint32_t count = Get16(countBytes.data(), le);
        if (count == 0 || count > kMaxEntries || !RangeOk(size_, at + 2, static_cast<std::uint64_t>(count) * 12)) {
            return false;
        }
        std::vector<std::uint8_t> raw(static_cast<std::size_t>(count) * 12);
        if (!src_.Read(at + 2, raw.data(), raw.size())) {
            return false;
        }
        if (nextOut != nullptr) {
            *nextOut = 0;
            std::array<std::uint8_t, 4> next{};
            const std::uint64_t nextAt = at + 2 + static_cast<std::uint64_t>(count) * 12;
            if (RangeOk(size_, nextAt, 4) && src_.Read(nextAt, next.data(), 4)) {
                *nextOut = Get32(next.data(), le);
            }
        }

        std::uint32_t compression = 0;
        std::uint32_t stripCount = 0;
        std::optional<std::uint32_t> stripOffset;
        std::optional<std::uint32_t> stripBytes;
        std::optional<std::uint32_t> jpegOffset;
        std::optional<std::uint32_t> jpegLength;
        std::optional<std::uint32_t> previewStart;   // maker note PreviewImageStart
        std::optional<std::uint32_t> previewLength;  // maker note PreviewImageLength
        std::optional<std::uint32_t> exifIfd;
        std::optional<std::uint32_t> childIfd;       // Olympus 0x2020 / Nikon 0x0011
        std::vector<std::uint32_t> subIfds;
        std::optional<std::uint64_t> makerNoteAt;
        std::uint32_t makerNoteLength = 0;

        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint8_t* p = raw.data() + static_cast<std::size_t>(i) * 12;
            IfdEntry e;
            e.tag = Get16(p, le);
            e.type = Get16(p + 2, le);
            e.count = Get32(p + 4, le);
            std::memcpy(e.value.data(), p + 8, 4);

            switch (kind) {
                case IfdKind::Standard:
                case IfdKind::Exif:
                    switch (e.tag) {
                        case 0x0112:  // Orientation
                            if (isRootIfd0 && scan_.containerOrientation == 0) {
                                const auto v = Element(e, base, le, 0);
                                if (v && *v >= 1 && *v <= 8) {
                                    scan_.containerOrientation = static_cast<int>(*v);
                                }
                            }
                            break;
                        case 0x0103: compression = Element(e, base, le, 0).value_or(0); break;
                        case 0x0111:
                            stripCount = e.count;
                            stripOffset = Element(e, base, le, 0);
                            break;
                        case 0x0117: stripBytes = Element(e, base, le, 0); break;
                        case 0x0201: jpegOffset = Element(e, base, le, 0); break;
                        case 0x0202: jpegLength = Element(e, base, le, 0); break;
                        case 0x014A:  // SubIFDs
                            for (std::uint32_t k = 0; k < e.count && k < kMaxSubIfds; ++k) {
                                if (const auto v = Element(e, base, le, k)) {
                                    subIfds.push_back(*v);
                                }
                            }
                            break;
                        case 0x8769: exifIfd = Element(e, base, le, 0); break;
                        case 0xC612: dng_ = true; break;  // DNGVersion
                        case 0x002E:                      // RW2 JpgFromRaw (UNDEFINED blob)
                            if (const auto off = DataOffset(e, le)) {
                                std::uint64_t target = 0;
                                if (AddOk(base, *off, target)) {
                                    AddCandidate(target, e.count);
                                }
                            }
                            break;
                        case 0x927C:  // MakerNote
                            if (kind == IfdKind::Exif) {
                                if (const auto off = DataOffset(e, le)) {
                                    std::uint64_t target = 0;
                                    if (AddOk(base, *off, target)) {
                                        makerNoteAt = target;
                                        makerNoteLength = e.count;
                                    }
                                }
                            }
                            break;
                        default: break;
                    }
                    break;
                case IfdKind::OlympusMain:
                    if (e.tag == 0x2020) {
                        childIfd = Element(e, base, le, 0);
                    }
                    break;
                case IfdKind::OlympusCameraSettings:
                    if (e.tag == 0x0101) {
                        previewStart = Element(e, base, le, 0);
                    } else if (e.tag == 0x0102) {
                        previewLength = Element(e, base, le, 0);
                    }
                    break;
                case IfdKind::PentaxMain:
                    if (e.tag == 0x0004) {
                        previewLength = Element(e, base, le, 0);
                    } else if (e.tag == 0x0005) {
                        previewStart = Element(e, base, le, 0);
                    }
                    break;
                case IfdKind::NikonMain:
                    if (e.tag == 0x0011) {
                        childIfd = Element(e, base, le, 0);
                    }
                    break;
            }
        }

        std::uint64_t target = 0;
        if (jpegOffset && jpegLength && AddOk(base, *jpegOffset, target)) {
            AddCandidate(target, *jpegLength);
        }
        if (stripCount == 1 && stripOffset && stripBytes &&
            (compression == 6 || compression == 7 || compression == 34892) && AddOk(base, *stripOffset, target)) {
            AddCandidate(target, *stripBytes);
        }
        if (previewStart && previewLength) {
            if (AddOk(base, *previewStart, target)) {
                AddCandidate(target, *previewLength);
            }
            if (kind == IfdKind::PentaxMain) {
                AddCandidate(*previewStart, *previewLength);  // PEF: relative to the file's TIFF header
            }
        }

        if (depth < kMaxDepth) {
            for (const std::uint32_t sub : subIfds) {
                ParseIfd(base, le, sub, depth + 1, IfdKind::Standard, nullptr, false);
            }
            if (exifIfd) {
                ParseIfd(base, le, *exifIfd, depth + 1, IfdKind::Exif, nullptr, false);
            }
            if (makerNoteAt) {
                ParseMakerNote(*makerNoteAt, makerNoteLength, base, le, depth + 1);
            }
            if (childIfd) {
                const IfdKind childKind =
                    kind == IfdKind::OlympusMain ? IfdKind::OlympusCameraSettings : IfdKind::Standard;
                ParseIfd(base, le, *childIfd, depth + 1, childKind, nullptr, false);
            }
        }
        return true;
    }

    void ParseMakerNote(std::uint64_t at, std::uint32_t length, std::uint64_t tiffBase, bool tiffLe, int depth) {
        std::array<std::uint8_t, 16> h{};
        if (length < 8 || !RangeOk(size_, at, std::min<std::uint64_t>(length, h.size()))) {
            return;
        }
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(length, h.size()));
        if (!src_.Read(at, h.data(), n)) {
            return;
        }
        if (n >= 16 && std::memcmp(h.data(), "OLYMPUS\0", 8) == 0) {
            // New style: "OLYMPUS\0" + byte order + version, IFD at +12, offsets relative to the note.
            ParseIfd(at, h[8] == 'I', 12, depth, IfdKind::OlympusMain, nullptr, false);
        } else if (n >= 16 && std::memcmp(h.data(), "OM SYSTEM\0", 10) == 0) {
            ParseIfd(at, h[12] == 'I', 16, depth, IfdKind::OlympusMain, nullptr, false);
        } else if (std::memcmp(h.data(), "OLYMP\0", 6) == 0 && at >= tiffBase) {
            // Old style: IFD at +8, offsets relative to the TIFF header.
            ParseIfd(tiffBase, tiffLe, at + 8 - tiffBase, depth, IfdKind::OlympusMain, nullptr, false);
        } else if (n >= 16 && std::memcmp(h.data(), "Nikon\0", 6) == 0) {
            ParseNestedTiff(at + 10, IfdKind::NikonMain, depth);
        } else if (std::memcmp(h.data(), "AOC\0", 4) == 0 && at >= tiffBase) {
            const bool le = (h[4] == 'I' && h[5] == 'I') ? true : (h[4] == 'M' && h[5] == 'M') ? false : tiffLe;
            ParseIfd(tiffBase, le, at + 6 - tiffBase, depth, IfdKind::PentaxMain, nullptr, false);
        }
    }

    // Orientation from a TIFF block at `base` that must stay below `limit`
    // (EXIF APP1 segment of an embedded JPEG). 0 when absent.
    int ReadTiffOrientation(std::uint64_t base, std::uint64_t limit) {
        std::array<std::uint8_t, 8> h{};
        if (limit > size_ || base > limit || limit - base < h.size() || !src_.Read(base, h.data(), h.size())) {
            return 0;
        }
        const bool le = h[0] == 'I' && h[1] == 'I';
        if ((!le && !(h[0] == 'M' && h[1] == 'M')) || Get16(h.data() + 2, le) != 42) {
            return 0;
        }
        std::uint64_t at = 0;
        std::array<std::uint8_t, 2> c{};
        if (!AddOk(base, Get32(h.data() + 4, le), at) || at > limit || limit - at < 2 || !src_.Read(at, c.data(), 2)) {
            return 0;
        }
        const std::uint32_t count = Get16(c.data(), le);
        if (count == 0 || count > 512 || (limit - at - 2) / 12 < count) {
            return 0;
        }
        std::vector<std::uint8_t> raw(static_cast<std::size_t>(count) * 12);
        if (!src_.Read(at + 2, raw.data(), raw.size())) {
            return 0;
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint8_t* p = raw.data() + static_cast<std::size_t>(i) * 12;
            if (Get16(p, le) == 0x0112 && Get16(p + 2, le) == 3 && Get32(p + 4, le) >= 1) {
                const std::uint16_t v = Get16(p + 8, le);
                return v >= 1 && v <= 8 ? v : 0;
            }
        }
        return 0;
    }

    // ---------------------------------------------------------------- JPEG

    void AddCandidate(std::uint64_t offset, std::uint64_t length) {
        if (scan_.candidates.size() >= kMaxCandidates) {
            return;
        }
        for (const RawPreviewCandidate& c : scan_.candidates) {
            if (c.offset == offset) {
                return;
            }
        }
        RawPreviewCandidate candidate;
        if (ValidateJpeg(offset, length, candidate)) {
            scan_.candidates.push_back(candidate);
        }
    }

    // Bounded marker walk: SOI, then segments up to the first SOF0/1/2.
    bool ValidateJpeg(std::uint64_t offset, std::uint64_t length, RawPreviewCandidate& out) {
        if (length < kMinPreviewBytes || length > kMaxPreviewBytes || !RangeOk(size_, offset, length)) {
            return false;
        }
        std::array<std::uint8_t, 8> b{};
        if (!src_.Read(offset, b.data(), 2) || b[0] != 0xFF || b[1] != 0xD8) {
            return false;
        }
        const std::uint64_t end = offset + length;
        std::uint64_t pos = offset + 2;
        int orientation = 0;
        for (int iter = 0; iter < kMaxJpegMarkers && end - pos >= 4; ++iter) {
            if (!src_.Read(pos, b.data(), 2) || b[0] != 0xFF) {
                return false;
            }
            const std::uint8_t marker = b[1];
            if (marker == 0xFF) {  // fill byte
                pos += 1;
                continue;
            }
            if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {  // standalone
                pos += 2;
                continue;
            }
            if (marker == 0xD8 || marker == 0xD9 || marker == 0xDA) {
                return false;  // no frame header before the scan / end
            }
            if (!src_.Read(pos + 2, b.data(), 2)) {
                return false;
            }
            const std::uint32_t segLength = Get16(b.data(), false);
            if (segLength < 2 || end - pos - 2 < segLength) {
                return false;
            }
            const std::uint64_t segStart = pos + 4;
            const std::uint64_t segEnd = pos + 2 + segLength;
            const bool isSof = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
            if (isSof) {
                // Only Huffman baseline / extended / progressive: lossless (C3,
                // raw sensor data) and arithmetic coding are not previews.
                if ((marker != 0xC0 && marker != 0xC1 && marker != 0xC2) || segLength < 8 ||
                    !src_.Read(segStart, b.data(), 5)) {
                    return false;
                }
                const std::uint32_t h = Get16(b.data() + 1, false);
                const std::uint32_t w = Get16(b.data() + 3, false);
                if (w == 0 || h == 0) {
                    return false;
                }
                out.offset = offset;
                out.length = length;
                out.width = w;
                out.height = h;
                out.jpegOrientation = orientation;
                out.progressive = marker == 0xC2;
                return true;
            }
            if (marker == 0xE1 && segLength >= 2 + 6 + 8 && orientation == 0) {
                std::array<std::uint8_t, 6> id{};
                if (src_.Read(segStart, id.data(), id.size()) && std::memcmp(id.data(), "Exif\0\0", 6) == 0) {
                    orientation = ReadTiffOrientation(segStart + 6, segEnd);
                }
            }
            pos = segEnd;
        }
        return false;
    }

    // ---------------------------------------------------------------- CR3

    void WalkBoxes(std::uint64_t start, std::uint64_t end, int depth) {
        if (depth > kMaxDepth || end > size_) {
            return;
        }
        std::uint64_t pos = start;
        while (pos < end && end - pos >= 8 && boxBudget_-- > 0) {
            std::array<std::uint8_t, 16> h{};
            if (!src_.Read(pos, h.data(), 8)) {
                return;
            }
            std::uint64_t boxSize = Get32(h.data(), false);
            std::uint64_t header = 8;
            if (boxSize == 1) {
                if (end - pos < 16 || !src_.Read(pos + 8, h.data() + 8, 8)) {
                    return;
                }
                boxSize = Get64BE(h.data() + 8);
                header = 16;
            } else if (boxSize == 0) {
                boxSize = end - pos;  // extends to the end of the enclosing range
            }
            if (boxSize < header || boxSize > end - pos) {
                return;  // corrupt: stop walking this level
            }
            structureOk_ = true;
            const std::uint64_t boxEnd = pos + boxSize;
            const std::uint64_t payload = pos + header;
            const char* type = reinterpret_cast<const char*>(h.data() + 4);

            if (std::memcmp(type, "moov", 4) == 0) {
                WalkBoxes(payload, boxEnd, depth + 1);
            } else if (std::memcmp(type, "uuid", 4) == 0 && boxEnd - payload >= 16) {
                std::array<std::uint8_t, 16> uuid{};
                if (src_.Read(payload, uuid.data(), uuid.size())) {
                    if (uuid == kCanonMoovUuid) {
                        WalkBoxes(payload + 16, boxEnd, depth + 1);
                    } else if (uuid == kCanonPreviewUuid && boxEnd - payload >= 24) {
                        WalkBoxes(payload + 24, boxEnd, depth + 1);  // 8 bytes of unknown data precede PRVW
                    }
                }
            } else if (std::memcmp(type, "PRVW", 4) == 0) {
                AddBoxJpeg(pos, boxEnd, 20);
            } else if (std::memcmp(type, "THMB", 4) == 0) {
                AddBoxJpeg(pos, boxEnd, 16);
            } else if (std::memcmp(type, "CMT1", 4) == 0 && scan_.containerOrientation == 0) {
                scan_.containerOrientation = ReadTiffOrientation(payload, boxEnd);
            }
            pos = boxEnd;
        }
    }

    // PRVW / THMB: 32-bit big-endian JPEG size at `sizeField`, JPEG at +24.
    void AddBoxJpeg(std::uint64_t box, std::uint64_t boxEnd, std::uint64_t sizeField) {
        if (boxEnd - box < 24 + kMinPreviewBytes) {
            return;
        }
        std::array<std::uint8_t, 4> s{};
        if (!src_.Read(box + sizeField, s.data(), 4)) {
            return;
        }
        const std::uint64_t available = boxEnd - (box + 24);
        std::uint64_t declared = Get32(s.data(), false);
        if (declared == 0 || declared > available) {
            declared = available;
        }
        const std::size_t before = scan_.candidates.size();
        AddCandidate(box + 24, declared);
        if (scan_.candidates.size() == before) {
            // Layout variant: look for the SOI in the first bytes of the payload.
            std::array<std::uint8_t, 48> head{};
            const std::uint64_t n = std::min<std::uint64_t>(head.size(), boxEnd - box - 8);
            if (src_.Read(box + 8, head.data(), static_cast<std::size_t>(n))) {
                for (std::size_t i = 0; i + 2 < n; ++i) {
                    if (head[i] == 0xFF && head[i + 1] == 0xD8 && head[i + 2] == 0xFF) {
                        const std::uint64_t soi = box + 8 + i;
                        AddCandidate(soi, boxEnd - soi);
                        break;
                    }
                }
            }
        }
    }

    // ---------------------------------------------------------------- RAF

    void ParseX3f(std::uint32_t version) {
        constexpr std::uint32_t kQuattroVersion = 0x00040000;
        constexpr std::uint32_t kNextMajorVersion = 0x00050000;
        constexpr std::size_t kDirectoryHeaderSize = 12;
        constexpr std::size_t kEntrySize = 12;
        constexpr std::size_t kMaxSections = 50;
        constexpr std::size_t kImageHeaderSize = 28;
        const std::uint64_t rotationOffset = version < kQuattroVersion ? 36 : 48;

        std::array<std::uint8_t, 4> word{};
        if (version >= kNextMajorVersion || size_ < rotationOffset + 8 ||
            !src_.Read(size_ - word.size(), word.data(), word.size())) {
            return;
        }
        const std::uint64_t footer = size_ - word.size();
        const std::uint64_t directory = Get32(word.data(), true);
        std::array<std::uint8_t, kDirectoryHeaderSize> dirHeader{};
        if (directory < rotationOffset + word.size() ||
            !RangeOk(footer, directory, dirHeader.size()) ||
            !src_.Read(directory, dirHeader.data(), dirHeader.size()) ||
            std::memcmp(dirHeader.data(), "SECd", 4) != 0) {
            return;
        }
        const std::size_t count = Get32(dirHeader.data() + 8, true);
        std::array<std::uint8_t, kMaxSections * kEntrySize> entries{};
        const std::uint64_t entriesOffset = directory + dirHeader.size();
        if (count > kMaxSections || !RangeOk(footer, entriesOffset, count * kEntrySize) ||
            !src_.Read(entriesOffset, entries.data(), count * kEntrySize)) {
            return;
        }
        structureOk_ = true;

        // FOVb v2/v3 and v4 both store the active canvas immediately before rotation.
        std::array<std::uint8_t, 8> canvas{};
        if (src_.Read(rotationOffset - canvas.size(), canvas.data(), canvas.size())) {
            scan_.x3fWidth = Get32(canvas.data(), true);
            scan_.x3fHeight = Get32(canvas.data() + 4, true);
        }
        if (src_.Read(rotationOffset, word.data(), word.size())) {
            switch (Get32(word.data(), true)) {
                case 0: scan_.containerOrientation = 1; break;
                case 90: scan_.containerOrientation = 6; break;
                case 180: scan_.containerOrientation = 3; break;
                case 270: scan_.containerOrientation = 8; break;
            }
        }

        for (std::size_t i = 0; i < count; ++i) {
            const auto* entry = entries.data() + i * kEntrySize;
            const std::uint64_t offset = Get32(entry, true);
            const std::uint64_t length = Get32(entry + 4, true);
            std::array<std::uint8_t, kImageHeaderSize> image{};
            if (offset < rotationOffset + word.size() || length < image.size() ||
                !RangeOk(directory, offset, length) || !src_.Read(offset, image.data(), image.size()) ||
                std::memcmp(image.data(), "SECi", 4) != 0) {
                continue;
            }
            // JPEG previews and JPEG thumbnails use formats 18 and 25.
            const auto format = Get32(image.data() + 12, true);
            if (Get32(image.data() + 8, true) == 2 && (format == 18 || format == 25)) {
                AddCandidate(offset + image.size(), length - image.size());
            }
        }
    }

    void ParseRaf() {
        std::array<std::uint8_t, 8> b{};
        if (!RangeOk(size_, 0x54, 8) || !src_.Read(0x54, b.data(), b.size())) {
            return;
        }
        structureOk_ = true;
        AddCandidate(Get32(b.data(), false), Get32(b.data() + 4, false));
    }

    IByteSource& src_;
    std::uint64_t size_;
    RawPreviewScan scan_;
    std::vector<std::uint64_t> visited_;
    int ifdBudget_ = kMaxIfds;
    int boxBudget_ = kMaxBoxes;
    bool dng_ = false;
    bool structureOk_ = false;
};

}  // namespace

// ------------------------------------------------------------------ sources

bool MemoryByteSource::Read(std::uint64_t offset, void* dst, std::size_t n) {
    if (!RangeOk(data_.size(), offset, n)) {
        return false;
    }
    if (n != 0) {
        std::memcpy(dst, data_.data() + offset, n);
    }
    return true;
}

FileByteSource::FileByteSource(std::string_view utf8Path) {
    std::error_code ec;
    const std::filesystem::path path = PathFromUtf8(utf8Path);
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        std::error_code ec2;
        exists_ = std::filesystem::exists(path, ec2);
        return;
    }
    exists_ = true;
    file_.open(path, std::ios::binary);
    open_ = file_.is_open();
    size_ = static_cast<std::uint64_t>(size);
}

bool FileByteSource::Read(std::uint64_t offset, void* dst, std::size_t n) {
    if (!open_ || !RangeOk(size_, offset, n)) {
        return false;
    }
    if (n == 0) {
        return true;
    }
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!file_) {
        return false;
    }
    file_.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
    return file_.gcount() == static_cast<std::streamsize>(n);
}

// ------------------------------------------------------------------ API

int RawPreviewScan::EffectiveOrientation(const RawPreviewCandidate& c) const noexcept {
    if (containerOrientation >= 1 && containerOrientation <= 8) {
        return containerOrientation;
    }
    if (c.jpegOrientation >= 1 && c.jpegOrientation <= 8) {
        return c.jpegOrientation;
    }
    return 1;
}

RawPreviewScan ScanRawPreviews(IByteSource& source, std::string_view extensionHint) {
    try {
        Scanner scanner(source);
        return scanner.Run(extensionHint);
    } catch (const std::bad_alloc&) {
        RawPreviewScan scan;
        scan.status = RawPreviewStatus::OutOfMemory;
        return scan;
    }
}

const RawPreviewCandidate* SelectRawPreview(const RawPreviewScan& scan, std::uint32_t boxWidth,
                                            std::uint32_t boxHeight) noexcept {
    if (scan.candidates.empty()) {
        return nullptr;
    }
    const RawPreviewCandidate* best = &scan.candidates.front();  // largest
    if (boxWidth == 0 || boxHeight == 0) {
        return best;
    }
    if (scan.format == "X3F") {
        // X3F JPEGs often come as a full rendition and a small rendition with
        // the same framing. A square thumbnail request is fitted to that
        // framing, so a 160x106 JPEG can cover the visible part of a 160x160 box.
        const bool swap = OrientationSwapsAxes(scan.EffectiveOrientation(*best));
        const std::uint32_t width = swap ? best->height : best->width;
        const std::uint32_t height = swap ? best->width : best->height;
        if (static_cast<std::uint64_t>(boxWidth) * height < static_cast<std::uint64_t>(boxHeight) * width) {
            boxHeight = std::max(1u, static_cast<std::uint32_t>(static_cast<std::uint64_t>(boxWidth) * height / width));
        } else {
            boxWidth = std::max(1u, static_cast<std::uint32_t>(static_cast<std::uint64_t>(boxHeight) * width / height));
        }
    }
    for (const RawPreviewCandidate& c : scan.candidates) {  // largest -> smallest
        const bool swap = OrientationSwapsAxes(scan.EffectiveOrientation(c));
        const std::uint32_t w = swap ? c.height : c.width;
        const std::uint32_t h = swap ? c.width : c.height;
        if (w >= boxWidth && h >= boxHeight) {
            best = &c;  // keeps shrinking while it still covers the box
        }
    }
    return best;
}

RawPreview ExtractRawPreview(IByteSource& source, std::string_view extensionHint, std::uint32_t boxWidth,
                             std::uint32_t boxHeight) {
    RawPreview result;
    const RawPreviewScan scan = ScanRawPreviews(source, extensionHint);
    result.status = scan.status;
    result.format = scan.format;
    result.candidateCount = scan.candidates.size();
    if (scan.status != RawPreviewStatus::Ok) {
        return result;
    }
    const RawPreviewCandidate* c = SelectRawPreview(scan, boxWidth, boxHeight);
    if (c == nullptr) {
        result.status = RawPreviewStatus::NoPreview;
        return result;
    }
    try {
        result.jpeg.resize(static_cast<std::size_t>(c->length));
    } catch (const std::bad_alloc&) {
        result.status = RawPreviewStatus::OutOfMemory;
        return result;
    }
    if (!source.Read(c->offset, result.jpeg.data(), result.jpeg.size())) {
        result.jpeg.clear();
        result.status = RawPreviewStatus::IoError;
        return result;
    }
    result.width = c->width;
    result.height = c->height;
    result.orientation = scan.EffectiveOrientation(*c);
    result.cameraFull = scan.format == "X3F" && c->width == scan.x3fWidth && c->height == scan.x3fHeight &&
                        c == &scan.candidates.front();
    result.largestWidth = scan.candidates.front().width;
    result.largestHeight = scan.candidates.front().height;
    return result;
}

RawPreview ExtractRawPreviewFile(std::string_view utf8Path, std::uint32_t boxWidth, std::uint32_t boxHeight) {
    FileByteSource source(utf8Path);
    if (!source.IsOpen()) {
        RawPreview result;
        result.status = source.Exists() ? RawPreviewStatus::IoError : RawPreviewStatus::NotFound;
        return result;
    }
    return ExtractRawPreview(source, ExtractExtension(utf8Path), boxWidth, boxHeight);
}

}  // namespace yaiv::core
