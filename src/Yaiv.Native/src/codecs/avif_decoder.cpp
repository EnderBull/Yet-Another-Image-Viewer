// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/avif_decoder.h"

#if defined(YAIV_HAVE_LIBAVIF)

#include <avif/avif.h>

#include <cstring>
#include <span>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/image_probe.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

class AvifState {
public:
    AvifState() noexcept : decoder_(avifDecoderCreate()) { std::memset(&rgb_, 0, sizeof(rgb_)); }
    ~AvifState() {
        if (rgbAllocated_) avifRGBImageFreePixels(&rgb_);
        if (decoder_ != nullptr) avifDecoderDestroy(decoder_);
    }
    AvifState(const AvifState&) = delete;
    AvifState& operator=(const AvifState&) = delete;
    avifDecoder* Decoder() const noexcept { return decoder_; }
    avifRGBImage& Rgb() noexcept { return rgb_; }
    void MarkAllocated() noexcept { rgbAllocated_ = true; }

private:
    avifDecoder* decoder_;
    avifRGBImage rgb_;
    bool rgbAllocated_ = false;
};

}  // namespace

DecodeResult AvifDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                    "AVIF: cannot read file");
    }
    if (core::SniffImageContainer(file.bytes.data(), file.bytes.size()) != core::ImageContainer::Avif) {
        return Fail(DecodeStatus::Unsupported, "not an AVIF file");
    }
    AvifState state;
    avifDecoder* d = state.Decoder();
    if (d == nullptr) {
        return Fail(DecodeStatus::OutOfMemory, "libavif: cannot create decoder");
    }
    d->maxThreads = 2;
    d->strictFlags = AVIF_STRICT_DISABLED;
    avifResult res = avifDecoderSetIOMemory(d, file.bytes.data(), file.bytes.size());
    if (res == AVIF_RESULT_OK) res = avifDecoderParse(d);
    if (res == AVIF_RESULT_OK && !request.cancel.IsCancelled()) res = avifDecoderNextImage(d);
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    if (res != AVIF_RESULT_OK || d->image == nullptr) {
        return Fail(DecodeStatus::Unsupported, std::string("libavif: ") + avifResultToString(res));
    }
    const avifImage* img = d->image;
    avifRGBImage& rgb = state.Rgb();
    avifRGBImageSetDefaults(&rgb, img);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.depth = img->depth > 8 ? 16 : 8;
    rgb.alphaPremultiplied = AVIF_FALSE;
    rgb.maxThreads = 2;
    if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK) {
        return Fail(DecodeStatus::OutOfMemory, "libavif: cannot allocate RGB pixels");
    }
    state.MarkAllocated();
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
    if (d->imageCount > 1) {
        image.frameCount = static_cast<std::uint32_t>(d->imageCount);  // still: first image of the sequence
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBAVIF
