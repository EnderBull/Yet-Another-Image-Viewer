// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: libheif decoder (libde265 + dav1d + jpeg plug-ins, YAIV_HAVE_LIBHEIF)
// for .heic / .heif / .hif, priority above WIC (store HEIF codec = fallback).
//   8 / 10-bit (any bit depth scaled to 16), nclx PQ / HLG HDR -> RGBA16F scRGB,
//   ICC (rICC / prof) -> lcms2 / built-in math, alpha (straight or
//   premultiplied), irot / imir / clap applied by libheif. Primary image only.
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

class HeifDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "libheif"; }
    std::vector<std::string> Extensions() const override { return {"heic", "heif", "hif"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

}  // namespace yaiv::native::codecs
