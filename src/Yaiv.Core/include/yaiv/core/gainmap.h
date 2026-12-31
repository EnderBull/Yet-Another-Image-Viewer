// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: Ultra HDR / gain map JPEG support in pure C++20.
//
// Detection
//   - Android Ultra HDR v1: primary XMP (hdrgm:Version + GContainer:Directory
//     with a "GainMap" item) and an MPF directory; the gain map JPEG carries
//     hdrgm:* XMP and/or an ISO 21496-1 APP2 block.
//   - ISO 21496-1: APP2 "urn:iso:std:iso:ts:21496:-1" binary metadata in the
//     gain map image (the primary only carries the version).
//   - Apple (pre ISO) HDR gain maps: MPF secondary image whose XMP names the
//     "urn:com:apple:photo:2020:aux:hdrgainmap" auxiliary type (approximation:
//     HDR = SDR * (1 + (headroom - 1) * gain), headroom from XMP or 4.0).
//
// Composition (ISO 21496-1 / Ultra HDR, forward direction, SDR base):
//   G      = gain sample in [0,1] ^ (1 / gamma)
//   boost  = exp2(mix(gainMapMin, gainMapMax, G) * weight)     (log2 domain)
//   HDR    = (SDR + offsetSdr) * boost - offsetHdr               (linear)
// with weight = 1 (full alternate rendition; the renderer tone maps for SDR
// displays). The gain map may have any size (bilinear upsampling) and one or
// three channels. The SDR base is decoded to linear BT.709 by LinearRowReader
// (so a Display P3 base is handled through PackOptions::primaries) and the
// result is scaled so SDR white sits at the BT.2408 HDR reference white
// (203 nits) in scRGB — the convention of the whole HDR pipeline.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/jpeg_metadata.h"
#include "yaiv/core/pixel_pack.h"

namespace yaiv::core {

enum class GainmapFlavor : std::uint8_t {
    UltraHdrXmp = 0,  // hdrgm:* XMP
    Iso21496 = 1,     // ISO 21496-1 binary metadata
    Apple = 2,        // Apple aux:hdrgainmap (linear model, approximate)
};

struct GainmapMetadata {
    GainmapFlavor flavor = GainmapFlavor::UltraHdrXmp;
    // log2 values, per channel (single-channel maps replicate channel 0).
    std::array<float, 3> gainMapMin{0.0f, 0.0f, 0.0f};
    std::array<float, 3> gainMapMax{1.0f, 1.0f, 1.0f};
    std::array<float, 3> gamma{1.0f, 1.0f, 1.0f};
    std::array<float, 3> offsetSdr{1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
    std::array<float, 3> offsetHdr{1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
    float hdrCapacityMin = 0.0f;  // log2 (base headroom)
    float hdrCapacityMax = 1.0f;  // log2 (alternate headroom)
    bool baseIsHdr = false;       // backward direction: not composed (base shown as SDR)
    bool multiChannel = false;
    bool useBaseColorSpace = true;
    float appleHeadroom = 4.0f;   // Apple flavour: linear headroom
};

// hdrgm:* attributes / elements (rdf:Seq per channel) of an XMP packet.
// nullopt when hdrgm:Version or the mandatory GainMapMax / HDRCapacityMax are missing.
std::optional<GainmapMetadata> ParseHdrgmXmp(std::string_view xmp);
// ISO 21496-1 payload (bytes after the URN). nullopt when malformed / unsupported
// version, and for the 4-byte version-only block of a primary image.
std::optional<GainmapMetadata> ParseIso21496Metadata(const std::uint8_t* data, std::size_t size);
// Apple aux hdrgainmap XMP (secondary image). nullopt when not Apple.
std::optional<GainmapMetadata> ParseAppleGainmapXmp(std::string_view xmp);

// Cheap pre-check on the primary image: MPF with secondary images, hdrgm /
// GContainer XMP or an ISO block. False means "plain JPEG".
bool MayContainGainmap(const JpegMetadata& primary);

struct GainmapSource {
    std::size_t offset = 0;  // gain map JPEG stream inside the file buffer
    std::size_t length = 0;
    GainmapMetadata metadata;
    JpegMetadata image;      // the gain map JPEG's own markers (size, components, ...)
};

// Finds the gain map JPEG (MPF entries, then the GContainer directory, then
// the first JPEG after the primary EOI) and resolves its metadata (ISO 21496-1
// first, then hdrgm XMP of the gain map, then of the primary, then Apple).
// nullopt for ordinary JPEGs and for backward-direction (HDR base) files.
std::optional<GainmapSource> FindGainmap(const std::uint8_t* data, std::size_t size, const JpegMetadata& primary);

// Interleaved 8-bit gain map samples: 1 (grey), 3 (RGB) or 4 (RGBX) bytes / pixel.
struct GainmapImage {
    const std::uint8_t* data = nullptr;
    std::size_t stride = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t bytesPerPixel = 1;
    // Two-byte monochrome samples use native little endian, right aligned.
    std::uint32_t sampleBits = 8;
};

struct GainmapComposeOptions {
    float weight = 1.0f;  // 0 = SDR base, 1 = full HDR alternate
    // scRGB value of SDR white in the output (default: 203 nits / 80 nits).
    float sdrWhiteScRgb = kHdrReferenceWhiteNits / kScRgbWhiteNits;
    CancellationToken cancel{};
    unsigned maxWorkers = 1;
};

// Composes base (SDR) + gain map into RGBA16F premultiplied linear scRGB.
// `base` may be any PixelView (8-bit sRGB, 16-bit linear from an ICC transform,
// ...) described by `baseOptions`. Empty frame on invalid input / OOM.
PackResult ComposeGainmapHdr(const PixelView& base, const PackOptions& baseOptions, const GainmapImage& gainmap,
                             const GainmapMetadata& metadata, const GainmapComposeOptions& options = {});

// Peak brightness (relative to SDR white, linear) the metadata can produce at
// weight 1: exp2(max(gainMapMax)) roughly; used for diagnostics / tests.
float GainmapMaxBoost(const GainmapMetadata& metadata) noexcept;

}  // namespace yaiv::core
