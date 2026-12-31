// SPDX-License-Identifier: GPL-3.0-or-later
#include "animation_stream.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <new>

#include "codecs/codec_common.h"
#include "yaiv/core/memory_budget.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native {

using core::DecodeStatus;

namespace {
std::atomic_uint activeStreams{0};
std::atomic_uint64_t cachedBytes{0};
constexpr auto kMemoryPoll = std::chrono::milliseconds(500);
constexpr auto kMaxCache = 640 * core::kMiB;
constexpr auto kMaxReplay = 8 * core::kGiB;
constexpr unsigned kLateThreshold = 4;
constexpr auto kMaxFrame = 512 * core::kMiB;
constexpr core::AnimationTiming kTiming{1, 100, 250};

void CopyFrame(const core::FrameBuffer& from, core::FrameBuffer& to) noexcept {
    std::memcpy(to.Data(), from.Data(), from.SizeBytes());
}
}  // namespace

#if defined(_WIN32)
AnimationFile::AnimationFile(std::string_view path) {
    const auto nativePath = core::PathFromUtf8(path);
    HANDLE file = CreateFileW(nativePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        status_ = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? DecodeStatus::NotFound
                                                                                : DecodeStatus::Failed;
        return;
    }
    file_ = file;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
        return;
    }
    if (static_cast<std::uint64_t>(size.QuadPart) > codecs::kMaxCodecFileBytes ||
        static_cast<std::uint64_t>(size.QuadPart) > std::numeric_limits<std::size_t>::max()) {
        status_ = DecodeStatus::OutOfMemory;
        return;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping == nullptr) {
        return;
    }
    const auto* data = static_cast<const std::uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    CloseHandle(mapping);
    if (data == nullptr) {
        return;
    }
    bytes_ = {data, static_cast<std::size_t>(size.QuadPart)};
    status_ = DecodeStatus::Ok;
}

AnimationFile::~AnimationFile() {
    if (!bytes_.empty()) {
        UnmapViewOfFile(bytes_.data());
    }
    if (file_ != nullptr) {
        CloseHandle(file_);
    }
}
#endif

AnimationStream::AnimationStream(std::unique_ptr<AnimationSource> source, bool offline)
    : source_(std::move(source)), frameCount_(source_->delays.size()),
      player_(source_->delays, source_->totalPlays, kTiming), offline_(offline) {
    source_->offline = offline;
    if (!offline_) ++activeStreams;
}

AnimationStream::~AnimationStream() {
    Cancel();
    if (worker_.joinable()) {
        worker_.join();
    }
    cachedBytes.fetch_sub(cacheBytes_, std::memory_order_relaxed);
    if (!offline_) --activeStreams;
}

DecodeStatus AnimationStream::Start(core::CancellationToken cancel) {
    if (offline_) return DecodeStatus::Unsupported;
    const auto memory = core::QuerySystemMemory();
    const std::uint64_t limit = memory ? std::min(kMaxFrame, memory->availablePhysical / 6) : kMaxFrame;
    // Count 8 bytes here even when the stream header has not supplied HDR metadata yet.
    if (source_->width > limit / 8 / source_->height) {
        return DecodeStatus::AnimationTooLarge;
    }
    Image first;
    const auto status = Decode(0, cancel, first, 0);
    if (status != DecodeStatus::Ok || cancel.IsCancelled()) {
        return cancel.IsCancelled() ? DecodeStatus::Cancelled : status;
    }
    frameBytes_ = first->frame.SizeBytes();
    if (source_->hdr && source_->totalPlays != 1 && frameCount_ <= 240 &&
        frameCount_ * frameBytes_ > kMaxCache) {
        std::uint64_t duration = 0;
        for (std::size_t i = 0; i < frameCount_; ++i) {
            duration += player_.FrameDelay(i);
        }
        shortLoop_ = duration <= 8000;
        if (shortLoop_) {
            planeBudget_ = source_->LoopPlaneBudget();
        }
    }
    frames_.emplace(0, std::move(first));
    RecountCache();
    AdjustCapacity();
    worker_ = std::thread([this] { Worker(); });
    return DecodeStatus::Ok;
}

void AnimationStream::Cancel() noexcept {
    std::atomic_ref(cancelled_).store(1, std::memory_order_relaxed);
    wake_.notify_all();
}

void AnimationStream::GetInfo(yaiv_anim_info& info) const {
    std::lock_guard lock(mutex_);
    info.canvas_width = source_->width;
    info.canvas_height = source_->height;
    info.frame_count = static_cast<std::uint32_t>(frameCount_);
    info.total_plays = source_->totalPlays;
    const auto current = frames_.find(player_.CurrentFrame());
    const auto& image = current == frames_.end() ? frames_.begin()->second : current->second;
    info.flags = image->flags;
    for (std::size_t i = 0; i < frameCount_; ++i) {
        info.total_duration_ms += player_.FrameDelay(i);
    }
    info.raw_bytes = cacheBytes_;
}

void AnimationStream::GetState(yaiv_anim_state& state) const {
    std::lock_guard lock(mutex_);
    state.frame_index = static_cast<std::int32_t>(player_.CurrentFrame());
    state.playing = player_.Playing() ? 1 : 0;
    state.finished = player_.Finished() ? 1 : 0;
    state.completed_plays = player_.CompletedPlays();
    state.frame_delay_ms = player_.FrameDelay(player_.CurrentFrame());
    state.elapsed_in_frame_ms = player_.ElapsedInFrameMs();
}

DecodeStatus AnimationStream::Tick(double elapsed, bool& changed) {
    std::lock_guard lock(mutex_);
    changed = false;
    if (failure_ != DecodeStatus::Ok) {
        return failure_;
    }
    if (pending_) {
        if (frames_.contains(*pending_)) {
            player_.Seek(*pending_);
            pending_.reset();
            changed = true;
        }
    } else if (redraw_ && frames_.contains(player_.CurrentFrame())) {
        redraw_ = false;
        changed = true;
    } else if (!redraw_) {
        const bool prepared = frames_.contains((player_.CurrentFrame() + 1) % frameCount_);
        changed = player_.AdvancePrepared(elapsed, prepared);
        if (shortLoop_ && !planeBudget_ && player_.Playing() && replay_.empty()) {
            // Count a missed decode deadline once, regardless of display refresh
            // rate. A long suspension of the UI clock is not decode pressure.
            if (changed) {
                if (waiting_) {
                    lateFrames_ = std::min(kLateThreshold, lateFrames_ + 1);
                } else if (lateFrames_) {
                    --lateFrames_;
                }
                waiting_ = false;
            } else if (!prepared && elapsed > 0 && elapsed < kTiming.maxCatchUpMs &&
                       player_.ElapsedInFrameMs() >= player_.FrameDelay(player_.CurrentFrame())) {
                waiting_ = true;
            }
        }
    }
    if (changed) {
        TrimCache();
        wake_.notify_one();
    }
    return DecodeStatus::Ok;
}

void AnimationStream::SetPlayingLocked(bool playing) {
    if (playing) {
        redraw_ |= player_.Finished();
        player_.Play();
    } else {
        player_.Pause();
        lateFrames_ = 0;
        waiting_ = false;
        spare_ = {};
        RecountCache();
    }
    wake_.notify_one();
}

void AnimationStream::SetPlaying(bool playing) {
    std::lock_guard lock(mutex_);
    SetPlayingLocked(playing);
}

void AnimationStream::TogglePlaying() {
    std::lock_guard lock(mutex_);
    SetPlayingLocked(!player_.Playing());
}

void AnimationStream::SeekLocked(std::size_t frame) {
    ++seekGeneration_;
    lateFrames_ = 0;
    waiting_ = false;
    redraw_ = false;
    if (frames_.contains(frame)) {
        player_.Seek(frame);
        pending_.reset();
    } else {
        pending_ = frame;
    }
    TrimCache();
    wake_.notify_one();
}

bool AnimationStream::Seek(std::size_t frame) {
    std::lock_guard lock(mutex_);
    if (frame >= frameCount_) {
        return false;
    }
    SeekLocked(frame);
    return true;
}

void AnimationStream::Step(int delta) {
    std::lock_guard lock(mutex_);
    player_.Pause();
    const auto count = static_cast<std::int64_t>(frameCount_);
    const auto current = static_cast<std::int64_t>(pending_.value_or(player_.CurrentFrame()));
    SeekLocked(static_cast<std::size_t>(((current + delta) % count + count) % count));
}

bool AnimationStream::Pending() const {
    std::lock_guard lock(mutex_);
    return pending_.has_value() || redraw_;
}

std::shared_ptr<const AnimationExport> AnimationStream::CaptureForCopy() const {
    if (frameCount_ > 4096) return {};
    auto snapshot = std::make_shared<AnimationExport>();
    source_->CapturePlanes(*snapshot);
    if (source_->formatName == "APNG") {
        snapshot->canvases.resize(frameCount_);
        std::lock_guard lock(mutex_);
        for (const auto& [i, image] : frames_) snapshot->canvases[i] = image;
        if (!replay_.empty()) {
            for (size_t i = 0; i < frameCount_; ++i) {
                if (auto& image = replay_[ReplaySlot(i)]) snapshot->canvases[i] = image;
            }
        }
    }
    return snapshot;
}

std::shared_ptr<const core::DecodedImage> AnimationStream::Current(
    std::shared_ptr<const core::DecodedImage>& nextFrame) const {
    std::lock_guard lock(mutex_);
    const auto current = player_.CurrentFrame();
    const auto next = (current + 1) % frameCount_;
    const bool finalFrame = next == 0 && source_->totalPlays && player_.CompletedPlays() >= source_->totalPlays - 1;
    if (frameBytes_ >= 32 * core::kMiB && frameBytes_ <= 80 * core::kMiB &&
        capacity_ >= 6 && player_.Playing() && !pending_ && !finalFrame) {
        // Acquire a strong reference under the same lock that guards spare_.
        // Read immutable frame flags, not decoder metadata being refreshed at wrap.
        if (const auto it = frames_.find(next); it != frames_.end() && (it->second->flags & core::kImageFlagHdr)) {
            nextFrame = it->second;
        }
    }
    const auto it = frames_.find(current);
    return it == frames_.end() ? nullptr : it->second;
}

void AnimationStream::AdjustCapacity() {
    const auto memory = core::QuerySystemMemory();
    const auto available = memory ? memory->availablePhysical + cachedBytes.load(std::memory_order_relaxed)
                                  : 3 * core::kGiB;
    const auto streams = std::max(1u, activeStreams.load(std::memory_order_relaxed));
    std::uint64_t budget = available / 10 / streams;
#if defined(_WIN32)
    // Physical memory can be plentiful even when a host limits process commit.
    // Reserve space for the decoder planes, upload resources and other windows.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    if (QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr) &&
        (limits.BasicLimitInformation.LimitFlags & (JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY))) {
        if (limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) {
            budget = std::min<std::uint64_t>(budget, limits.ProcessMemoryLimit / 6 / streams);
        }
        if (limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_JOB_MEMORY) {
            budget = std::min<std::uint64_t>(budget, limits.JobMemoryLimit / 6 / streams);
        }
    }
#endif
    replayBudget_ = shortLoop_ && memory ? std::min(budget, kMaxReplay) : 0;
#if defined(_WIN32)
    if (replayBudget_) {
        MEMORYSTATUSEX status{sizeof(status)};
        replayBudget_ = GlobalMemoryStatusEx(&status)
            ? std::min<std::uint64_t>(replayBudget_, (status.ullAvailPageFile + cacheBytes_) / 8 / streams) : 0;
    }
#endif
    budget = std::min(kMaxCache, budget);
    const auto target = frameCount_ <= 120 && frameBytes_ * frameCount_ <= 128 * core::kMiB ? frameCount_ : 11u;
    capacity_ = std::min(frameCount_, static_cast<std::size_t>(std::clamp<std::uint64_t>(
                                         budget / frameBytes_, 2, std::max<std::uint64_t>(2, target))));
    TrimCache();
}

void AnimationStream::RecountCache() {
    const auto resident = replay_.empty() ? frames_.size() : retained_;
    const std::uint64_t now = resident * frameBytes_ + spare_.SizeBytes() + planeBytes_;
    if (now >= cacheBytes_) {
        cachedBytes.fetch_add(now - cacheBytes_, std::memory_order_relaxed);
    } else {
        cachedBytes.fetch_sub(cacheBytes_ - now, std::memory_order_relaxed);
    }
    cacheBytes_ = now;
}

void AnimationStream::TrimCache() {
    const auto current = player_.CurrentFrame();
    const std::size_t history = std::min<std::size_t>(2, capacity_ / 4);
    std::erase_if(frames_, [&](const auto& item) {
        if (pending_) {
            return item.first != current && item.first != *pending_ &&
                   (item.first + frameCount_ - current) % frameCount_ >= capacity_ - 1;
        }
        const auto ahead = (item.first + frameCount_ - current) % frameCount_;
        if (ahead < capacity_ - history || frameCount_ - ahead <= history) {
            return false;
        }
        // Only this map can publish a new reference, under mutex_. Neither a
        // retained renderer image nor the decoder's active canvas can be reused.
        if (!spare_.Valid() && player_.Playing() && capacity_ >= 4 && item.second.use_count() == 1 &&
            item.second->frame.Format() == core::PixelFormat::Rgba16FloatPremultiplied) {
            spare_ = std::move(item.second->frame);
        }
        return true;
    });
    if (frames_.size() >= capacity_ || capacity_ < 4 || pending_ || !player_.Playing()) {
        spare_ = {};
    }
    RecountCache();
}

std::optional<std::size_t> AnimationStream::NextNeeded() const {
    if (pending_) {
        return frames_.contains(*pending_) ? std::nullopt : pending_;
    }
    const auto current = player_.CurrentFrame();
    const auto ahead = player_.Playing() ? capacity_ - std::min<std::size_t>(2, capacity_ / 4) : 1u;
    for (std::size_t i = 0; i < ahead; ++i) {
        const auto index = (current + i) % frameCount_;
        if (!frames_.contains(index)) {
            return index;
        }
    }
    return std::nullopt;
}

void AnimationStream::UpdateReplayCache(std::unique_lock<std::mutex>& lock, core::CancellationToken cancel) {
    if (planeBudget_) {
        // The compact copy can regenerate display frames without another
        // AV1 decode. Keep a short upload queue rather than two deep caches.
        constexpr std::size_t kDisplayFrames = 6;
        const auto bytes = planeBudget_ + kDisplayFrames * frameBytes_;
        const bool enable = player_.Playing() && !pending_ && capacity_ >= kDisplayFrames &&
                            bytes + (planeLoop_ ? 0 : bytes / 10) <= replayBudget_;
        if (enable && capacity_ > kDisplayFrames) {
            capacity_ = kDisplayFrames;
            TrimCache();
        }
        if (planeLoop_ != enable) {
            lock.unlock();
            source_->SetLoopPlanes(enable);
            lock.lock();
            planeLoop_ = enable;
            planeBytes_ = source_->LoopPlaneBytes();
            RecountCache();
        }
        return;
    }
    if (!replay_.empty()) {
        if (!player_.Playing() || slotCount_ * frameBytes_ > replayBudget_) {
            std::vector<Image> retired;
            retired.swap(replay_);
            retained_ = 0;
            lateFrames_ = 0;
            waiting_ = false;
            RecountCache();
            lock.unlock();
            retired.clear();  // VirtualFree can take many milliseconds.
            lock.lock();
        }
        return;
    }
    if (lateFrames_ < kLateThreshold || !player_.Playing() || replayBudget_ <= kMaxCache) {
        return;
    }
    if (!slotCount_) {
        lock.unlock();
        std::vector<std::size_t> slots;
        try {
            slots = source_->ReplaySlots(cancel);
        } catch (const std::bad_alloc&) {
            lock.lock();
            shortLoop_ = false;
            replayBudget_ = 0;
            return;
        }
        lock.lock();
        slots_ = std::move(slots);
        slotCount_ = slots_.empty() ? frameCount_ : *std::max_element(slots_.begin(), slots_.end()) + 1;
    }
    // Leave headroom for other windows starting at nearly the same time.
    const auto bytes = slotCount_ * frameBytes_;
    if (!player_.Playing() || lateFrames_ < kLateThreshold || pending_ || cancel.IsCancelled() ||
        bytes + bytes / 10 > replayBudget_) {
        return;
    }
    try {
        replay_.resize(slotCount_);
    } catch (const std::bad_alloc&) {
        shortLoop_ = false;
        replayBudget_ = 0;
        return;
    }
    for (auto& [index, image] : frames_) {
        auto& slot = replay_[ReplaySlot(index)];
        if (!slot) {
            slot = image;
            ++retained_;
        } else {
            image = slot;
        }
    }
    RecountCache();
}

void AnimationStream::Worker() {
    const core::CancellationToken cancel(&cancelled_);
    try {
        std::unique_lock lock(mutex_);
        auto nextMemoryPoll = std::chrono::steady_clock::now() + kMemoryPoll;
        unsigned memoryRetries = 0;
        bool prefetched = false;
        while (!cancel.IsCancelled()) {
            if (std::chrono::steady_clock::now() >= nextMemoryPoll) {
                AdjustCapacity();
                nextMemoryPoll = std::chrono::steady_clock::now() + kMemoryPoll;
            }
            UpdateReplayCache(lock, cancel);
            if (cancel.IsCancelled()) {
                return;
            }
            const bool canPrefetch = !pending_ && player_.Playing() && capacity_ >= 6 &&
                                     (replay_.empty() || retained_ < slotCount_);
            if (prefetched && !canPrefetch) {
                lock.unlock();
                source_->ReleaseReadAhead();
                lock.lock();
                prefetched = false;
                continue;
            }
            const auto target = NextNeeded();
            if (!target) {
                if (planeLoop_ && canPrefetch) {
                    lock.unlock();
                    const bool advanced = source_->ReadAheadPlane();
                    lock.lock();
                    planeBytes_ = source_->LoopPlaneBytes();
                    RecountCache();
                    if (advanced || NextNeeded() || !player_.Playing() || cancel.IsCancelled()) {
                        continue;
                    }
                }
                wake_.wait_until(lock, nextMemoryPoll);
                continue;
            }
            if (!replay_.empty() && replay_[ReplaySlot(*target)]) {
                frames_.insert_or_assign(*target, replay_[ReplaySlot(*target)]);
                TrimCache();
                continue;
            }
            const auto seekGeneration = seekGeneration_.load(std::memory_order_relaxed);
            const auto next = (*target + 1) % frameCount_;
            const bool finalFrame = next == 0 && source_->totalPlays != 0 &&
                                    player_.CompletedPlays() >= source_->totalPlays - 1;
            const bool prefetch = canPrefetch && !frames_.contains(next) && !finalFrame &&
                                  (replay_.empty() || !replay_[ReplaySlot(next)]);
            prefetched = prefetch;
            auto destination = std::move(spare_);
            if (destination.Valid()) {
                RecountCache();  // The worker owns it now, even if a seek supersedes this read.
            }
            lock.unlock();
            Image image;
            const auto status = Decode(*target, cancel, image, seekGeneration, std::move(destination), prefetch);
            lock.lock();
            if (planeLoop_) {
                planeBytes_ = source_->LoopPlaneBytes();
                RecountCache();
            }
            if (cancel.IsCancelled()) {
                return;
            }
            if (seekGeneration != seekGeneration_.load(std::memory_order_relaxed)) {
                memoryRetries = 0;
                continue;
            }
            if (status == DecodeStatus::OutOfMemory && memoryRetries < 3) {
                // Yield speculative/history frames to the next required frame.
                // Give a renderer still using the previous frame time to release
                // it. Bound retries so a hard limit cannot turn into a busy loop.
                capacity_ = 2;
                replayBudget_ = 0;
                lateFrames_ = 0;
                TrimCache();
                // Keep the small window for two seconds, but allow each new
                // frame its own bounded retries while startup resources drain.
                nextMemoryPoll = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                const auto delay = std::chrono::milliseconds(20u << memoryRetries++);
                UpdateReplayCache(lock, cancel);
                wake_.wait_for(lock, delay, [&] {
                    return cancel.IsCancelled() || !player_.Playing() ||
                           seekGeneration != seekGeneration_.load(std::memory_order_relaxed);
                });
                continue;
            }
            if (status != DecodeStatus::Ok) {
                failure_ = status;
                player_.Pause();
                UpdateReplayCache(lock, cancel);
                return;
            }
            memoryRetries = 0;
            if (!replay_.empty()) {
                replay_[ReplaySlot(*target)] = image;
                ++retained_;
            }
            frames_.insert_or_assign(*target, std::move(image));
            TrimCache();
        }
    } catch (const std::bad_alloc&) {
        std::lock_guard lock(mutex_);
        failure_ = DecodeStatus::OutOfMemory;
        player_.Pause();
    } catch (...) {
        std::lock_guard lock(mutex_);
        failure_ = DecodeStatus::Failed;
        player_.Pause();
    }
}

DecodeStatus AnimationStream::Decode(std::size_t target, core::CancellationToken cancel, Image& image,
                                     std::uint64_t seekGeneration, core::FrameBuffer destination, bool prefetch) {
    if (decodedIndex_ && *decodedIndex_ == target) {
        image = canvas_;
        return DecodeStatus::Ok;
    }
    const auto restart = source_->RestartAt(target);
    if (!decodedIndex_ || target < *decodedIndex_ || restart > *decodedIndex_) {
        decodedIndex_.reset();
        canvas_.reset();
        beforePrevious_ = {};
        disposal_ = core::DisposalMethod::None;
    }
    const auto begin = decodedIndex_ ? *decodedIndex_ + 1 : restart;
    for (std::size_t index = begin; index <= target; ++index) {
        if (cancel.IsCancelled() || seekGeneration != seekGeneration_.load(std::memory_order_relaxed)) {
            return DecodeStatus::Cancelled;
        }
        core::AnimationFrame frame;
        if (index == target) {
            frame.pixels = std::move(destination);
        }
        float peak = 0.0f;
        const auto status = source_->Read(index, cancel, frame, peak, prefetch && index == target);
        if (status != DecodeStatus::Ok) {
            return status;
        }
        const auto composition = Compose(std::move(frame), peak, image);
        if (composition != DecodeStatus::Ok) {
            return composition;
        }
        decodedIndex_ = index;
    }
    return DecodeStatus::Ok;
}

DecodeStatus AnimationStream::Compose(core::AnimationFrame frame, float peak, Image& image) {
    const auto width = frame.pixels.Width();
    const auto height = frame.pixels.Height();
    const bool fullReplace = width == source_->width && height == source_->height &&
                             frame.blend == core::BlendMode::Replace &&
                             frame.disposal != core::DisposalMethod::RestorePrevious;
    auto next = std::make_shared<core::DecodedImage>();
    if (fullReplace) {
        next->frame = std::move(frame.pixels);
        beforePrevious_ = {};
    } else {
        auto buffer = core::FrameBuffer::Allocate(source_->width, source_->height, frame.pixels.Format());
        if (!buffer.Valid()) {
            return DecodeStatus::OutOfMemory;
        }
        if (canvas_) {
            CopyFrame(canvas_->frame, buffer);
            core::DisposeAnimationArea(buffer, left_, top_, width_, height_, disposal_,
                                       beforePrevious_.Valid() ? &beforePrevious_ : nullptr);
            peak = std::max(peak, canvas_->contentPeakNits);
        } else {
            std::memset(buffer.Data(), 0, buffer.SizeBytes());
        }
        if (frame.disposal == core::DisposalMethod::RestorePrevious) {
            if (!beforePrevious_.Valid()) {
                beforePrevious_ = core::FrameBuffer::Allocate(source_->width, source_->height, frame.pixels.Format());
                if (!beforePrevious_.Valid()) {
                    return DecodeStatus::OutOfMemory;
                }
            }
            CopyFrame(buffer, beforePrevious_);
        }
        core::DrawAnimationFrame(buffer, frame);
        next->frame = std::move(buffer);
    }
    next->sourceWidth = source_->width;
    next->sourceHeight = source_->height;
    next->frameCount = static_cast<std::uint32_t>(frameCount_);
    next->flags = core::kImageFlagAnimated | (source_->hasAlpha ? core::kImageFlagHasAlpha : 0u);
    if (source_->hdr && next->frame.Format() == core::PixelFormat::Rgba16FloatPremultiplied) {
        next->flags |= core::kImageFlagHdr | core::kImageFlagHighBitDepth;
        next->contentPeakNits = peak;
    }
    next->formatName = source_->formatName;
    canvas_ = next;
    image = std::move(next);
    left_ = frame.left;
    top_ = frame.top;
    width_ = width;
    height_ = height;
    disposal_ = frame.disposal;
    return DecodeStatus::Ok;
}

}  // namespace yaiv::native
