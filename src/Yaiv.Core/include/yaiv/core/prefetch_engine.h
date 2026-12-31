// SPDX-License-Identifier: GPL-3.0-or-later
// Multi-threaded, direction-aware prefetch engine on top of PrefetchCache.
//
//   Normal browsing : the current image first, then a small window around it
//                     biased towards the travel direction (+1 +2 -1 +3 +4 -2 ...),
//                     inside the normal budget (default 1.5 GiB).
//   Burst           : (arrow key held) increase concurrency as the consecutive
//                     ready frames run low in the travel direction. Keep frames
//                     inside the burst budget (default
//                     50 % of RAM, no fixed 16 GiB ceiling). Reversing the
//                     direction cancels in-flight work that is now behind.
//   Burst release   : leaving burst starts a short grace period (default 500 ms,
//                     a quick re-press keeps everything); then frames beyond the
//                     normal budget are evicted, farthest-behind first, and their
//                     OS pages are returned immediately (PageAlignedBuffer).
//
// All public methods are thread-safe. The decode function must be thread-safe.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/memory_budget.h"
#include "yaiv/core/prefetch_cache.h"

namespace yaiv::core {

struct PrefetchConfig {
    int workerThreads = 0;  // 0 = DefaultWorkerCount(std::thread::hardware_concurrency())
    MemoryPolicy memory{};
    std::chrono::milliseconds burstReleaseDelay{500};
    int normalAhead = 8;          // frames prefetched ahead while browsing (bounded by normal budget)
    int normalBehind = 3;         // frames prefetched behind while browsing
    int burstMaxLookahead = 24;   // about 800 ms at 30 fps
    std::uint32_t fullMaxEdge = 16384;  // box of Full tier decodes (GPU texture limit)
    PixelFormat pixelFormat = PixelFormat::Bgra8Premultiplied;
    std::chrono::milliseconds memoryRefreshInterval{200};
};

enum class LookupState : std::int32_t {
    Ready = 0,    // entry holds a decoded frame
    Failed = 1,   // decode failed; `status` tells why (cached, not retried)
    Pending = 2,  // not decoded yet (queued, in flight or not requested)
    Invalid = 3,  // index out of range / no list
};

struct FrameLookup {
    LookupState state = LookupState::Invalid;
    DecodeStatus status = DecodeStatus::Failed;
    PrefetchCache::Entry entry;
};

struct PrefetchStats {
    std::uint64_t usedBytes = 0;             // OS memory held by cached frames
    std::uint64_t budgetBytes = 0;           // budget in force right now
    std::uint64_t normalBudgetBytes = 0;     // effective normal budget
    std::uint64_t burstBudgetBytes = 0;      // effective burst budget
    std::uint64_t totalPhysicalBytes = 0;    // 0 when unknown
    std::uint64_t availablePhysicalBytes = 0;
    std::size_t frameCount = 0;
    std::size_t inflightCount = 0;
    std::int64_t currentIndex = -1;
    int direction = +1;
    bool burst = false;
    bool burstGrace = false;  // burst released, trim pending
    bool suspended = false;   // Clear() was called, idle until next navigation
    int workerThreads = 0;
    std::uint64_t decodesCompleted = 0;
    std::uint64_t decodesCancelled = 0;
};

class PrefetchEngine {
public:
    using DecodeFunction = std::function<DecodeResult(const std::string& utf8Path, const DecodeRequest& request)>;
    using MemoryInfoFunction = std::function<std::optional<SystemMemoryInfo>()>;

    // clamp(hardwareConcurrency - 2, 2, 12)
    static int DefaultWorkerCount(unsigned hardwareConcurrency) noexcept;

    // `memoryInfo` defaults to QuerySystemMemory (tests inject fixed values).
    PrefetchEngine(PrefetchConfig config, DecodeFunction decode, MemoryInfoFunction memoryInfo = {});
    ~PrefetchEngine();
    PrefetchEngine(const PrefetchEngine&) = delete;
    PrefetchEngine& operator=(const PrefetchEngine&) = delete;

    void SetMemoryPolicy(const MemoryPolicy& policy);
    MemoryPolicy GetMemoryPolicy() const;
    void SetBurstReleaseDelay(std::chrono::milliseconds delay);

    // New folder: drops every cached frame (pages returned to the OS), cancels
    // in-flight work, leaves burst mode. `current` may be -1 (nothing yet).
    void SetList(std::vector<std::string> utf8Paths, std::int64_t current, PrefetchCache::Entry preview = {},
                 int direction = 1, PrefetchCache::Entry adjacent = {});
    // Phase 4: the same folder in another order, or with entries removed /
    // added (sort change, delete to recycle bin, undo). Frames whose path is
    // still listed are kept and re-indexed; the others are dropped. In-flight
    // work is cancelled and re-planned around `current`.
    void RemapList(std::vector<std::string> utf8Paths, std::int64_t current);
    std::size_t ListSize() const;

    // Preview box in physical pixels (the canvas size).
    void SetViewport(std::uint32_t width, std::uint32_t height);

    // Moves the current image. Outside burst mode the travel direction is
    // inferred from the move. Returns false for an invalid index.
    bool SetCurrent(std::int64_t index);

    // Enters / leaves burst mode. direction: +1 / -1 (0 keeps the current one).
    void SetBurst(bool enabled, int direction);
    void SetAstroGrid(bool enabled, bool linear);

    // Asynchronously decodes one frame with top priority (e.g. Full tier after
    // the user dwells on an image). Returns false for an invalid index.
    bool Request(std::int64_t index, QualityTier tier);

    // Reuse an already decoded standalone full frame without displacing
    // neighbours, replacing a cache job, or changing the current selection.
    bool SeedFull(std::int64_t index, PrefetchCache::Entry frame);

    // Non-blocking lookup.
    FrameLookup TryGet(std::int64_t index, QualityTier tier) const;
    // Blocking lookup (requests the frame when needed). Pending on timeout.
    FrameLookup Wait(std::int64_t index, QualityTier tier, std::chrono::milliseconds timeout);

    // Leaves burst mode and trims to the normal budget right now.
    void ReleaseBurst();
    // Drops every cached frame and pauses prefetching until the next
    // SetCurrent / SetList / Request call ("release cache now").
    void Clear();

    // Waits until no work is in flight or plannable (tests / diagnostics).
    bool WaitForIdle(std::chrono::milliseconds timeout);

    PrefetchStats Stats() const;

private:
    struct Job {
        FrameKey key;
        std::string path;
        std::uint64_t generation = 0;
        std::uint32_t boxWidth = 0;
        std::uint32_t boxHeight = 0;
        std::uint64_t estimatedBytes = 0;
        unsigned decodeThreads = 0;  // 0 = decoder default for an explicitly requested frame
        alignas(4) std::int32_t cancel = 0;
    };

    void WorkerLoop();
    void MaintenanceLoop();

    std::shared_ptr<Job> PickJobLocked();
    std::optional<FrameKey> NextCandidateLocked();
    FrameKey KeyLocked(std::int64_t index, QualityTier tier) const;
    bool IsAstroLocked(std::int64_t index) const;
    std::optional<FrameKey> AstroDetailLocked(std::uint64_t budget, std::uint64_t used) const;
    bool CanPrefetchLocked() const;
    bool RapidJpegLocked() const;
    bool HeavyDngLocked() const;
    bool RequestViableLocked(const FrameKey& key) const;
    bool NeedsDecodeLocked(const FrameKey& key) const;
    bool InflightLocked(const FrameKey& key) const;
    bool RelevantLocked(const Job& job) const;
    bool IndexValidLocked(std::int64_t index) const noexcept;
    void CancelIrrelevantLocked();
    void CancelAllLocked();
    void TrimLocked(std::vector<PrefetchCache::Entry>& released);
    void RefreshMemoryLocked() const;
    std::uint64_t BudgetLocked() const;
    std::uint64_t InflightBytesLocked() const;
    std::uint64_t EstimateBytesLocked(const FrameKey& key) const;
    EvictionContext ContextLocked() const noexcept;
    DecodeResult RunDecode(Job& job) const;

    PrefetchConfig config_;
    DecodeFunction decode_;
    MemoryInfoFunction memoryInfo_;

    mutable std::mutex mutex_;
    bool astroGrid_ = false;
    bool astroLinear_ = false;
    std::condition_variable workCv_;
    std::condition_variable readyCv_;
    std::condition_variable maintenanceCv_;
    PrefetchCache cache_;

    std::vector<std::string> paths_;
    std::uint64_t generation_ = 1;
    std::int64_t current_ = -1;
    int direction_ = +1;
    unsigned adjacentTaps_ = 0;
    std::chrono::steady_clock::time_point lastTap_{};
    bool burst_ = false;
    double burstDecodeMs_ = 0.0;  // recent preview decode latency while playing
    bool burstGrace_ = false;
    bool trimPending_ = false;
    std::chrono::steady_clock::time_point trimDeadline_{};
    bool suspended_ = false;
    bool stop_ = false;
    std::uint32_t boxWidth_ = 1920;
    std::uint32_t boxHeight_ = 1080;
    std::vector<std::shared_ptr<Job>> inflight_;
    std::deque<FrameKey> requests_;
    // Rate-limited snapshot of the system memory (refreshed from const paths).
    mutable std::optional<SystemMemoryInfo> memory_;
    mutable std::chrono::steady_clock::time_point memoryStamp_{};
    mutable bool memoryQueried_ = false;
    double previewBytesEma_ = 0.0;
    std::uint64_t decodesCompleted_ = 0;
    std::uint64_t decodesCancelled_ = 0;

    std::vector<std::thread> workers_;
    std::thread maintenance_;
};

}  // namespace yaiv::core
