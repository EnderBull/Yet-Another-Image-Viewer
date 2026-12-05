// SPDX-License-Identifier: GPL-3.0-or-later
#include "raw/raw_decoder.h"

#include <string>
#include <utility>

#include "wic/wic_decoder.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/raw_preview_extractor.h"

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
    DecodeResult r = wic::DecodeMemory(preview.jpeg.data(), preview.jpeg.size(), request,
                                       request.applyExifOrientation ? preview.orientation : 1);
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

#if defined(YAIV_HAS_LIBRAW)
    // Phase 3 extension point: full LibRaw demosaic (libraw_open_file ->
    // libraw_unpack -> libraw_dcraw_process -> 16-bit RGB -> FrameBuffer).
    // Return here on success; fall through to the WIC / embedded paths otherwise.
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
