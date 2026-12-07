// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decision Q23): compact thumbnail block stored by the disk cache.
//
//   header (48 bytes, little endian): "YTB1", codec, flags, width, height,
//   source width / height, exif orientation, format name (16 bytes, NUL padded)
//   payload:
//     ThumbCodec::Qoi  — lossless QOI-style run / index / delta coding of the
//                        BGRA8 premultiplied pixels (pure C++, used for
//                        thumbnails with transparency and whenever no JPEG
//                        encoder is available);
//     ThumbCodec::Jpeg — a baseline JPEG (Q85, written by Yaiv.Native through
//                        libjpeg-turbo for opaque thumbnails).
// Pure C++20.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace yaiv::core {

enum class ThumbCodec : std::uint8_t {
    Qoi = 1,
    Jpeg = 2,
};

struct ThumbBlobInfo {
    ThumbCodec codec = ThumbCodec::Qoi;
    std::uint32_t flags = 0;          // ImageFlags of the decoded thumbnail (HasAlpha, EmbeddedPreview, ...)
    std::uint32_t width = 0;          // thumbnail pixels
    std::uint32_t height = 0;
    std::uint32_t sourceWidth = 0;    // full picture, display orientation
    std::uint32_t sourceHeight = 0;
    std::int32_t exifOrientation = 1;
    std::string formatName;           // container name of the source ("JPEG", "ARW", ...), <= 15 bytes kept
};

inline constexpr std::size_t kThumbBlobHeaderSize = 48;

// Lossless QOI-style coding of tightly packed BGRA8 (stride = width * 4).
std::vector<std::uint8_t> QoiEncodeBgra(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height);
// Decodes exactly width * height pixels; nullopt on truncated / malformed data.
std::optional<std::vector<std::uint8_t>> QoiDecodeBgra(std::span<const std::uint8_t> data, std::uint32_t width,
                                                       std::uint32_t height);

// Header + payload.
std::vector<std::uint8_t> WriteThumbBlob(const ThumbBlobInfo& info, std::span<const std::uint8_t> payload);
// Parses the header; *payload (optional) receives the payload view into `blob`.
std::optional<ThumbBlobInfo> ReadThumbBlob(std::span<const std::uint8_t> blob,
                                           std::span<const std::uint8_t>* payload = nullptr);

// True when every pixel is fully opaque (alpha == 255).
bool IsOpaqueBgra(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height, std::size_t stride) noexcept;

}  // namespace yaiv::core
