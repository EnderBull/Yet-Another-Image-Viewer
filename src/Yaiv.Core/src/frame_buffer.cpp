// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/frame_buffer.h"

#include <cstring>
#include <limits>
#include <new>

namespace yaiv::core {

std::uint32_t BytesPerPixel(PixelFormat format) noexcept {
    switch (format) {
        case PixelFormat::Bgra8Premultiplied:
            return 4;
        case PixelFormat::Rgba16FloatPremultiplied:
            return 8;
        default:
            return 0;
    }
}

FrameBuffer FrameBuffer::Allocate(std::uint32_t width, std::uint32_t height, PixelFormat format) {
    FrameBuffer fb;
    const std::uint32_t bpp = BytesPerPixel(format);
    if (width == 0 || height == 0 || bpp == 0) {
        return fb;
    }
    const std::uint64_t stride = static_cast<std::uint64_t>(width) * bpp;
    if (stride > std::numeric_limits<std::uint32_t>::max()) {
        return fb;
    }
    const std::uint64_t size = stride * height;
    if (size > static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
        return fb;
    }
    std::unique_ptr<std::byte[]> data(new (std::nothrow) std::byte[static_cast<std::size_t>(size)]);
    if (!data) {
        return fb;
    }
    fb.data_ = std::move(data);
    fb.size_ = static_cast<std::size_t>(size);
    fb.width_ = width;
    fb.height_ = height;
    fb.stride_ = static_cast<std::uint32_t>(stride);
    fb.format_ = format;
    return fb;
}

bool OrientationSwapsAxes(int exifOrientation) noexcept {
    return exifOrientation >= 5 && exifOrientation <= 8;
}

FrameBuffer ApplyExifOrientation(const FrameBuffer& source, int o) {
    if (!source.Valid() || o < 2 || o > 8) {
        return {};
    }
    const std::uint32_t w = source.Width();
    const std::uint32_t h = source.Height();
    const bool swap = OrientationSwapsAxes(o);
    FrameBuffer out = FrameBuffer::Allocate(swap ? h : w, swap ? w : h, source.Format());
    if (!out.Valid()) {
        return {};
    }
    const std::uint32_t bpp = BytesPerPixel(source.Format());
    const std::uint32_t ow = out.Width();
    const std::uint32_t oh = out.Height();

    for (std::uint32_t y = 0; y < oh; ++y) {
        std::byte* dst = out.Row(y);
        for (std::uint32_t x = 0; x < ow; ++x) {
            std::uint32_t sx = x;
            std::uint32_t sy = y;
            switch (o) {
                case 2: sx = w - 1 - x; sy = y; break;              // mirror horizontal
                case 3: sx = w - 1 - x; sy = h - 1 - y; break;      // rotate 180
                case 4: sx = x; sy = h - 1 - y; break;              // mirror vertical
                case 5: sx = y; sy = x; break;                      // transpose
                case 6: sx = y; sy = h - 1 - x; break;              // rotate 90 CW
                case 7: sx = w - 1 - y; sy = h - 1 - x; break;      // transverse
                case 8: sx = w - 1 - y; sy = x; break;              // rotate 90 CCW
                default: break;
            }
            std::memcpy(dst + static_cast<std::size_t>(x) * bpp,
                        source.Row(sy) + static_cast<std::size_t>(sx) * bpp, bpp);
        }
    }
    return out;
}

}  // namespace yaiv::core
