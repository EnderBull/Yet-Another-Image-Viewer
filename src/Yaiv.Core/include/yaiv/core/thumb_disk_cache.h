// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decision Q23): persistent on-disk thumbnail cache.
//
//   - one file per thumbnail, "<16 hex digits>.ytc" directly inside the
//     configured folder; nothing is ever written, renamed or deleted outside
//     that folder, and only files matching that exact pattern (plus our own
//     ".ytc.tmp*" leftovers) are ever touched there;
//   - key = 64-bit hash of the folded (lower-case, '/' separated) path, the
//     file size, modified time, thumbnail edge and source file identity /
//     change time. Stale entries simply age out;
//   - writes go to a unique temporary file that is renamed over the target
//     (atomic: readers never see half a thumbnail);
//   - every Get / Put refreshes the entry's access time (the file's mtime);
//     Prune evicts entries not accessed for max_age_days (0 = no limit), then
//     the least recently used ones until the total fits max_bytes;
//   - truncated / corrupt files (bad magic, size or checksum, key mismatch)
//     are reported as a miss and deleted.
// Thread-safe. Pure C++20 (std::filesystem, UTF-8 paths through utf8.h).
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace yaiv::core {

inline constexpr std::uint64_t kDefaultThumbCacheBytes = 512ull << 20;  // 512 MiB
inline constexpr std::uint32_t kDefaultThumbCacheAgeDays = 30;

struct ThumbCacheConfig {
    bool enabled = true;
    std::string cacheDir;                           // UTF-8; empty = disabled (the caller supplies the default)
    std::uint64_t maxBytes = kDefaultThumbCacheBytes;  // 0 = default
    std::uint32_t maxAgeDays = kDefaultThumbCacheAgeDays;  // 0 = no time limit
};

struct ThumbCacheKey {
    std::string path;            // UTF-8 source path
    std::uint64_t fileSize = 0;
    std::int64_t mtimeUtcNs = 0;
    std::uint32_t maxEdge = 0;
    std::uint64_t volume = 0;
    std::uint64_t fileIdLow = 0;
    std::uint64_t fileIdHigh = 0;
    std::uint64_t changeTime = 0;  // metadata change stamp (platform clock)

    friend bool operator==(const ThumbCacheKey&, const ThumbCacheKey&) = default;
};

struct ThumbCacheStats {
    std::uint64_t totalBytes = 0;  // bytes of the cache files
    std::uint32_t entryCount = 0;
};

struct ThumbPruneResult {
    std::uint32_t expired = 0;  // removed by the age limit
    std::uint32_t evicted = 0;  // removed by the size limit (LRU)
    std::uint32_t corrupt = 0;  // unreadable files removed
};

// Stable across runs and platforms ("C:\\A\\b.JPG" and "c:/a/b.jpg" are the same key).
std::uint64_t ThumbCacheKeyHash(const ThumbCacheKey& key) noexcept;
// Second, independent hash stored in each file to reject 64-bit collisions.
std::uint64_t ThumbCacheKeyCheck(const ThumbCacheKey& key) noexcept;
// "0123456789abcdef.ytc"
std::string ThumbCacheFileName(std::uint64_t hash);

class ThumbDiskCache {
public:
    // Seconds since the Unix epoch; injectable for tests.
    using Clock = std::function<std::int64_t()>;

    explicit ThumbDiskCache(ThumbCacheConfig config = {}, Clock clock = {});
    ThumbDiskCache(const ThumbDiskCache&) = delete;
    ThumbDiskCache& operator=(const ThumbDiskCache&) = delete;

    // Applies a new configuration; a different folder re-indexes lazily. Limits
    // are enforced right away (Prune) when the folder is already indexed.
    void Configure(const ThumbCacheConfig& config);
    ThumbCacheConfig Config() const;
    bool Enabled() const;

    std::optional<std::vector<std::uint8_t>> Get(const ThumbCacheKey& key);
    bool Put(const ThumbCacheKey& key, std::span<const std::uint8_t> payload);
    ThumbPruneResult Prune();
    ThumbCacheStats QueryStats();
    // Removes every cache file of the folder (never the folder itself). True
    // when nothing is left behind.
    bool ClearAll();

private:
    struct Entry {
        std::uint64_t bytes = 0;
        std::int64_t accessSeconds = 0;
    };

    std::int64_t Now() const;
    std::filesystem::path FilePath(std::uint64_t hash) const;
    void EnsureIndexedLocked();
    ThumbPruneResult PruneLocked(std::uint64_t targetBytes);
    void RemoveLocked(std::uint64_t hash);
    void Touch(const std::filesystem::path& file, std::int64_t seconds) const;

    mutable std::mutex mutex_;
    ThumbCacheConfig config_;
    std::filesystem::path dir_;
    Clock clock_;
    bool indexed_ = false;
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::uint64_t totalBytes_ = 0;
};

}  // namespace yaiv::core
