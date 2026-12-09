// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/avif_decoder.h"

#if defined(YAIV_HAVE_LIBAVIF)

#include <avif/avif.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <span>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/image_probe.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

using AvifDecoderPtr = std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)>;

struct AvifPixels {
    avifRGBImage rgb{};
    ~AvifPixels() { avifRGBImageFreePixels(&rgb); }
};

avifResult Parse(avifDecoder& decoder, const FileBytes& file) {
    decoder.maxThreads = static_cast<int>(core::ScopedDecodeThreadLimit::Cap(2));
    decoder.strictFlags = AVIF_STRICT_DISABLED;
    const avifResult result = avifDecoderSetIOMemory(&decoder, file.bytes.data(), file.bytes.size());
    return result == AVIF_RESULT_OK ? avifDecoderParse(&decoder) : result;
}

DecodeResult DecodeFrame(const avifImage* img, const core::DecodeRequest& request) {
    AvifPixels pixels;
    avifRGBImage& rgb = pixels.rgb;
    avifRGBImageSetDefaults(&rgb, img);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.depth = img->depth > 8 ? 16 : 8;
    rgb.alphaPremultiplied = AVIF_FALSE;
    rgb.maxThreads = static_cast<int>(core::ScopedDecodeThreadLimit::Cap(2));
    if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK) {
        return Fail(DecodeStatus::OutOfMemory, "libavif: cannot allocate RGB pixels");
    }
    if (avifImageYUVToRGB(img, &rgb) != AVIF_RESULT_OK) {
        return Fail(DecodeStatus::Unsupported, "libavif: YUV to RGB conversion failed");
    }

    color::ConvertRequest cr;
    cr.view.data = rgb.pixels;
    cr.view.width = rgb.width;
    cr.view.height = rgb.height;
    cr.view.stride = rgb.rowBytes;
    cr.view.type = rgb.depth > 8 ? core::SampleType::U16 : core::SampleType::U8;
    cr.view.model = core::ColorModel::Rgb;
    // AVIF_RGB_FORMAT_RGBA always carries 4 samples (opaque alpha when the image
    // has no alpha plane); HasAlpha is derived from the actual alpha values.
    cr.view.hasAlpha = true;
    cr.view.alphaPremultiplied = false;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.cancel = request.cancel;
    const core::TransferFunction tf = core::TransferFromCicp(static_cast<std::uint8_t>(img->transferCharacteristics));
    const core::ColorPrimaries cp = core::PrimariesFromCicp(static_cast<std::uint8_t>(img->colorPrimaries));
    cr.fallback.transfer = tf == core::TransferFunction::Unknown ? core::TransferFunction::Srgb : tf;
    cr.fallback.primaries = cp == core::ColorPrimaries::Unknown ? core::ColorPrimaries::Bt709 : cp;
    if (IsHdrTransfer(tf)) {
        cr.forceScRgb = true;
        cr.hdr = true;  // CICP HDR wins over any ICC
    } else if (img->icc.size > 0 && img->icc.data != nullptr) {
        cr.icc = std::span<const std::uint8_t>(img->icc.data, img->icc.size);
    }
    core::DecodedImage image;
    image.formatName = "AVIF";
    const DecodeStatus s = color::ConvertToImage(image, cr);
    if (s != DecodeStatus::Ok) {
        return Fail(s, "AVIF colour conversion failed");
    }
    if (img->depth > 8) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    const int rotation = (img->transformFlags & AVIF_TRANSFORM_IROT) != 0 ? img->irot.angle : 0;
    const int mirror = (img->transformFlags & AVIF_TRANSFORM_IMIR) != 0 ? img->imir.axis : -1;
    const int orientation = OrientationFromIrotImir(rotation, mirror);
    if (FinishFrame(image, orientation, rgb.width, rgb.height, request) != DecodeStatus::Ok ||
        !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "AVIF: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

}  // namespace

DecodeResult AvifDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status, "AVIF: cannot read file");
    }
    if (core::SniffImageContainer(file.bytes.data(), file.bytes.size()) != core::ImageContainer::Avif) {
        return Fail(DecodeStatus::Unsupported, "not an AVIF file");
    }
    AvifDecoderPtr decoder(avifDecoderCreate(), avifDecoderDestroy);
    if (!decoder) {
        return Fail(DecodeStatus::OutOfMemory, "libavif: cannot create decoder");
    }
    avifResult status = Parse(*decoder, file);
    if (status == AVIF_RESULT_OK && !request.cancel.IsCancelled()) {
        status = avifDecoderNextImage(decoder.get());
    }
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    if (status != AVIF_RESULT_OK || decoder->image == nullptr) {
        return Fail(DecodeStatus::Unsupported, std::string("libavif: ") + avifResultToString(status));
    }
    DecodeResult result = DecodeFrame(decoder->image, request);
    if (result.status == DecodeStatus::Ok && decoder->imageCount > 1) {
        result.image.frameCount = static_cast<std::uint32_t>(decoder->imageCount);
        result.image.flags |= core::kImageFlagAnimated;
    }
    return result;
}

core::AnimationDecodeResult AvifDecoder::DecodeAnimation(std::string_view utf8Path,
                                                        const core::AnimationRequest& request) {
    if (request.cancel.IsCancelled()) {
        return {DecodeStatus::Cancelled, {}, {}};
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return {file.status, {}, "AVIF: cannot read file"};
    }
    AvifDecoderPtr decoder(avifDecoderCreate(), avifDecoderDestroy);
    if (!decoder) {
        return {DecodeStatus::OutOfMemory, {}, "libavif: cannot create decoder"};
    }
    if (Parse(*decoder, file) != AVIF_RESULT_OK) {
        return {DecodeStatus::Corrupt, {}, "AVIF: cannot read animation header"};
    }
    if (decoder->imageCount < 2) {
        return {DecodeStatus::Unsupported, {}, {}};
    }
    core::DecodeRequest frameRequest;
    frameRequest.cancel = request.cancel;
    core::AnimationData animation;
    animation.formatName = "AVIF";
    animation.totalPlays = decoder->repetitionCount >= 0
                               ? static_cast<std::uint32_t>(decoder->repetitionCount) + 1u : 0u;
    std::uint64_t remaining = request.maxRawBytes;
    for (int i = 0; i < decoder->imageCount; ++i) {
        if (request.cancel.IsCancelled()) {
            return {DecodeStatus::Cancelled, {}, {}};
        }
        if (avifDecoderNextImage(decoder.get()) != AVIF_RESULT_OK || decoder->image == nullptr) {
            return {DecodeStatus::Corrupt, {}, "AVIF: missing animation frame"};
        }
        const avifImage* img = decoder->image;
        const bool hdr = IsHdrTransfer(core::TransferFromCicp(static_cast<std::uint8_t>(img->transferCharacteristics)));
        if (i == 0) {
            animation.hdr = hdr;
            frameRequest.allowHdrPromotion = hdr;
        } else if (animation.hdr != hdr) {
            return {DecodeStatus::Unsupported, {}, "AVIF: animation changes dynamic range between frames"};
        }
        const auto format = hdr ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied;
        if (img->height == 0 || img->width == 0) {
            return {DecodeStatus::Corrupt, {}, "AVIF: invalid frame size"};
        }
        if (img->width > remaining / core::BytesPerPixel(format) / img->height) {
            return {DecodeStatus::AnimationTooLarge, {}, "AVIF: animation exceeds the frame memory limit"};
        }
        DecodeResult decoded = DecodeFrame(img, frameRequest);
        if (decoded.status != DecodeStatus::Ok) {
            return {decoded.status, {}, std::move(decoded.message)};
        }
        core::FrameBuffer& pixels = decoded.image.frame;
        if (pixels.Format() != format || pixels.SizeBytes() > remaining) {
            return {DecodeStatus::Corrupt, {}, "AVIF: unexpected animation frame format"};
        }
        if (i == 0) {
            animation.canvasWidth = pixels.Width();
            animation.canvasHeight = pixels.Height();
            animation.hasAlpha = false;
        } else if (pixels.Width() != animation.canvasWidth || pixels.Height() != animation.canvasHeight) {
            return {DecodeStatus::Corrupt, {}, "AVIF: animation frame dimensions changed"};
        }
        animation.hasAlpha |= (decoded.image.flags & core::kImageFlagHasAlpha) != 0;
        animation.contentPeakNits = std::max(animation.contentPeakNits, decoded.image.contentPeakNits);
        remaining -= pixels.SizeBytes();
        const double seconds = decoder->imageTiming.duration;
        const auto delay = std::isfinite(seconds) && seconds > 0
                               ? static_cast<std::uint32_t>(std::round(std::min(seconds * 1000.0,
                                     static_cast<double>(std::numeric_limits<std::uint32_t>::max())))) : 0u;
        animation.frames.push_back({std::move(pixels), 0, 0, delay, core::DisposalMethod::None, core::BlendMode::Replace});
    }
    return {DecodeStatus::Ok, std::move(animation), {}};
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBAVIF
