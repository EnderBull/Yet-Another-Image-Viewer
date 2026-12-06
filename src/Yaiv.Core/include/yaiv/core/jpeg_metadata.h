// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: zero-dependency JPEG marker walk shared by the libjpeg-turbo
// decoder and the Ultra HDR / gain map detector:
//   SOFn          size, components, precision, progressive / lossless / arithmetic
//   APP1 Exif     EXIF orientation (1..8)
//   APP1 XMP      standard XMP packet (hdrgm:*, GContainer:Directory, Apple aux)
//   APP2 ICC      ICC_PROFILE chunks reassembled in sequence order
//   APP2 MPF      Multi-Picture Format entries (absolute file offsets)
//   APP2 ISO      ISO 21496-1 gain map metadata payload
//   APP14 Adobe   colour transform (inverted CMYK / YCCK)
// Every length is bounds checked; the walk stops at SOS (scan data is never
// parsed except by FindJpegStreamEnd, which skips entropy-coded bytes).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace yaiv::core {

struct JpegMpfEntry {
    std::uint32_t attribute = 0;  // MP type code in the low 24 bits
    std::uint32_t size = 0;       // bytes
    std::uint64_t offset = 0;     // absolute offset in the parsed buffer (first image: its own start)
    std::uint16_t dependent1 = 0;
    std::uint16_t dependent2 = 0;
};

struct JpegMetadata {
    bool valid = false;            // SOI found and a SOF parsed before SOS
    std::uint32_t width = 0;       // SOF (stored orientation)
    std::uint32_t height = 0;
    std::uint8_t components = 0;
    std::uint8_t precision = 0;
    bool progressive = false;
    bool lossless = false;
    bool arithmetic = false;
    int orientation = 0;           // EXIF orientation 1..8, 0 = none
    std::vector<std::uint8_t> icc; // complete ICC profile (empty when absent / incomplete)
    std::string xmp;               // standard XMP packet (UTF-8)
    std::vector<JpegMpfEntry> mpf; // Multi-Picture Format directory
    std::vector<std::uint8_t> iso21496;  // APP2 ISO 21496-1 payload (after the URN)
    bool hasAdobe = false;
    int adobeTransform = -1;       // APP14 transform byte (0 = none/CMYK, 1 = YCbCr, 2 = YCCK)
    std::uint64_t scanOffset = 0;  // offset of the first SOS marker
};

// Parses the JPEG stream that starts at data[0] (SOI). `data` may extend past
// the stream (MPF offsets are resolved relative to data[0]).
JpegMetadata ParseJpegMetadata(const std::uint8_t* data, std::size_t size);

// Offset just past the EOI marker of the JPEG stream starting at data[start];
// 0 when the stream is not a JPEG or no EOI is found.
std::size_t FindJpegStreamEnd(const std::uint8_t* data, std::size_t size, std::size_t start = 0) noexcept;

// EXIF orientation from a TIFF-structured block (after "Exif\0\0"): 1..8 or 0.
int ParseTiffOrientation(const std::uint8_t* tiff, std::size_t size) noexcept;

// Adobe CMYK JPEGs (APP14 present) store inverted ink values.
inline bool JpegCmykIsInverted(const JpegMetadata& m) noexcept {
    return m.hasAdobe;
}

}  // namespace yaiv::core
