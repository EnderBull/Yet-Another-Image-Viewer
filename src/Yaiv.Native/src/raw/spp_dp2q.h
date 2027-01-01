// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::raw {

core::DecodeResult DecodeSppDp2Quattro(std::string_view utf8Path, const core::DecodeRequest& request);

}  // namespace yaiv::native::raw
