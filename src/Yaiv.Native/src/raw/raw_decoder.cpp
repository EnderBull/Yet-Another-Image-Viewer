// SPDX-License-Identifier: GPL-3.0-or-later
#include "raw/raw_decoder.h"

#include <memory>
#include <new>
#include <string>
#include <utility>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "wic/wic_decoder.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/raw_preview_extractor.h"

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

// Stage two with LibRaw: camera white balance, 16-bit linear sRGB-primaries
// output, flip applied by dcraw_make_mem_image. Unsupported on any failure so
// the WIC / embedded-preview fallbacks run.
DecodeResult DecodeLibRaw(std::string_view utf8Path, const core::DecodeRequest& request) {
    // Read through std::filesystem (UTF-16 on Windows): LibRaw never sees the UTF-8 path.
    codecs::FileBytes file = codecs::ReadAll(utf8Path, 2ull << 30);
    if (file.status != DecodeStatus::Ok) {
        return Make(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                    "LibRaw: cannot read file");
    }
    try {
        auto raw = std::make_unique<LibRaw>(0);
        libraw_output_params_t& p = raw->imgdata.params;
        p.use_camera_wb = 1;
        p.use_auto_wb = 0;
        p.output_bps = 16;
        p.output_color = 1;  // sRGB / BT.709 primaries
        p.gamm[0] = 1.0;     // linear output
        p.gamm[1] = 1.0;
        p.user_flip = -1;    // honour the camera orientation
        raw->set_progress_handler(LibRawProgress, const_cast<core::CancellationToken*>(&request.cancel));
        if (raw->open_buffer(file.bytes.data(), file.bytes.size()) != LIBRAW_SUCCESS || raw->unpack() != LIBRAW_SUCCESS) {
            return Make(DecodeStatus::Unsupported, "LibRaw: unsupported or damaged RAW");
        }
        if (request.cancel.IsCancelled()) {
            return Make(DecodeStatus::Cancelled, "cancelled");
        }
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
        raw->recycle();
        file.bytes = {};

        color::ConvertRequest cr;
        cr.view.data = out.image->data;
        cr.view.width = out.image->width;
        cr.view.height = out.image->height;
        cr.view.stride = static_cast<std::size_t>(out.image->width) * 6;
        cr.view.type = core::SampleType::U16;
        cr.view.model = core::ColorModel::Rgb;
        cr.fallback.transfer = core::TransferFunction::Linear;
        cr.fallback.primaries = core::ColorPrimaries::Bt709;
        cr.forceScRgb = request.allowHdrPromotion;  // 16-bit linear: no banding in shadows
        cr.allowWideGamut = request.allowHdrPromotion;
        cr.cancel = request.cancel;
        core::DecodedImage image;
        const DecodeStatus s = color::ConvertToImage(image, cr);
        if (s != DecodeStatus::Ok) {
            return Make(s, "LibRaw: colour conversion failed");
        }
        image.formatName = Upper(core::ExtractExtension(utf8Path));
        image.flags |= core::kImageFlagHighBitDepth;
        // dcraw_make_mem_image already applied the flip: the buffer is upright.
        if (codecs::FinishFrame(image, 1, out.image->width, out.image->height, request) != DecodeStatus::Ok ||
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
        // No embedded preview: let a system RAW codec try (downscaled by WIC).
        DecodeResult viaWic = wic::DecodeFile(utf8Path, request);
        if (viaWic.status == DecodeStatus::Ok) {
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
    return full;
}

}  // namespace yaiv::native::raw
