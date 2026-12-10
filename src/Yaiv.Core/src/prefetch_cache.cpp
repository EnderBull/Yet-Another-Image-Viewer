// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/prefetch_cache.h"

#include <algorithm>
#include <utility>

namespace yaiv::core {

namespace {

constexpr double kFullTierPenalty = 1.0e6;
constexpr double kBurstBehindPenalty = 1.0e9;
constexpr double kNormalBehindWeight = 2.0;

}  // namespace

double PrefetchCache::EvictionCost(const FrameKey& key, const EvictionContext& ctx) noexcept {
    if (key.index == ctx.current) {
        return -1.0;  // displayed image: never evicted
    }
    const int dir = ctx.direction < 0 ? -1 : 1;
    const double ahead = static_cast<double>(key.index - ctx.current) * dir;  // > 0 ahead, < 0 behind
    double cost = 0.0;
    if (ahead > 0) {
        cost = ahead;
    } else if (ctx.burst) {
        cost = kBurstBehindPenalty - ahead;  // -ahead = distance behind
    } else {
        cost = -ahead * kNormalBehindWeight + 0.5;
    }
    if (key.tier == QualityTier::Full) {
        cost += kFullTierPenalty;
    }
    return cost;
}

PrefetchCache::Entry PrefetchCache::Find(const FrameKey& key) const {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : it->second;
}

bool PrefetchCache::Contains(const FrameKey& key) const {
    std::lock_guard lock(mutex_);
    return entries_.find(key) != entries_.end();
}

bool PrefetchCache::Insert(const FrameKey& key, Entry entry, std::uint64_t budget, const EvictionContext& ctx,
                           std::vector<Entry>* released) {
    if (!entry) {
        return false;
    }
    std::vector<Entry> local;
    std::vector<Entry>& out = released != nullptr ? *released : local;
    bool kept = false;
    {
        std::lock_guard lock(mutex_);
        const std::uint64_t added = entry->Bytes();
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            bytes_ -= it->second->Bytes();
            out.push_back(std::move(it->second));
            it->second = std::move(entry);
        } else {
            it = entries_.emplace(key, std::move(entry)).first;
        }
        bytes_ += added;
        EvictLocked(budget, ctx, out);
        kept = entries_.find(key) != entries_.end();
    }
    return kept;  // `local` (if used) is destroyed here, outside the lock
}

std::size_t PrefetchCache::EvictToBudget(std::uint64_t budget, const EvictionContext& ctx, std::vector<Entry>* released) {
    std::vector<Entry> local;
    std::size_t evicted = 0;
    {
        std::lock_guard lock(mutex_);
        evicted = EvictLocked(budget, ctx, released != nullptr ? *released : local);
    }
    return evicted;
}

std::size_t PrefetchCache::EvictLocked(std::uint64_t budget, const EvictionContext& ctx, std::vector<Entry>& out) {
    if (bytes_ <= budget) {
        return 0;
    }
    struct Candidate {
        double cost;
        FrameKey key;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(entries_.size());
    for (const auto& [key, entry] : entries_) {
        const double cost = EvictionCost(key, ctx);
        if (cost >= 0.0 && entry->Bytes() > 0) {
            candidates.push_back({cost, key});
        }
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.cost > b.cost; });
    std::size_t evicted = 0;
    for (const Candidate& c : candidates) {
        if (bytes_ <= budget) {
            break;
        }
        auto it = entries_.find(c.key);
        bytes_ -= it->second->Bytes();
        out.push_back(std::move(it->second));
        entries_.erase(it);
        ++evicted;
    }
    return evicted;
}

double PrefetchCache::WorstEvictableCost(const EvictionContext& ctx) const {
    std::lock_guard lock(mutex_);
    double worst = -1.0;
    for (const auto& [key, entry] : entries_) {
        if (entry->Bytes() > 0) {
            worst = std::max(worst, EvictionCost(key, ctx));
        }
    }
    return worst;
}

std::size_t PrefetchCache::Clear(std::vector<Entry>* released) {
    std::vector<Entry> local;
    std::vector<Entry>& out = released != nullptr ? *released : local;
    std::size_t n = 0;
    {
        std::lock_guard lock(mutex_);
        n = entries_.size();
        out.reserve(out.size() + n);
        for (auto& [key, entry] : entries_) {
            out.push_back(std::move(entry));
        }
        entries_.clear();
        bytes_ = 0;
    }
    return n;
}

std::size_t PrefetchCache::Remap(const std::function<std::int64_t(std::int64_t)>& newIndexOf,
                                std::vector<Entry>* released) {
    std::vector<Entry> local;
    std::vector<Entry>& out = released != nullptr ? *released : local;
    std::size_t kept = 0;
    {
        std::lock_guard lock(mutex_);
        std::unordered_map<FrameKey, Entry, FrameKeyHash> remapped;
        remapped.reserve(entries_.size());
        std::uint64_t bytes = 0;
        for (auto& [key, entry] : entries_) {
            const std::int64_t index = newIndexOf(key.index);
            if (index < 0) {
                out.push_back(std::move(entry));
                continue;
            }
            const FrameKey newKey{index, key.tier, key.astroLinear};
            const auto [it, inserted] = remapped.emplace(newKey, std::move(entry));
            if (!inserted) {
                out.push_back(std::move(it->second));  // two old keys onto one: keep neither ambiguity
                it->second = nullptr;
            }
        }
        for (auto it = remapped.begin(); it != remapped.end();) {
            if (!it->second) {
                it = remapped.erase(it);
            } else {
                bytes += it->second->Bytes();
                ++it;
            }
        }
        entries_ = std::move(remapped);
        bytes_ = bytes;
        kept = entries_.size();
    }
    return kept;
}

std::uint64_t PrefetchCache::BytesUsed() const {
    std::lock_guard lock(mutex_);
    return bytes_;
}

std::size_t PrefetchCache::Count() const {
    std::lock_guard lock(mutex_);
    return entries_.size();
}

std::vector<FrameKey> PrefetchCache::Keys() const {
    std::lock_guard lock(mutex_);
    std::vector<FrameKey> keys;
    keys.reserve(entries_.size());
    for (const auto& [key, entry] : entries_) {
        keys.push_back(key);
    }
    return keys;
}

}  // namespace yaiv::core
