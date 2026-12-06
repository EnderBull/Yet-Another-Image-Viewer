// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: libjxl decoder (YAIV_HAVE_LIBJXL), priority above WIC.
//   - JxlThreadParallelRunner per decode, capped at 4 workers (the prefetch
//     engine already runs up to 12 decodes in parallel);
//   - SDR sRGB -> 8-bit; PQ / HLG (encoded profile) -> 16-bit -> RGBA16F scRGB
//     HDR; XYB wide-gamut / float images -> linear float scRGB; anything else
//     through the data ICC profile (lcms2 / built-in math);
//   - alpha (straight or premultiplied), orientation applied by libjxl;
//   - first frame of animations.
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

class JpegXlDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "libjxl"; }
    std::vector<std::string> Extensions() const override { return {"jxl"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

}  // namespace yaiv::native::codecs
