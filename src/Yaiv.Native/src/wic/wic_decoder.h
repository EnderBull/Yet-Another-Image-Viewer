// SPDX-License-Identifier: GPL-3.0-or-later
// IImageDecoder implementation on top of Windows Imaging Component.
// Phase 1 formats: JPEG, PNG, WebP*, BMP, GIF (first frame), TIFF (first page),
// ICO (largest embedded size), JPEG XR.
// Phase 3A: HDR promotion (float JPEG XR / TIFF, PQ / HLG PNG), any ICO size,
// GIF and animated WebP frame sequences.
// (*) WebP needs the Windows WebP codec, which ships with Windows 11.
#pragma once

#include <cstddef>

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::wic {

class WicDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "WIC"; }
    std::vector<std::string> Extensions() const override;
    int Priority() const noexcept override { return 0; }  // generic fallback; specialised decoders go higher
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
    // Phase 3A: ICO embedded sizes; GIF / animated WebP frames.
    std::vector<core::SubImageInfo> ListSubImages(std::string_view utf8Path) override;
    core::AnimationDecodeResult DecodeAnimation(std::string_view utf8Path, const core::AnimationRequest& request) override;
};

// Decodes a file with whichever WIC codec claims it (built-in codecs, and the
// system RAW codec when the "Raw Image Extension" is installed).
core::DecodeResult DecodeFile(std::string_view utf8Path, const core::DecodeRequest& request);

// Decodes an in-memory image (IWICStream::InitializeFromMemory), e.g. the JPEG
// preview extracted from a RAW file. `data` must stay valid during the call.
// orientationOverride: 1..8 applies that EXIF orientation instead of reading
// the stream's own metadata; 0 reads it from the stream.
core::DecodeResult DecodeMemory(const void* data, std::size_t size, const core::DecodeRequest& request,
                                int orientationOverride);

}  // namespace yaiv::native::wic
