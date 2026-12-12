// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/thumb_disk_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/utf8.h"

namespace yaiv::core {

namespace fs = std::filesystem;

namespace {

constexpr char kMagic[4] = {'Y', 'T', 'C', '1'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::size_t kHeaderSize = 40;
constexpr std::uint64_t kMaxPayloadBytes = 64ull << 20;  // sanity bound of one thumbnail
constexpr std::string_view kExtension = ".ytc";
constexpr std::string_view kTmpMarker = ".ytc.tmp";
constexpr std::int64_t kStaleTmpSeconds = 3600;
std::atomic<std::uint64_t> gTempCounter{0};

std::string TempName(std::uint64_t hash) {
#if defined(_WIN32)
    const auto pid = ::GetCurrentProcessId();
#else
    const auto pid = ::getpid();
#endif
    const auto counter = gTempCounter.fetch_add(1, std::memory_order_relaxed);
    return ThumbCacheFileName(hash) + ".tmp" + std::to_string(pid) + "." + std::to_string(counter);
}

int CreateTemp(const fs::path& path, std::FILE*& file) {
#if defined(_WIN32)
    return _wfopen_s(&file, path.c_str(), L"wbx");
#else
    file = std::fopen(path.c_str(), "wbx");
    return file != nullptr ? 0 : errno;
#endif
}

struct Hasher {
    std::uint64_t h;
    explicit Hasher(std::uint64_t seed) noexcept : h(seed) {}
    void Byte(std::uint8_t b) noexcept { h = (h ^ b) * 1099511628211ull; }
    void U64(std::uint64_t v) noexcept {
        for (int i = 0; i < 8; ++i) {
            Byte(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    void Path(std::string_view utf8) noexcept {
        std::size_t pos = 0;
        while (pos < utf8.size()) {
            char32_t cp = DecodeUtf8(utf8, pos);
            if (cp == U'\\') {
                cp = U'/';
            }
            cp = SimpleCaseFold(cp);
            for (int i = 0; i < 4; ++i) {
                Byte(static_cast<std::uint8_t>(static_cast<std::uint32_t>(cp) >> (8 * i)));
            }
        }
        Byte(0xFF);  // terminator (never part of an encoded code point above)
    }
};

std::uint64_t Mix(std::uint64_t x) noexcept {  // splitmix64 finaliser
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

std::uint64_t HashKey(const ThumbCacheKey& key, std::uint64_t seed) noexcept {
    Hasher hasher(seed);
    hasher.Path(key.path);
    hasher.U64(key.fileSize);
    hasher.U64(static_cast<std::uint64_t>(key.mtimeUtcNs));
    hasher.U64(key.maxEdge);
    hasher.U64(key.volume);
    hasher.U64(key.fileIdLow);
    hasher.U64(key.fileIdHigh);
    hasher.U64(key.changeTime);
    return Mix(hasher.h);
}

std::uint32_t Checksum(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < size; ++i) {
        h = (h ^ data[i]) * 16777619u;
    }
    return h;
}

void PutU32(std::uint8_t* p, std::uint32_t v) noexcept {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
void PutU64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
std::uint32_t GetU32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
std::uint64_t GetU64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

bool IsHex(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

// "<16 lower-case hex>.ytc" -> hash.
std::optional<std::uint64_t> ParseCacheName(std::string_view name) {
    if (name.size() != 16 + kExtension.size() || name.substr(16) != kExtension) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        const char c = name[i];
        if (!IsHex(c)) {
            return std::nullopt;
        }
        v = (v << 4) | static_cast<std::uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    return v;
}

// Both the legacy counter and the current PID.counter are recognized for stale cleanup.
bool IsTmpName(std::string_view name) {
    if (name.size() <= 16 + kTmpMarker.size() || name.substr(16, kTmpMarker.size()) != kTmpMarker) {
        return false;
    }
    for (std::size_t i = 0; i < 16; ++i) {
        if (!IsHex(name[i])) return false;
    }
    const auto suffix = name.substr(16 + kTmpMarker.size());
    const auto digits = [](std::string_view s) {
        return !s.empty() && s.find_first_not_of("0123456789") == std::string_view::npos;
    };
    const auto dot = suffix.find('.');
    return dot == std::string_view::npos ? digits(suffix)
        : digits(suffix.substr(0, dot)) && digits(suffix.substr(dot + 1));
}

std::int64_t SecondsOf(fs::file_time_type t) noexcept {
    return FileTimeToUnixNs(t) / 1'000'000'000;
}

std::optional<std::vector<std::uint8_t>> ReadWhole(const fs::path& file) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec || size < kHeaderSize || size > kHeaderSize + kMaxPayloadBytes) {
        return std::nullopt;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (static_cast<std::uintmax_t>(in.gcount()) != size) {
        return std::nullopt;
    }
    return bytes;
}

}  // namespace

std::uint64_t ThumbCacheKeyHash(const ThumbCacheKey& key) noexcept {
    return HashKey(key, 1469598103934665603ull);
}

std::uint64_t ThumbCacheKeyCheck(const ThumbCacheKey& key) noexcept {
    return HashKey(key, 0x9e3779b97f4a7c15ull);
}

std::string ThumbCacheFileName(std::uint64_t hash) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string name(16, '0');
    for (int i = 15; i >= 0; --i) {
        name[static_cast<std::size_t>(i)] = kDigits[hash & 0xF];
        hash >>= 4;
    }
    name += kExtension;
    return name;
}

ThumbDiskCache::ThumbDiskCache(ThumbCacheConfig config, Clock clock) : clock_(std::move(clock)) {
    Configure(config);
}

std::int64_t ThumbDiskCache::Now() const {
    if (clock_) {
        return clock_();
    }
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void ThumbDiskCache::Configure(const ThumbCacheConfig& config) {
    std::lock_guard lock(mutex_);
    ThumbCacheConfig c = config;
    if (c.maxBytes == 0) {
        c.maxBytes = kDefaultThumbCacheBytes;
    }
    const fs::path dir = c.cacheDir.empty() ? fs::path() : PathFromUtf8(c.cacheDir).lexically_normal();
    if (dir != dir_) {
        dir_ = dir;
        indexed_ = false;
        entries_.clear();
        totalBytes_ = 0;
    }
    config_ = std::move(c);
    if (indexed_) {
        PruneLocked(config_.maxBytes);
    }
}

ThumbCacheConfig ThumbDiskCache::Config() const {
    std::lock_guard lock(mutex_);
    return config_;
}

bool ThumbDiskCache::Enabled() const {
    std::lock_guard lock(mutex_);
    return config_.enabled && !dir_.empty();
}

fs::path ThumbDiskCache::FilePath(std::uint64_t hash) const {
    return dir_ / ThumbCacheFileName(hash);
}

void ThumbDiskCache::Touch(const fs::path& file, std::int64_t seconds) const {
    std::error_code ec;
    fs::last_write_time(file, UnixNsToFileTime(seconds * 1'000'000'000), ec);
}

void ThumbDiskCache::EnsureIndexedLocked() {
    if (indexed_ || dir_.empty()) {
        return;
    }
    indexed_ = true;
    entries_.clear();
    totalBytes_ = 0;
    std::error_code ec;
    fs::directory_iterator it(dir_, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        return;  // folder missing: created by the first Put
    }
    const std::int64_t now = Now();
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        std::error_code entryEc;
        if (!it->is_regular_file(entryEc) || entryEc) {
            continue;
        }
        const std::string name = PathToUtf8(it->path().filename());
        if (const auto hash = ParseCacheName(name)) {
            Entry e;
            e.bytes = static_cast<std::uint64_t>(it->file_size(entryEc));
            if (entryEc) {
                continue;
            }
            const auto t = it->last_write_time(entryEc);
            e.accessSeconds = entryEc ? 0 : SecondsOf(t);
            entries_[*hash] = e;
            totalBytes_ += e.bytes;
        } else if (IsTmpName(name)) {
            const auto t = it->last_write_time(entryEc);
            if (!entryEc && now - SecondsOf(t) > kStaleTmpSeconds) {
                fs::remove(it->path(), entryEc);  // leftover of an interrupted write
            }
        }
    }
    PruneLocked(config_.maxBytes);
}

void ThumbDiskCache::RemoveLocked(std::uint64_t hash) {
    std::error_code ec;
    fs::remove(FilePath(hash), ec);
    const auto it = entries_.find(hash);
    if (it != entries_.end()) {
        totalBytes_ -= std::min(totalBytes_, it->second.bytes);
        entries_.erase(it);
    }
}

ThumbPruneResult ThumbDiskCache::PruneLocked(std::uint64_t targetBytes) {
    ThumbPruneResult result;
    if (dir_.empty()) {
        return result;
    }
    std::vector<std::pair<std::int64_t, std::uint64_t>> byAge;  // (access, hash)
    byAge.reserve(entries_.size());
    for (const auto& [hash, e] : entries_) {
        byAge.emplace_back(e.accessSeconds, hash);
    }
    std::sort(byAge.begin(), byAge.end());
    std::size_t next = 0;
    if (config_.maxAgeDays > 0) {
        const std::int64_t cutoff = Now() - static_cast<std::int64_t>(config_.maxAgeDays) * 86400;
        while (next < byAge.size() && byAge[next].first < cutoff) {
            RemoveLocked(byAge[next].second);
            ++result.expired;
            ++next;
        }
    }
    while (totalBytes_ > targetBytes && next < byAge.size()) {
        RemoveLocked(byAge[next].second);
        ++result.evicted;
        ++next;
    }
    return result;
}

std::optional<std::vector<std::uint8_t>> ThumbDiskCache::Get(const ThumbCacheKey& key) {
    const std::uint64_t hash = ThumbCacheKeyHash(key);
    fs::path file;
    {
        std::lock_guard lock(mutex_);
        if (!config_.enabled || dir_.empty()) {
            return std::nullopt;
        }
        EnsureIndexedLocked();
        file = FilePath(hash);
    }
    // File I/O outside the lock: other workers keep going. A concurrent prune
    // deleting the file simply turns this into a miss.
    std::optional<std::vector<std::uint8_t>> bytes = ReadWhole(file);
    if (!bytes) {
        std::error_code ec;
        if (fs::exists(file, ec)) {
            std::lock_guard lock(mutex_);
            RemoveLocked(hash);  // truncated / unreadable
        }
        return std::nullopt;
    }
    const std::uint8_t* p = bytes->data();
    const std::uint64_t payloadSize = GetU64(p + 24);
    const bool valid = std::memcmp(p, kMagic, 4) == 0 && GetU32(p + 4) == kFormatVersion &&
                       GetU64(p + 8) == hash && GetU64(p + 16) == ThumbCacheKeyCheck(key) &&
                       payloadSize == bytes->size() - kHeaderSize &&
                       GetU32(p + 32) == Checksum(p + kHeaderSize, static_cast<std::size_t>(payloadSize));
    if (!valid) {
        std::lock_guard lock(mutex_);
        RemoveLocked(hash);
        return std::nullopt;
    }
    {
        // Registration and the access-time touch happen under the lock: a concurrent
        // prune either ran before (the file is gone: nothing is indexed) or after.
        std::lock_guard lock(mutex_);
        const std::int64_t now = Now();
        const auto it = entries_.find(hash);
        std::error_code ec;
        if (it != entries_.end()) {
            it->second.accessSeconds = now;
            Touch(file, now);
        } else if (dir_ == file.parent_path() && fs::exists(file, ec)) {
            entries_[hash] = Entry{bytes->size(), now};  // written by another process since indexing
            totalBytes_ += bytes->size();
            Touch(file, now);
        }
    }
    bytes->erase(bytes->begin(), bytes->begin() + static_cast<std::ptrdiff_t>(kHeaderSize));
    return bytes;
}

bool ThumbDiskCache::Put(const ThumbCacheKey& key, std::span<const std::uint8_t> payload) {
    if (payload.empty() || payload.size() > kMaxPayloadBytes) {
        return false;
    }
    const std::uint64_t hash = ThumbCacheKeyHash(key);
    fs::path file;
    fs::path tmp;
    {
        std::lock_guard lock(mutex_);
        if (!config_.enabled || dir_.empty()) {
            return false;
        }
        EnsureIndexedLocked();
        file = FilePath(hash);
    }
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);

    std::array<std::uint8_t, kHeaderSize> header{};
    std::memcpy(header.data(), kMagic, 4);
    PutU32(header.data() + 4, kFormatVersion);
    PutU64(header.data() + 8, hash);
    PutU64(header.data() + 16, ThumbCacheKeyCheck(key));
    PutU64(header.data() + 24, payload.size());
    PutU32(header.data() + 32, Checksum(payload.data(), payload.size()));
    std::FILE* out = nullptr;
    for (unsigned attempt = 0; attempt < 16 && out == nullptr; ++attempt) {
        tmp = file.parent_path() / PathFromUtf8(TempName(hash));
        const int error = CreateTemp(tmp, out);
        if (error != 0 && error != EEXIST) {
            return false;
        }
    }
    if (out == nullptr) {
        return false;
    }
    const bool written = std::fwrite(header.data(), 1, header.size(), out) == header.size() &&
                         std::fwrite(payload.data(), 1, payload.size(), out) == payload.size();
    const int closeError = std::fclose(out);
    if (!written || closeError != 0) {
        fs::remove(tmp, ec);
        return false;
    }
    // The rename and the index update form one step under the lock, so a concurrent
    // prune can never delete the new file between them (index and folder stay equal).
    std::lock_guard lock(mutex_);
    fs::rename(tmp, file, ec);  // replaces an existing entry atomically
    if (ec) {
        std::error_code removeEc;
        fs::remove(tmp, removeEc);
        return false;
    }
    const std::int64_t now = Now();
    Touch(file, now);
    if (dir_ != file.parent_path()) {
        return true;  // reconfigured meanwhile: the new folder indexes it itself
    }
    Entry& e = entries_[hash];
    totalBytes_ -= std::min(totalBytes_, e.bytes);
    e.bytes = kHeaderSize + payload.size();
    e.accessSeconds = now;
    totalBytes_ += e.bytes;
    if (totalBytes_ > config_.maxBytes) {
        // Evict down to 90 % so that a full cache does not prune on every write.
        PruneLocked(config_.maxBytes / 10 * 9);
    }
    return true;
}

ThumbPruneResult ThumbDiskCache::Prune() {
    std::lock_guard lock(mutex_);
    if (dir_.empty()) {
        return {};
    }
    if (!indexed_) {
        EnsureIndexedLocked();  // already prunes
        return {};
    }
    return PruneLocked(config_.maxBytes);
}

ThumbCacheStats ThumbDiskCache::QueryStats() {
    std::lock_guard lock(mutex_);
    EnsureIndexedLocked();
    ThumbCacheStats stats;
    stats.totalBytes = totalBytes_;
    stats.entryCount = static_cast<std::uint32_t>(std::min<std::size_t>(entries_.size(), 0xFFFFFFFFu));
    return stats;
}

bool ThumbDiskCache::ClearAll() {
    std::lock_guard lock(mutex_);
    entries_.clear();
    totalBytes_ = 0;
    indexed_ = !dir_.empty();
    if (dir_.empty()) {
        return true;
    }
    bool ok = true;
    std::error_code ec;
    fs::directory_iterator it(dir_, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        return !fs::exists(dir_, ec);
    }
    std::vector<fs::path> doomed;
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            ok = false;
            break;
        }
        const std::string name = PathToUtf8(it->path().filename());
        if (ParseCacheName(name) || IsTmpName(name)) {
            doomed.push_back(it->path());
        }
    }
    for (const fs::path& p : doomed) {
        std::error_code removeEc;
        if (!fs::remove(p, removeEc) && removeEc) {
            ok = false;
        }
    }
    return ok;
}

}  // namespace yaiv::core
