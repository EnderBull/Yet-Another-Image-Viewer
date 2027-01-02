// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-dependency extraction of the JPEG previews embedded in camera RAW files
// (stage one of the two-stage RAW pipeline, decision Q3):
//
//   TIFF family  DNG, NEF, CR2, ARW, PEF, SRW, ORF ("IIRO"/"IIRS"), RW2 ("IIU")
//                IFD chain + SubIFDs + EXIF IFD, JPEGInterchangeFormat(Length),
//                single-strip JPEG (Compression 6/7/34892), RW2 JpgFromRaw (0x2E),
//                Nikon / Olympus (PreviewImageStart/Length) / Pentax maker notes.
//   Canon CR3    ISO BMFF: moov/uuid{CMT1 (orientation), THMB} + uuid{PRVW}.
//   Fujifilm RAF fixed header: JPEG offset/length at 0x54/0x58.
//   Foveon X3F  Footer points to SECd directory with SECi JPEG sections.
//
// Every offset and length read from the file is bounds checked against the
// file size (overflow-safe), IFD loops / recursion / entry counts are capped,
// and each candidate must be a real baseline/progressive JPEG (SOI + SOF0/1/2
// found by a bounded marker walk) — lossless-JPEG raw data is rejected.
// Only a few small reads are issued; the pixel data is never touched.
#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace yaiv::core {

// Random-access, bounds-checked byte source.
class IByteSource {
public:
    virtual ~IByteSource() = default;
    virtual std::uint64_t Size() const noexcept = 0;
    // Reads exactly `n` bytes at `offset`. False when the range is outside the
    // source or on I/O error (dst content is then unspecified).
    virtual bool Read(std::uint64_t offset, void* dst, std::size_t n) = 0;
    // For widely separated rows, a buffered source can skip read-ahead.
    virtual bool ReadSparse(std::uint64_t offset, void* dst, std::size_t n) {
        return Read(offset, dst, n);
    }
    // Optional direct read-only view (memory buffer or OS memory-mapped file).
    // Empty when the source must be accessed through Read().
    virtual std::span<const std::uint8_t> MappedData() const noexcept { return {}; }
};

class MemoryByteSource final : public IByteSource {
public:
    explicit MemoryByteSource(std::span<const std::byte> data) noexcept : data_(data) {}
    std::uint64_t Size() const noexcept override { return data_.size(); }
    bool Read(std::uint64_t offset, void* dst, std::size_t n) override;
    std::span<const std::uint8_t> MappedData() const noexcept override {
        return {reinterpret_cast<const std::uint8_t*>(data_.data()), data_.size()};
    }

private:
    std::span<const std::byte> data_;
};

class FileByteSource final : public IByteSource {
public:
    // Opens a UTF-8 path. Check IsOpen().
    explicit FileByteSource(std::string_view utf8Path);
    bool IsOpen() const noexcept { return open_; }
    bool Exists() const noexcept { return exists_; }
    std::uint64_t Size() const noexcept override { return size_; }
    bool Read(std::uint64_t offset, void* dst, std::size_t n) override;

private:
    std::ifstream file_;
    std::uint64_t size_ = 0;
    bool open_ = false;
    bool exists_ = false;
};

enum class RawPreviewStatus : std::int32_t {
    Ok = 0,
    NotFound = 1,   // file missing
    IoError = 2,    // cannot open / read
    NotRaw = 3,     // no known RAW container signature
    NoPreview = 4,  // container recognised, no usable JPEG preview
    Corrupt = 5,    // structure broken before anything usable was found
    OutOfMemory = 6,
};

struct RawPreviewCandidate {
    std::uint64_t offset = 0;  // absolute file offset of the JPEG SOI
    std::uint64_t length = 0;  // bytes
    std::uint32_t width = 0;   // from the JPEG SOF (stored orientation)
    std::uint32_t height = 0;
    int jpegOrientation = 0;   // EXIF orientation inside the JPEG, 0 = none
    bool progressive = false;
};

struct RawPreviewScan {
    RawPreviewStatus status = RawPreviewStatus::NotRaw;
    std::string format;            // "DNG", "NEF", "CR3", "RAF", ...
    std::uint32_t x3fWidth = 0, x3fHeight = 0; // active image, before rotation
    int containerOrientation = 0;  // RAW-level EXIF orientation, 0 = unknown
    std::vector<RawPreviewCandidate> candidates;  // unique, largest area first

    // Container orientation when known (the RAW's IFD0 describes the shot),
    // else the JPEG's own EXIF orientation, else 1.
    int EffectiveOrientation(const RawPreviewCandidate& c) const noexcept;
};

// `extensionHint` (e.g. "nef") only names the format; detection is by content.
RawPreviewScan ScanRawPreviews(IByteSource& source, std::string_view extensionHint = {});

// Smallest candidate that covers the box in display orientation (fast path for
// screen-sized previews); the largest one when none covers it or the box is 0.
// nullptr when there are no candidates.
const RawPreviewCandidate* SelectRawPreview(const RawPreviewScan& scan, std::uint32_t boxWidth,
                                            std::uint32_t boxHeight) noexcept;

struct RawPreview {
    RawPreviewStatus status = RawPreviewStatus::NotRaw;
    std::string format;
    std::vector<std::byte> jpeg;  // complete JPEG stream
    std::uint32_t width = 0;      // of the selected JPEG (stored orientation)
    std::uint32_t height = 0;
    int orientation = 1;          // effective EXIF orientation to apply (1..8)
    std::uint32_t largestWidth = 0;   // largest embedded preview (stored orientation)
    std::uint32_t largestHeight = 0;
    bool cameraFull = false;
    std::size_t candidateCount = 0;
};

RawPreview ExtractRawPreview(IByteSource& source, std::string_view extensionHint, std::uint32_t boxWidth = 0,
                             std::uint32_t boxHeight = 0);
RawPreview ExtractRawPreviewFile(std::string_view utf8Path, std::uint32_t boxWidth = 0, std::uint32_t boxHeight = 0);

}  // namespace yaiv::core
