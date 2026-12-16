// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "yaiv/core/image_decoder.h"

namespace yaiv::native::raw {
// Preview returns an RGB frame. Full expands the VC-5 tile into a private DNG
// buffer and passes the original camera calibration through to LibRaw.
core::DecodeResult DecodeGpr(std::vector<std::uint8_t>& file, const core::DecodeRequest& request);
}
