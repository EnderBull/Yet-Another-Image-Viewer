// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#if defined(YAIV_HAVE_TURBOJPEG)
#include "codecs/jpeg_decoder.h"
#endif
#if !defined(YAIV_SHELL_EXTENDED)
#include "wic/wic_decoder.h"
#endif
#include <libraw/libraw.h>

namespace yaiv::native::raw {
// Caller owns the file or memory buffer for the lifetime of the LibRaw instance.
inline core::DecodeResult UnpackPreview(LibRaw& raw, const std::string& format, const core::DecodeRequest& request) {
    using core::DecodeResult;
    using core::DecodeStatus;
    if (raw.unpack_thumb() != LIBRAW_SUCCESS) {
        return codecs::Fail(DecodeStatus::Unsupported, "LibRaw: no usable embedded thumbnail");
    }
    if (request.cancel.IsCancelled()) {
        return codecs::Fail(DecodeStatus::Cancelled, "cancelled");
    }

    const auto& thumb = raw.imgdata.thumbnail;
    if (thumb.thumb == nullptr || thumb.tlength == 0) {
        return codecs::Fail(DecodeStatus::Unsupported, "LibRaw: empty thumbnail");
    }
    constexpr int orientations[]{1, 2, 4, 3, 5, 8, 6, 7};
    const int flip = raw.imgdata.sizes.flip;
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
#if defined(YAIV_SHELL_EXTENDED)
            return result; // stream provider can still delegate to Windows
#else
            result = wic::DecodeMemory(pixels, thumb.tlength, request, orientation);
#endif
        }
    } else if (thumb.tformat == LIBRAW_THUMBNAIL_BITMAP && thumb.twidth != 0 && thumb.theight != 0 &&
               (thumb.tcolors == 1 || thumb.tcolors == 3)) {
        const auto stride = static_cast<std::size_t>(thumb.twidth) * static_cast<std::size_t>(thumb.tcolors);
        if (stride * thumb.theight > thumb.tlength) {
            return codecs::Fail(DecodeStatus::Unsupported, "LibRaw: truncated thumbnail");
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
            return codecs::Fail(DecodeStatus::OutOfMemory, "LibRaw: thumbnail allocation failed");
        }
    } else {
        return codecs::Fail(DecodeStatus::Unsupported, "LibRaw: unsupported thumbnail encoding");
    }
    if (result.status == DecodeStatus::Ok) {
        auto& image = result.image;
        const bool swapped = core::OrientationSwapsAxes(orientation);
        const std::uint32_t rawWidth = swapped ? raw.imgdata.sizes.height : raw.imgdata.sizes.width;
        const std::uint32_t rawHeight = swapped ? raw.imgdata.sizes.width : raw.imgdata.sizes.height;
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
}  // namespace yaiv::native::raw
