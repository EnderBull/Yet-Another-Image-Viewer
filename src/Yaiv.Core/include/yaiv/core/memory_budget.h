// SPDX-License-Identifier: GPL-3.0-or-later
// System memory query + cache budget policy (decision Q8, revised):
//   * normal browsing cache : default 1.5 GiB (configurable);
//   * burst (arrow key held) cache, NO fixed 16 GiB ceiling:
//       Auto      (default) min(50 % of total RAM, 80 % of the memory available to the cache)
//       Fixed     user value (any size), still kept under the 85 % safety red line
//       Unlimited only the 85 % safety red line applies.
// "Memory available to the cache" = OS available physical memory + what the
// cache already holds (that memory would be available again if it was freed),
// so the budget does not collapse while the cache itself is filling up.
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace yaiv::core {

inline constexpr std::uint64_t kMiB = 1024ull * 1024ull;
inline constexpr std::uint64_t kGiB = 1024ull * kMiB;

struct SystemMemoryInfo {
    std::uint64_t totalPhysical = 0;      // bytes
    std::uint64_t availablePhysical = 0;  // bytes
};

// Windows: GlobalMemoryStatusEx. Linux: /proc/meminfo. nullopt when unknown.
std::optional<SystemMemoryInfo> QuerySystemMemory() noexcept;

// Parses the text of /proc/meminfo (MemTotal + MemAvailable, falling back to
// MemFree + Buffers + Cached on old kernels). nullopt when MemTotal is missing.
std::optional<SystemMemoryInfo> ParseProcMeminfo(std::string_view text) noexcept;

enum class BurstPolicy : std::int32_t {
    Auto = 0,
    Fixed = 1,
    Unlimited = 2,
};

struct MemoryPolicy {
    std::uint64_t normalBudgetBytes = 3 * kGiB / 2;  // 1.5 GiB
    BurstPolicy burstPolicy = BurstPolicy::Auto;
    std::uint64_t burstFixedBytes = 16 * kGiB;       // used by BurstPolicy::Fixed
    double autoTotalFraction = 0.50;                 // Auto: share of total RAM
    double autoAvailableFraction = 0.80;             // Auto: share of available RAM
    double safetyAvailableFraction = 0.85;           // red line for every mode
};

// floor((available + cacheBytes) * fraction), saturating.
std::uint64_t AvailableCeiling(const SystemMemoryInfo& info, std::uint64_t cacheBytes, double fraction) noexcept;

// Effective normal browsing budget (configured value, under the red line).
std::uint64_t ComputeNormalBudget(const MemoryPolicy& policy, const std::optional<SystemMemoryInfo>& info,
                                  std::uint64_t cacheBytes) noexcept;

// Effective burst budget; never smaller than the effective normal budget.
// Without system information Auto / Unlimited fall back to 2 x normal.
std::uint64_t ComputeBurstBudget(const MemoryPolicy& policy, const std::optional<SystemMemoryInfo>& info,
                                 std::uint64_t cacheBytes) noexcept;

}  // namespace yaiv::core
