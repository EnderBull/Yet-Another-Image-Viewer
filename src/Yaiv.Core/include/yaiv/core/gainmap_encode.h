// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q14): Ultra HDR / ISO 21496-1 gain map ENCODING, the
// inverse of gainmap.h.
//
//   1. ComputeGainmap: HDR scRGB + the 8-bit sRGB SDR base actually stored in
//      the file -> log2 gain map (1 or 3 channels, optionally downscaled) and
//      GainmapMetadata such that gainmap.h's ComposeGainmapHdr rebuilds the
//      HDR rendition:
//          boost = (HDR / sdrWhite + offsetHdr) / (SDR + offsetSdr)
//          g     = ((log2(boost) - gainMapMin) / (gainMapMax - gainMapMin)) ^ gamma
//   2. Metadata serialisation: hdrgm:* XMP (gain map image), GContainer
//      directory XMP (primary image), ISO 21496-1 binary payload.
//   3. AssembleUltraHdrJpeg: primary JPEG + gain map JPEG (both plain streams
//      from any JPEG encoder) -> one Ultra HDR v1 file:
//        primary:  SOI, APP1 Exif (optional), APP1 XMP (hdrgm:Version +
//                  Container:Directory), APP2 ISO 21496-1 version block,
//                  APP2 MPF (2 images), original segments...
//        gain map: SOI, APP1 XMP (hdrgm:*), APP2 ISO 21496-1 metadata, ...
//      APP0 (JFIF) / APP1 segments of the input streams are dropped.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "yaiv/core/color_transfer.h"
#include "yaiv/core/edit_pipeline.h"
#include "yaiv/core/gainmap.h"

namespace yaiv::core {

struct GainmapEncodeOptions {
    std::uint32_t downscale = 2;     // gain map = picture / downscale per axis (1..16)
    bool multiChannel = false;       // false: one luminance gain channel
    float gamma = 1.0f;
    float offsetSdr = 1.0f / 64.0f;
    float offsetHdr = 1.0f / 64.0f;
    // scRGB value of SDR white in the HDR input (the convention of the decoder).
    float sdrWhiteScRgb = kHdrReferenceWhiteNits / kScRgbWhiteNits;
};

struct GainmapEncodeResult {
    bool ok = false;
    GainmapMetadata metadata;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channels = 1;      // 1 or 3, interleaved
    std::vector<std::uint8_t> pixels;
};

// `hdr`: scRGB FloatImage. `sdrRgb`: the SDR base exactly as it will be
// decoded, interleaved 8-bit sRGB with `sdrChannels` (3 or 4) channels.
GainmapEncodeResult ComputeGainmap(const FloatImage& hdr, const std::uint8_t* sdrRgb, std::size_t sdrStride,
                                   std::uint32_t sdrChannels, const GainmapEncodeOptions& options = {});

// rdf:Description with hdrgm:* (Version 1.0) for the gain map image.
std::string BuildGainmapXmp(const GainmapMetadata& metadata);
// Primary image XMP: hdrgm:Version + Container:Directory (Primary, GainMap of
// `gainmapLength` bytes).
std::string BuildPrimaryXmp(std::size_t gainmapLength);
// ISO 21496-1 payload (without the URN), common denominator form.
std::vector<std::uint8_t> BuildIso21496Payload(const GainmapMetadata& metadata);

// One APPn / COM segment for InsertJpegSegments: marker byte (0xE0..0xEF,
// 0xFE) and body (without the length field, <= 65533 bytes).
struct JpegSegment {
    std::uint8_t marker = 0xE1;
    std::vector<std::uint8_t> body;
};

// Returns `jpeg` with its leading APP0 / APP1 segments removed and `segments`
// inserted right after SOI. Empty on malformed input or an oversized body.
std::vector<std::uint8_t> InsertJpegSegments(const std::vector<std::uint8_t>& jpeg,
                                             const std::vector<JpegSegment>& segments);

// APP1 Exif body ("Exif\0\0" + TIFF block).
std::vector<std::uint8_t> ExifSegmentBody(const std::vector<std::uint8_t>& tiff);

// Builds the Ultra HDR file. `exifTiff` (TIFF block, may be empty) goes into
// the primary image. Empty on malformed input.
std::vector<std::uint8_t> AssembleUltraHdrJpeg(const std::vector<std::uint8_t>& primaryJpeg,
                                               const std::vector<std::uint8_t>& gainmapJpeg,
                                               const GainmapMetadata& metadata,
                                               const std::vector<std::uint8_t>& exifTiff = {});

}  // namespace yaiv::core
