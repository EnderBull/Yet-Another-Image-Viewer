// SPDX-License-Identifier: GPL-3.0-or-later
// HEIF / HEIC HDR gain map detection (iPhone HDR photos).
//
// Two layouts exist in the wild:
//   - ISO 21496-1 (iPhone 16 / iOS 18 and later): a 'tmap' derived image item
//     whose body is a 1-byte version (0) followed by the ISO 21496-1 gain map
//     metadata; its 'dimg' inputs name the SDR base item and the gain map
//     image item (auxC urn ... aux:hdrgainmap).
//   - Apple pre-ISO: an auxiliary image with auxC
//     "urn:com:apple:photo:2020:aux:hdrgainmap" plus XMP metadata
//     (HDRGainMapHeadroom) describing the gain map.
//
// The container walk only locates the gain map image item ID (for libheif's
// auxiliary image API) and its metadata (for core::ComposeGainmapHdr). No
// pixels are decoded here. Pure C++20, cross-platform, unit tested.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "yaiv/core/gainmap.h"

namespace yaiv::core {

enum class HeifGainmapSource : std::uint8_t {
    IsoTmap = 0,   // ISO 21496-1 metadata in a 'tmap' derived image item
    AppleXmp = 1,  // Apple aux:hdrgainmap + HDRGainMapHeadroom XMP
};

struct HeifGainmapInfo {
    HeifGainmapSource source = HeifGainmapSource::IsoTmap;
    std::uint32_t gainmapItemId = 0;  // item ID of the gain map picture (auxiliary image)
    GainmapMetadata metadata;
};

// Returns the gain map description of a HEIF/HEIC container, or nullopt when
// the file carries no HDR gain map (plain SDR HEIC, 10-bit PQ / HLG HEIC, ...).
std::optional<HeifGainmapInfo> FindHeifGainmap(const std::uint8_t* data, std::size_t size);

}  // namespace yaiv::core
