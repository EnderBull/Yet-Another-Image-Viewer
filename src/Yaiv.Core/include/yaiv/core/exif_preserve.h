// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q6): keeps the camera EXIF of an edited picture.
//
// Extraction returns the raw EXIF TIFF block (starting with "II*\0" or
// "MM\0*"):
//   JPEG  APP1 "Exif\0\0" payload, byte for byte;
//   PNG   eXIf chunk, byte for byte;
//   WebP  RIFF "EXIF" chunk (an optional "Exif\0\0" prefix is removed);
//   TIFF and TIFF-structured RAW (DNG, NEF, ARW, CR2, ORF, RW2, PEF, ...):
//         the descriptive IFD0 tags + Exif IFD + GPS IFD re-serialised into a
//         compact standalone block (strip / tile data, MakerNote and the
//         interoperability IFD are left out because their offsets point into
//         the original file).
// The editor bakes rotation / mirroring into the pixels, so the Orientation
// tag (0x0112) must become 1 (Normal) or viewers would rotate the result a
// second time: NormalizeExifOrientation rewrites it in place for both byte
// orders. PixelXDimension / PixelYDimension follow the new size and the IFD1
// thumbnail (a picture of the unedited original) is dropped.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace yaiv::core {

// Empty when the container has no EXIF (or is not recognised).
std::vector<std::uint8_t> ExtractExifTiff(const std::uint8_t* data, std::size_t size);

// True when `tiff` starts with a valid TIFF header and IFD0 could be walked.
bool IsValidExifTiff(const std::vector<std::uint8_t>& tiff) noexcept;
// Orientation of IFD0 (1..8), 0 when absent / malformed.
int ReadExifOrientation(const std::vector<std::uint8_t>& tiff) noexcept;
// Sets IFD0 Orientation to 1 in place. False when the block is malformed
// (a block without the tag is valid and left as is).
bool NormalizeExifOrientation(std::vector<std::uint8_t>& tiff) noexcept;
// Exif IFD PixelXDimension (0xA002) / PixelYDimension (0xA003), if present.
bool UpdateExifPixelDimensions(std::vector<std::uint8_t>& tiff, std::uint32_t width, std::uint32_t height) noexcept;
// Rebuilds the metadata without IFD1, private MakerNotes or unreferenced
// thumbnail bytes. Clears the block if no metadata can be recovered.
bool DropExifThumbnail(std::vector<std::uint8_t>& tiff) noexcept;

// ExtractExifTiff + Orientation -> 1 + new pixel size + no thumbnail.
// Empty when absent, malformed or larger than maxBytes (JPEG APP1 limit).
std::vector<std::uint8_t> PrepareExifForExport(const std::uint8_t* data, std::size_t size, std::uint32_t width,
                                               std::uint32_t height, std::size_t maxBytes = 65527);

// Merges prepared EXIF into a freshly encoded single-page classic TIFF of the same byte order.
bool AttachExifToTiff(std::vector<std::uint8_t>& encoded, std::vector<std::uint8_t> exif);

}  // namespace yaiv::core
