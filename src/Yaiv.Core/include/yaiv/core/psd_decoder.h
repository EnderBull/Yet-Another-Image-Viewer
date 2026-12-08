// SPDX-License-Identifier: GPL-3.0-or-later
// Photoshop PSD (version 1) / PSB (version 2, large
// document) reader for the final composite ("merged") image — decision Q9.
//
//   Section 1  File header           (version, channels, size, depth, colour mode)
//   Section 2  Colour mode data      (Indexed palette; Duotone data is ignored -> grey)
//   Section 3  Image resources       (0x040F ICC profile, 0x0422 EXIF orientation,
//                                     0x0417 indexed transparency, 0x0421 version info)
//   Section 4  Layer & mask info     skipped; only the layer count sign is read
//                                     (negative -> first extra channel is the merged
//                                     transparency), including Lr16 / Lr32 blocks
//   Section 5  Image data            raw, PackBits RLE, or optional ZIP with or without prediction
//
// Colour modes: Bitmap, Grayscale, Duotone (as grey), Indexed, RGB, CMYK, Lab
// (converted to linear sRGB floats). Depths 1 / 8 / 16 / 32 (float, linear).
// Every offset, length and count is bounds and overflow checked; malformed RLE
// never writes outside its row; output size is capped.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/pixel_pack.h"
#include "yaiv/core/raw_preview_extractor.h"

namespace yaiv::core {

enum class PsdColorMode : std::uint16_t {
    Bitmap = 0,
    Grayscale = 1,
    Indexed = 2,
    Rgb = 3,
    Cmyk = 4,
    Multichannel = 7,
    Duotone = 8,
    Lab = 9,
};

enum class PsdStatus : std::int32_t {
    Ok = 0,
    NotPsd = 1,        // no "8BPS" signature / unknown version
    Unsupported = 2,   // valid file using a feature this build does not decode
    Corrupt = 3,
    TooLarge = 4,      // exceeds PsdDecodeOptions::maxOutputBytes
    Cancelled = 5,
    OutOfMemory = 6,
    NoComposite = 7,
};

struct PsdThumbnail {
    std::uint64_t offset = 0;
    std::uint32_t length = 0;
};

struct PsdInfo {
    std::uint16_t version = 0;   // 1 = PSD, 2 = PSB
    std::uint16_t channels = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint16_t depth = 0;
    PsdColorMode colorMode = PsdColorMode::Rgb;
    std::uint16_t compression = 0;
    int orientation = 0;              // EXIF 1..8, 0 = none
    bool mergedTransparency = false;  // first extra channel = composite alpha
    bool hasRealMergedData = true;    // false: saved without "Maximize compatibility"
    std::vector<std::uint8_t> icc;    // embedded ICC profile (0x040F)
    std::vector<std::uint8_t> palette;  // Indexed: 768 bytes (R[256], G[256], B[256])
    std::array<PsdThumbnail, 2> thumbnails{};  // modern RGB (1036), legacy BGR (1033)
    int transparentIndex = -1;          // Indexed: 0x0417
};

struct PsdDecodeOptions {
    // Keep every n-th row / column (1 = full resolution). When 0 and
    // targetBoxWidth/Height are non-zero, chooses the largest decimation whose
    // decoded size still covers the box (fast preview without re-parsing the
    // header). Clamped to [1, 64].
    std::uint32_t decimation = 1;
    std::uint32_t targetBoxWidth = 0;
    std::uint32_t targetBoxHeight = 0;
    bool applyExifOrientation = true;
    // Upper bound of the interleaved output buffer.
    std::uint64_t maxOutputBytes = 4ull << 30;
    CancellationToken cancel{};
};

struct PsdImage {
    PsdStatus status = PsdStatus::NotPsd;
    std::string message;
    PsdInfo info;
    // Interleaved samples (colour channels, then alpha when present), native
    // byte order, rows `stride` bytes apart.
    std::vector<std::uint8_t> pixels;
    std::uint32_t width = 0;  // after decimation
    std::uint32_t height = 0;
    std::size_t stride = 0;
    SampleType type = SampleType::U8;
    ColorModel model = ColorModel::Rgb;
    bool hasAlpha = false;
    bool cmykInverted = false;
    TransferFunction transfer = TransferFunction::Srgb;  // Linear for 32-bit float and Lab

    PixelView View() const noexcept;
};

// Header + resources + layer-count probe without touching pixel data or
// reading the layer section from disk.
std::optional<PsdInfo> ParsePsdInfo(IByteSource& source);
std::optional<PsdInfo> ParsePsdInfo(std::span<const std::uint8_t> data);

PsdImage DecodePsd(IByteSource& source, const PsdDecodeOptions& options = {});
PsdImage DecodePsd(std::span<const std::uint8_t> data, const PsdDecodeOptions& options = {});

// PackBits (Apple / TIFF / PSD RLE). Decodes `src` into exactly dst.size()
// bytes; never reads or writes out of bounds. Returns the number of bytes
// produced (a short row is zero-filled by the caller).
std::size_t UnpackBits(std::span<const std::uint8_t> src, std::span<std::uint8_t> dst) noexcept;

}  // namespace yaiv::core
