// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: cfitsio FITS decoder (YAIV_HAVE_CFITSIO) for .fit / .fits / .fts.
//
//   - CFITSIO reads the file directly using its UTF-8 disk API. The memory
//     driver is a fallback if it cannot open the path;
//   - the first IMAGE HDU with NAXIS >= 2 is used (empty primary HDUs and
//     tile-compressed images are handled by cfitsio); 8 / 16 / 32-bit integers
//     and 32 / 64-bit floats are read as float with BSCALE / BZERO applied;
//     NAXIS3 >= 3 -> RGB planes;
//   - previews of ordinary float32 and int16 images bin strips before rendering;
//   - BAYERPAT (+ XBAYROFF / YBAYROFF) -> Malvar-He-Cutler debayer (superpixel
//     for the Preview tier), ROWORDER handled, Auto-STF (default) or linear
//     (DecodeRequest::fitsLinear) rendering by Yaiv.Core; kImageFlagFits set;
//   - cfitsio calls are serialised by a process-wide mutex unless the library
//     reports a reentrant build (its file table / error stack are global); the
//     heavy debayer / stretch work runs outside the lock.
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::core { class IByteSource; }

namespace yaiv::native::codecs {

class FitsDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "cfitsio"; }
    std::vector<std::string> Extensions() const override;
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

#if defined(YAIV_SHELL_ASTRO)
core::DecodeResult DecodeFitsThumbnail(core::IByteSource& source, const core::DecodeRequest& request);
#endif

}  // namespace yaiv::native::codecs
