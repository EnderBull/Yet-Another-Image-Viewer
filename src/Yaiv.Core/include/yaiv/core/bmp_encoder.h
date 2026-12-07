// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5: zero-dependency BMP writer for SDR exports.
//   24-bit: BITMAPINFOHEADER, BI_RGB, bottom-up rows padded to 4 bytes.
//   32-bit: BITMAPV4HEADER, BI_BITFIELDS (B8 G8 R8 A8 masks), straight alpha,
//           as written by Windows / WIC for transparent bitmaps.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace yaiv::core {

// `pixels`: interleaved 8-bit RGB (channels 3) or RGBA (channels 4, straight
// alpha), `stride` bytes per row. withAlpha (channels 4 only) selects the
// 32-bit layout. Empty on invalid input or when the file would exceed 4 GiB.
std::vector<std::uint8_t> EncodeBmp(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height,
                                    std::size_t stride, std::uint32_t channels, bool withAlpha);

}  // namespace yaiv::core
