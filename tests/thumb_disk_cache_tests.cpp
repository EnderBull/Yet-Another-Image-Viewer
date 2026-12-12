// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decision Q23): on-disk thumbnail cache (keys, atomic writes, TTL +
// LRU eviction, corruption handling, ClearAll never touching foreign files,
// thread safety) and the compact thumbnail block (QOI-style lossless codec).
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/thumb_blob.h"
#include "yaiv/core/thumb_disk_cache.h"
#include "yaiv/core/utf8.h"

using namespace yaiv::core;
namespace fs = std::filesystem;

namespace {

ThumbCacheKey Key(const std::string& path, std::uint64_t size = 100, std::int64_t mtime = 5, std::uint32_t edge = 360) {
    return ThumbCacheKey{path, size, mtime, edge};
}

std::vector<std::uint8_t> Payload(std::size_t n, std::uint8_t seed) {
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i) {
        v[i] = static_cast<std::uint8_t>(seed + i * 7);
    }
    return v;
}

std::size_t CountFiles(const fs::path& dir) {
    std::size_t n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        n += e.is_regular_file() ? 1 : 0;
    }
    return n;
}

struct FakeClock {
    std::shared_ptr<std::atomic<std::int64_t>> now = std::make_shared<std::atomic<std::int64_t>>(1'700'000'000);
    ThumbDiskCache::Clock Fn() const {
        auto n = now;
        return [n] { return n->load(); };
    }
};

}  // namespace

TEST_CASE("key: folded path / separators, size, mtime and edge all matter") {
    const std::uint64_t a = ThumbCacheKeyHash(Key("C:\\Photos\\IMG_1.JPG"));
    CHECK_EQ(a, ThumbCacheKeyHash(Key("c:/photos/img_1.jpg")));
    CHECK(a != ThumbCacheKeyHash(Key("c:/photos/img_2.jpg")));
    CHECK(a != ThumbCacheKeyHash(Key("c:/photos/img_1.jpg", 101)));
    CHECK(a != ThumbCacheKeyHash(Key("c:/photos/img_1.jpg", 100, 6)));
    CHECK(a != ThumbCacheKeyHash(Key("c:/photos/img_1.jpg", 100, 5, 200)));
    CHECK(ThumbCacheKeyCheck(Key("c:/photos/img_1.jpg")) != a);
    CHECK_EQ(ThumbCacheFileName(0x0123456789abcdefull), std::string("0123456789abcdef.ytc"));
    CHECK_EQ(ThumbCacheKeyHash(Key("/a")), ThumbCacheKeyHash(Key("/a")));  // stable
}

TEST_CASE("key: replacement or in-place edit with the original size and time misses") {
    auto key = Key("/photos/IMG_2.jpg");
    const auto before = ThumbCacheKeyHash(key);
    key.volume = 1;
    CHECK(ThumbCacheKeyHash(key) != before);
    const auto volume = ThumbCacheKeyHash(key);
    key.fileIdLow = 42;
    CHECK(ThumbCacheKeyHash(key) != volume);
    const auto original = ThumbCacheKeyHash(key);
    key.fileIdHigh = 1;
    CHECK(ThumbCacheKeyHash(key) != original);
    key.fileIdHigh = 0;
    key.changeTime = 1;
    CHECK(ThumbCacheKeyHash(key) != original);
}

TEST_CASE("cache: PID-scoped temp collisions never truncate an existing writer") {
    yaiv::test::ScopedTempDir dir("thumbcache-temp-collision");
#if defined(_WIN32)
    const auto pid = ::GetCurrentProcessId();
#else
    const auto pid = ::getpid();
#endif
    const auto key = Key("/p/a.jpg");
    const auto prefix = ThumbCacheFileName(ThumbCacheKeyHash(key)) + ".tmp";
    const fs::path occupied = dir.Path() / (prefix + std::to_string(pid) + ".0");
    const fs::path legacy = dir.Path() / (prefix + "1");
    std::ofstream(occupied, std::ios::binary) << "existing writer";
    std::ofstream(legacy, std::ios::binary) << "legacy writer";
    ThumbDiskCache cache(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 0});
    const auto data = Payload(100, 3);
    REQUIRE(cache.Put(key, data));
    CHECK_EQ(fs::file_size(occupied), 15u);
    CHECK_EQ(fs::file_size(legacy), 13u);
    CHECK_EQ(CountFiles(dir.Path()), 3u);
    CHECK(cache.Get(key) == data);
}

TEST_CASE("cache: put / get round trip, miss on changed source, disabled cache") {
    yaiv::test::ScopedTempDir dir("thumbcache-basic");
    const std::string cacheDir = dir.Utf8() + "/cache";  // created on first Put
    ThumbDiskCache cache(ThumbCacheConfig{true, cacheDir, 1 << 20, 30});
    CHECK(cache.Enabled());
    CHECK(!cache.Get(Key("/p/a.jpg")).has_value());
    const auto data = Payload(1000, 3);
    REQUIRE(cache.Put(Key("/p/a.jpg"), data));
    const auto got = cache.Get(Key("/P/A.JPG"));
    REQUIRE(got.has_value());
    CHECK(*got == data);
    CHECK(!cache.Get(Key("/p/a.jpg", 100, 6)).has_value());  // source modified
    const ThumbCacheStats stats = cache.QueryStats();
    CHECK_EQ(stats.entryCount, 1u);
    CHECK_EQ(stats.totalBytes, 1000u + 40u);
    CHECK_EQ(CountFiles(PathFromUtf8(cacheDir)), 1u);  // no temporary left behind

    ThumbDiskCache off(ThumbCacheConfig{false, cacheDir, 1 << 20, 30});
    CHECK(!off.Enabled());
    CHECK(!off.Get(Key("/p/a.jpg")).has_value());
    CHECK(!off.Put(Key("/p/b.jpg"), data));
    CHECK_EQ(off.QueryStats().entryCount, 1u);  // stats still readable while disabled
    ThumbDiskCache noDir(ThumbCacheConfig{true, "", 1 << 20, 30});
    CHECK(!noDir.Enabled());
    CHECK(!noDir.Put(Key("/p/b.jpg"), data));
}

TEST_CASE("cache: a second instance indexes the existing folder") {
    yaiv::test::ScopedTempDir dir("thumbcache-reindex");
    {
        ThumbDiskCache cache(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 0});
        REQUIRE(cache.Put(Key("/p/1.jpg"), Payload(100, 1)));
        REQUIRE(cache.Put(Key("/p/2.jpg"), Payload(200, 2)));
    }
    ThumbDiskCache again(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 0});
    const ThumbCacheStats stats = again.QueryStats();
    CHECK_EQ(stats.entryCount, 2u);
    CHECK_EQ(stats.totalBytes, 300u + 80u);
    CHECK(again.Get(Key("/p/2.jpg")).has_value());
}

TEST_CASE("cache: LRU eviction keeps the total under max_bytes") {
    yaiv::test::ScopedTempDir dir("thumbcache-lru");
    FakeClock clock;
    ThumbDiskCache cache(ThumbCacheConfig{true, dir.Utf8(), 3 * 1040, 0}, clock.Fn());
    for (int i = 0; i < 3; ++i) {
        REQUIRE(cache.Put(Key("/p/" + std::to_string(i)), Payload(1000, static_cast<std::uint8_t>(i))));
        *clock.now += 10;
    }
    CHECK(cache.Get(Key("/p/0")).has_value());  // 0 becomes most recently used
    *clock.now += 10;
    REQUIRE(cache.Put(Key("/p/3"), Payload(1000, 9)));  // over budget -> evict to 90 %
    const ThumbCacheStats stats = cache.QueryStats();
    CHECK(stats.totalBytes <= 3u * 1040u);
    CHECK(!cache.Get(Key("/p/1")).has_value());  // least recently used went first
    CHECK(cache.Get(Key("/p/0")).has_value());
    *clock.now += 10;
    CHECK(cache.Get(Key("/p/3")).has_value());
    CHECK_EQ(CountFiles(dir.Path()), static_cast<std::size_t>(cache.QueryStats().entryCount));

    // Lowering the limit prunes immediately.
    cache.Configure(ThumbCacheConfig{true, dir.Utf8(), 1040, 0});
    CHECK(cache.QueryStats().totalBytes <= 1040u);
    CHECK(cache.Get(Key("/p/3")).has_value());  // the newest survives
}

TEST_CASE("cache: entries not accessed within max_age_days expire, 0 = no limit") {
    yaiv::test::ScopedTempDir dir("thumbcache-ttl");
    FakeClock clock;
    ThumbDiskCache cache(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 30}, clock.Fn());
    REQUIRE(cache.Put(Key("/p/old"), Payload(10, 1)));
    *clock.now += 20 * 86400;
    REQUIRE(cache.Put(Key("/p/new"), Payload(10, 2)));
    *clock.now += 15 * 86400;  // old: 35 days, new: 15 days
    ThumbPruneResult r = cache.Prune();
    CHECK_EQ(r.expired, 1u);
    CHECK(!cache.Get(Key("/p/old")).has_value());
    CHECK(cache.Get(Key("/p/new")).has_value());  // access refreshed now
    *clock.now += 29 * 86400;
    r = cache.Prune();
    CHECK_EQ(r.expired, 0u);
    // Age limit 0 keeps everything; a reload uses the files' access times.
    *clock.now += 400 * 86400;
    ThumbDiskCache unlimited(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 0}, clock.Fn());
    CHECK_EQ(unlimited.QueryStats().entryCount, 1u);
    ThumbDiskCache limited(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 30}, clock.Fn());
    CHECK_EQ(limited.QueryStats().entryCount, 0u);  // indexing prunes by mtime = last access
}

TEST_CASE("cache: truncated or corrupt files are a silent miss and are removed") {
    yaiv::test::ScopedTempDir dir("thumbcache-corrupt");
    ThumbDiskCache cache(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 0});
    REQUIRE(cache.Put(Key("/p/a"), Payload(500, 1)));
    REQUIRE(cache.Put(Key("/p/b"), Payload(500, 2)));
    REQUIRE(cache.Put(Key("/p/c"), Payload(500, 3)));
    const fs::path a = dir.Path() / ThumbCacheFileName(ThumbCacheKeyHash(Key("/p/a")));
    const fs::path b = dir.Path() / ThumbCacheFileName(ThumbCacheKeyHash(Key("/p/b")));
    const fs::path c = dir.Path() / ThumbCacheFileName(ThumbCacheKeyHash(Key("/p/c")));
    fs::resize_file(a, 300);  // truncated
    {
        std::fstream f(b, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(100);
        f.put('\x55');  // payload byte flipped -> checksum mismatch
    }
    {
        std::ofstream f(c, std::ios::binary | std::ios::trunc);
        f << "garbage";
    }
    CHECK(!cache.Get(Key("/p/a")).has_value());
    CHECK(!cache.Get(Key("/p/b")).has_value());
    CHECK(!cache.Get(Key("/p/c")).has_value());
    CHECK(!fs::exists(a));
    CHECK(!fs::exists(b));
    CHECK(!fs::exists(c));
    CHECK_EQ(cache.QueryStats().entryCount, 0u);
    CHECK_EQ(cache.QueryStats().totalBytes, 0u);
}

TEST_CASE("cache: ClearAll removes only cache files, never foreign files or the folder") {
    yaiv::test::ScopedTempDir dir("thumbcache-clear");
    const std::string foreign = dir.Touch("holiday.jpg");
    const std::string lookalike = dir.Touch("0123.ytc");  // wrong pattern
    ThumbDiskCache cache(ThumbCacheConfig{true, dir.Utf8(), 1 << 20, 0});
    REQUIRE(cache.Put(Key("/p/a"), Payload(50, 1)));
    REQUIRE(cache.Put(Key("/p/b"), Payload(50, 2)));
    {
        std::ofstream f(dir.Path() / "00000000000000aa.ytc.tmp17", std::ios::binary);
        f << "left over";
    }
    CHECK(cache.ClearAll());
    CHECK(fs::exists(PathFromUtf8(foreign)));
    CHECK(fs::exists(PathFromUtf8(lookalike)));
    CHECK(fs::exists(dir.Path()));
    CHECK_EQ(CountFiles(dir.Path()), 2u);
    CHECK_EQ(cache.QueryStats().entryCount, 0u);
    CHECK(!cache.Get(Key("/p/a")).has_value());
    REQUIRE(cache.Put(Key("/p/a"), Payload(50, 1)));  // usable afterwards
    CHECK_EQ(cache.QueryStats().entryCount, 1u);
}

TEST_CASE("cache: switching folders re-indexes, files stay inside the configured folder") {
    yaiv::test::ScopedTempDir dir("thumbcache-switch");
    const std::string one = dir.MakeDir("one");
    const std::string two = dir.MakeDir("two");
    ThumbDiskCache cache(ThumbCacheConfig{true, one, 1 << 20, 0});
    REQUIRE(cache.Put(Key("/p/a"), Payload(10, 1)));
    cache.Configure(ThumbCacheConfig{true, two, 1 << 20, 0});
    CHECK(!cache.Get(Key("/p/a")).has_value());
    CHECK_EQ(cache.QueryStats().entryCount, 0u);
    REQUIRE(cache.Put(Key("/p/b"), Payload(10, 2)));
    CHECK_EQ(CountFiles(PathFromUtf8(one)), 1u);
    CHECK_EQ(CountFiles(PathFromUtf8(two)), 1u);
    CHECK_EQ(CountFiles(dir.Path()), 0u);  // nothing written beside the folders
}

TEST_CASE("cache: concurrent put / get / prune from several threads") {
    yaiv::test::ScopedTempDir dir("thumbcache-threads");
    ThumbDiskCache cache(ThumbCacheConfig{true, dir.Utf8(), 40 * 1064, 0});
    std::atomic<int> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 60; ++i) {
                const ThumbCacheKey key = Key("/p/" + std::to_string((i * 7 + t) % 50));
                const auto data = Payload(1024, static_cast<std::uint8_t>((i * 7 + t) % 50));
                cache.Put(key, data);
                if (const auto got = cache.Get(key); got && *got != data) {
                    ++mismatches;
                }
                if (i % 20 == 0) {
                    cache.Prune();
                    cache.QueryStats();
                }
            }
        });
    }
    for (std::thread& th : threads) {
        th.join();
    }
    CHECK_EQ(mismatches.load(), 0);
    const ThumbCacheStats stats = cache.QueryStats();
    CHECK(stats.totalBytes <= 40u * 1064u);
    CHECK_EQ(CountFiles(dir.Path()), static_cast<std::size_t>(stats.entryCount));
}

TEST_CASE("blob: QOI round trip is lossless, compact for flat areas, rejects damage") {
    const std::uint32_t w = 37, h = 23;
    std::vector<std::uint8_t> px(w * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t* p = &px[(y * w + x) * 4];
            const bool flat = x < 10;
            p[0] = flat ? 10 : static_cast<std::uint8_t>(x * 5 + y);
            p[1] = flat ? 20 : static_cast<std::uint8_t>(x * 3 + y * 2);
            p[2] = flat ? 30 : static_cast<std::uint8_t>((x * y) & 0xFF);
            p[3] = (x + y) % 9 == 0 ? 128 : 255;
        }
    }
    const auto encoded = QoiEncodeBgra(px.data(), w, h);
    REQUIRE(!encoded.empty());
    CHECK(encoded.size() < px.size());
    const auto decoded = QoiDecodeBgra(encoded, w, h);
    REQUIRE(decoded.has_value());
    CHECK(*decoded == px);
    std::vector<std::uint8_t> cut(encoded.begin(), encoded.end() - 3);
    CHECK(!QoiDecodeBgra(cut, w, h).has_value());
    std::vector<std::uint8_t> extra = encoded;
    extra.push_back(0);
    CHECK(!QoiDecodeBgra(extra, w, h).has_value());
    CHECK(!QoiDecodeBgra(encoded, w, h + 1).has_value());
    const std::vector<std::uint8_t> solid(64 * 64 * 4, 0xFF);
    CHECK(QoiEncodeBgra(solid.data(), 64, 64).size() < 100);  // runs
    CHECK(IsOpaqueBgra(solid.data(), 64, 64, 64 * 4));
    CHECK(!IsOpaqueBgra(px.data(), w, h, w * 4));
}

TEST_CASE("blob: header round trip, payload view, malformed headers rejected") {
    ThumbBlobInfo info;
    info.codec = ThumbCodec::Jpeg;
    info.flags = 0x19;
    info.width = 360;
    info.height = 240;
    info.sourceWidth = 6000;
    info.sourceHeight = 4000;
    info.exifOrientation = 6;
    info.formatName = "A_VERY_LONG_FORMAT_NAME";  // clipped to 15 bytes
    const std::vector<std::uint8_t> payload = {1, 2, 3, 4, 5};
    const auto blob = WriteThumbBlob(info, payload);
    CHECK_EQ(blob.size(), kThumbBlobHeaderSize + payload.size());
    std::span<const std::uint8_t> view;
    const auto back = ReadThumbBlob(blob, &view);
    REQUIRE(back.has_value());
    CHECK(back->codec == ThumbCodec::Jpeg);
    CHECK_EQ(back->flags, 0x19u);
    CHECK_EQ(back->width, 360u);
    CHECK_EQ(back->sourceHeight, 4000u);
    CHECK_EQ(back->exifOrientation, 6);
    CHECK_EQ(back->formatName, std::string("A_VERY_LONG_FOR"));
    CHECK(std::vector<std::uint8_t>(view.begin(), view.end()) == payload);
    auto bad = blob;
    bad[0] = 'X';
    CHECK(!ReadThumbBlob(bad).has_value());
    bad = blob;
    bad[4] = 9;  // unknown codec
    CHECK(!ReadThumbBlob(bad).has_value());
    bad = blob;
    bad[12] = bad[13] = bad[14] = bad[15] = 0;  // zero width
    CHECK(!ReadThumbBlob(bad).has_value());
    CHECK(!ReadThumbBlob(std::span<const std::uint8_t>(blob.data(), kThumbBlobHeaderSize)).has_value());
}

YAIV_TEST_MAIN()
