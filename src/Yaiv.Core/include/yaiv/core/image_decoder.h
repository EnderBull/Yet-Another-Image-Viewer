// SPDX-License-Identifier: GPL-3.0-or-later
// Decoder abstraction. Phase 1 ships a WIC implementation (Yaiv.Native);
// Phase 2/3 add LibRaw, libjxl, libheif, libavif, cfitsio, libtiff, libpng,
// libwebp, libjpeg-turbo (+ Ultra HDR gain maps) and PSD/PSB simply by
// registering more IImageDecoder instances in the DecoderRegistry.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "yaiv/core/animation.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_probe.h"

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

// Bounds nested parallelism on the calling decode thread. Zero leaves the
// decoder's normal limit in force for single-image work.
class ScopedDecodeThreadLimit {
public:
    explicit ScopedDecodeThreadLimit(unsigned limit) noexcept : previous_(limit_) { limit_ = limit; }
    ~ScopedDecodeThreadLimit() { limit_ = previous_; }
    ScopedDecodeThreadLimit(const ScopedDecodeThreadLimit&) = delete;
    ScopedDecodeThreadLimit& operator=(const ScopedDecodeThreadLimit&) = delete;

    static unsigned Cap(unsigned threads) noexcept { return limit_ != 0 && limit_ < threads ? limit_ : threads; }

private:
    inline static thread_local unsigned limit_ = 0;
    unsigned previous_;
};

struct LuminanceStats;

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
    // Phase 3A ----------------------------------------------------------
    // Container sub-image (ICO size, ...): -1 = decoder default (largest icon).
    std::int32_t subImageIndex = -1;
    // HDR sources (float JPEG XR, PQ / HLG PNG) are returned as RGBA16F scRGB
    // even when BGRA8 was requested, so the renderer can show real HDR.
    // Phase 3B: the same rule lets ICC-managed wide-gamut sources (Display P3,
    // Adobe RGB, ProPhoto, ...) come back as RGBA16F linear scRGB (not flagged
    // HDR) so colours outside sRGB survive as negative / >1 coordinates.
    bool allowHdrPromotion = true;
    // Moving frames use a bounded luminance sample for tone mapping.
    std::uint32_t hdrPeakSamples = 0;
    // Vector formats (SVG): rasterisation scale relative to the intrinsic size
    // (0 = 1.0). The result is still bounded by maxWidth / maxHeight.
    double vectorScale = 0.0;
    // Vector formats: optional region of the image (intrinsic units) to
    // rasterise; width/height 0 = whole image.
    float regionX = 0.0f;
    float regionY = 0.0f;
    float regionWidth = 0.0f;
    float regionHeight = 0.0f;
    // Phase 3B ----------------------------------------------------------
    // FITS/XISF: false (default) = Auto-STF stretch (faint nebulae visible at once),
    // true = original linear brightness (valid min/max or 0..1 mapping).
    bool fitsLinear = false;
    // Only the interactive viewer may substitute a verified camera rendition.
    bool cameraRendition = false;
    // Persistent thumbnails must never bake a temporary JXL DNG contact sheet into the cache.
    bool finalThumbnail = false;
    // Astronomy-only request: return original pixel statistics without rendering.
    LuminanceStats* sourceLuminance = nullptr;
};

enum class DecodeStatus : std::int32_t {
    Ok = 0,
    NotFound = 1,
    Unsupported = 2,  // this decoder cannot handle the file -> registry tries the next one
    Corrupt = 3,
    Cancelled = 4,
    OutOfMemory = 5,
    Failed = 6,
    NoComposite = 7,  // Photoshop document without a usable composite or preview
    AnimationTooLarge = 8,  // decoded frames exceed the configured playback budget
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
    // Phase 3A
    kImageFlagVector = 1u << 5,        // resolution independent (SVG): re-rasterise when zooming
    kImageFlagHighBitDepth = 1u << 6,  // > 8 bits per channel in the source
    kImageFlagMultiSize = 1u << 7,     // several embedded sizes (ICO): see ListSubImages
    // Phase 3B
    kImageFlagFits = 1u << 8,          // astronomical FITS (Auto-STF / linear toggle: DecodeRequest::fitsLinear)
    // Phase 6
    kImageFlagThumbCache = 1u << 9,    // thumbnail served by the on-disk thumbnail cache
    kImageFlagDocumentPreview = 1u << 10,  // Saved preview only (Photoshop or Illustrator)
    kImageFlagDdsCube = 1u << 12,    // frameCount is face count, six per cube
    kImageFlagCameraFull = 1u << 14,
    kImageFlagDdsVolume = 1u << 13,  // frameCount is base-level depth
    kImageFlagXisf = 1u << 11,        // XISF with the same stretch control as FITS
};

// Version of the file that supplied the pixels. A zero change time means the
// version is unknown (e.g. a generated image) and cannot authorize file actions.
struct SourceFileVersion {
    std::uint64_t volume = 0;
    std::uint64_t fileId = 0;
    std::uint64_t size = 0;
    std::uint64_t created = 0;
    std::uint64_t written = 0;
    std::uint64_t changed = 0;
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
    float contentPeakNits = 0.0f;  // HDR frames: robust brightest level (nits), 0 = SDR / unknown
    SourceFileVersion sourceVersion{};
    // Internal scheduling hint, never part of the public image flags.
    bool expensiveDngPreview = false;
    // Optional full-frame copy data. Count these with the frame in the cache,
    // but keep pixels_size and the display surface strictly pixel-only.
    PageAlignedBuffer rawCopy;
    std::function<FrameBuffer(CancellationToken)> sdrBase;
    std::size_t sdrBaseBytes = 0;
    bool directHdrSdr = false;
};

struct DecodeResult {
    DecodeStatus status = DecodeStatus::Failed;
    DecodedImage image;
    std::string message;  // diagnostic, UTF-8 (may be empty)
};

struct AnimationRequest {
    // Raw (sub-rectangle) frame memory limit; larger animations fail with
    // OutOfMemory and the viewer keeps showing the still first frame.
    std::uint64_t maxRawBytes = 1ull << 30;
    CancellationToken cancel{};
};

struct AnimationDecodeResult {
    DecodeStatus status = DecodeStatus::Failed;
    AnimationData animation;
    std::string message;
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

    // Phase 3A optional capabilities (thread-safe as well).
    // Embedded sizes of a multi-size container (ICO); empty = single image.
    virtual std::vector<SubImageInfo> ListSubImages(std::string_view /*utf8Path*/) { return {}; }
    // All frames of an animated image; Unsupported when the file is not animated
    // or the decoder cannot animate it.
    virtual AnimationDecodeResult DecodeAnimation(std::string_view /*utf8Path*/, const AnimationRequest& /*request*/) {
        AnimationDecodeResult r;
        r.status = DecodeStatus::Unsupported;
        return r;
    }
};

}  // namespace yaiv::core
