// SPDX-License-Identifier: GPL-3.0-or-later
// Thread-safe cache of decoded frames keyed by (image index, quality tier),
// with distance-based eviction around the image being displayed.
//
// Entries are shared (std::shared_ptr): a frame handed out to the UI stays
// valid after eviction, and its OS pages are released as soon as the last
// reference goes away. Evicted entries are destroyed outside the cache lock.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "yaiv/core/image_decoder.h"

namespace yaiv::core {

struct FrameKey {
    std::int64_t index = -1;
    QualityTier tier = QualityTier::Preview;
    bool astroLinear = false;

    friend bool operator==(const FrameKey& a, const FrameKey& b) noexcept {
        return a.index == b.index && a.tier == b.tier && a.astroLinear == b.astroLinear;
    }
};

struct FrameKeyHash {
    std::size_t operator()(const FrameKey& k) const noexcept {
        return std::hash<std::int64_t>{}(k.index * 4 + static_cast<std::int64_t>(k.tier) * 2 + k.astroLinear);
    }
};

// One cached decode result (success or failure — failures are cached too so a
// corrupt file is not decoded again and again while the user holds a key).
struct CachedFrame {
    DecodeStatus status = DecodeStatus::Failed;
    std::shared_ptr<const DecodedImage> image;  // shared with the first-paint loader and UI
    std::uint32_t boxWidth = 0;      // request box the frame was decoded for (0 = unlimited)
    std::uint32_t boxHeight = 0;
    std::uint64_t generation = 0;    // list generation it belongs to

    bool Ok() const noexcept { return status == DecodeStatus::Ok && image && image->frame.Valid(); }
    // Bytes of OS memory held by this entry (whole pages).
    std::uint64_t Bytes() const noexcept {
        return Ok() ? image->frame.CommittedBytes() + image->rawCopy.CommittedBytes() + image->sdrBaseBytes : 0;
    }
};

// Where the user is and where they are heading — drives eviction order.
struct EvictionContext {
    std::int64_t current = -1;
    int direction = +1;   // +1 forward, -1 backward
    bool burst = false;   // burst playback: everything behind goes first
};

class PrefetchCache {
public:
    using Entry = std::shared_ptr<const CachedFrame>;

    // Eviction cost (higher = evicted first). Rules, in order:
    //   * the frames of the current index are never evicted (cost < 0);
    //   * Full-tier frames of other indices go first (they are 5-30x larger);
    //   * burst: every frame behind the current position goes before any frame
    //     ahead, farthest behind first; then the farthest ahead;
    //   * normal browsing: farthest first, with distances behind weighted x2 so
    //     the opposite direction is dropped first while a short history stays.
    static double EvictionCost(const FrameKey& key, const EvictionContext& ctx) noexcept;

    Entry Find(const FrameKey& key) const;
    bool Contains(const FrameKey& key) const;

    // Inserts (or replaces) an entry, then evicts in cost order until the
    // total is within `budget`. Returns false when the new entry itself had to
    // be evicted (it was the least valuable). Displaced entries are appended to
    // `released` when given (so the caller can drop them outside its own
    // locks), otherwise they are destroyed after the cache lock is released.
    bool Insert(const FrameKey& key, Entry entry, std::uint64_t budget, const EvictionContext& ctx,
                std::vector<Entry>* released = nullptr);

    // Evicts in cost order until within budget. Returns the number evicted.
    std::size_t EvictToBudget(std::uint64_t budget, const EvictionContext& ctx, std::vector<Entry>* released = nullptr);

    // Highest cost among evictable entries holding memory; -1 when none.
    double WorstEvictableCost(const EvictionContext& ctx) const;

    // Removes everything. Returns the number of entries removed.
    std::size_t Clear(std::vector<Entry>* released = nullptr);

    // Phase 4: re-keys every entry through `newIndexOf(oldIndex)` (same tier).
    // Entries mapped to a negative index are removed (appended to `released`).
    // Returns the number of entries kept.
    std::size_t Remap(const std::function<std::int64_t(std::int64_t)>& newIndexOf,
                      std::vector<Entry>* released = nullptr);

    std::uint64_t BytesUsed() const;
    std::size_t Count() const;
    std::vector<FrameKey> Keys() const;

private:
    std::size_t EvictLocked(std::uint64_t budget, const EvictionContext& ctx, std::vector<Entry>& out);

    mutable std::mutex mutex_;
    std::unordered_map<FrameKey, Entry, FrameKeyHash> entries_;
    std::uint64_t bytes_ = 0;
};

}  // namespace yaiv::core
