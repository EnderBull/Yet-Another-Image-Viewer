// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: libjpeg-turbo (TurboJPEG 3 API) JPEG decoder + Ultra HDR gain maps.
// Compiled when YAIV_HAVE_TURBOJPEG is defined; priority above WIC.
//
//   - Preview tier: native IDCT scaling (1/2, 1/4, 1/8, ...) to the smallest
//     size that still covers the box, then an area downscale into the box;
//   - no ICC / sRGB-equivalent ICC: decoded straight into the BGRA8 frame
//     (TJPF_BGRA, zero extra copies);
//   - other ICC profiles (Display P3, Adobe RGB, CMYK / YCCK, ...): lcms2;
//   - Ultra HDR / ISO 21496-1 / Apple gain map: base + gain map composed by
//     Yaiv.Core into RGBA16F scRGB (kImageFlagHdr, contentPeakNits) when
//     request.allowHdrPromotion;
//   - EXIF orientation from the shared Yaiv.Core marker parser.
// Lossless / 12-bit / broken streams return Unsupported (WIC fallback).
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

class JpegDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "libjpeg-turbo"; }
    std::vector<std::string> Extensions() const override;
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

// Decodes an in-memory JPEG (e.g. a RAW embedded preview). `orientation`
// overrides the stream's EXIF orientation when 1..8 (0 = read from stream).
core::DecodeResult DecodeJpegMemory(const std::uint8_t* data, std::size_t size, const core::DecodeRequest& request,
                                    int orientation);

}  // namespace yaiv::native::codecs
