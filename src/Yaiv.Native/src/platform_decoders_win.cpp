// SPDX-License-Identifier: GPL-3.0-or-later
// Windows decoder set. Phase 2 adds the two-stage RAW decoder (embedded
// preview + system WIC RAW codec); Phase 3 will register LibRaw, libjxl,
// libheif, libavif, libultrahdr, cfitsio, ... with a higher Priority() than WIC.
#include <memory>

#include "platform_decoders.h"
#include "raw/raw_decoder.h"
#include "wic/wic_decoder.h"

namespace yaiv::native {

void RegisterPlatformDecoders(core::DecoderRegistry& registry) {
    registry.Register(std::make_shared<wic::WicDecoder>());
    registry.Register(std::make_shared<raw::RawDecoder>());
}

}  // namespace yaiv::native
