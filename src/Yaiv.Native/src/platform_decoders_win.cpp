// SPDX-License-Identifier: GPL-3.0-or-later
// Windows decoder set. Phase 2/3 will register LibRaw, libjxl, libheif,
// libavif, libultrahdr, cfitsio, ... here with a higher Priority() than WIC.
#include <memory>

#include "platform_decoders.h"
#include "wic/wic_decoder.h"

namespace yaiv::native {

void RegisterPlatformDecoders(core::DecoderRegistry& registry) {
    registry.Register(std::make_shared<wic::WicDecoder>());
}

}  // namespace yaiv::native
