// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: libpng decoder (YAIV_HAVE_LIBPNG), priority above WIC.
//   8 / 16-bit, palette / grey / RGB with alpha or tRNS, interlaced;
//   cICP (PNG v3) PQ / HLG HDR -> RGBA16F scRGB; iCCP -> lcms2 / built-in;
//   gAMA 1.0 -> linear. libpng errors are contained in setjmp frames holding
//   no C++ objects; failures return Unsupported (WIC fallback).
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

class PngDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "libpng"; }
    std::vector<std::string> Extensions() const override { return {"png", "apng"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
    core::AnimationDecodeResult DecodeAnimation(std::string_view utf8Path, const core::AnimationRequest& request) override;
};

}  // namespace yaiv::native::codecs
