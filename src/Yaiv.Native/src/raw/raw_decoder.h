// SPDX-License-Identifier: GPL-3.0-or-later
// Two-stage camera RAW decoder (decision Q3), Windows only.
//
//   Stage one  (QualityTier::Preview — browsing / burst playback):
//       Yaiv.Core RawPreviewExtractor finds the embedded JPEG preview in a few
//       small reads; libjpeg-turbo (YAIV_HAVE_TURBOJPEG, native IDCT scaling)
//       or WIC decodes it from memory straight to the screen-sized box.
//       Milliseconds per frame.
//   Stage two  (QualityTier::Full — dwell 150 ms / zoom):
//       YAIV_HAVE_LIBRAW (Phase 3B): thread-safe LibRaw demosaic (camera white
//       balance, camera orientation, 16-bit linear -> RGBA16F scRGB), file read
//       through std::filesystem so UTF-8 / Chinese paths work.
//       Otherwise / on failure the system WIC RAW codec ("Raw Image Extension")
//       when installed; if not, the largest embedded preview is returned and
//       flagged kImageFlagEmbeddedPreview so the UI can say so.
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::raw {

core::DecodeResult QuickDngThumbnail(std::string_view path, const core::DecodeRequest& request);

class RawDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "RAW"; }
    std::vector<std::string> Extensions() const override;
    int Priority() const noexcept override { return 10; }  // above the generic WIC decoder
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

}  // namespace yaiv::native::raw
