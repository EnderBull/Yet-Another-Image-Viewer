// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace yaiv::native::codecs {

// Only for large, independent XISF zlib data blocks. On failure the caller
// must decode the original input normally. No partial pixels are returned.
bool TryInflateXisf(std::span<const std::uint8_t> input, std::size_t expectedSize,
                    std::unique_ptr<std::uint8_t[]>& output) noexcept;

}  // namespace yaiv::native::codecs
