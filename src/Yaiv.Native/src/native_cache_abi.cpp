// SPDX-License-Identifier: GPL-3.0-or-later
// C ABI of the Phase 2 prefetch cache (yaiv_cache_*), platform neutral.
// Decoding goes through the same process-wide DecoderRegistry as
// yaiv_decode_file (WIC + RAW on Windows, fake decoders in the unit tests).
#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "abi_types.h"
#include "platform_decoders.h"
#include "yaiv/core/prefetch_engine.h"
#include "yaiv_native.h"

static_assert(sizeof(yaiv_cache_config) == 40, "yaiv_cache_config layout is mirrored in C#");
static_assert(sizeof(yaiv_cache_stats) == 72, "yaiv_cache_stats layout is mirrored in C#");

struct yaiv_cache {
    std::unique_ptr<yaiv::core::PrefetchEngine> engine;
    std::mutex bindMutex;
    std::uint64_t scanId = 0;
};

namespace {

using yaiv::core::BurstPolicy;
using yaiv::core::FrameLookup;
using yaiv::core::LookupState;
using yaiv::core::MemoryPolicy;
using yaiv::core::PrefetchConfig;
using yaiv::core::PrefetchEngine;
using yaiv::core::QualityTier;

constexpr int32_t kDefaultReleaseDelayMs = 500;

bool ValidConfig(const yaiv_cache_config* config) noexcept {
    return config == nullptr || config->struct_size >= sizeof(yaiv_cache_config);
}

bool ToTier(yaiv_quality_tier tier, QualityTier& out) noexcept {
    switch (tier) {
        case YAIV_TIER_PREVIEW: out = QualityTier::Preview; return true;
        case YAIV_TIER_FULL: out = QualityTier::Full; return true;
        default: return false;
    }
}

MemoryPolicy ToPolicy(const yaiv_cache_config& c) noexcept {
    MemoryPolicy policy;
    if (c.normal_budget_bytes != 0) {
        policy.normalBudgetBytes = c.normal_budget_bytes;
    }
    switch (c.burst_policy) {
        case YAIV_BURST_FIXED: policy.burstPolicy = BurstPolicy::Fixed; break;
        case YAIV_BURST_UNLIMITED: policy.burstPolicy = BurstPolicy::Unlimited; break;
        default: policy.burstPolicy = BurstPolicy::Auto; break;
    }
    if (c.burst_fixed_bytes != 0) {
        policy.burstFixedBytes = c.burst_fixed_bytes;
    }
    return policy;
}

std::chrono::milliseconds ToDelay(int32_t ms) noexcept {
    return std::chrono::milliseconds(ms < 0 ? kDefaultReleaseDelayMs : ms);
}

yaiv_status LookupToStatus(FrameLookup&& lookup, yaiv_image** outImage) {
    switch (lookup.state) {
        case LookupState::Ready: {
            *outImage = new yaiv_image{lookup.entry->image};
            return YAIV_OK;
        }
        case LookupState::Failed: {
            const yaiv_status s = yaiv::native::abi::FromDecodeStatus(lookup.status);
            return s == YAIV_OK ? YAIV_E_FAILED : s;
        }
        case LookupState::Pending: return YAIV_E_PENDING;
        case LookupState::Invalid:
        default: return YAIV_E_INVALID_ARG;
    }
}

// Exceptions must never cross the C boundary.
template <typename Fn>
yaiv_status Guard(Fn&& fn) noexcept {
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

// A rescan may replace any file, even keeping its timestamp and length. Drop
// both tiers and failures without opening each path on the UI thread. A sort
// or deletion within the same scan can still remap the existing hot frames.
yaiv_status BindList(yaiv_cache* cache, const yaiv_list* list, bool sync, const yaiv_image* preview,
                     uint32_t width, uint32_t height, int direction = 1, const yaiv_image* adjacent = nullptr) {
    if (!cache || !list) {
        return YAIV_E_INVALID_ARG;
    }
    return Guard([&] {
        std::lock_guard binding(cache->bindMutex);
        std::vector<std::string> paths;
        std::uint64_t scanId;
        std::int64_t current;
        {
            std::lock_guard lock(list->mutex);
            paths = list->list.Paths();
            scanId = list->list.ScanId();
            const std::size_t i = list->list.CurrentIndex();
            current = i == yaiv::core::ImageList::npos ? -1 : static_cast<std::int64_t>(i);
        }
        if (sync && scanId == cache->scanId) {
            cache->engine->RemapList(std::move(paths), current);
            return YAIV_OK;
        }
        auto seed = [&](const yaiv_image* image) {
            if (!image || current < 0) return std::shared_ptr<yaiv::core::CachedFrame>{};
            auto frame = std::make_shared<yaiv::core::CachedFrame>();
            frame->status = yaiv::core::DecodeStatus::Ok;
            frame->image = image->image;
            frame->boxWidth = width;
            frame->boxHeight = height;
            return frame;
        };
        cache->engine->SetList(std::move(paths), current, seed(preview), direction, seed(adjacent));
        cache->scanId = scanId;
        return YAIV_OK;
    });
}

}  // namespace

extern "C" {

void YAIV_CALL yaiv_cache_config_init(yaiv_cache_config* config) {
    if (config == nullptr) {
        return;
    }
    const MemoryPolicy defaults;
    *config = yaiv_cache_config{};
    config->struct_size = sizeof(yaiv_cache_config);
    config->worker_threads = 0;
    config->normal_budget_bytes = defaults.normalBudgetBytes;
    config->burst_policy = YAIV_BURST_AUTO;
    config->burst_release_delay_ms = kDefaultReleaseDelayMs;
    config->burst_fixed_bytes = defaults.burstFixedBytes;
    config->full_max_edge = 16384;
}

yaiv_cache* YAIV_CALL yaiv_cache_create(const yaiv_cache_config* config) {
    if (!ValidConfig(config)) {
        return nullptr;
    }
    try {
        yaiv_cache_config c{};
        yaiv_cache_config_init(&c);
        if (config != nullptr) {
            c = *config;
        }
        PrefetchConfig pc;
        pc.workerThreads = c.worker_threads > 0 ? c.worker_threads : 0;
        pc.memory = ToPolicy(c);
        pc.burstReleaseDelay = ToDelay(c.burst_release_delay_ms);
        if (c.full_max_edge != 0) {
            pc.fullMaxEdge = c.full_max_edge;
        }
        auto decode = [](const std::string& path, const yaiv::core::DecodeRequest& request) {
            auto viewer = request;
            viewer.cameraRendition = true;
            return yaiv::native::abi::DecodeViewerFile(path, viewer);
        };
        auto cache = std::make_unique<yaiv_cache>();
        cache->engine = std::make_unique<PrefetchEngine>(std::move(pc), std::move(decode));
        return cache.release();
    } catch (...) {
        return nullptr;
    }
}

void YAIV_CALL yaiv_cache_destroy(yaiv_cache* cache) {
    delete cache;
}

yaiv_status YAIV_CALL yaiv_cache_configure(yaiv_cache* cache, const yaiv_cache_config* config) {
    if (cache == nullptr || config == nullptr || !ValidConfig(config)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        cache->engine->SetMemoryPolicy(ToPolicy(*config));
        cache->engine->SetBurstReleaseDelay(ToDelay(config->burst_release_delay_ms));
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_cache_set_list(yaiv_cache* cache, const yaiv_list* list) {
    return yaiv_cache_set_list_with_preview(cache, list, nullptr, 0, 0);
}

yaiv_status YAIV_CALL yaiv_cache_set_list_with_preview(yaiv_cache* cache, const yaiv_list* list,
                                                      const yaiv_image* preview, uint32_t width, uint32_t height) {
    return BindList(cache, list, false, preview, width, height);
}

yaiv_status YAIV_CALL yaiv_cache_enter_folder(yaiv_cache* cache, const yaiv_list* list, const yaiv_image* preview,
                                               uint32_t width, uint32_t height, int32_t direction, const yaiv_image* adjacent) {
    if (direction != -1 && direction != 1) return YAIV_E_INVALID_ARG;
    return BindList(cache, list, false, preview, width, height, direction, adjacent);
}

yaiv_status YAIV_CALL yaiv_cache_sync_list(yaiv_cache* cache, const yaiv_list* list) {
    return BindList(cache, list, true, nullptr, 0, 0);
}

yaiv_status YAIV_CALL yaiv_cache_set_viewport(yaiv_cache* cache, uint32_t width, uint32_t height) {
    if (cache == nullptr || width == 0 || height == 0) {
        return YAIV_E_INVALID_ARG;
    }
    return Guard([&] {
        cache->engine->SetViewport(width, height);
        return YAIV_OK;
    });
}

yaiv_status YAIV_CALL yaiv_cache_set_current(yaiv_cache* cache, int32_t index) {
    if (cache == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    return Guard([&] { return cache->engine->SetCurrent(index) ? YAIV_OK : YAIV_E_INVALID_ARG; });
}

yaiv_status YAIV_CALL yaiv_cache_set_burst(yaiv_cache* cache, int32_t enabled, int32_t direction) {
    if (cache == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    return Guard([&] {
        cache->engine->SetBurst(enabled != 0, direction < 0 ? -1 : (direction > 0 ? 1 : 0));
        return YAIV_OK;
    });
}

yaiv_status YAIV_CALL yaiv_cache_set_astro_grid(yaiv_cache* cache, int32_t enabled, int32_t linear) {
    if (!cache) {
        return YAIV_E_INVALID_ARG;
    }
    return Guard([&] {
        cache->engine->SetAstroGrid(enabled != 0, linear != 0);
        return YAIV_OK;
    });
}

yaiv_status YAIV_CALL yaiv_cache_request(yaiv_cache* cache, int32_t index, yaiv_quality_tier tier) {
    QualityTier t{};
    if (cache == nullptr || index < 0 || !ToTier(tier, t)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        return cache->engine->Request(index, t) ? YAIV_OK : YAIV_E_INVALID_ARG;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_cache_seed_full(yaiv_cache* cache, int32_t index, const yaiv_image* image) {
    if (!cache || index < 0 || !image || !image->image) return YAIV_E_INVALID_ARG;
    return Guard([&] {
        auto frame = std::make_shared<yaiv::core::CachedFrame>();
        frame->status = yaiv::core::DecodeStatus::Ok;
        frame->image = image->image;
        return cache->engine->SeedFull(index, std::move(frame)) ? YAIV_OK : YAIV_E_FAILED;
    });
}

yaiv_status YAIV_CALL yaiv_cache_try_get(yaiv_cache* cache, int32_t index, yaiv_quality_tier tier,
                                         yaiv_image** outImage) {
    if (outImage == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outImage = nullptr;
    QualityTier t{};
    if (cache == nullptr || index < 0 || !ToTier(tier, t)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        return LookupToStatus(cache->engine->TryGet(index, t), outImage);
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_cache_wait(yaiv_cache* cache, int32_t index, yaiv_quality_tier tier, uint32_t timeoutMs,
                                      yaiv_image** outImage) {
    if (outImage == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outImage = nullptr;
    QualityTier t{};
    if (cache == nullptr || index < 0 || !ToTier(tier, t)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        return LookupToStatus(cache->engine->Wait(index, t, std::chrono::milliseconds(timeoutMs)), outImage);
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_cache_release_burst(yaiv_cache* cache) {
    if (cache == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    return Guard([&] {
        cache->engine->ReleaseBurst();
        return YAIV_OK;
    });
}

yaiv_status YAIV_CALL yaiv_cache_clear(yaiv_cache* cache) {
    if (cache == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    return Guard([&] {
        cache->engine->Clear();
        return YAIV_OK;
    });
}

yaiv_status YAIV_CALL yaiv_cache_get_stats(const yaiv_cache* cache, yaiv_cache_stats* outStats) {
    if (cache == nullptr || outStats == nullptr || outStats->struct_size < sizeof(yaiv_cache_stats)) {
        return YAIV_E_INVALID_ARG;
    }
    yaiv::core::PrefetchStats s;
    const yaiv_status st = Guard([&] {
        s = cache->engine->Stats();
        return YAIV_OK;
    });
    if (st != YAIV_OK) {
        return st;
    }
    yaiv_cache_stats out{};
    out.struct_size = sizeof(yaiv_cache_stats);
    out.in_burst = s.burst ? 1 : 0;
    out.used_bytes = s.usedBytes;
    out.budget_bytes = s.budgetBytes;
    out.normal_budget_bytes = s.normalBudgetBytes;
    out.burst_budget_bytes = s.burstBudgetBytes;
    out.total_physical_bytes = s.totalPhysicalBytes;
    out.available_physical_bytes = s.availablePhysicalBytes;
    out.frame_count = static_cast<uint32_t>(std::min<std::size_t>(s.frameCount, std::numeric_limits<uint32_t>::max()));
    out.inflight_count = static_cast<uint32_t>(std::min<std::size_t>(s.inflightCount, std::numeric_limits<uint32_t>::max()));
    out.current_index = s.currentIndex < 0 || s.currentIndex > std::numeric_limits<int32_t>::max()
                            ? -1
                            : static_cast<int32_t>(s.currentIndex);
    out.worker_threads = s.workerThreads;
    *outStats = out;
    return YAIV_OK;
}

}  // extern "C"
