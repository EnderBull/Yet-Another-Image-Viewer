// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "yaiv/core/extension_filter.h"
#include "yaiv/core/image_decoder.h"

namespace yaiv::core {

// Maps extensions to decoders. Register everything during start-up, then the
// registry is read-only and safe to use from any thread.
class DecoderRegistry {
public:
    void Register(std::shared_ptr<IImageDecoder> decoder);

    // Candidates for a path ordered by priority (desc), then registration order.
    std::vector<IImageDecoder*> CandidatesFor(std::string_view utf8Path) const;

    // Tries every candidate until one returns something other than Unsupported.
    // Returns Unsupported if no decoder claims the extension.
    DecodeResult Decode(std::string_view utf8Path, const DecodeRequest& request) const;

    // First non-empty sub-image list among the candidates.
    std::vector<SubImageInfo> ListSubImages(std::string_view utf8Path) const;
    // Same fallback rule as Decode for animations.
    AnimationDecodeResult DecodeAnimation(std::string_view utf8Path, const AnimationRequest& request) const;

    const ExtensionFilter& SupportedExtensions() const noexcept { return extensions_; }
    std::size_t DecoderCount() const noexcept { return decoders_.size(); }

private:
    std::vector<std::shared_ptr<IImageDecoder>> decoders_;
    ExtensionFilter extensions_;
};

}  // namespace yaiv::core
