// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: libtiff decoder (YAIV_HAVE_LIBTIFF), priority above WIC.
//
// The file is opened through TIFFClientOpenExt() on a std::ifstream built from
// std::filesystem::path (UTF-16 on Windows), never TIFFOpen(UTF-8), so Chinese
// paths work; error / warning handlers are per-handle (TIFFOpenOptions), so
// concurrent decodes never touch libtiff's global handler state.
//   - 8 / 16-bit integer and 32-bit float, grey / RGB / CMYK (+ alpha,
//     associated or not), contiguous or planar, strips or tiles, any codec
//     libtiff was built with (LZW, Deflate, Zstd, LZMA, JPEG, PackBits, ...);
//   - TIFFTAG_ICCPROFILE through lcms2 / built-in math, float data as linear
//     scRGB (HDR), first page only (decision Q9);
//   - palette, 1/2/4-bit, YCbCr subsampled, LogLuv, ... via TIFFReadRGBAImage;
//   - anything else returns Unsupported (WIC fallback).
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

// Checks that the current TIFF can be replaced by the single-image 8-bit encoder.
bool CanOverwriteTiff(std::string_view utf8Path);

class TiffDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "libtiff"; }
    std::vector<std::string> Extensions() const override { return {"tif", "tiff"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

}  // namespace yaiv::native::codecs
