// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <span>

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::shell {

// For the Shell's square SDR thumbnail request. A non-OK result calls for
// decoding the original stream with the regular JPEG decoder.
core::DecodeResult TryDecodeProgressiveJpegThumbnail(std::span<const std::uint8_t> data,
                                                     const core::DecodeRequest& request);

}  // namespace yaiv::native::shell
