// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/memory_budget.h"

#include <algorithm>
#include <cmath>
#include <limits>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <cstdio>
#  include <string>
#endif

namespace yaiv::core {

namespace {

constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();

std::uint64_t SaturatingAdd(std::uint64_t a, std::uint64_t b) noexcept {
    return a > kMax - b ? kMax : a + b;
}

std::uint64_t Scale(std::uint64_t value, double fraction) noexcept {
    if (!(fraction > 0.0)) {
        return 0;
    }
    const long double scaled = static_cast<long double>(value) * static_cast<long double>(fraction);
    if (scaled >= static_cast<long double>(kMax)) {
        return kMax;
    }
    return static_cast<std::uint64_t>(scaled);
}

// Reads "<Key>:   <number> kB" from /proc/meminfo text.
std::optional<std::uint64_t> FindKiB(std::string_view text, std::string_view key) noexcept {
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::string_view line = text.substr(pos, end - pos);
        pos = end + 1;
        if (line.size() <= key.size() || line.substr(0, key.size()) != key || line[key.size()] != ':') {
            continue;
        }
        std::size_t i = key.size() + 1;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
            ++i;
        }
        if (i >= line.size() || line[i] < '0' || line[i] > '9') {
            return std::nullopt;
        }
        std::uint64_t value = 0;
        while (i < line.size() && line[i] >= '0' && line[i] <= '9') {
            const auto digit = static_cast<std::uint64_t>(line[i] - '0');
            if (value > (kMax - digit) / 10) {
                return std::nullopt;
            }
            value = value * 10 + digit;
            ++i;
        }
        // Values are documented as kB (KiB).
        if (value > kMax / 1024) {
            return std::nullopt;
        }
        return value * 1024;
    }
    return std::nullopt;
}

}  // namespace

std::optional<SystemMemoryInfo> ParseProcMeminfo(std::string_view text) noexcept {
    const auto total = FindKiB(text, "MemTotal");
    if (!total || *total == 0) {
        return std::nullopt;
    }
    SystemMemoryInfo info;
    info.totalPhysical = *total;
    if (const auto available = FindKiB(text, "MemAvailable")) {
        info.availablePhysical = *available;
    } else {
        const std::uint64_t free = FindKiB(text, "MemFree").value_or(0);
        const std::uint64_t buffers = FindKiB(text, "Buffers").value_or(0);
        const std::uint64_t cached = FindKiB(text, "Cached").value_or(0);
        info.availablePhysical = SaturatingAdd(SaturatingAdd(free, buffers), cached);
    }
    info.availablePhysical = std::min(info.availablePhysical, info.totalPhysical);
    return info;
}

std::optional<SystemMemoryInfo> QuerySystemMemory() noexcept {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!::GlobalMemoryStatusEx(&status) || status.ullTotalPhys == 0) {
        return std::nullopt;
    }
    SystemMemoryInfo info;
    info.totalPhysical = status.ullTotalPhys;
    info.availablePhysical = std::min<std::uint64_t>(status.ullAvailPhys, status.ullTotalPhys);
    return info;
#else
    std::FILE* file = std::fopen("/proc/meminfo", "rb");
    if (file == nullptr) {
        return std::nullopt;
    }
    char buffer[8192];
    const std::size_t n = std::fread(buffer, 1, sizeof(buffer), file);
    std::fclose(file);
    return ParseProcMeminfo(std::string_view(buffer, n));
#endif
}

std::uint64_t AvailableCeiling(const SystemMemoryInfo& info, std::uint64_t cacheBytes, double fraction) noexcept {
    const std::uint64_t usable = std::min(SaturatingAdd(info.availablePhysical, cacheBytes),
                                          info.totalPhysical == 0 ? kMax : info.totalPhysical);
    return Scale(usable, fraction);
}

std::uint64_t ComputeNormalBudget(const MemoryPolicy& policy, const std::optional<SystemMemoryInfo>& info,
                                  std::uint64_t cacheBytes) noexcept {
    if (!info) {
        return policy.normalBudgetBytes;
    }
    return std::min(policy.normalBudgetBytes, AvailableCeiling(*info, cacheBytes, policy.safetyAvailableFraction));
}

std::uint64_t ComputeBurstBudget(const MemoryPolicy& policy, const std::optional<SystemMemoryInfo>& info,
                                 std::uint64_t cacheBytes) noexcept {
    const std::uint64_t normal = ComputeNormalBudget(policy, info, cacheBytes);
    std::uint64_t burst = 0;
    if (!info) {
        burst = policy.burstPolicy == BurstPolicy::Fixed ? policy.burstFixedBytes
                                                         : SaturatingAdd(policy.normalBudgetBytes, policy.normalBudgetBytes);
        return std::max(burst, normal);
    }
    const std::uint64_t redLine = AvailableCeiling(*info, cacheBytes, policy.safetyAvailableFraction);
    switch (policy.burstPolicy) {
        case BurstPolicy::Fixed:
            burst = std::min(policy.burstFixedBytes, redLine);
            break;
        case BurstPolicy::Unlimited:
            burst = redLine;
            break;
        case BurstPolicy::Auto:
        default:
            burst = std::min({Scale(info->totalPhysical, policy.autoTotalFraction),
                              AvailableCeiling(*info, cacheBytes, policy.autoAvailableFraction), redLine});
            break;
    }
    return std::max(burst, normal);
}

}  // namespace yaiv::core
