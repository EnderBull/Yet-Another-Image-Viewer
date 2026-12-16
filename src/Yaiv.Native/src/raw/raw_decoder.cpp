// SPDX-License-Identifier: GPL-3.0-or-later
#include "raw/raw_decoder.h"

#include <memory>
#include <new>
#include <span>
#include <string>
#include <utility>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#if defined(YAIV_HAVE_GPR)
#include "gpr.h"
#endif
#include "wic/wic_decoder.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/raw_preview_extractor.h"
#include "yaiv/core/raw_tone_match.h"
#include "yaiv/core/utf8.h"

#if defined(YAIV_HAVE_TURBOJPEG)
#include "codecs/jpeg_decoder.h"
#endif

#if defined(YAIV_HAVE_LIBRAW)
#include <libraw/libraw.h>
#endif

namespace yaiv::native::raw {

using core::DecodeResult;
using core::DecodeStatus;
using core::RawPreviewStatus;

namespace {

DecodeResult Make(DecodeStatus status, std::string message) {
    DecodeResult r;
    r.status = status;
    r.message = std::move(message);
    return r;
}

DecodeStatus MapPreviewStatus(RawPreviewStatus s) noexcept {
    switch (s) {
        case RawPreviewStatus::Ok: return DecodeStatus::Ok;
        case RawPreviewStatus::NotFound: return DecodeStatus::NotFound;
        case RawPreviewStatus::NotRaw: return DecodeStatus::Unsupported;
        case RawPreviewStatus::NoPreview: return DecodeStatus::Unsupported;
        case RawPreviewStatus::Corrupt: return DecodeStatus::Corrupt;
        case RawPreviewStatus::OutOfMemory: return DecodeStatus::OutOfMemory;
        case RawPreviewStatus::IoError:
        default: return DecodeStatus::Failed;
    }
}

std::string Upper(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return s;
}

// Stage one: embedded JPEG. `largest` ignores the box (Full-tier fallback).
DecodeResult DecodeEmbeddedPreview(std::string_view utf8Path, const core::DecodeRequest& request, bool largest) {
    const std::uint32_t boxW = largest ? 0 : request.maxWidth;
    const std::uint32_t boxH = largest ? 0 : request.maxHeight;
    core::RawPreview preview = core::ExtractRawPreviewFile(utf8Path, boxW, boxH);
    if (preview.status != RawPreviewStatus::Ok) {
        return Make(MapPreviewStatus(preview.status), "RAW: no usable embedded preview");
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }
    // Orientation of the RAW container wins over the JPEG's own EXIF (and is
    // applied exactly once — the stream's metadata is not read again).
    const int orientation = request.applyExifOrientation ? preview.orientation : 1;
    DecodeResult r;
#if defined(YAIV_HAVE_TURBOJPEG)
    // Phase 3B: SIMD libjpeg-turbo with native IDCT scaling (burst playback).
    core::DecodeRequest jpegRequest = request;
    jpegRequest.allowHdrPromotion = false;  // embedded previews are SDR
    r = codecs::DecodeJpegMemory(reinterpret_cast<const std::uint8_t*>(preview.jpeg.data()), preview.jpeg.size(),
                                 jpegRequest, orientation);
    if (r.status != DecodeStatus::Ok && r.status != DecodeStatus::Cancelled)
#endif
    {
        r = wic::DecodeMemory(preview.jpeg.data(), preview.jpeg.size(), request, orientation);
    }
    if (r.status != DecodeStatus::Ok) {
        return r;
    }
    r.image.formatName = preview.format;
    r.image.flags |= core::kImageFlagEmbeddedPreview;

    // Report the largest embedded rendition as the source size when a smaller
    // one was decoded (same aspect ratio only), so the viewer knows there is
    // more resolution to fetch when the user zooms in.
    const int o = request.applyExifOrientation ? preview.orientation : 1;
    const bool swap = core::OrientationSwapsAxes(o);
    const std::uint32_t lw = swap ? preview.largestHeight : preview.largestWidth;
    const std::uint32_t lh = swap ? preview.largestWidth : preview.largestHeight;
    if (lw > r.image.sourceWidth && lh > r.image.sourceHeight && r.image.sourceWidth > 0 && r.image.sourceHeight > 0) {
        const double a = static_cast<double>(lw) / lh;
        const double b = static_cast<double>(r.image.sourceWidth) / r.image.sourceHeight;
        if (a / b > 0.98 && a / b < 1.02) {
            r.image.sourceWidth = lw;
            r.image.sourceHeight = lh;
            r.image.flags |= core::kImageFlagDownscaled;
        }
    }
    return r;
}

#if defined(YAIV_HAVE_LIBRAW)

int LibRawProgress(void* data, enum LibRaw_progress, int, int) {
    const auto* cancel = static_cast<const core::CancellationToken*>(data);
    return cancel != nullptr && cancel->IsCancelled() ? 1 : 0;
}

struct ProcessedImage {
    libraw_processed_image_t* image = nullptr;
    ~ProcessedImage() {
        if (image != nullptr) {
            LibRaw::dcraw_clear_mem(image);
        }
    }
};

DecodeResult DecodeLibRawPreview(std::string_view utf8Path, const core::DecodeRequest& request) {
    const std::string format = Upper(core::ExtractExtension(utf8Path));
    // Try LibRaw's vendor thumbnail before the heavier half-size demosaic.
    if (format != "3FR" && format != "IIQ" && format != "NRW" && format != "FFF" &&
        format != "CRW" && format != "SRF" && format != "SR2" &&
        format != "MRW" && format != "X3F" && format != "DCR" && format != "KDC" && format != "ERF") {
        return Make(DecodeStatus::Unsupported, {});
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }
    auto raw = std::make_unique<LibRaw>();
    const auto path = core::PathFromUtf8(utf8Path);
    if (raw->open_file(path.c_str()) != LIBRAW_SUCCESS || raw->unpack_thumb() != LIBRAW_SUCCESS) {
        return Make(DecodeStatus::Unsupported, "LibRaw: no usable embedded thumbnail");
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }

    const auto& thumb = raw->imgdata.thumbnail;
    if (thumb.thumb == nullptr || thumb.tlength == 0) {
        return Make(DecodeStatus::Unsupported, "LibRaw: empty thumbnail");
    }
    constexpr int orientations[]{1, 2, 4, 3, 5, 8, 6, 7};
    const int flip = raw->imgdata.sizes.flip;
    const int orientation = request.applyExifOrientation && flip >= 0 && flip < 8 ? orientations[flip] : 1;
    const auto* pixels = reinterpret_cast<const std::uint8_t*>(thumb.thumb);
    DecodeResult result;
    if (thumb.tformat == LIBRAW_THUMBNAIL_JPEG) {
#if defined(YAIV_HAVE_TURBOJPEG)
        core::DecodeRequest jpegRequest = request;
        jpegRequest.allowHdrPromotion = false;
        result = codecs::DecodeJpegMemory(pixels, thumb.tlength, jpegRequest, orientation);
        if (result.status != DecodeStatus::Ok && result.status != DecodeStatus::Cancelled)
#endif
        {
            result = wic::DecodeMemory(pixels, thumb.tlength, request, orientation);
        }
    } else if (thumb.tformat == LIBRAW_THUMBNAIL_BITMAP && thumb.twidth != 0 && thumb.theight != 0 &&
               (thumb.tcolors == 1 || thumb.tcolors == 3)) {
        const auto stride = static_cast<std::size_t>(thumb.twidth) * static_cast<std::size_t>(thumb.tcolors);
        if (stride * thumb.theight > thumb.tlength) {
            return Make(DecodeStatus::Unsupported, "LibRaw: truncated thumbnail");
        }
        color::ConvertRequest convert;
        convert.view.data = pixels;
        convert.view.width = thumb.twidth;
        convert.view.height = thumb.theight;
        convert.view.stride = stride;
        convert.view.model = thumb.tcolors == 1 ? core::ColorModel::Gray : core::ColorModel::Rgb;
        convert.cancel = request.cancel;
        result.status = color::ConvertToImage(result.image, convert);
        if (result.status == DecodeStatus::Ok &&
            (codecs::FinishFrame(result.image, orientation, thumb.twidth, thumb.theight, request) != DecodeStatus::Ok ||
             !codecs::ApplyFormatPolicy(result.image, request))) {
            return Make(DecodeStatus::OutOfMemory, "LibRaw: thumbnail allocation failed");
        }
    } else {
        return Make(DecodeStatus::Unsupported, "LibRaw: unsupported thumbnail encoding");
    }
    if (result.status == DecodeStatus::Ok) {
        auto& image = result.image;
        const bool swapped = core::OrientationSwapsAxes(orientation);
        const std::uint32_t rawWidth = swapped ? raw->imgdata.sizes.height : raw->imgdata.sizes.width;
        const std::uint32_t rawHeight = swapped ? raw->imgdata.sizes.width : raw->imgdata.sizes.height;
        if (rawWidth >= image.frame.Width() && rawHeight >= image.frame.Height()) {
            image.sourceWidth = rawWidth;
            image.sourceHeight = rawHeight;
            if (rawWidth > image.frame.Width() || rawHeight > image.frame.Height()) {
                image.flags |= core::kImageFlagDownscaled;
            }
        }
        image.formatName = format;
        image.flags |= core::kImageFlagEmbeddedPreview;
    }
    return result;
}

// Stage two with LibRaw: camera white balance, un-stretched 16-bit linear
// sRGB-primaries output, smoothly tone-matched to the RAW's own embedded
// camera preview so Stage-2 sharpening does not jump to lifted shadows or
// compressed highlights.
DecodeResult DecodeLibRaw(std::string_view utf8Path, const core::DecodeRequest& request) {
    const bool halfSize = request.quality == core::QualityTier::Preview;
    // Read through std::filesystem (UTF-16 on Windows): LibRaw never sees the UTF-8 path.
    codecs::FileBytes file = codecs::ReadAll(utf8Path, 2ull << 30);
    if (file.status != DecodeStatus::Ok) {
        return Make(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                    "LibRaw: cannot read file");
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }

#if defined(YAIV_HAVE_GPR)
    if (core::ExtractExtension(utf8Path) == "gpr") {
        auto decoded = DecodeGpr(file.bytes, request);
        if (decoded.status != DecodeStatus::Ok || halfSize) return decoded;
    }
#endif
    // Decode a tiny (~256 px) copy of the embedded camera preview straight from
    // `file.bytes` (zero extra disk I/O) as the tonal reference for Stage-2 RAW.
    core::FrameBuffer refPreview;
    if (!halfSize) {
        core::MemoryByteSource memSrc(std::as_bytes(std::span<const std::uint8_t>(file.bytes)));
        core::RawPreview preview = core::ExtractRawPreview(memSrc, core::ExtractExtension(utf8Path), 256, 256);
        if (preview.status == RawPreviewStatus::Ok && !preview.jpeg.empty() && !request.cancel.IsCancelled()) {
            core::DecodeRequest refReq;
            refReq.quality = core::QualityTier::Preview;
            refReq.format = core::PixelFormat::Bgra8Premultiplied;
            refReq.maxWidth = 256;
            refReq.maxHeight = 256;
            refReq.applyExifOrientation = request.applyExifOrientation;
            refReq.allowHdrPromotion = false;
            refReq.cancel = request.cancel;
            const int orientation = request.applyExifOrientation ? preview.orientation : 1;
            DecodeResult rr;
#if defined(YAIV_HAVE_TURBOJPEG)
            rr = codecs::DecodeJpegMemory(reinterpret_cast<const std::uint8_t*>(preview.jpeg.data()),
                                          preview.jpeg.size(), refReq, orientation);
            if (rr.status != DecodeStatus::Ok && rr.status != DecodeStatus::Cancelled)
#endif
            {
                rr = wic::DecodeMemory(preview.jpeg.data(), preview.jpeg.size(), refReq, orientation);
            }
            if (rr.status == DecodeStatus::Ok && rr.image.frame.Valid() &&
                rr.image.frame.Format() == core::PixelFormat::Bgra8Premultiplied) {
                refPreview = std::move(rr.image.frame);
            }
        }
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }

    try {
        auto raw = std::make_unique<LibRaw>(0);
        libraw_output_params_t& p = raw->imgdata.params;
        p.half_size = halfSize ? 1 : 0;
        p.use_camera_wb = 1;
        p.use_auto_wb = 0;
        p.use_camera_matrix = 1;
        p.output_bps = 16;
        p.output_color = 1;   // sRGB / BT.709 primaries
        p.gamm[0] = 1.0;      // linear sensor output
        p.gamm[1] = 1.0;
        p.no_auto_bright = 1; // keep raw highlight headroom; tone curve fitted cleanly below
        p.highlight = 0;      // clean clip without magenta highlight artefacts
        p.user_flip = request.applyExifOrientation ? -1 : 0;
        raw->set_progress_handler(LibRawProgress, const_cast<core::CancellationToken*>(&request.cancel));
        if (raw->open_buffer(file.bytes.data(), file.bytes.size()) != LIBRAW_SUCCESS || raw->unpack() != LIBRAW_SUCCESS) {
            return Make(DecodeStatus::Unsupported, "LibRaw: unsupported or damaged RAW");
        }
        if (request.cancel.IsCancelled()) {
            return Make(DecodeStatus::Cancelled, "cancelled");
        }
        const std::uint32_t rawWidth = raw->imgdata.sizes.width;
        const std::uint32_t rawHeight = raw->imgdata.sizes.height;
        const int processed = raw->dcraw_process();
        if (request.cancel.IsCancelled() || processed == LIBRAW_CANCELLED_BY_CALLBACK) {
            return Make(DecodeStatus::Cancelled, "cancelled");
        }
        if (processed != LIBRAW_SUCCESS) {
            return Make(DecodeStatus::Unsupported, "LibRaw: processing failed");
        }
        int error = 0;
        ProcessedImage out;
        out.image = raw->dcraw_make_mem_image(&error);
        if (out.image == nullptr || error != LIBRAW_SUCCESS || out.image->type != LIBRAW_IMAGE_BITMAP ||
            out.image->colors != 3 || out.image->bits != 16 || out.image->width == 0 || out.image->height == 0) {
            return Make(DecodeStatus::Unsupported, "LibRaw: unexpected output image");
        }
        const bool axesSwapped = request.applyExifOrientation && (raw->imgdata.sizes.flip & 4) != 0;
        raw->recycle();
        file.bytes = {};

        const auto* rgb16 = reinterpret_cast<const std::uint16_t*>(out.image->data);
        const core::RawToneCurve curve = core::FitRawToneCurve(
            rgb16, out.image->width, out.image->height, refPreview.Valid() ? &refPreview : nullptr);
        refPreview = {};

        const bool toScRgb = request.allowHdrPromotion || request.format == core::PixelFormat::Rgba16FloatPremultiplied;
        core::FrameBuffer frame =
            core::ApplyRawToneCurve(rgb16, out.image->width, out.image->height, curve, toScRgb, request.cancel);
        if (request.cancel.IsCancelled()) {
            return Make(DecodeStatus::Cancelled, "cancelled");
        }
        if (!frame.Valid()) {
            return Make(DecodeStatus::OutOfMemory, "LibRaw: out of memory");
        }

        core::DecodedImage image;
        image.frame = std::move(frame);
        image.formatName = Upper(core::ExtractExtension(utf8Path));
        image.flags |= core::kImageFlagHighBitDepth;
        // dcraw_make_mem_image already applied the flip: the buffer is upright.
        const std::uint32_t width = halfSize && rawWidth != 0 && rawHeight != 0
                                        ? (axesSwapped ? rawHeight : rawWidth) : out.image->width;
        const std::uint32_t height = halfSize && rawWidth != 0 && rawHeight != 0
                                         ? (axesSwapped ? rawWidth : rawHeight) : out.image->height;
        if (codecs::FinishFrame(image, 1, width, height, request) != DecodeStatus::Ok ||
            !codecs::ApplyFormatPolicy(image, request)) {
            return Make(DecodeStatus::OutOfMemory, "LibRaw: out of memory");
        }
        DecodeResult r;
        r.status = DecodeStatus::Ok;
        r.image = std::move(image);
        return r;
    } catch (const std::bad_alloc&) {
        return Make(DecodeStatus::OutOfMemory, "LibRaw: out of memory");
    } catch (...) {
        return Make(DecodeStatus::Unsupported, "LibRaw: exception");
    }
}

#endif  // YAIV_HAVE_LIBRAW

}  // namespace

std::vector<std::string> RawDecoder::Extensions() const {
    return core::ExtensionFilter::RawDefaults().Extensions();
}

DecodeResult RawDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }
    if (request.quality == core::QualityTier::Preview) {
        DecodeResult preview = DecodeEmbeddedPreview(utf8Path, request, false);
        if (preview.status == DecodeStatus::Ok || preview.status == DecodeStatus::Cancelled ||
            preview.status == DecodeStatus::NotFound) {
            return preview;
        }
#if defined(YAIV_HAVE_LIBRAW)
        DecodeResult thumbnail = DecodeLibRawPreview(utf8Path, request);
        if (thumbnail.status == DecodeStatus::Ok || thumbnail.status == DecodeStatus::Cancelled) {
            return thumbnail;
        }
        DecodeResult half = DecodeLibRaw(utf8Path, request);
        if (half.status == DecodeStatus::Ok || half.status == DecodeStatus::Cancelled ||
            half.status == DecodeStatus::NotFound) {
            return half;
        }
#endif
        // Keep the system fallback for cameras LibRaw cannot read.
        DecodeResult viaWic = wic::DecodeFile(utf8Path, request);
        if (viaWic.status == DecodeStatus::Ok || viaWic.status == DecodeStatus::Cancelled) {
            return viaWic;
        }
        return preview;
    }

#if defined(YAIV_HAVE_LIBRAW)
    // Phase 3B: full LibRaw demosaic first; WIC / embedded preview otherwise.
    {
        DecodeResult libraw = DecodeLibRaw(utf8Path, request);
        if (libraw.status == DecodeStatus::Ok || libraw.status == DecodeStatus::Cancelled ||
            libraw.status == DecodeStatus::NotFound) {
            return libraw;
        }
    }
#endif

    // Stage two: the system WIC RAW codec, when the user installed one.
    DecodeResult full = wic::DecodeFile(utf8Path, request);
    if (full.status == DecodeStatus::Ok) {
        full.image.formatName = Upper(core::ExtractExtension(utf8Path));
        return full;
    }
    if (full.status == DecodeStatus::Cancelled || full.status == DecodeStatus::NotFound) {
        return full;
    }
    // Graceful fallback: highest-resolution embedded preview, flagged.
    DecodeResult fallback = DecodeEmbeddedPreview(utf8Path, request, true);
    if (fallback.status == DecodeStatus::Ok) {
        return fallback;
    }
#if defined(YAIV_HAVE_LIBRAW)
    DecodeResult thumbnail = DecodeLibRawPreview(utf8Path, request);
    if (thumbnail.status == DecodeStatus::Ok || thumbnail.status == DecodeStatus::Cancelled) {
        return thumbnail;
    }
#endif
    return full;
}

}  // namespace yaiv::native::raw
