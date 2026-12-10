// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

#include "yaiv/core/fits_stretch.h"
#include "yaiv/core/pixel_pack.h"

namespace yaiv::native::codecs {

inline std::uint32_t AstroPreviewFactor(std::uint32_t width, std::uint32_t height,
                                        const core::DecodeRequest& request) {
    if (request.quality != core::QualityTier::Preview) {
        return 1;
    }
    const auto [w, h] = core::FitWithin(width, height, request.maxWidth, request.maxHeight);
    return std::max(1u, std::min(width / w, height / h));
}

// Shell thumbnails only: keep a grid several times denser than the final
// bitmap so normal binning can still preserve small features and suppress noise.
inline std::uint32_t AstroThumbnailStep(std::uint32_t width, std::uint32_t height,
                                        const core::DecodeRequest& request) {
    return std::max(1u, AstroPreviewFactor(width, height, request) / 4);
}

// Convert directly to the working size, keeping the original range for STF/linear
// display. Accumulate each box in the same row order as core::BinPlanes.
template <class ReadSample, class PrepareRow>
bool ReadAstroPixels(core::FitsPlanes& planes, std::uint32_t factor, core::FitsRenderOptions& options,
                     ReadSample sample, PrepareRow prepare) {
    const std::uint32_t width = planes.width;
    const std::uint32_t height = planes.height;
    planes.width = width / factor;
    planes.height = height / factor;
    planes.data.resize(planes.PlaneSize() * planes.channels);
    const std::size_t sourcePlane = static_cast<std::size_t>(width) * height;
    float lo = std::numeric_limits<float>::max();
    float hi = std::numeric_limits<float>::lowest();
    const auto finiteSample = [&](std::size_t index) {
        const float value = sample(index);
        if (std::isfinite(value)) {
            lo = std::min(lo, value);
            hi = std::max(hi, value);
            return value;
        }
        return 0.0f;
    };
    const float inverseArea = 1.0f / (static_cast<float>(factor) * factor);
    for (std::uint32_t c = 0; c < planes.channels; ++c) {
        const std::size_t base = c * sourcePlane;
        float* output = planes.data.data() + c * planes.PlaneSize();
        for (std::uint32_t y = 0; y < planes.height; ++y) {
            if (options.cancel.IsCancelled()) {
                return false;
            }
            for (std::uint32_t yy = 0; yy < factor; ++yy) {
                const std::size_t row = base + static_cast<std::size_t>(y * factor + yy) * width;
                if (!prepare(row, width)) {
                    return false;
                }
                if (factor == 1) {
                    for (std::uint32_t x = 0; x < width; ++x) {
                        output[x] = sample(row + x);
                        if (std::isfinite(output[x])) {
                            lo = std::min(lo, output[x]);
                            hi = std::max(hi, output[x]);
                        }
                    }
                    continue;
                }
                for (std::uint32_t x = 0; x < planes.width; ++x) {
                    float sum = output[x];
                    for (std::uint32_t xx = 0; xx < factor; ++xx) {
                        sum += finiteSample(row + x * factor + xx);
                    }
                    output[x] = sum;
                }
                for (std::uint32_t x = planes.width * factor; x < width; ++x) {
                    finiteSample(row + x);
                }
            }
            if (factor != 1) {
                for (std::uint32_t x = 0; x < planes.width; ++x) {
                    output[x] *= inverseArea;
                }
            }
            output += planes.width;
        }
        for (std::uint32_t y = planes.height * factor; y < height; ++y) {
            const std::size_t row = base + static_cast<std::size_t>(y) * width;
            if (options.cancel.IsCancelled() || !prepare(row, width)) {
                return false;
            }
            for (std::uint32_t x = 0; x < width; ++x) {
                finiteSample(row + x);
            }
        }
    }
    options.originalRange = {lo, hi};
    return true;
}

template <class ReadSample>
bool ReadAstroPixels(core::FitsPlanes& planes, std::uint32_t factor, core::FitsRenderOptions& options,
                     ReadSample sample) {
    return ReadAstroPixels(planes, factor, options, sample, [](std::size_t, std::uint32_t) { return true; });
}

}  // namespace yaiv::native::codecs
