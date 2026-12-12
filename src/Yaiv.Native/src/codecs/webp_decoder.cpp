// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/webp_decoder.h"

#if defined(YAIV_HAVE_LIBWEBP)

#include <webp/decode.h>
#include <webp/demux.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <span>
#include <vector>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/animation.h"
#include "yaiv/core/icc_profile.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/jpeg_metadata.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

class Demux {
public:
    Demux(const std::uint8_t* data, std::size_t size) noexcept {
        WebPData wd;
        wd.bytes = data;
        wd.size = size;
        demux_ = WebPDemux(&wd);
    }
    ~Demux() {
        if (demux_ != nullptr) WebPDemuxDelete(demux_);
    }
    Demux(const Demux&) = delete;
    Demux& operator=(const Demux&) = delete;
    WebPDemuxer* Get() const noexcept { return demux_; }

private:
    WebPDemuxer* demux_ = nullptr;
};

class FrameIter {
public:
    FrameIter() noexcept { std::memset(&iter_, 0, sizeof(iter_)); }
    ~FrameIter() {
        if (valid_) WebPDemuxReleaseIterator(&iter_);
    }
    FrameIter(const FrameIter&) = delete;
    FrameIter& operator=(const FrameIter&) = delete;
    bool Get(WebPDemuxer* d, int frame) noexcept {
        if (valid_) {
            WebPDemuxReleaseIterator(&iter_);
        }
        valid_ = WebPDemuxGetFrame(d, frame, &iter_) != 0;
        return valid_;
    }
    const WebPIterator& operator*() const noexcept { return iter_; }

private:
    WebPIterator iter_;
    bool valid_ = false;
};

// Decodes one frame bitstream into `out` with the requested colourspace and
// optional scaling (external memory: no extra copy).
bool DecodeFragment(const WebPData& fragment, WEBP_CSP_MODE mode, std::uint8_t* out, int stride, std::size_t outSize,
                    int scaledW, int scaledH, bool allowThreads = false) {
    WebPDecoderConfig config;
    if (WebPInitDecoderConfig(&config) == 0) {
        return false;
    }
    if (allowThreads && WebPGetFeatures(fragment.bytes, fragment.size, &config.input) == VP8_STATUS_OK) {
        config.options.use_threads = config.input.format == 1;  // Lossy VP8 only.
    }
    if (scaledW > 0 && scaledH > 0) {
        config.options.use_scaling = 1;
        config.options.scaled_width = scaledW;
        config.options.scaled_height = scaledH;
    }
    config.output.colorspace = mode;
    config.output.is_external_memory = 1;
    config.output.u.RGBA.rgba = out;
    config.output.u.RGBA.stride = stride;
    config.output.u.RGBA.size = outSize;
    const VP8StatusCode status = WebPDecode(fragment.bytes, fragment.size, &config);
    WebPFreeDecBuffer(&config.output);
    return status == VP8_STATUS_OK;
}

std::span<const std::uint8_t> IccOf(WebPDemuxer* d) {
    if ((WebPDemuxGetI(d, WEBP_FF_FORMAT_FLAGS) & ICCP_FLAG) == 0) {
        return {};
    }
    WebPChunkIterator chunk;
    std::memset(&chunk, 0, sizeof(chunk));
    if (WebPDemuxGetChunk(d, "ICCP", 1, &chunk) == 0) {
        return {};
    }
    // The payload points into the caller's file buffer and stays valid after release.
    std::span<const std::uint8_t> icc(chunk.chunk.bytes, chunk.chunk.size);
    WebPDemuxReleaseChunkIterator(&chunk);
    return icc;
}

int WebpOrientation(WebPDemuxer* demux) {
    WebPChunkIterator chunk{};
    if (WebPDemuxGetChunk(demux, "EXIF", 1, &chunk) == 0) {
        return 1;
    }
    // The payload is owned by the original file buffer.
    std::span<const std::uint8_t> tiff(chunk.chunk.bytes, chunk.chunk.size);
    WebPDemuxReleaseChunkIterator(&chunk);
    if (tiff.size() >= 6 && std::memcmp(tiff.data(), "Exif\0\0", 6) == 0) {
        tiff = tiff.subspan(6);
    }
    return std::max(1, core::ParseTiffOrientation(tiff.data(), tiff.size()));
}

DecodeResult DecodeWebp(std::span<const std::uint8_t> bytes, const core::DecodeRequest& request, bool shellThumbnail) {
    if (core::SniffImageContainer(bytes.data(), bytes.size()) != core::ImageContainer::WebP) {
        return Fail(DecodeStatus::Unsupported, "not a WebP file");
    }
    Demux demux(bytes.data(), bytes.size());
    if (demux.Get() == nullptr) {
        return Fail(DecodeStatus::Unsupported, "libwebp: cannot parse container");
    }
    const auto canvasW = WebPDemuxGetI(demux.Get(), WEBP_FF_CANVAS_WIDTH);
    const auto canvasH = WebPDemuxGetI(demux.Get(), WEBP_FF_CANVAS_HEIGHT);
    const auto frames = WebPDemuxGetI(demux.Get(), WEBP_FF_FRAME_COUNT);
    const std::uint32_t flags = WebPDemuxGetI(demux.Get(), WEBP_FF_FORMAT_FLAGS);
    const auto pixels = static_cast<std::uint64_t>(canvasW) * canvasH;
    FrameIter iter;
    if (canvasW == 0 || canvasH == 0 || (shellThumbnail && pixels > 100000000) ||
        frames == 0 || !iter.Get(demux.Get(), 1)) {
        return Fail(DecodeStatus::Unsupported, "libwebp: no frame");
    }
    const std::span<const std::uint8_t> icc = IccOf(demux.Get());
    bool iccIsSrgb = icc.empty();
    if (!icc.empty()) {
        const core::IccSummary s = core::ParseIccProfile(icc.data(), icc.size());
        iccIsSrgb = !s.valid || core::IccIsSrgbEquivalent(s);
    }
    const bool animated = frames > 1;
    const int orientation = request.applyExifOrientation ? WebpOrientation(demux.Get()) : 1;
    const bool allowThreads = shellThumbnail && (flags & ANIMATION_FLAG) == 0 && pixels >= 1000000;
    const WebPIterator& it = *iter;
    const bool fullCanvas = it.x_offset == 0 && it.y_offset == 0 && static_cast<std::uint32_t>(it.width) == canvasW &&
                            static_cast<std::uint32_t>(it.height) == canvasH;

    core::DecodedImage image;
    image.formatName = "WebP";
    if (iccIsSrgb) {
        // Premultiplied BGRA straight into the frame; scaled decoding for previews.
        // libwebp scales the stored pixels before FinishFrame rotates them.
        const bool swap = core::OrientationSwapsAxes(orientation);
        const auto maxW = swap ? request.maxHeight : request.maxWidth;
        const auto maxH = swap ? request.maxWidth : request.maxHeight;
        auto [w, h] = fullCanvas ? core::FitWithin(canvasW, canvasH, maxW, maxH)
                                 : std::pair<std::uint32_t, std::uint32_t>{canvasW, canvasH};
        image.frame = core::FrameBuffer::Allocate(w, h, core::PixelFormat::Bgra8Premultiplied);
        if (!image.frame.Valid()) {
            return Fail(DecodeStatus::OutOfMemory, "WebP: cannot allocate frame");
        }
        std::memset(image.frame.Data(), 0, image.frame.SizeBytes());
        auto* base = reinterpret_cast<std::uint8_t*>(image.frame.Data());
        bool ok;
        if (fullCanvas) {
            const bool scaled = w != canvasW || h != canvasH;
            ok = DecodeFragment(it.fragment, MODE_bgrA, base, static_cast<int>(image.frame.Stride()), image.frame.SizeBytes(),
                                scaled ? static_cast<int>(w) : 0, scaled ? static_cast<int>(h) : 0, allowThreads);
        } else {
            // First frame of an animation placed on a transparent canvas.
            std::uint8_t* dst = base + static_cast<std::size_t>(it.y_offset) * image.frame.Stride() +
                                static_cast<std::size_t>(it.x_offset) * 4;
            const std::size_t room = image.frame.SizeBytes() - static_cast<std::size_t>(dst - base);
            ok = it.x_offset + it.width <= static_cast<int>(canvasW) && it.y_offset + it.height <= static_cast<int>(canvasH) &&
                 DecodeFragment(it.fragment, MODE_bgrA, dst, static_cast<int>(image.frame.Stride()), room, 0, 0);
        }
        if (!ok) {
            return Fail(DecodeStatus::Unsupported, "libwebp: decode failed");
        }
        if (it.has_alpha != 0 || (flags & ALPHA_FLAG) != 0 || !fullCanvas) {
            image.flags |= core::kImageFlagHasAlpha;
        }
    } else {
        // ICC managed: straight RGBA, then lcms2 / built-in conversion.
        std::vector<std::uint8_t> rgba;
        try {
            rgba.assign(static_cast<std::size_t>(canvasW) * canvasH * 4, 0);
        } catch (const std::bad_alloc&) {
            return Fail(DecodeStatus::OutOfMemory, "WebP: out of memory");
        }
        const std::size_t stride = static_cast<std::size_t>(canvasW) * 4;
        if (it.x_offset + it.width > static_cast<int>(canvasW) || it.y_offset + it.height > static_cast<int>(canvasH)) {
            return Fail(DecodeStatus::Unsupported, "libwebp: frame outside canvas");
        }
        std::uint8_t* dst = rgba.data() + static_cast<std::size_t>(it.y_offset) * stride + static_cast<std::size_t>(it.x_offset) * 4;
        if (!DecodeFragment(it.fragment, MODE_RGBA, dst, static_cast<int>(stride),
                            rgba.size() - static_cast<std::size_t>(dst - rgba.data()), 0, 0, allowThreads)) {
            return Fail(DecodeStatus::Unsupported, "libwebp: decode failed");
        }
        color::ConvertRequest cr;
        cr.view.data = rgba.data();
        cr.view.width = canvasW;
        cr.view.height = canvasH;
        cr.view.stride = stride;
        cr.view.type = core::SampleType::U8;
        cr.view.model = core::ColorModel::Rgb;
        cr.view.hasAlpha = true;
        cr.icc = icc;
        cr.allowWideGamut = request.allowHdrPromotion;
        cr.cancel = request.cancel;
        const DecodeStatus s = color::ConvertToImage(image, cr);
        if (s != DecodeStatus::Ok) {
            return Fail(s, "WebP colour conversion failed");
        }
    }
    if (animated) {
        image.flags |= core::kImageFlagAnimated;
        image.frameCount = frames;
    }
    if (FinishFrame(image, orientation, canvasW, canvasH, request) != DecodeStatus::Ok || !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "WebP: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

}  // namespace

DecodeResult WebpDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                    "WebP: cannot read file");
    }
    return DecodeWebp(file.bytes, request, false);
}

DecodeResult DecodeWebpThumbnail(std::span<const std::uint8_t> bytes, const core::DecodeRequest& request) {
    return DecodeWebp(bytes, request, true);
}

core::AnimationDecodeResult WebpDecoder::DecodeAnimation(std::string_view utf8Path, const core::AnimationRequest& request) {
    core::AnimationDecodeResult r;
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        r.status = file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported;
        return r;
    }
    Demux demux(file.bytes.data(), file.bytes.size());
    if (demux.Get() == nullptr) {
        r.status = DecodeStatus::Unsupported;
        return r;
    }
    const auto frames = WebPDemuxGetI(demux.Get(), WEBP_FF_FRAME_COUNT);
    if (frames < 2) {
        r.status = DecodeStatus::Unsupported;  // not animated
        return r;
    }
    core::AnimationData& anim = r.animation;
    const int orientation = WebpOrientation(demux.Get());
    const bool swap = core::OrientationSwapsAxes(orientation);
    const auto canvasW = WebPDemuxGetI(demux.Get(), WEBP_FF_CANVAS_WIDTH);
    const auto canvasH = WebPDemuxGetI(demux.Get(), WEBP_FF_CANVAS_HEIGHT);
    anim.canvasWidth = swap ? canvasH : canvasW;
    anim.canvasHeight = swap ? canvasW : canvasH;
    anim.totalPlays = core::WebPTotalPlays(WebPDemuxGetI(demux.Get(), WEBP_FF_LOOP_COUNT));
    anim.hasAlpha = (WebPDemuxGetI(demux.Get(), WEBP_FF_FORMAT_FLAGS) & ALPHA_FLAG) != 0;
    anim.formatName = "WebP";
    std::uint64_t rawBytes = 0;
    FrameIter iter;
    try {
        anim.frames.reserve(frames);
        for (std::uint32_t i = 1; i <= frames; ++i) {
            if (request.cancel.IsCancelled()) {
                r.status = DecodeStatus::Cancelled;
                return r;
            }
            if (!iter.Get(demux.Get(), static_cast<int>(i))) {
                r.status = DecodeStatus::Corrupt;
                r.message = "libwebp: missing frame";
                return r;
            }
            const WebPIterator& it = *iter;
            if (it.width <= 0 || it.height <= 0 || it.x_offset < 0 || it.y_offset < 0 ||
                it.width > static_cast<int>(canvasW) - it.x_offset ||
                it.height > static_cast<int>(canvasH) - it.y_offset) {
                r.status = DecodeStatus::Corrupt;
                return r;
            }
            core::AnimationFrame frame;
            frame.pixels = core::FrameBuffer::Allocate(static_cast<std::uint32_t>(it.width), static_cast<std::uint32_t>(it.height),
                                                       core::PixelFormat::Bgra8Premultiplied);
            if (!frame.pixels.Valid()) {
                r.status = DecodeStatus::OutOfMemory;
                return r;
            }
            rawBytes += frame.pixels.SizeBytes();
            if (rawBytes > request.maxRawBytes) {
                r.status = DecodeStatus::OutOfMemory;
                r.message = "animation exceeds the frame memory limit";
                return r;
            }
            if (!DecodeFragment(it.fragment, MODE_bgrA, reinterpret_cast<std::uint8_t*>(frame.pixels.Data()),
                                static_cast<int>(frame.pixels.Stride()), frame.pixels.SizeBytes(), 0, 0)) {
                r.status = DecodeStatus::Corrupt;
                r.message = "libwebp: frame decode failed";
                return r;
            }
            frame.left = it.x_offset;
            frame.top = it.y_offset;
            if (orientation != 1) {
                // Transform each delta rectangle and its position in the
                // stored canvas, so blending and disposal stay aligned.
                if (orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8) {
                    frame.left = static_cast<int>(canvasW) - it.x_offset - it.width;
                }
                if (orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7) {
                    frame.top = static_cast<int>(canvasH) - it.y_offset - it.height;
                }
                if (swap) std::swap(frame.left, frame.top);
                frame.pixels = core::ApplyExifOrientation(frame.pixels, orientation);
                if (!frame.pixels.Valid()) {
                    r.status = DecodeStatus::OutOfMemory;
                    return r;
                }
            }
            frame.delayMs = it.duration > 0 ? static_cast<std::uint32_t>(it.duration) : 0u;
            frame.disposal = it.dispose_method == WEBP_MUX_DISPOSE_BACKGROUND ? core::DisposalMethod::RestoreBackground
                                                                              : core::DisposalMethod::None;
            frame.blend = it.blend_method == WEBP_MUX_NO_BLEND ? core::BlendMode::Replace : core::BlendMode::AlphaOver;
            anim.frames.push_back(std::move(frame));
        }
    } catch (const std::bad_alloc&) {
        r.status = DecodeStatus::OutOfMemory;
        return r;
    }
    r.status = DecodeStatus::Ok;
    return r;
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBWEBP
