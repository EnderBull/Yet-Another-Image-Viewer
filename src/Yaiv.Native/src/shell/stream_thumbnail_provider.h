// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <guiddef.h>

#include <span>
#include <string_view>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/raw_preview_extractor.h"

namespace yaiv::native::shell {

struct ThumbnailFormat {
    GUID id;
    core::DecodeResult (*decode)(core::IByteSource&, const core::DecodeRequest&, std::string_view hint);
    std::uint64_t maxBytes;
    bool systemFallback = false;
    bool supportsAlpha = false;
    std::string_view hint{};
    bool (*preferWindows)(core::IByteSource&, unsigned) = nullptr;
};

// Each Shell DLL supplies the formats it registers.
std::span<const ThumbnailFormat> ThumbnailFormats() noexcept;

}  // namespace yaiv::native::shell
