// SPDX-License-Identifier: GPL-3.0-or-later
// Lightweight container probes that need no codec: PNG header / cICP (HDR
// signalling) and the ICO directory (embedded icon sizes).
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
