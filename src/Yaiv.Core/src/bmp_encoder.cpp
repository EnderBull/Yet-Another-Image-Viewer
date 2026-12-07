// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/bmp_encoder.h"

#include <limits>
#include <new>

namespace yaiv::core {

namespace {

void Le16(std::vector<std::uint8_t>& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v & 0xFF));
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void Le32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    Le16(b, v & 0xFFFF);
    Le16(b, v >> 16);
}

}  // namespace

std::vector<std::uint8_t> EncodeBmp(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height,
                                    std::size_t stride, std::uint32_t channels, bool withAlpha) {
    if (pixels == nullptr || width == 0 || height == 0 || (channels != 3 && channels != 4) ||
        stride < static_cast<std::size_t>(width) * channels || width > 0x7FFFFFFFu || height > 0x7FFFFFFFu) {
        return {};
    }
    const bool alpha = withAlpha && channels == 4;
    const std::uint32_t bpp = alpha ? 32u : 24u;
    const std::uint64_t rowBytes = ((static_cast<std::uint64_t>(width) * bpp + 31u) / 32u) * 4u;
    const std::uint32_t headerSize = alpha ? 108u : 40u;
    const std::uint64_t offset = 14u + headerSize;
    const std::uint64_t imageBytes = rowBytes * height;
    const std::uint64_t fileSize = offset + imageBytes;
    if (fileSize > std::numeric_limits<std::uint32_t>::max()) {
        return {};
    }
    std::vector<std::uint8_t> out;
    try {
        out.reserve(static_cast<std::size_t>(fileSize));
    } catch (const std::bad_alloc&) {
        return {};
    }
    // BITMAPFILEHEADER
    out.push_back('B');
    out.push_back('M');
    Le32(out, static_cast<std::uint32_t>(fileSize));
    Le32(out, 0);
    Le32(out, static_cast<std::uint32_t>(offset));
    // BITMAPINFOHEADER / BITMAPV4HEADER
    Le32(out, headerSize);
    Le32(out, width);
    Le32(out, height);  // positive: bottom-up
    Le16(out, 1);
    Le16(out, bpp);
    Le32(out, alpha ? 3u : 0u);  // BI_BITFIELDS / BI_RGB
    Le32(out, static_cast<std::uint32_t>(imageBytes));
    Le32(out, 2835);  // 72 dpi
    Le32(out, 2835);
    Le32(out, 0);
    Le32(out, 0);
    if (alpha) {
        Le32(out, 0x00FF0000u);  // red
        Le32(out, 0x0000FF00u);  // green
        Le32(out, 0x000000FFu);  // blue
        Le32(out, 0xFF000000u);  // alpha
        Le32(out, 0x73524742u);  // LCS_sRGB ('sRGB')
        for (int i = 0; i < 9 + 3; ++i) {
            Le32(out, 0);        // endpoints + gamma (unused for sRGB)
        }
    }
    const std::size_t pad = static_cast<std::size_t>(rowBytes) - static_cast<std::size_t>(width) * (bpp / 8u);
    for (std::uint32_t y = height; y-- > 0;) {
        const std::uint8_t* row = pixels + static_cast<std::size_t>(y) * stride;
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * channels;
            out.push_back(p[2]);
            out.push_back(p[1]);
            out.push_back(p[0]);
            if (alpha) {
                out.push_back(p[3]);
            }
        }
        out.insert(out.end(), pad, 0);
    }
    return out;
}

}  // namespace yaiv::core
