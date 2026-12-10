// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {

// Log2 histogram over [2^-8, 2^12), with 1/16 stop bins and an overflow bin.
class HdrPeakHistogram {
public:
    static std::uint16_t Bin(float value) noexcept {
        if (!(value > 0.0f)) {
            return 0;
        }
        if (value >= 4096.0f) {
            return kBins;
        }
        const float log = std::log2(value);
        const auto bin = static_cast<int>(std::floor((log - static_cast<float>(kMinLog)) * kBinsPerStop));
        return static_cast<std::uint16_t>(std::clamp(bin, 0, kBins));
    }

    void Add(std::uint16_t bin) noexcept {
        ++histogram_[bin];
        ++count_;
    }

    void Merge(const HdrPeakHistogram& other) noexcept {
        for (std::size_t i = 0; i < histogram_.size(); ++i) {
            histogram_[i] += other.histogram_[i];
        }
        count_ += other.count_;
    }

    std::uint64_t Count() const noexcept { return count_; }

    float PeakNits() const noexcept {
        if (!count_) {
            return 0.0f;
        }
        const auto target = count_ - count_ / 2000;  // 99.95th percentile.
        std::uint64_t cumulative = 0;
        for (int bin = 0; bin <= kBins; ++bin) {
            cumulative += histogram_[bin];
            if (cumulative >= target) {
                const float upper = std::exp2(static_cast<float>(kMinLog) + static_cast<float>(bin + 1) / kBinsPerStop);
                return upper * kScRgbWhiteNits;
            }
        }
        return std::exp2(static_cast<float>(kMaxLog)) * kScRgbWhiteNits;
    }

private:
    static constexpr int kMinLog = -8;
    static constexpr int kMaxLog = 12;
    static constexpr int kBinsPerStop = 16;
    static constexpr int kBins = (kMaxLog - kMinLog) * kBinsPerStop;
    std::array<std::uint64_t, kBins + 1> histogram_{};
    std::uint64_t count_ = 0;
};

}  // namespace yaiv::core
