// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#include "animation_source.h"
#include "yaiv_native.h"

namespace yaiv::native {

class AnimationStream {
public:
    explicit AnimationStream(std::unique_ptr<AnimationSource> source, bool offline = false);
    ~AnimationStream();
    core::DecodeStatus Start(core::CancellationToken cancel);
    void Cancel() noexcept;
    void GetInfo(yaiv_anim_info& info) const;
    void GetState(yaiv_anim_state& state) const;
    core::DecodeStatus Tick(double elapsed, bool& changed);
    void SetPlaying(bool playing);
    void TogglePlaying();
    void Step(int delta);
    bool Seek(std::size_t frame);
    bool Pending() const;
    std::shared_ptr<const AnimationExport> CaptureForCopy() const;
    // Offline conversion uses a separate stream without starting the playback
    // worker or its loop cache. Reuse exactly the same disposal/blending logic.
    std::shared_ptr<core::DecodedImage> ReadOffline(std::size_t index, core::CancellationToken cancel,
                                                   core::FrameBuffer spare, bool prefetch) {
        Image image;
        if (!offline_ || index >= frameCount_ ||
            Decode(index, cancel, image, 0, std::move(spare), prefetch) != core::DecodeStatus::Ok) return {};
        return image;
    }
    std::shared_ptr<const core::DecodedImage> Current(std::shared_ptr<const core::DecodedImage>& nextFrame) const;

private:
    using Image = std::shared_ptr<core::DecodedImage>;

    core::DecodeStatus Decode(std::size_t target, core::CancellationToken cancel, Image& image,
                              std::uint64_t seekGeneration, core::FrameBuffer destination = {}, bool prefetch = false);
    core::DecodeStatus Compose(core::AnimationFrame frame, float peak, Image& image);
    void Worker();
    void SetPlayingLocked(bool playing);
    void SeekLocked(std::size_t frame);
    std::optional<std::size_t> NextNeeded() const;
    void TrimCache();
    void RecountCache();
    void AdjustCapacity();
    void UpdateReplayCache(std::unique_lock<std::mutex>& lock, core::CancellationToken cancel);
    std::size_t ReplaySlot(std::size_t index) const { return slots_.empty() ? index : slots_[index]; }

    std::unique_ptr<AnimationSource> source_;
    const std::size_t frameCount_;
    core::AnimationPlayer player_;
    const bool offline_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::map<std::size_t, Image> frames_;
    core::FrameBuffer spare_;  // at most one evicted HDR frame, included in cacheBytes_
    std::optional<std::size_t> pending_;
    bool redraw_ = false;
    core::DecodeStatus failure_ = core::DecodeStatus::Ok;
    std::uint64_t frameBytes_ = 0;
    std::uint64_t cacheBytes_ = 0;
    std::size_t capacity_ = 2;
    // The rolling window borrows immutable frames from this optional short loop.
    std::vector<Image> replay_;
    std::vector<std::size_t> slots_;
    std::size_t slotCount_ = 0;
    std::size_t retained_ = 0;
    std::uint64_t replayBudget_ = 0;
    unsigned lateFrames_ = 0;
    bool waiting_ = false;
    bool shortLoop_ = false;
    std::uint64_t planeBudget_ = 0;
    std::uint64_t planeBytes_ = 0;
    bool planeLoop_ = false;
    std::int32_t cancelled_ = 0;
    std::atomic_uint64_t seekGeneration_{0};

    // The worker owns the decoder and canvas after Start returns.
    std::optional<std::size_t> decodedIndex_;
    Image canvas_;
    core::FrameBuffer beforePrevious_;
    core::DisposalMethod disposal_ = core::DisposalMethod::None;
    std::int32_t left_ = 0;
    std::int32_t top_ = 0;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::thread worker_;
};

}  // namespace yaiv::native
