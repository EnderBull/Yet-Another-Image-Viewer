// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/psd_native_decoder.h"

#include <algorithm>
#include <utility>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/psd_decoder.h"

namespace yaiv::native::codecs {

using core::DecodeResult;
using core::DecodeStatus;

std::vector<std::string> PsdNativeDecoder::Extensions() const {
    return core::ExtensionFilter::PhotoshopDefaults().Extensions();
}

DecodeResult PsdNativeDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    core::FileByteSource source(utf8Path);
    if (!source.IsOpen()) {
        return Fail(source.Exists() ? DecodeStatus::Failed : DecodeStatus::NotFound, "PSD: cannot read file");
    }
    std::uint8_t magic[6];
    if (source.Size() < sizeof(magic) || !source.Read(0, magic, sizeof(magic))) {
        return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
    }
    const core::ImageContainer container = core::SniffImageContainer(magic, sizeof(magic));
    if (container != core::ImageContainer::Psd && container != core::ImageContainer::Psb) {
        return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
    }
    core::PsdDecodeOptions options;
    options.cancel = request.cancel;
    options.applyExifOrientation = request.applyExifOrientation;
    if (request.quality == core::QualityTier::Preview && request.maxWidth > 0 && request.maxHeight > 0) {
        options.decimation = 0;  // auto-select from header + target box in one pass
        options.targetBoxWidth = request.maxWidth;
        options.targetBoxHeight = request.maxHeight;
    }
    core::PsdImage psd = core::DecodePsd(source, options);
    switch (psd.status) {
        case core::PsdStatus::Ok: break;
        case core::PsdStatus::Cancelled: return Fail(DecodeStatus::Cancelled, "cancelled");
        case core::PsdStatus::OutOfMemory:
        case core::PsdStatus::TooLarge: return Fail(DecodeStatus::OutOfMemory, psd.message);
        case core::PsdStatus::Corrupt: return Fail(DecodeStatus::Corrupt, psd.message);
        case core::PsdStatus::NotPsd:
        case core::PsdStatus::Unsupported:
        default: return Fail(DecodeStatus::Unsupported, psd.message);
    }
    color::ConvertRequest cr;
    cr.view = psd.View();
    cr.icc = psd.info.icc;
    cr.fallback.transfer = psd.transfer;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.cancel = request.cancel;
    const bool floatDoc = psd.info.depth == 32;
    if (floatDoc) {
        cr.forceScRgb = true;  // linear 32-bit: keep values above SDR white
        cr.hdr = true;
    } else if (psd.info.colorMode == core::PsdColorMode::Lab) {
        cr.forceScRgb = request.allowHdrPromotion;  // Lab gamut exceeds sRGB
    }
    core::DecodedImage image;
    image.formatName = psd.info.version == 2 ? "PSB" : "PSD";
    const DecodeStatus s = color::ConvertToImage(image, cr);
    if (s != DecodeStatus::Ok) {
        return Fail(s, "PSD colour conversion failed");
    }
    psd.pixels = {};
    if ((image.flags & core::kImageFlagHdr) != 0 && image.contentPeakNits <= core::kScRgbWhiteNits * 1.05f) {
        image.flags &= ~static_cast<std::uint32_t>(core::kImageFlagHdr);
        image.contentPeakNits = 0.0f;
    }
    if (FinishFrame(image, psd.info.orientation, psd.info.width, psd.info.height, request) != DecodeStatus::Ok ||
        !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "PSD: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    r.message = psd.message;
    return r;
}

}  // namespace yaiv::native::codecs
