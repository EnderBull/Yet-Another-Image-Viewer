// SPDX-License-Identifier: GPL-3.0-or-later
// PrefetchCache eviction rules and the multi-threaded PrefetchEngine:
// directional window, burst read-ahead in order, burst memory release,
// cancellation on direction reversal, failure caching, Full tier, Clear,
// and a concurrency stress test (run under ASan/UBSan in Debug).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/page_aligned_buffer.h"
#include "yaiv/core/prefetch_cache.h"
#include "yaiv/core/prefetch_engine.h"

using namespace yaiv::core;
using namespace std::chrono_literals;

namespace {

std::uint64_t Page() {
    return PageAlignedBuffer::PageSize();
}

// 32x32 BGRA preview (4 KiB) / 64x64 full frame; with 4 KiB pages one preview = one page.
constexpr std::uint32_t kPreviewEdge = 32;
constexpr std::uint32_t kFullEdge = 64;

std::uint64_t PreviewBytes() {
    const std::uint64_t raw = kPreviewEdge * kPreviewEdge * 4ull;
    return (raw + Page() - 1) / Page() * Page();
}

std::vector<std::string> MakePaths(int n) {
    std::vector<std::string> paths;
    paths.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "frame_%05d.raw", i);
        paths.emplace_back(name);
    }
    return paths;
}

int IndexOf(const std::string& path) {
    return std::atoi(path.c_str() + 6);
}

class FakeDecoder {
public:
    bool heavyDng = false;
    std::atomic<int> calls{0};
    std::atomic<int> cancelled{0};
    std::atomic<int> concurrent{0};
    std::atomic<int> maxConcurrent{0};
    std::atomic<bool> block{false};     // hold every decode until cancelled / released
    std::atomic<int> delayMicros{0};
    std::set<int> corrupt;              // set before use

    int CallsFor(int index) {
        std::lock_guard lock(mutex_);
        return perIndex_[index];
    }

    DecodeResult operator()(const std::string& path, const DecodeRequest& request) {
        const int index = IndexOf(path);
        {
            std::lock_guard lock(mutex_);
            ++perIndex_[index];
        }
        ++calls;
        const int now = ++concurrent;
        int seen = maxConcurrent.load();
        while (now > seen && !maxConcurrent.compare_exchange_weak(seen, now)) {
        }
        DecodeResult r;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (block.load() && !request.cancel.IsCancelled() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(200us);
        }
        if (const int d = delayMicros.load(); d > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(d));
        }
        --concurrent;
        if (request.cancel.IsCancelled()) {
            ++cancelled;
            r.status = DecodeStatus::Cancelled;
            return r;
        }
        if (corrupt.count(index) != 0) {
            r.status = DecodeStatus::Corrupt;
            return r;
        }
        const bool full = request.quality == QualityTier::Full;
        const std::uint32_t edge = full ? kFullEdge : kPreviewEdge;
        r.image.frame = FrameBuffer::Allocate(edge, edge, request.format);
        if (!r.image.frame.Valid()) {
            r.status = DecodeStatus::OutOfMemory;
            return r;
        }
        r.image.frame.Data()[0] = static_cast<std::byte>(index & 0xFF);
        r.image.sourceWidth = kFullEdge;
        r.image.sourceHeight = kFullEdge;
        r.image.flags = full ? kImageFlagNone : kImageFlagDownscaled;
        r.image.formatName = "FAKE";
        r.image.expensiveDngPreview = heavyDng && !full && path.ends_with(".dng");
        r.status = DecodeStatus::Ok;
        return r;
    }

private:
    std::mutex mutex_;
    std::map<int, int> perIndex_;
};

struct Harness {
    FakeDecoder decoder;
    std::unique_ptr<PrefetchEngine> engine;

    Harness(std::uint64_t normalPages, std::uint64_t systemPages, int workers = 4, int normalAhead = 8,
            int normalBehind = 3) {
        PrefetchConfig config;
        config.workerThreads = workers;
        config.memory.normalBudgetBytes = normalPages * PreviewBytes();
        config.normalAhead = normalAhead;
        config.normalBehind = normalBehind;
        config.burstReleaseDelay = 40ms;
        config.fullMaxEdge = 4096;
        const SystemMemoryInfo info{systemPages * PreviewBytes(), systemPages * PreviewBytes()};
        engine = std::make_unique<PrefetchEngine>(
            config, [this](const std::string& p, const DecodeRequest& r) { return decoder(p, r); },
            [info] { return std::optional<SystemMemoryInfo>(info); });
        // Box = fake preview size, so the engine's first size estimate is exact.
        engine->SetViewport(kPreviewEdge, kPreviewEdge);
    }

    std::set<std::int64_t> CachedPreviews() const {
        std::set<std::int64_t> out;
        const auto n = static_cast<std::int64_t>(engine->ListSize());
        for (std::int64_t i = 0; i < n; ++i) {
            if (engine->TryGet(i, QualityTier::Preview).state == LookupState::Ready) {
                out.insert(i);
            }
        }
        return out;
    }
};

template <typename Pred>
bool Eventually(Pred pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

std::shared_ptr<const CachedFrame> MakeEntry(std::uint32_t edge) {
    auto f = std::make_shared<CachedFrame>();
    f->status = DecodeStatus::Ok;
    auto image = std::make_shared<DecodedImage>();
    image->frame = FrameBuffer::Allocate(edge, edge, PixelFormat::Bgra8Premultiplied);
    f->image = std::move(image);
    return f;
}

}  // namespace

// ------------------------------------------------------------ PrefetchCache --

TEST_CASE("prefetch cache: eviction cost order (current protected, burst evicts behind first)") {
    EvictionContext burst{100, +1, true};
    CHECK(PrefetchCache::EvictionCost({100, QualityTier::Preview}, burst) < 0);
    CHECK(PrefetchCache::EvictionCost({100, QualityTier::Full}, burst) < 0);
    // Behind (any distance) > ahead (any distance) in burst mode.
    CHECK(PrefetchCache::EvictionCost({99, QualityTier::Preview}, burst) >
          PrefetchCache::EvictionCost({600, QualityTier::Preview}, burst));
    CHECK(PrefetchCache::EvictionCost({10, QualityTier::Preview}, burst) >
          PrefetchCache::EvictionCost({99, QualityTier::Preview}, burst));
    CHECK(PrefetchCache::EvictionCost({110, QualityTier::Preview}, burst) >
          PrefetchCache::EvictionCost({101, QualityTier::Preview}, burst));
    // Direction -1 mirrors it.
    EvictionContext back{100, -1, true};
    CHECK(PrefetchCache::EvictionCost({101, QualityTier::Preview}, back) >
          PrefetchCache::EvictionCost({40, QualityTier::Preview}, back));
    // Normal: behind weighted x2, non-current Full first.
    EvictionContext normal{100, +1, false};
    CHECK(PrefetchCache::EvictionCost({97, QualityTier::Preview}, normal) >
          PrefetchCache::EvictionCost({105, QualityTier::Preview}, normal));
    CHECK(PrefetchCache::EvictionCost({99, QualityTier::Preview}, normal) <
          PrefetchCache::EvictionCost({103, QualityTier::Preview}, normal));
    CHECK(PrefetchCache::EvictionCost({101, QualityTier::Full}, normal) >
          PrefetchCache::EvictionCost({50, QualityTier::Preview}, normal));
}

TEST_CASE("prefetch cache: insert evicts to budget, rejects the least valuable, never the current") {
    PrefetchCache cache;
    const std::uint64_t one = MakeEntry(kPreviewEdge)->Bytes();
    const std::uint64_t budget = 4 * one;
    EvictionContext ctx{10, +1, true};
    for (std::int64_t i = 10; i < 14; ++i) {
        CHECK(cache.Insert({i, QualityTier::Preview}, MakeEntry(kPreviewEdge), budget, ctx));
    }
    CHECK_EQ(cache.BytesUsed(), budget);
    CHECK_EQ(cache.Count(), 4u);
    // A farther frame is the worst one: rejected, nothing else lost.
    CHECK(!cache.Insert({20, QualityTier::Preview}, MakeEntry(kPreviewEdge), budget, ctx));
    CHECK(!cache.Contains({20, QualityTier::Preview}));
    CHECK_EQ(cache.Count(), 4u);
    // Move forward: index 10 is now behind and goes first.
    ctx.current = 11;
    CHECK(cache.Insert({14, QualityTier::Preview}, MakeEntry(kPreviewEdge), budget, ctx));
    CHECK(!cache.Contains({10, QualityTier::Preview}));
    CHECK(cache.Contains({14, QualityTier::Preview}));
    // Current survives even when it alone exceeds the budget.
    CHECK(cache.Insert({11, QualityTier::Full}, MakeEntry(kFullEdge), one, ctx));
    CHECK(cache.Contains({11, QualityTier::Full}));
    CHECK(cache.Contains({11, QualityTier::Preview}));
    CHECK_EQ(cache.Count(), 2u);
    CHECK(cache.WorstEvictableCost(ctx) < 0);
    // Failure entries hold no memory and are not evicted for space.
    auto failed = std::make_shared<CachedFrame>();
    failed->status = DecodeStatus::Corrupt;
    CHECK(cache.Insert({30, QualityTier::Preview}, failed, 0, ctx));
    CHECK_EQ(cache.Find({30, QualityTier::Preview})->Bytes(), 0u);
    // Replacing an entry keeps the accounting right.
    const std::uint64_t before = cache.BytesUsed();
    CHECK(cache.Insert({11, QualityTier::Preview}, MakeEntry(kPreviewEdge), UINT64_MAX, ctx));
    CHECK_EQ(cache.BytesUsed(), before);
    std::vector<PrefetchCache::Entry> released;
    CHECK_EQ(cache.Clear(&released), 3u);
    CHECK_EQ(released.size(), 3u);
    CHECK_EQ(cache.BytesUsed(), 0u);
}

TEST_CASE("prefetch cache: concurrent insert / find / evict is safe and accounting stays exact") {
    PrefetchCache cache;
    const std::uint64_t one = MakeEntry(kPreviewEdge)->Bytes();
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng(static_cast<unsigned>(t) * 7919u + 1u);
            for (int i = 0; i < 1500; ++i) {
                const std::int64_t idx = static_cast<std::int64_t>(rng() % 64);
                EvictionContext ctx{static_cast<std::int64_t>(rng() % 64), (rng() & 1) ? 1 : -1, (rng() & 2) != 0};
                switch (rng() % 4) {
                    case 0:
                    case 1: cache.Insert({idx, QualityTier::Preview}, MakeEntry(kPreviewEdge), 16 * one, ctx); break;
                    case 2: (void)cache.Find({idx, QualityTier::Preview}); break;
                    default: cache.EvictToBudget(8 * one, ctx); break;
                }
            }
        });
    }
    for (std::thread& th : threads) {
        th.join();
    }
    std::uint64_t sum = 0;
    for (const FrameKey& k : cache.Keys()) {
        sum += cache.Find(k)->Bytes();
    }
    CHECK_EQ(sum, cache.BytesUsed());
    CHECK(cache.BytesUsed() <= 16 * one + one);  // last insert may keep a protected current frame
}

// ----------------------------------------------------------- PrefetchEngine --

TEST_CASE("prefetch engine: default worker count is clamp(cores - 2, 2, 12)") {
    CHECK_EQ(PrefetchEngine::DefaultWorkerCount(0), 2);
    CHECK_EQ(PrefetchEngine::DefaultWorkerCount(1), 2);
    CHECK_EQ(PrefetchEngine::DefaultWorkerCount(4), 2);
    CHECK_EQ(PrefetchEngine::DefaultWorkerCount(8), 6);
    CHECK_EQ(PrefetchEngine::DefaultWorkerCount(14), 12);
    CHECK_EQ(PrefetchEngine::DefaultWorkerCount(128), 12);
}

TEST_CASE("prefetch engine: sensor previews respect memory, direction and mixed neighbours") {
    auto paths = MakePaths(40);
    for (auto& p : paths) p.replace(p.size() - 3, 3, "dng");
    paths[15] = "frame_00015.jpg";
    Harness h(64, 4000000);
    h.decoder.heavyDng = true;
    h.engine->SetList(paths, 10);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    const std::set<std::int64_t> expected{9, 10, 11, 12, 15};
    CHECK(h.CachedPreviews() == expected);
    REQUIRE(h.engine->SetCurrent(9));
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK(h.CachedPreviews().count(7) == 1);
    CHECK(h.CachedPreviews().count(6) == 0);
    Harness tight(64, 100000);
    tight.decoder.heavyDng = true;
    tight.engine->SetList(paths, 10);
    REQUIRE(tight.engine->WaitForIdle(5000ms));
    const std::set<std::int64_t> limited{10, 11, 15};
    CHECK(tight.CachedPreviews() == limited);
    Harness fast(64, 100000);
    fast.engine->SetList(paths, 10);
    REQUIRE(fast.engine->WaitForIdle(5000ms));
    CHECK_EQ(fast.CachedPreviews().size(), 12u);
}

TEST_CASE("prefetch engine: normal window around the current image, biased to the travel direction") {
    Harness h(64, 100000);
    h.engine->SetList(MakePaths(100), 50);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    std::set<std::int64_t> expected;
    for (std::int64_t i = 47; i <= 58; ++i) {
        expected.insert(i);
    }
    CHECK(h.CachedPreviews() == expected);  // 50, +1..+8, -1..-3
    CHECK(h.engine->TryGet(50, QualityTier::Full).state == LookupState::Pending);  // Full only on demand
    CHECK(h.engine->TryGet(1000, QualityTier::Preview).state == LookupState::Invalid);

    // Moving backwards flips the bias: 8 frames ahead in the new direction.
    REQUIRE(h.engine->SetCurrent(49));
    REQUIRE(h.engine->WaitForIdle(5000ms));
    const auto cached = h.CachedPreviews();
    CHECK(cached.count(41) == 1);
    CHECK(cached.count(40) == 0);
    CHECK_EQ(h.engine->Stats().direction, -1);
    CHECK_EQ(h.engine->Stats().workerThreads, 4);
    CHECK(!h.engine->SetCurrent(100));
    CHECK(!h.engine->SetCurrent(-1));
}

TEST_CASE("folder transition: seed both directions and discard the previous scan") {
    Harness h(8, 400, 2);
    for (int direction : {1, -1}) {
        const auto first = MakeEntry(kPreviewEdge);
        const auto next = MakeEntry(kPreviewEdge);
        const int edge = direction > 0 ? 0 : 15;
        h.engine->SetList(MakePaths(16), edge, first, direction, next);
        CHECK_EQ(h.engine->Stats().direction, direction);
        CHECK(h.engine->TryGet(edge, QualityTier::Preview).entry == first);
        CHECK(h.engine->TryGet(edge + direction, QualityTier::Preview).entry == next);
        REQUIRE(h.engine->WaitForIdle(5000ms));
        CHECK(h.engine->Stats().usedBytes <= h.engine->Stats().normalBudgetBytes);
    }
}

TEST_CASE("prefetch engine: standalone full frame uses only spare current-slot capacity") {
    Harness h(30, 400, 4);
    const auto preview = MakeEntry(kPreviewEdge);
    const auto full = MakeEntry(kPreviewEdge * 2);
    h.engine->SetList(MakePaths(2), 0, preview);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK(!h.engine->SeedFull(1, full));
    CHECK(!h.engine->SeedFull(0, {}));
    REQUIRE(h.engine->SeedFull(0, full));
    CHECK(!h.engine->SeedFull(0, preview));
    CHECK(h.engine->TryGet(0, QualityTier::Preview).entry == preview);
    CHECK(h.engine->TryGet(0, QualityTier::Full).entry == full);
    CHECK(h.engine->TryGet(1, QualityTier::Preview).state == LookupState::Ready);
}

TEST_CASE("prefetch engine: reuse the first preview and reserve capacity for a foreground request") {
    Harness h(30, 400, 4);
    const auto first = MakeEntry(kPreviewEdge);
    h.decoder.block = true;
    h.engine->SetList(MakePaths(100), 20, first);
    CHECK(h.engine->TryGet(20, QualityTier::Preview).entry == first);
    REQUIRE(Eventually([&] { return h.engine->Stats().inflightCount == 2; }));
    REQUIRE(h.engine->Request(20, QualityTier::Full));
    REQUIRE(Eventually([&] { return h.engine->Stats().inflightCount == 3; }));
    h.decoder.block = false;
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK_EQ(h.decoder.CallsFor(20), 1);  // only the explicit full-size decode
    CHECK(h.engine->TryGet(20, QualityTier::Preview).entry == first);
    CHECK(h.engine->TryGet(20, QualityTier::Full).state == LookupState::Ready);
}

TEST_CASE("prefetch engine: rapid JPEG taps overlap adjacent previews without crossing into RAW") {
    Harness h(32, 1000, 8);
    auto paths = MakePaths(16);
    for (int i = 0; i <= 6; ++i) paths[i].replace(paths[i].size() - 3, 3, "JpG");
    h.decoder.block = true;
    h.engine->SetList(paths, 0);
    // Make the slow-decoder case deterministic. Each prior foreground
    // decode is still busy when the third tap starts the JPEG pipeline.
    REQUIRE(Eventually([&] { return h.decoder.CallsFor(0) > 0; }));
    for (int i = 1; i <= 3; ++i) {
        REQUIRE(h.engine->SetCurrent(i));
        REQUIRE(Eventually([&] { return h.decoder.CallsFor(i) > 0; }));
    }
    const bool overlapped = Eventually([&] { return h.decoder.CallsFor(6) > 0; });
    CHECK(h.decoder.CallsFor(7) == 0);
    CHECK(h.engine->Stats().inflightCount < 8);  // foreground capacity stays reserved
    h.decoder.block = false;
    CHECK(overlapped);
    REQUIRE(h.engine->SetCurrent(2));
    CHECK(Eventually([&] { return h.engine->TryGet(2, QualityTier::Preview).state == LookupState::Ready; }));
}

TEST_CASE("prefetch engine: burst reads ahead in order inside the burst budget, playback never skips") {
    // normal = 8 frames, system = 400 frames -> Auto burst = 200 frames.
    Harness h(8, 400, 6);
    h.decoder.delayMicros = 300;  // long enough for the workers to overlap
    h.engine->SetList(MakePaths(2000), 0);
    h.engine->SetBurst(true, +1);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    PrefetchStats s = h.engine->Stats();
    CHECK(s.burst);
    CHECK_EQ(s.burstBudgetBytes, 200 * PreviewBytes());
    CHECK(s.usedBytes <= s.burstBudgetBytes);
    const auto cached = h.CachedPreviews();
    CHECK(cached.size() == 25);  // current + 800 ms of ready frames at 30 fps
    // Contiguous run starting at the current frame, nothing behind.
    std::int64_t expect = 0;
    for (std::int64_t i : cached) {
        CHECK_EQ(i, expect);
        ++expect;
    }
    CHECK(h.decoder.maxConcurrent.load() >= 2);

    // Frame stepper: 1 -> 2 -> 3 ... every frame shows up, in order.
    bool allReady = true;
    for (std::int64_t i = 1; i <= 600; ++i) {
        const FrameLookup f = h.engine->Wait(i, QualityTier::Preview, 3000ms);
        allReady = allReady && f.state == LookupState::Ready && f.entry &&
                   f.entry->image->frame.Data()[0] == static_cast<std::byte>(i & 0xFF);
        h.engine->SetCurrent(i);
    }
    CHECK(allReady);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    s = h.engine->Stats();
    CHECK(s.usedBytes <= s.burstBudgetBytes);
    CHECK(h.engine->TryGet(300, QualityTier::Preview).state == LookupState::Pending);  // long gone (behind)
    CHECK(h.engine->TryGet(624, QualityTier::Preview).state == LookupState::Ready);    // read ahead
    CHECK(h.engine->TryGet(625, QualityTier::Preview).state == LookupState::Pending);  // enough buffered
}

TEST_CASE("prefetch engine: leaving burst returns memory after the grace period (re-press keeps it)") {
    Harness h(8, 400, 6);
    h.engine->SetList(MakePaths(1000), 0);
    const std::uint64_t liveBefore = PageAlignedBuffer::LiveCommittedBytes();
    h.engine->SetBurst(true, +1);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    const std::uint64_t burstUsed = h.engine->Stats().usedBytes;
    CHECK(burstUsed > 8 * PreviewBytes());

    // Quick release + re-press inside the grace period keeps the frames.
    h.engine->SetBurst(false, 0);
    CHECK(h.engine->Stats().burstGrace);
    h.engine->SetBurst(true, +1);
    std::this_thread::sleep_for(120ms);
    CHECK(h.engine->Stats().usedBytes >= burstUsed);

    // Real release: after ~40 ms only the normal budget remains, pages returned to the OS.
    h.engine->SetBurst(false, 0);
    CHECK(Eventually([&] { return h.engine->Stats().usedBytes <= 8 * PreviewBytes(); }));
    REQUIRE(h.engine->WaitForIdle(5000ms));
    const PrefetchStats s = h.engine->Stats();
    CHECK(!s.burst);
    CHECK(!s.burstGrace);
    CHECK(s.usedBytes <= s.normalBudgetBytes);
    CHECK(Eventually([&] { return PageAlignedBuffer::LiveCommittedBytes() <= liveBefore + h.engine->Stats().usedBytes; }));
    CHECK(h.engine->TryGet(0, QualityTier::Preview).state == LookupState::Ready);  // current kept
}

TEST_CASE("prefetch engine: ReleaseBurst trims immediately; Clear frees everything and pauses") {
    Harness h(8, 400, 4);
    const std::uint64_t liveBefore = PageAlignedBuffer::LiveCommittedBytes();
    h.engine->SetList(MakePaths(500), 10);
    h.engine->SetBurst(true, +1);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK(h.engine->Stats().usedBytes > 8 * PreviewBytes());
    h.engine->ReleaseBurst();
    CHECK(h.engine->Stats().usedBytes <= 8 * PreviewBytes());
    CHECK(!h.engine->Stats().burst);

    h.engine->Clear();
    PrefetchStats s = h.engine->Stats();
    CHECK_EQ(s.usedBytes, 0u);
    CHECK_EQ(s.frameCount, 0u);
    CHECK(s.suspended);
    // Frames of decodes cancelled by Clear() are dropped by their worker right after.
    CHECK(Eventually([&] { return PageAlignedBuffer::LiveCommittedBytes() == liveBefore; }));
    REQUIRE(h.engine->WaitForIdle(2000ms));
    std::this_thread::sleep_for(30ms);
    CHECK_EQ(h.engine->Stats().frameCount, 0u);  // paused: nothing re-decoded

    REQUIRE(h.engine->SetCurrent(11));  // navigation resumes prefetching
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK(h.engine->Stats().frameCount > 0);
    CHECK(!h.engine->Stats().suspended);
}

TEST_CASE("prefetch engine: reversing direction cancels the in-flight read-ahead") {
    Harness h(8, 400, 4);
    h.decoder.block = true;
    h.engine->SetList(MakePaths(1000), 500);
    h.engine->SetBurst(true, +1);
    REQUIRE(Eventually([&] { return h.engine->Stats().inflightCount == 4; }));  // 500..503
    REQUIRE(Eventually([&] { return h.engine->Stats().inflightCount == 4 && h.decoder.concurrent.load() == 4; }));
    const int cancelledBefore = h.decoder.cancelled.load();
    h.engine->SetBurst(true, -1);
    CHECK(Eventually([&] { return h.decoder.cancelled.load() - cancelledBefore >= 3; }, 2000ms));
    h.decoder.block = false;
    REQUIRE(h.engine->WaitForIdle(5000ms));
    const auto cached = h.CachedPreviews();
    CHECK(!cached.empty());
    CHECK(*cached.rbegin() == 500);  // nothing ahead of the old direction was kept
    CHECK(cached.count(499) == 1);
    CHECK(h.engine->Stats().decodesCancelled >= 3);
}

TEST_CASE("prefetch engine: failures are cached (not retried), Full tier on demand only for the current image") {
    Harness h(64, 100000);
    h.decoder.corrupt = {5};
    h.engine->SetList(MakePaths(20), 5);
    const FrameLookup bad = h.engine->Wait(5, QualityTier::Preview, 3000ms);
    CHECK(bad.state == LookupState::Failed);
    CHECK(bad.status == DecodeStatus::Corrupt);
    CHECK(!bad.entry);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    h.engine->SetCurrent(6);
    h.engine->SetCurrent(5);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK_EQ(h.decoder.CallsFor(5), 1);

    REQUIRE(h.engine->SetCurrent(7));
    CHECK(h.engine->Request(7, QualityTier::Full));
    const FrameLookup full = h.engine->Wait(7, QualityTier::Full, 3000ms);
    REQUIRE(full.state == LookupState::Ready);
    CHECK_EQ(full.entry->image->frame.Width(), kFullEdge);
    CHECK_EQ(full.entry->boxWidth, 4096u);

    // A Full request for a non-current image is dropped.
    CHECK(h.engine->Request(9, QualityTier::Full));
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK(h.engine->TryGet(9, QualityTier::Full).state == LookupState::Pending);
    CHECK(!h.engine->Request(99, QualityTier::Full));
}

TEST_CASE("prefetch engine: handed-out frames survive eviction; larger canvas re-decodes previews") {
    Harness h(4, 100000, 2, 2, 1);
    h.engine->SetViewport(800, 600);
    h.engine->SetList(MakePaths(50), 0);
    FrameLookup held = h.engine->Wait(0, QualityTier::Preview, 3000ms);
    REQUIRE(held.state == LookupState::Ready);
    h.engine->SetList(MakePaths(50), 10);  // new folder: cache dropped
    CHECK(held.entry->image->frame.Valid());  // ...but our reference keeps the pixels
    CHECK(held.entry->image->frame.Data()[0] == std::byte{0});
    held = {};

    REQUIRE(h.engine->WaitForIdle(5000ms));
    const int before = h.decoder.CallsFor(10);
    h.engine->SetViewport(820, 610);  // < 10 % larger: still fine
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK_EQ(h.decoder.CallsFor(10), before);
    h.engine->SetViewport(2400, 1600);  // much larger: refresh
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK_EQ(h.decoder.CallsFor(10), before + 1);
    CHECK_EQ(h.engine->TryGet(10, QualityTier::Preview).entry->boxWidth, 2400u);
}

TEST_CASE("prefetch engine: RemapList keeps decoded frames by path (sort change, delete, undo)") {
    Harness h(64, 100000);
    std::vector<std::string> paths = MakePaths(100);
    h.engine->SetList(paths, 50);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    REQUIRE(h.engine->TryGet(50, QualityTier::Preview).state == LookupState::Ready);
    const int callsBefore = h.decoder.calls.load();

    // Reverse order (e.g. name descending): frame_00050 is now at index 49.
    std::vector<std::string> reversed(paths.rbegin(), paths.rend());
    h.engine->RemapList(reversed, 49);
    const FrameLookup moved = h.engine->TryGet(49, QualityTier::Preview);
    REQUIRE(moved.state == LookupState::Ready);
    CHECK_EQ(static_cast<int>(moved.entry->image->frame.Data()[0]), 50);  // same pixels, new index
    CHECK_EQ(h.decoder.CallsFor(50), 1);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK_EQ(h.decoder.CallsFor(50), 1);  // never decoded again
    CHECK(h.decoder.calls.load() - callsBefore < 12);  // only the window edges that were new

    // Delete frame_00051 (index 48 in the reversed list): its frame is dropped, others shift.
    std::vector<std::string> removed = reversed;
    removed.erase(removed.begin() + 48);
    const auto statsBefore = h.engine->Stats();
    h.engine->RemapList(removed, 48);
    CHECK(h.engine->Stats().frameCount < statsBefore.frameCount);
    const FrameLookup next = h.engine->TryGet(48, QualityTier::Preview);
    REQUIRE(next.state == LookupState::Ready);
    CHECK_EQ(static_cast<int>(next.entry->image->frame.Data()[0]), 50);
    CHECK_EQ(h.engine->ListSize(), 99u);

    // Undo: the path comes back and only it has to be decoded.
    h.engine->RemapList(reversed, 48);
    REQUIRE(h.engine->WaitForIdle(5000ms));
    CHECK_EQ(h.decoder.CallsFor(51), 2);
    CHECK_EQ(h.decoder.CallsFor(50), 1);
    h.engine->RemapList({}, -1);
    CHECK_EQ(h.engine->ListSize(), 0u);
    CHECK_EQ(h.engine->Stats().frameCount, 0u);
}

TEST_CASE("prefetch engine: concurrent API use under load is safe (stress)") {
    Harness h(16, 300, 6);
    h.decoder.delayMicros = 150;
    h.engine->SetList(MakePaths(400), 0);
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng(static_cast<unsigned>(t) + 42u);
            while (!stop.load()) {
                const auto idx = static_cast<std::int64_t>(rng() % 420);
                switch (rng() % 9) {
                    case 0: h.engine->SetCurrent(idx); break;
                    case 1: h.engine->SetBurst((rng() & 1) != 0, (rng() & 2) ? 1 : -1); break;
                    case 2: (void)h.engine->TryGet(idx, (rng() & 1) ? QualityTier::Full : QualityTier::Preview); break;
                    case 3: h.engine->Request(idx, (rng() & 1) ? QualityTier::Full : QualityTier::Preview); break;
                    case 4: (void)h.engine->Stats(); break;
                    case 5:
                        h.engine->SetViewport(static_cast<std::uint32_t>(200 + rng() % 2000),
                                              static_cast<std::uint32_t>(200 + rng() % 2000));
                        break;
                    case 6: (void)h.engine->Wait(idx, QualityTier::Preview, 2ms); break;
                    case 7:
                        if (rng() % 50 == 0) {
                            h.engine->SetList(MakePaths(static_cast<int>(100 + rng() % 300)), idx % 100);
                        }
                        break;
                    default:
                        if (rng() % 20 == 0) {
                            (rng() & 1) ? h.engine->Clear() : h.engine->ReleaseBurst();
                        }
                        break;
                }
            }
        });
    }
    std::this_thread::sleep_for(400ms);
    stop = true;
    for (std::thread& th : threads) {
        th.join();
    }
    h.engine->SetBurst(false, 0);
    h.engine->ReleaseBurst();
    CHECK(h.engine->WaitForIdle(5000ms));
    const PrefetchStats s = h.engine->Stats();
    CHECK(s.usedBytes <= s.normalBudgetBytes + 2 * kFullEdge * kFullEdge * 4);  // current frames are protected
    CHECK(h.decoder.calls.load() > 0);
    h.engine.reset();  // joins workers while decodes may still be queued
    CHECK_EQ(h.decoder.concurrent.load(), 0);
}

YAIV_TEST_MAIN()
