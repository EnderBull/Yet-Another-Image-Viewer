// SPDX-License-Identifier: GPL-3.0-or-later
// Lightweight container probes that need no codec: PNG header / cICP (HDR
// signalling), the ICO directory (embedded icon sizes) and (Phase 3B) magic
// number sniffing so specialised decoders can hand files whose extension lies
// back to the registry (Unsupported -> next decoder / WIC).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {

// Reads a whole file (UTF-8 path). nullopt when it does not exist, cannot be
// read or is larger than maxBytes.
std::optional<std::vector<std::uint8_t>> ReadFileBytes(std::string_view utf8Path, std::uint64_t maxBytes);

// ---- container sniffing (Phase 3B) ------------------------------------------------

enum class ImageContainer : std::uint8_t {
    Unknown = 0,
    Jpeg,
    Png,
    Gif,
    Bmp,
    Tiff,      // classic or BigTIFF, either byte order (also most TIFF-based RAW)
    WebP,
    JpegXl,    // naked codestream (FF 0A) or ISO BMFF container ("JXL ")
    Avif,      // ISO BMFF ftyp avif / avis
    Heif,      // ISO BMFF ftyp heic / heix / hevc / mif1 / msf1 / ...
    Fits,      // "SIMPLE  =" primary header card
    Psd,       // "8BPS" version 1
    Psb,       // "8BPS" version 2 (large document)
    Ico,
    JpegXr,    // "II\xBC"
};

// Bytes needed by SniffImageContainer to recognise every container.
inline constexpr std::size_t kSniffBytes = 64;

// Identifies a container from its first bytes (pass at least kSniffBytes when
// the file is that large). Never reads beyond `size`.
ImageContainer SniffImageContainer(const std::uint8_t* data, std::size_t size) noexcept;
// Reads the first kSniffBytes of a file (UTF-8 path); Unknown when unreadable.
ImageContainer ProbeImageContainer(std::string_view utf8Path);
// Short stable name, e.g. "JPEG", "JPEG XL", "FITS" ("" for Unknown).
const char* ImageContainerName(ImageContainer container) noexcept;

// ---- PNG -----------------------------------------------------------------------

struct CicpInfo {
    std::uint8_t colourPrimaries = 0;           // H.273 code points
    std::uint8_t transferCharacteristics = 0;
    std::uint8_t matrixCoefficients = 0;
    std::uint8_t fullRange = 1;
};

struct PngInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t bitDepth = 0;
    std::uint8_t colorType = 0;
    std::uint32_t animationFrames = 0;
    std::optional<CicpInfo> cicp;
};

// Parses the PNG signature, IHDR and the chunks before the first IDAT.
// Returns nullopt when the bytes are not a PNG. A truncated stream after a
// valid IHDR still yields the header (cicp may then be missing).
std::optional<PngInfo> ParsePngHeader(const std::uint8_t* data, std::size_t size) noexcept;
// Same, reading only chunk headers from the file (seeks over large chunks).
std::optional<PngInfo> ProbePngFile(std::string_view utf8Path);

// H.273 code points -> pipeline enums (Unknown for anything unsupported).
TransferFunction TransferFromCicp(std::uint8_t transferCharacteristics) noexcept;
ColorPrimaries PrimariesFromCicp(std::uint8_t colourPrimaries) noexcept;
// True for PQ or HLG signalling (an HDR PNG).
bool IsHdrCicp(const CicpInfo& cicp) noexcept;

// ---- ICO (multi-size icons) ---------------------------------------------------------

struct SubImageInfo {
    std::uint32_t index = 0;          // frame index in the container
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t bitsPerPixel = 0;   // 0 = unknown
    bool png = false;                 // PNG compressed entry (Vista+ icons)
};

// Parses an ICO / CUR file held in memory. Sizes come from the embedded PNG
// IHDR or BMP header when present (the directory stores 0 for 256 and cannot
// express larger sizes). Returns an empty vector when the bytes are not an icon.
std::vector<SubImageInfo> ParseIcoDirectory(const std::uint8_t* data, std::size_t size);
std::vector<SubImageInfo> ProbeIcoFile(std::string_view utf8Path);

// Index (into `images`) of the largest entry: area, then bit depth, then the
// first one. Returns 0 for an empty list.
std::size_t PickLargestSubImage(const std::vector<SubImageInfo>& images) noexcept;

}  // namespace yaiv::core
