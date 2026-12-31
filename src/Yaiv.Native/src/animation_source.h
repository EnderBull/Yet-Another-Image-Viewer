// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <memory>
#include <span>

#include "yaiv/core/image_decoder.h"

namespace yaiv::native {

// A short-lived, read-only view for one clipboard request. No player,
// worker, mutable decoder or source file has to stay alive during export.
struct ExportPlanes {
    virtual ~ExportPlanes() = default;
    std::atomic_size_t ready{0};
};
struct AnimationExport {
    std::vector<std::shared_ptr<const core::DecodedImage>> canvases;
    std::shared_ptr<const ExportPlanes> planes;
};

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
    // frame.pixels may carry a uniquely owned destination from the stream's cache.
    // Only sequential playback may start the following frame ahead of demand.
    virtual core::DecodeStatus Read(std::size_t index, core::CancellationToken cancel,
                                    core::AnimationFrame& frame, float& peak, bool prefetch = false) = 0;
    // Called only by the decoder worker, without holding the player lock.
    virtual void ReleaseReadAhead() {}
    // Optional lossless decoder-side loop cache. The stream owns the budget,
    // the decoder worker alone creates, fills and releases the backing planes.
    virtual std::uint64_t LoopPlaneBudget() const noexcept { return 0; }
    virtual void SetLoopPlanes(bool) {}
    virtual std::uint64_t LoopPlaneBytes() const noexcept { return 0; }
    virtual bool ReadAheadPlane() { return false; }
    // Optional dense slot per frame. Only byte-identical independent frames
    // may share a slot. Empty keeps every frame distinct.
    virtual std::vector<std::size_t> ReplaySlots(core::CancellationToken) const { return {}; }
    // Earliest frame needed for the requested canvas. AVIF handles references internally.
    virtual std::size_t RestartAt(std::size_t index) const noexcept { return index; }
    // Only split an export at a decoder-confirmed independent sample.
    virtual bool IsKeyframe(std::size_t) const noexcept { return false; }
    virtual void CapturePlanes(AnimationExport&) const {}

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t totalPlays = 0;
    bool hdr = false;
    bool hasAlpha = true;
    bool offline = false;
    const AnimationExport* snapshot = nullptr;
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
