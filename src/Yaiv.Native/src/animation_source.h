// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <span>

#include "yaiv/core/image_decoder.h"

namespace yaiv::native {

// Read-only mapping avoids copying the compressed contents of a long animation.
class AnimationFile {
public:
    explicit AnimationFile(std::string_view path);
    ~AnimationFile();
    AnimationFile(const AnimationFile&) = delete;
    AnimationFile& operator=(const AnimationFile&) = delete;

    std::span<const std::uint8_t> Bytes() const noexcept { return bytes_; }
    core::DecodeStatus Status() const noexcept { return status_; }

private:
    void* file_ = nullptr;
    std::span<const std::uint8_t> bytes_;
    core::DecodeStatus status_ = core::DecodeStatus::Failed;
};

class AnimationSource {
public:
    virtual ~AnimationSource() = default;
    virtual core::DecodeStatus Read(std::size_t index, core::CancellationToken cancel,
                                    core::AnimationFrame& frame, float& peak) = 0;
    // Earliest frame needed for the requested canvas. AVIF handles references internally.
    virtual std::size_t RestartAt(std::size_t index) const noexcept { return index; }

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t totalPlays = 0;
    bool hdr = false;
    bool hasAlpha = true;
    std::string_view formatName;
    std::vector<std::uint32_t> delays;
};

struct AnimationSourceResult {
    core::DecodeStatus status;
    std::unique_ptr<AnimationSource> source;
};

AnimationSourceResult OpenPngAnimation(std::string_view path, core::CancellationToken cancel);
AnimationSourceResult OpenAvifAnimation(std::string_view path, core::CancellationToken cancel);

}  // namespace yaiv::native
