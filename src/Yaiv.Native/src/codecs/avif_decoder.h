// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: libavif (dav1d) decoder (YAIV_HAVE_LIBAVIF), priority above WIC.
//   8 / 10 / 12-bit, CICP PQ / HLG HDR (BT.2020 / P3 / BT.709) -> RGBA16F
//   scRGB; ICC -> lcms2 / built-in math; alpha; irot / imir transforms mapped
//   to an EXIF orientation. First image of sequences.
#pragma once

#include <span>

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

class AvifDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "libavif"; }
    std::vector<std::string> Extensions() const override { return {"avif"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
    core::AnimationDecodeResult DecodeAnimation(std::string_view utf8Path, const core::AnimationRequest& request) override;
};

// PQ HDR Shell preview. Unsupported inputs can use the Windows provider.
core::DecodeResult DecodeAvifThumbnail(std::span<const std::uint8_t> bytes, const core::DecodeRequest& request);

}  // namespace yaiv::native::codecs
