// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::raw {

// Independent, in-process development of linear Foveon RGB. The stages follow
// the measurements recorded in docs/X3F与画廊.md: an edge-preserving colour
// base, luminance ratio reconstruction with the reciprocal dark-side gain, and
// detail extracted before the contrast gain is applied.
struct SppDevelopOptions {
    float contrast = 1.0f;   // 1 reproduces the measured 8/3 local contrast
    float sharpness = 1.0f;  // final detail amount; 0 removes the final pass
};

// The reciprocal dark-side branch measured from the reference developer.
// `contrast` is the effective expansion factor (8/3 at the neutral setting).
float SppContrastGain(float ratio, float contrast) noexcept;

bool DevelopFoveon(std::uint16_t* rgb, std::uint32_t width, std::uint32_t height,
                   const core::CancellationToken& cancel, const SppDevelopOptions& options = {});

}  // namespace yaiv::native::raw
