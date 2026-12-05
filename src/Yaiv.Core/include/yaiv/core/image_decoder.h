// SPDX-License-Identifier: GPL-3.0-or-later
// Decoder abstraction. Phase 1 ships a WIC implementation (Yaiv.Native);
// Phase 2/3 add LibRaw, libjxl, libheif, libavif, libultrahdr, cfitsio, ...
// simply by registering more IImageDecoder instances in the DecoderRegistry.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yaiv/core/frame_buffer.h"

namespace yaiv::core {

// Cooperative cancellation backed by a plain int32 owned by the caller
// (e.g. pinned memory on the C# side). Non-zero means "cancel".
class CancellationToken {
public:
    CancellationToken() noexcept = default;
    explicit CancellationToken(std::int32_t* flag) noexcept : flag_(flag) {}
    bool IsCancelled() const noexcept {
        return flag_ != nullptr && std::atomic_ref<std::int32_t>(*flag_).load(std::memory_order_relaxed) != 0;
    }

private:
    std::int32_t* flag_ = nullptr;
};

// Quality tier of a decode / cache entry (two-stage progressive pipeline).
//   Preview : fastest screen-sized frame. RAW decoders return the embedded
//             JPEG preview (milliseconds) — used for browsing and burst playback.
//   Full    : best available rendition (full RAW demosaic when a codec exists).
enum class QualityTier : std::uint8_t {
    Preview = 0,
    Full = 1,
};

struct DecodeRequest {
    PixelFormat format = PixelFormat::Bgra8Premultiplied;
    QualityTier quality = QualityTier::Full;
    // Optional bounding box (in upright/display orientation). When non-zero
    // and the image is larger, decoders should produce a downscaled image that
    // fits the box, preserving aspect ratio (fast preview path).
    std::uint32_t maxWidth = 0;
    std::uint32_t maxHeight = 0;
    bool applyExifOrientation = true;
    CancellationToken cancel{};
};

enum class DecodeStatus : std::int32_t {
    Ok = 0,
    NotFound = 1,
    Unsupported = 2,  // this decoder cannot handle the file -> registry tries the next one
    Corrupt = 3,
    Cancelled = 4,
    OutOfMemory = 5,
    Failed = 6,
};

enum ImageFlags : std::uint32_t {
    kImageFlagNone = 0,
    kImageFlagHasAlpha = 1u << 0,
    kImageFlagHdr = 1u << 1,
    kImageFlagAnimated = 1u << 2,
    kImageFlagDownscaled = 1u << 3,  // frame is smaller than the source (preview)
    // Frame comes from a JPEG preview embedded in a RAW file (stage one), or a
    // Full request fell back to it because no RAW codec is available.
    kImageFlagEmbeddedPreview = 1u << 4,
};

struct DecodedImage {
    FrameBuffer frame;
    // Full source dimensions in display orientation (after EXIF rotation).
    std::uint32_t sourceWidth = 0;
    std::uint32_t sourceHeight = 0;
    std::uint32_t frameCount = 1;
    std::uint32_t flags = kImageFlagNone;
    int exifOrientation = 1;
    std::string formatName;  // e.g. "JPEG"
};

struct DecodeResult {
    DecodeStatus status = DecodeStatus::Failed;
    DecodedImage image;
    std::string message;  // diagnostic, UTF-8 (may be empty)
};

class IImageDecoder {
public:
    virtual ~IImageDecoder() = default;

    virtual std::string_view Name() const noexcept = 0;
    // Lower-case extensions without dots, e.g. {"jpg", "jpeg"}.
    virtual std::vector<std::string> Extensions() const = 0;
    // Higher priority decoders are tried first for the same extension.
    virtual int Priority() const noexcept { return 0; }
    // Must be thread-safe: the registry may call Decode concurrently.
    virtual DecodeResult Decode(std::string_view utf8Path, const DecodeRequest& request) = 0;
};

}  // namespace yaiv::core
