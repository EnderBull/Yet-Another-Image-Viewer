// SPDX-License-Identifier: GPL-3.0-or-later
// Unified CPU frame buffer produced by every decoder.
#pragma once

#include <cstddef>
#include <cstdint>

#include "yaiv/core/page_aligned_buffer.h"

namespace yaiv::core {

enum class PixelFormat : std::uint32_t {
    Unknown = 0,
    Bgra8Premultiplied = 1,     // 4 bytes / pixel, sRGB, premultiplied alpha (XAML / D2D native)
    Rgba16FloatPremultiplied = 2,  // 8 bytes / pixel, linear scRGB half floats (HDR path)
};

std::uint32_t BytesPerPixel(PixelFormat format) noexcept;

// Owning, move-only, tightly packed (stride == width * bpp) pixel buffer.
// Pixels live in OS pages (PageAlignedBuffer: VirtualAlloc / mmap), so
// destroying a frame returns its memory to the operating system immediately.
class FrameBuffer {
public:
    FrameBuffer() = default;
    FrameBuffer(FrameBuffer&&) noexcept = default;
    FrameBuffer& operator=(FrameBuffer&&) noexcept = default;
    FrameBuffer(const FrameBuffer&) = delete;
    FrameBuffer& operator=(const FrameBuffer&) = delete;

    // Returns an empty buffer when the size overflows or allocation fails.
    static FrameBuffer Allocate(std::uint32_t width, std::uint32_t height, PixelFormat format);

    bool Valid() const noexcept { return storage_.Valid(); }
    std::uint32_t Width() const noexcept { return width_; }
    std::uint32_t Height() const noexcept { return height_; }
    std::uint32_t Stride() const noexcept { return stride_; }
    PixelFormat Format() const noexcept { return format_; }
    std::size_t SizeBytes() const noexcept { return storage_.Size(); }
    // Memory really held (whole OS pages); used for cache accounting.
    std::size_t CommittedBytes() const noexcept { return storage_.CommittedBytes(); }
    std::byte* Data() noexcept { return storage_.Data(); }
    const std::byte* Data() const noexcept { return storage_.Data(); }
    std::byte* Row(std::uint32_t y) noexcept { return storage_.Data() + static_cast<std::size_t>(y) * stride_; }
    const std::byte* Row(std::uint32_t y) const noexcept {
        return storage_.Data() + static_cast<std::size_t>(y) * stride_;
    }

private:
    PageAlignedBuffer storage_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::uint32_t stride_ = 0;
    PixelFormat format_ = PixelFormat::Unknown;
};

// EXIF orientation (1..8) helpers. Values outside 1..8 are treated as 1.
bool OrientationSwapsAxes(int exifOrientation) noexcept;

// Returns a new buffer with the EXIF orientation applied (so the result is
// upright). Orientation 1 (or invalid) returns an empty buffer: callers keep
// the source as-is. Works for any pixel format (pixels are moved as opaque
// BytesPerPixel-sized blocks).
FrameBuffer ApplyExifOrientation(const FrameBuffer& source, int exifOrientation);

}  // namespace yaiv::core
