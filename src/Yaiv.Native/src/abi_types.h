// SPDX-License-Identifier: GPL-3.0-or-later
// Internal definitions of the opaque C ABI handles, shared by the translation
// units implementing yaiv_native.h (native_abi.cpp, native_cache_abi.cpp).
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/image_list.h"
#include "yaiv_native.h"

namespace yaiv::native { struct AnimationExport; }

struct yaiv_list {
    mutable std::mutex mutex;
    yaiv::core::ImageList list;
    std::string directory;
};

// Shared, immutable decoded image. Every retained handle keeps its pixels alive.
struct yaiv_image {
    std::shared_ptr<const yaiv::core::DecodedImage> image;
    // Optional upload hint on a freshly rendered animation frame only.
    std::shared_ptr<const yaiv::core::DecodedImage> nextFrame{};
    std::shared_ptr<const yaiv::native::AnimationExport> exportCache{};
};

namespace yaiv::native::abi {

core::DecodeResult DecodeViewerFile(const std::string& path, const core::DecodeRequest& request);
yaiv_status FromDecodeStatus(core::DecodeStatus status) noexcept;
yaiv_status CopyString(const std::string& value, char* buffer, int32_t bufferSize, int32_t* requiredSize);

}  // namespace yaiv::native::abi
