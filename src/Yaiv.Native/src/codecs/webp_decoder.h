// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: libwebp + libwebpdemux decoder (YAIV_HAVE_LIBWEBP), priority above
// WIC, so neither still nor animated WebP depends on the system WIC codec.
//   - still images: native scaled decoding for the Preview tier, straight into
//     the BGRA8 frame (MODE_bgrA, premultiplied) when there is no ICC profile;
//     ICCP chunk -> lcms2 / built-in math;
//   - animated images: the still frame is the composited first frame;
//     DecodeAnimation() returns every frame rectangle with its offset, delay,
//     dispose and blend mode for the shared Yaiv.Core compositor / player.
#pragma once

#include <span>

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

class WebpDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "libwebp"; }
    std::vector<std::string> Extensions() const override { return {"webp"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
    core::AnimationDecodeResult DecodeAnimation(std::string_view utf8Path, const core::AnimationRequest& request) override;
};

// Shell preview of a still image or the displayed first animation frame.
core::DecodeResult DecodeWebpThumbnail(std::span<const std::uint8_t> bytes, const core::DecodeRequest& request);

}  // namespace yaiv::native::codecs
