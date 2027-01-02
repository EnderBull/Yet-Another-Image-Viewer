// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

#include "yaiv/core/frame_buffer.h"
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

// 3x3 linear colour matrix, row-major: out[c] = sum_i matrix[c * 3 + i] * in[i].
// Foveon LibRaw output is not camera-calibrated, so the embedded camera JPEG
// is used as a scene-referred colour reference before the contrast stages.
struct SppColorMatrix {
    float value[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
};

bool FitPreviewColorMatrix(const std::uint16_t* rgb, std::uint32_t width, std::uint32_t height,
                           const core::FrameBuffer& preview, SppColorMatrix& matrix);
void ApplyColorMatrix(std::uint16_t* rgb, std::uint32_t width, std::uint32_t height,
                      const SppColorMatrix& matrix);

bool DevelopFoveon(std::uint16_t* rgb, std::uint32_t width, std::uint32_t height,
                   const core::CancellationToken& cancel, const SppDevelopOptions& options = {});

}  // namespace yaiv::native::raw
