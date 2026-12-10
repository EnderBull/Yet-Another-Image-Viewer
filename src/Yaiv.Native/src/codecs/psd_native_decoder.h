// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: Photoshop PSD / PSB composite decoder. Always built (the parser is
// the zero-dependency Yaiv.Core reader); the embedded ICC profile and CMYK go
// through color::ConvertToImage (lcms2 when YAIV_HAVE_LCMS2, otherwise the
// built-in / naive conversions). 32-bit documents are linear floats (RGBA16F
// scRGB, HDR when brighter than SDR white). The Preview tier keeps every n-th
// row / column of huge documents before the final area downscale.
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::core {
class IByteSource;
}

namespace yaiv::native::codecs {

core::DecodeResult DecodePsdDocument(core::IByteSource& source, const core::DecodeRequest& request);

class PsdNativeDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "PSD/PSB"; }
    std::vector<std::string> Extensions() const override;
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

}  // namespace yaiv::native::codecs
