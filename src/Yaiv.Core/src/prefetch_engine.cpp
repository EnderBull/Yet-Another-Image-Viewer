// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/prefetch_engine.h"
#include "yaiv/core/extension_filter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <new>
#include <unordered_map>
#include <utility>

namespace yaiv::core {

namespace {

constexpr std::size_t kMaxQueuedRequests = 64;
constexpr std::uint32_t kMinBoxEdge = 16;
constexpr std::uint32_t kMaxBoxEdge = 16384;
// Give the viewer about a third of a second of runway before decoding at
// maximum concurrency again. Above that, replenish at the rate of playback.
constexpr double kBurstFrameMs = 1000.0 / 30.0;
constexpr int kBurstLowFrames = 10;
constexpr int kBurstComfortableFrames = 18;

bool IsJpegPath(std::string_view path) {
    const auto ext = ExtractExtension(path);
    return ext == "jpg" || ext == "jpeg" || ext == "jpe" || ext == "jfif" || ext == "jif" || ext == "jfi";
}

void SetCancel(std::int32_t& flag) noexcept {
    std::atomic_ref<std::int32_t>(flag).store(1, std::memory_order_relaxed);
}

bool IsCancelled(std::int32_t& flag) noexcept {
    return std::atomic_ref<std::int32_t>(flag).load(std::memory_order_relaxed) != 0;
}

}  // namespace

int PrefetchEngine::DefaultWorkerCount(unsigned hardwareConcurrency) noexcept {
    const int hc = hardwareConcurrency > 64u ? 64 : static_cast<int>(hardwareConcurrency);
    return std::clamp(hc - 2, 2, 12);
}

PrefetchEngine::PrefetchEngine(PrefetchConfig config, DecodeFunction decode, MemoryInfoFunction memoryInfo)
    : config_(std::move(config)), decode_(std::move(decode)), memoryInfo_(std::move(memoryInfo)) {
    if (!memoryInfo_) {
        memoryInfo_ = [] { return QuerySystemMemory(); };
    }
    config_.normalAhead = std::max(config_.normalAhead, 0);
    config_.normalBehind = std::max(config_.normalBehind, 0);
    config_.burstMaxLookahead = std::max(config_.burstMaxLookahead, 1);
    config_.fullMaxEdge = std::clamp(config_.fullMaxEdge, kMinBoxEdge, kMaxBoxEdge);
    const int workers = config_.workerThreads > 0 ? std::min(config_.workerThreads, 64)
                                                  : DefaultWorkerCount(std::thread::hardware_concurrency());
    config_.workerThreads = workers;
    try {
        workers_.reserve(static_cast<std::size_t>(workers));
        for (int i = 0; i < workers; ++i) {
            workers_.emplace_back([this] { WorkerLoop(); });
        }
        maintenance_ = std::thread([this] { MaintenanceLoop(); });
    } catch (...) {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        workCv_.notify_all();
        maintenanceCv_.notify_all();
        for (std::thread& t : workers_) {
            if (t.joinable()) {
                t.join();
            }
        }
        throw;
    }
}

PrefetchEngine::~PrefetchEngine() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        CancelAllLocked();
    }
    workCv_.notify_all();
    readyCv_.notify_all();
    maintenanceCv_.notify_all();
    for (std::thread& t : workers_) {
        if (t.joinable()) {
            t.join();
        }
    }
    if (maintenance_.joinable()) {
        maintenance_.join();
    }
}

// ------------------------------------------------------------------ config

void PrefetchEngine::SetMemoryPolicy(const MemoryPolicy& policy) {
    std::vector<PrefetchCache::Entry> released;
    {
        std::lock_guard lock(mutex_);
        config_.memory = policy;
        memoryQueried_ = false;  // re-evaluate with fresh numbers
        cache_.EvictToBudget(BudgetLocked(), ContextLocked(), &released);
    }
    workCv_.notify_all();
}

MemoryPolicy PrefetchEngine::GetMemoryPolicy() const {
    std::lock_guard lock(mutex_);
    return config_.memory;
}

void PrefetchEngine::SetBurstReleaseDelay(std::chrono::milliseconds delay) {
    std::lock_guard lock(mutex_);
    config_.burstReleaseDelay = std::max(delay, std::chrono::milliseconds(0));
}

void PrefetchEngine::SetList(std::vector<std::string> utf8Paths, std::int64_t current, PrefetchCache::Entry preview,
                             int direction, PrefetchCache::Entry adjacent) {
    std::vector<PrefetchCache::Entry> released;
    {
        std::lock_guard lock(mutex_);
        ++generation_;
        CancelAllLocked();
        requests_.clear();
        cache_.Clear(&released);
        paths_ = std::move(utf8Paths);
        current_ = (current >= 0 && static_cast<std::uint64_t>(current) < paths_.size()) ? current
                   : paths_.empty()                                                       ? -1
                                                                                          : 0;
        direction_ = direction < 0 ? -1 : +1;
        burst_ = false;
        burstDecodeMs_ = 0.0;
        burstGrace_ = false;
        trimPending_ = false;
        suspended_ = false;
        previewBytesEma_ = 0.0;
        if (current_ >= 0 && preview && preview->Ok()) {
            previewBytesEma_ = static_cast<double>(preview->Bytes());
            cache_.Insert({current_, QualityTier::Preview}, std::move(preview), BudgetLocked(), ContextLocked(), &released);
            const auto next = current_ + direction_;
            if (adjacent && adjacent->Ok() && next >= 0 && static_cast<std::uint64_t>(next) < paths_.size()) {
                cache_.Insert({next, QualityTier::Preview}, std::move(adjacent), BudgetLocked(), ContextLocked(), &released);
            }
        }
    }
    released.clear();  // pages go back to the OS here, outside the lock
    workCv_.notify_all();
    readyCv_.notify_all();
}

void PrefetchEngine::RemapList(std::vector<std::string> utf8Paths, std::int64_t current) {
    std::vector<PrefetchCache::Entry> released;
    {
        std::unordered_map<std::string, std::int64_t> newIndex;
        newIndex.reserve(utf8Paths.size());
        for (std::size_t i = 0; i < utf8Paths.size(); ++i) {
            newIndex.emplace(utf8Paths[i], static_cast<std::int64_t>(i));
        }
        std::lock_guard lock(mutex_);
        ++generation_;
        CancelAllLocked();
        requests_.clear();
        const std::vector<std::string>& oldPaths = paths_;
        cache_.Remap(
            [&](std::int64_t oldIndex) -> std::int64_t {
                if (oldIndex < 0 || static_cast<std::uint64_t>(oldIndex) >= oldPaths.size()) {
                    return -1;
                }
                const auto it = newIndex.find(oldPaths[static_cast<std::size_t>(oldIndex)]);
                return it == newIndex.end() ? -1 : it->second;
            },
            &released);
        paths_ = std::move(utf8Paths);
        current_ = (current >= 0 && static_cast<std::uint64_t>(current) < paths_.size()) ? current
                   : paths_.empty()                                                       ? -1
                                                                                          : 0;
        burst_ = false;
        burstGrace_ = false;
        trimPending_ = false;
        suspended_ = false;
    }
    released.clear();  // pages of dropped frames go back to the OS here, outside the lock
    workCv_.notify_all();
    readyCv_.notify_all();
}

std::size_t PrefetchEngine::ListSize() const {
    std::lock_guard lock(mutex_);
    return paths_.size();
}

void PrefetchEngine::SetViewport(std::uint32_t width, std::uint32_t height) {
    {
        std::lock_guard lock(mutex_);
        boxWidth_ = std::clamp(width, kMinBoxEdge, kMaxBoxEdge);
        boxHeight_ = std::clamp(height, kMinBoxEdge, kMaxBoxEdge);
    }
    workCv_.notify_all();
}

// ------------------------------------------------------------------ navigation

bool PrefetchEngine::SetCurrent(std::int64_t index) {
    {
        std::lock_guard lock(mutex_);
        if (!IndexValidLocked(index)) {
            return false;
        }
        if (!burst_ && current_ >= 0 && index != current_) {
            const int step = index > current_ ? +1 : -1;
            const auto now = std::chrono::steady_clock::now();
            if (index - current_ != step) {
                adjacentTaps_ = 0;
            } else {
                adjacentTaps_ = step == direction_ && now - lastTap_ < std::chrono::milliseconds(90)
                    ? std::min(3u, adjacentTaps_ + 1) : 1u;
                lastTap_ = now;
            }
            direction_ = step;
        }
        current_ = index;
        suspended_ = false;
        CancelIrrelevantLocked();
    }
    workCv_.notify_all();
    return true;
}

void PrefetchEngine::SetBurst(bool enabled, int direction) {
    std::vector<PrefetchCache::Entry> released;
    {
        std::lock_guard lock(mutex_);
        if (direction != 0) {
            direction_ = direction < 0 ? -1 : +1;
        }
        adjacentTaps_ = 0;
        if (enabled) {
            burst_ = true;
            burstGrace_ = false;
            trimPending_ = false;
            suspended_ = false;
        } else if (burst_) {
            burst_ = false;
            if (config_.burstReleaseDelay.count() <= 0) {
                burstGrace_ = false;
                trimPending_ = false;
                TrimLocked(released);
            } else {
                burstGrace_ = true;
                trimPending_ = true;
                trimDeadline_ = std::chrono::steady_clock::now() + config_.burstReleaseDelay;
            }
        }
        CancelIrrelevantLocked();
    }
    released.clear();
    workCv_.notify_all();
    maintenanceCv_.notify_all();
}

void PrefetchEngine::SetAstroGrid(bool enabled, bool linear) {
    {
        std::lock_guard lock(mutex_);
        if (astroGrid_ == enabled && astroLinear_ == (enabled && linear)) {
            return;
        }
        astroGrid_ = enabled;
        astroLinear_ = enabled && linear;
        CancelIrrelevantLocked();
    }
    workCv_.notify_all();
}

bool PrefetchEngine::IsAstroLocked(std::int64_t index) const {
    if (!IndexValidLocked(index)) {
        return false;
    }
    const auto ext = ExtractExtension(paths_[static_cast<std::size_t>(index)]);
    return IsGzipFits(ext) || ext == "fit" || ext == "fits" || ext == "fts" || ext == "fz" || ext == "xisf";
}

FrameKey PrefetchEngine::KeyLocked(std::int64_t index, QualityTier tier) const {
    return {index, tier, astroLinear_ && IsAstroLocked(index)};
}

bool PrefetchEngine::Request(std::int64_t index, QualityTier tier) {
    {
        std::lock_guard lock(mutex_);
        if (!IndexValidLocked(index)) {
            return false;
        }
        suspended_ = false;
        const FrameKey key = KeyLocked(index, tier);
        if (!NeedsDecodeLocked(key) || InflightLocked(key)) {
            return true;
        }
        const auto it = std::find(requests_.begin(), requests_.end(), key);
        if (it != requests_.end()) {
            requests_.erase(it);
        }
        requests_.push_front(key);
        while (requests_.size() > kMaxQueuedRequests) {
            requests_.pop_back();
        }
    }
    workCv_.notify_all();
    return true;
}

bool PrefetchEngine::SeedFull(std::int64_t index, PrefetchCache::Entry frame) {
    std::lock_guard lock(mutex_);
    if (!frame || !frame->Ok() || stop_ || suspended_ || index != current_ || !IndexValidLocked(index))
        return false;
    const auto key = KeyLocked(index, QualityTier::Full);
    if (cache_.Contains(key) || InflightLocked(key)) return false;
    const auto budget = BudgetLocked();
    const auto used = cache_.BytesUsed() + InflightBytesLocked();
    if (used >= budget || frame->Bytes() > budget - used) return false;
    if (!cache_.Insert(key, std::move(frame), budget, ContextLocked())) return false;
    readyCv_.notify_all();
    return true;
}

FrameLookup PrefetchEngine::TryGet(std::int64_t index, QualityTier tier) const {
    std::lock_guard lock(mutex_);
    FrameLookup result;
    if (!IndexValidLocked(index)) {
        return result;
    }
    result.entry = cache_.Find(KeyLocked(index, tier));
    if (!result.entry) {
        result.state = LookupState::Pending;
        return result;
    }
    result.status = result.entry->status;
    result.state = result.entry->Ok() ? LookupState::Ready : LookupState::Failed;
    if (result.state == LookupState::Failed) {
        result.entry.reset();
    }
    return result;
}

FrameLookup PrefetchEngine::Wait(std::int64_t index, QualityTier tier, std::chrono::milliseconds timeout) {
    FrameLookup first = TryGet(index, tier);
    if (first.state != LookupState::Pending) {
        return first;
    }
    Request(index, tier);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lock(mutex_);
    readyCv_.wait_until(lock, deadline, [&] { return stop_ || !IndexValidLocked(index) || cache_.Contains(KeyLocked(index, tier)); });
    lock.unlock();
    return TryGet(index, tier);
}

void PrefetchEngine::ReleaseBurst() {
    std::vector<PrefetchCache::Entry> released;
    {
        std::lock_guard lock(mutex_);
        burst_ = false;
        burstGrace_ = false;
        trimPending_ = false;
        TrimLocked(released);
    }
    released.clear();
    workCv_.notify_all();
    maintenanceCv_.notify_all();
}

void PrefetchEngine::Clear() {
    std::vector<PrefetchCache::Entry> released;
    {
        std::lock_guard lock(mutex_);
        CancelAllLocked();
        requests_.clear();
        cache_.Clear(&released);
        burst_ = false;
        burstGrace_ = false;
        trimPending_ = false;
        suspended_ = true;
    }
    released.clear();
    readyCv_.notify_all();
    maintenanceCv_.notify_all();
}

bool PrefetchEngine::WaitForIdle(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return readyCv_.wait_for(lock, timeout, [&] { return stop_ || (inflight_.empty() && !NextCandidateLocked()); });
}

PrefetchStats PrefetchEngine::Stats() const {
    std::lock_guard lock(mutex_);
    PrefetchStats s;
    s.budgetBytes = BudgetLocked();
    const std::uint64_t used = cache_.BytesUsed();
    s.usedBytes = used;
    s.normalBudgetBytes = ComputeNormalBudget(config_.memory, memory_, used);
    s.burstBudgetBytes = ComputeBurstBudget(config_.memory, memory_, used);
    if (memory_) {
        s.totalPhysicalBytes = memory_->totalPhysical;
        s.availablePhysicalBytes = memory_->availablePhysical;
    }
    s.frameCount = cache_.Count();
    s.inflightCount = inflight_.size();
    s.currentIndex = current_;
    s.direction = direction_;
    s.burst = burst_;
    s.burstGrace = burstGrace_;
    s.suspended = suspended_;
    s.workerThreads = config_.workerThreads;
    s.decodesCompleted = decodesCompleted_;
    s.decodesCancelled = decodesCancelled_;
    return s;
}

// ------------------------------------------------------------------ threads

void PrefetchEngine::WorkerLoop() {
    std::unique_lock lock(mutex_);
    while (true) {
        std::shared_ptr<Job> job;
        while (true) {
            if (stop_) {
                return;
            }
            try {
                job = PickJobLocked();
            } catch (const std::exception&) {
                readyCv_.notify_all();
                workCv_.wait_for(lock, std::chrono::milliseconds(25), [&] { return stop_; });
                continue;
            }
            if (job) {
                break;
            }
            workCv_.wait(lock);
        }
        lock.unlock();

        const auto decodeStart = std::chrono::steady_clock::now();
        DecodeResult result = RunDecode(*job);
        const auto elapsed = std::chrono::steady_clock::now() - decodeStart;

        std::vector<PrefetchCache::Entry> released;
        lock.lock();
        inflight_.erase(std::remove(inflight_.begin(), inflight_.end(), job), inflight_.end());
        const bool cancelled = IsCancelled(job->cancel) || job->generation != generation_ ||
                               result.status == DecodeStatus::Cancelled || stop_;
        if (cancelled) {
            ++decodesCancelled_;
        } else {
            ++decodesCompleted_;
            try {
                auto frame = std::make_shared<CachedFrame>();
                frame->status = result.status;
                frame->boxWidth = job->boxWidth;
                frame->boxHeight = job->boxHeight;
                frame->generation = job->generation;
                if (result.status == DecodeStatus::Ok) {
                    if (result.image.frame.Valid()) {
                        frame->image = std::make_shared<const DecodedImage>(std::move(result.image));
                    } else {
                        frame->status = DecodeStatus::Failed;
                    }
                }
                if (job->key.tier == QualityTier::Preview && frame->Bytes() > 0) {
                    const double bytes = static_cast<double>(frame->Bytes());
                    previewBytesEma_ = previewBytesEma_ <= 0.0 ? bytes : previewBytesEma_ * 0.8 + bytes * 0.2;
                    if (burst_) {
                        const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
                        burstDecodeMs_ = burstDecodeMs_ <= 0.0 ? ms : burstDecodeMs_ * 0.8 + ms * 0.2;
                    }
                }
                cache_.Insert(job->key, std::move(frame), BudgetLocked(), ContextLocked(), &released);
            } catch (const std::bad_alloc&) {
                // Bookkeeping allocation failed: drop the frame, the planner retries later.
            }
        }
        readyCv_.notify_all();
        workCv_.notify_all();
        if (!released.empty()) {
            lock.unlock();
            released.clear();
            lock.lock();
        }
    }
}

void PrefetchEngine::MaintenanceLoop() {
    std::unique_lock lock(mutex_);
    while (!stop_) {
        if (!trimPending_) {
            maintenanceCv_.wait(lock);
            continue;
        }
        if (std::chrono::steady_clock::now() < trimDeadline_) {
            maintenanceCv_.wait_until(lock, trimDeadline_);
            continue;
        }
        trimPending_ = false;
        burstGrace_ = false;
        std::vector<PrefetchCache::Entry> released;
        TrimLocked(released);
        lock.unlock();
        released.clear();
        workCv_.notify_all();
        lock.lock();
    }
}

DecodeResult PrefetchEngine::RunDecode(Job& job) const {
    DecodeRequest request;
    request.format = config_.pixelFormat;
    request.quality = job.key.tier;
    request.maxWidth = job.boxWidth;
    request.maxHeight = job.boxHeight;
    request.applyExifOrientation = true;
    request.fitsLinear = job.key.astroLinear;
    request.cancel = CancellationToken(&job.cancel);
    const ScopedDecodeThreadLimit threadLimit(job.decodeThreads);
    try {
        if (!decode_) {
            DecodeResult r;
            r.status = DecodeStatus::Failed;
            return r;
        }
        return decode_(job.path, request);
    } catch (const std::bad_alloc&) {
        DecodeResult r;
        r.status = DecodeStatus::OutOfMemory;
        return r;
    } catch (...) {
        DecodeResult r;
        r.status = DecodeStatus::Failed;
        return r;
    }
}

// ------------------------------------------------------------------ planning

std::shared_ptr<PrefetchEngine::Job> PrefetchEngine::PickJobLocked() {
    // Drop queued requests that no longer make sense.
    requests_.erase(std::remove_if(requests_.begin(), requests_.end(),
                                   [&](const FrameKey& k) { return !RequestViableLocked(k); }),
                    requests_.end());
    const std::optional<FrameKey> key = NextCandidateLocked();
    if (!key) {
        return nullptr;
    }
    const auto it = std::find(requests_.begin(), requests_.end(), *key);
    auto job = std::make_shared<Job>();
    job->key = *key;
    job->path = paths_[static_cast<std::size_t>(key->index)];
    job->generation = generation_;
    if (key->tier == QualityTier::Full) {
        job->boxWidth = config_.fullMaxEdge;
        job->boxHeight = config_.fullMaxEdge;
    } else {
        job->boxWidth = boxWidth_;
        job->boxHeight = boxHeight_;
    }
    job->estimatedBytes = EstimateBytesLocked(*key);
    if (it == requests_.end() && key->index != current_) {
        // A group of image jobs can already use the machine in parallel.
        // Avoid multiplying that again inside pixel conversion and codecs.
        job->decodeThreads = (burst_ || RapidJpegLocked()) ? 1u : 2u;
    } else if (burst_ || (key->tier == QualityTier::Preview && RapidJpegLocked())) {
        job->decodeThreads = 1u;
    }
    inflight_.push_back(job);
    if (it != requests_.end()) {
        requests_.erase(it);
    }
    return job;
}

std::optional<FrameKey> PrefetchEngine::NextCandidateLocked() {
    if (stop_ || suspended_ || paths_.empty() || current_ < 0) {
        return std::nullopt;
    }
    // 1. Explicit requests, most recent first.
    for (const FrameKey& k : requests_) {
        if (RequestViableLocked(k)) {
            return k;
        }
    }

    // 2. Directional plan.
    const EvictionContext ctx = ContextLocked();
    const std::uint64_t budget = BudgetLocked();
    const std::uint64_t used = cache_.BytesUsed() + InflightBytesLocked();
    double worst = 0.0;
    bool worstKnown = false;

    const bool heavyDng = HeavyDngLocked();
    auto consider = [&](std::int64_t offset) -> std::optional<FrameKey> {
        const std::int64_t index = current_ + offset * direction_;
        if (!IndexValidLocked(index)) {
            return std::nullopt;
        }
        // A missing embedded preview can turn every speculative neighbour into
        // a full sensor read. Keep the next two and one reverse preview warm,
        // without changing the lookahead for JPEGs in the same directory.
        if (heavyDng && offset != 0 && ExtractExtension(paths_[index]) == "dng") {
            const bool tight = memory_ && memory_->availablePhysical < 3 * kGiB;
            if (offset > (tight ? 1 : 2) || offset < (tight ? 0 : -1)) return std::nullopt;
            const auto active = std::count_if(inflight_.begin(), inflight_.end(), [](const auto& j) {
                return j->key.tier == QualityTier::Preview && ExtractExtension(j->path) == "dng";
            });
            if (active >= (tight ? 1 : 2)) return std::nullopt;
        }
        const FrameKey key = KeyLocked(index, QualityTier::Preview);
        if (InflightLocked(key) || !NeedsDecodeLocked(key)) {
            return std::nullopt;
        }
        if (offset != 0 && used + EstimateBytesLocked(key) > budget) {
            // Over budget: only worth it if something less valuable can make room.
            if (!worstKnown) {
                worst = cache_.WorstEvictableCost(ctx);
                worstKnown = true;
            }
            if (!(PrefetchCache::EvictionCost(key, ctx) < worst)) {
                return std::nullopt;
            }
        }
        return key;
    };

    if (auto k = consider(0)) {
        return k;
    }
    const bool rapid = RapidJpegLocked();
    if (!burst_ && !rapid && NeedsDecodeLocked(KeyLocked(current_, QualityTier::Preview))) {
        // Give the currently requested image full disk/CPU bandwidth until its
        // preview finishes instead of racing 11 heavy neighbours against it.
        return std::nullopt;
    }
    if (astroGrid_) {
        if (auto detail = AstroDetailLocked(budget, used)) {
            return detail;
        }
    }
    if (!CanPrefetchLocked()) {
        return std::nullopt;
    }
    if (burst_) {
        for (std::int64_t offset = 1; offset <= config_.burstMaxLookahead; ++offset) {
            const std::int64_t index = current_ + offset * direction_;
            if (!IndexValidLocked(index)) {
                break;
            }
            if (auto k = consider(offset)) {
                return k;
            }
        }
        return std::nullopt;
    }
    if (rapid) {
        // Never switch into playback or borrow its larger cache budget. Keep
        // a short runway only until the next tap, without racing heavy RAWs.
        for (int offset = 1; offset <= std::min(8, config_.normalAhead); ++offset) {
            const auto index = current_ + offset * direction_;
            if (!IndexValidLocked(index) || !IsJpegPath(paths_[static_cast<std::size_t>(index)])) break;
            if (auto k = consider(offset)) return k;
        }
        // Only consecutive JPEG previews get extra slots, never mixed neighbours.
        if (inflight_.size() >= 2 || NeedsDecodeLocked(KeyLocked(current_, QualityTier::Preview))) {
            return std::nullopt;
        }
    }
    // Normal browsing: two ahead, one behind, two ahead, one behind, ...
    std::int64_t ahead = 1;
    std::int64_t behind = 1;
    while (ahead <= config_.normalAhead || behind <= config_.normalBehind) {
        for (int i = 0; i < 2 && ahead <= config_.normalAhead; ++i, ++ahead) {
            if (auto k = consider(ahead)) {
                return k;
            }
        }
        if (behind <= config_.normalBehind) {
            if (auto k = consider(-behind)) {
                return k;
            }
            ++behind;
        }
    }
    return std::nullopt;
}

std::optional<FrameKey> PrefetchEngine::AstroDetailLocked(std::uint64_t budget, std::uint64_t used) const {
    if (used >= budget || inflight_.size() >= static_cast<std::size_t>(std::max(1, config_.workerThreads - 1)) ||
        std::any_of(inflight_.begin(), inflight_.end(), [](const auto& job) {
            return job->key.tier == QualityTier::Full;
        })) {
        return std::nullopt;
    }
    if (burst_) {
        for (int i = 1; i <= kBurstLowFrames; ++i) {
            const auto index = current_ + i * direction_;
            if (IndexValidLocked(index) && NeedsDecodeLocked(KeyLocked(index, QualityTier::Preview))) {
                return std::nullopt;
            }
        }
    }
    for (const int offset : {0, 1, -1}) {
        if (burst_ && offset < 0) {
            continue;
        }
        const auto index = current_ + offset * direction_;
        if (!IsAstroLocked(index)) {
            continue;
        }
        const auto preview = cache_.Find(KeyLocked(index, QualityTier::Preview));
        const auto full = KeyLocked(index, QualityTier::Full);
        if (preview && preview->Ok() && (preview->image->flags & kImageFlagDownscaled) != 0 &&
            std::max(preview->image->sourceWidth, preview->image->sourceHeight) <= config_.fullMaxEdge &&
            RequestViableLocked(full) && EstimateBytesLocked(full) <= budget - used) {
            return full;
        }
    }
    return std::nullopt;
}

bool PrefetchEngine::HeavyDngLocked() const {
    if (!IndexValidLocked(current_) || ExtractExtension(paths_[current_]) != "dng") return false;
    const auto frame = cache_.Find(KeyLocked(current_, QualityTier::Preview));
    return frame && frame->Ok() && frame->image->expensiveDngPreview;
}

bool PrefetchEngine::RapidJpegLocked() const {
    return !burst_ && !astroGrid_ && adjacentTaps_ >= 3 && IndexValidLocked(current_) &&
           std::chrono::steady_clock::now() - lastTap_ < std::chrono::milliseconds(110) &&
           IsJpegPath(paths_[static_cast<std::size_t>(current_)]);
}

bool PrefetchEngine::CanPrefetchLocked() const {
    const int workers = config_.workerThreads;
    const bool rapid = RapidJpegLocked();
    int limit = std::min(rapid ? 6 : 2, std::max(1, workers - 1));
    // Three taps can leave all three prior foreground decodes in flight.
    // Allow the third forward JPEG in that case, without cancelling a useful
    // reverse preview or taking the last worker reserved for explicit requests.
    if (rapid && workers >= 8 && inflight_.size() == 6) {
        const auto behind = std::count_if(inflight_.begin(), inflight_.end(), [this](const auto& job) {
            return job->key.tier == QualityTier::Preview && (job->key.index - current_) * direction_ < 0;
        });
        if (behind >= 3) ++limit;
    }
    if (burst_) {
        int ready = 0;
        const int target = config_.burstMaxLookahead;
        while (ready < target) {
            const auto index = current_ + static_cast<std::int64_t>(ready + 1) * direction_;
            if (!IndexValidLocked(index) || NeedsDecodeLocked(KeyLocked(index, QualityTier::Preview))) {
                break;
            }
            ++ready;
        }
        if (ready == target) {
            return false;
        }
        limit = static_cast<int>(std::clamp(std::ceil(burstDecodeMs_ / kBurstFrameMs),
                                           1.0, static_cast<double>(workers)));
        if (ready < kBurstLowFrames) {
            limit = workers;
        } else if (ready < kBurstComfortableFrames) {
            limit = std::max(limit, (workers + 1) / 2);
        }
    }
    return inflight_.size() < static_cast<std::size_t>(limit);
}

bool PrefetchEngine::RequestViableLocked(const FrameKey& key) const {
    if (!IndexValidLocked(key.index)) {
        return false;
    }
    if (key != KeyLocked(key.index, key.tier)) {
        return false;
    }
    if (key.tier == QualityTier::Full && key.index != current_ &&
        (!astroGrid_ || key.index < current_ - 1 || key.index > current_ + 1 || !IsAstroLocked(key.index))) {
        return false;
    }
    return NeedsDecodeLocked(key) && !InflightLocked(key);
}

bool PrefetchEngine::NeedsDecodeLocked(const FrameKey& key) const {
    const PrefetchCache::Entry entry = cache_.Find(key);
    if (!entry) {
        return true;
    }
    if (key.tier == QualityTier::Preview && entry->Ok() && (entry->image->flags & kImageFlagDownscaled) != 0) {
        // The canvas grew by more than ~10 %: the cached preview is too soft.
        const bool tooNarrow = static_cast<std::uint64_t>(entry->boxWidth) * 10 < static_cast<std::uint64_t>(boxWidth_) * 9;
        const bool tooShort = static_cast<std::uint64_t>(entry->boxHeight) * 10 < static_cast<std::uint64_t>(boxHeight_) * 9;
        return tooNarrow || tooShort;
    }
    return false;
}

bool PrefetchEngine::InflightLocked(const FrameKey& key) const {
    return std::any_of(inflight_.begin(), inflight_.end(), [&](const std::shared_ptr<Job>& j) {
        return j->key == key && j->generation == generation_ && !IsCancelled(j->cancel);
    });
}

bool PrefetchEngine::RelevantLocked(const Job& job) const {
    if (job.generation != generation_ || suspended_ || stop_ || job.key != KeyLocked(job.key.index, job.key.tier)) {
        return false;
    }
    if (job.key.tier == QualityTier::Full) {
        return job.key.index == current_ || (astroGrid_ && IsAstroLocked(job.key.index) &&
            (job.key.index == current_ + direction_ || (!burst_ && job.key.index == current_ - direction_)));
    }
    const std::int64_t ahead = (job.key.index - current_) * direction_;
    if ((ahead < -1 || ahead > 2) && HeavyDngLocked() && ExtractExtension(job.path) == "dng")
        return false;
    if (burst_) {
        return ahead >= 0 && ahead <= config_.burstMaxLookahead;
    }
    if (ahead >= -config_.normalBehind && ahead <= config_.normalAhead) {
        return true;
    }
    return std::find(requests_.begin(), requests_.end(), job.key) != requests_.end();
}

bool PrefetchEngine::IndexValidLocked(std::int64_t index) const noexcept {
    return index >= 0 && static_cast<std::uint64_t>(index) < paths_.size();
}

void PrefetchEngine::CancelIrrelevantLocked() {
    for (const std::shared_ptr<Job>& job : inflight_) {
        if (!RelevantLocked(*job)) {
            SetCancel(job->cancel);
        }
    }
}

void PrefetchEngine::CancelAllLocked() {
    adjacentTaps_ = 0;
    for (const std::shared_ptr<Job>& job : inflight_) {
        SetCancel(job->cancel);
    }
}

void PrefetchEngine::TrimLocked(std::vector<PrefetchCache::Entry>& released) {
    const std::uint64_t normal = ComputeNormalBudget(config_.memory, memory_, cache_.BytesUsed());
    EvictionContext ctx = ContextLocked();
    ctx.burst = true;  // after a burst, whatever is behind goes first
    cache_.EvictToBudget(normal, ctx, &released);
    CancelIrrelevantLocked();
}

void PrefetchEngine::RefreshMemoryLocked() const {
    const auto now = std::chrono::steady_clock::now();
    if (memoryQueried_ && now - memoryStamp_ < config_.memoryRefreshInterval) {
        return;
    }
    memory_ = memoryInfo_ ? memoryInfo_() : std::nullopt;
    memoryStamp_ = now;
    memoryQueried_ = true;
}

std::uint64_t PrefetchEngine::BudgetLocked() const {
    RefreshMemoryLocked();
    const std::uint64_t used = cache_.BytesUsed();
    if (burst_ || burstGrace_) {
        return ComputeBurstBudget(config_.memory, memory_, used);
    }
    return ComputeNormalBudget(config_.memory, memory_, used);
}

std::uint64_t PrefetchEngine::InflightBytesLocked() const {
    std::uint64_t sum = 0;
    for (const std::shared_ptr<Job>& job : inflight_) {
        if (!IsCancelled(job->cancel)) {
            sum += job->estimatedBytes;
        }
    }
    return sum;
}

std::uint64_t PrefetchEngine::EstimateBytesLocked(const FrameKey& key) const {
    if (key.tier == QualityTier::Full) {
        const PrefetchCache::Entry preview = cache_.Find(FrameKey{key.index, QualityTier::Preview, key.astroLinear});
        if (preview && preview->Ok()) {
            return static_cast<std::uint64_t>(preview->image->sourceWidth) * preview->image->sourceHeight * 4u;
        }
        return static_cast<std::uint64_t>(boxWidth_) * boxHeight_ * 16u;
    }
    if (previewBytesEma_ > 0.0) {
        return static_cast<std::uint64_t>(previewBytesEma_);
    }
    return static_cast<std::uint64_t>(boxWidth_) * boxHeight_ * 4u;
}

EvictionContext PrefetchEngine::ContextLocked() const noexcept {
    EvictionContext ctx;
    ctx.current = current_;
    ctx.direction = direction_;
    ctx.burst = burst_ || burstGrace_;
    return ctx;
}

}  // namespace yaiv::core
