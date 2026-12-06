// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4 (decision Q12): metadata for the info drawer and the status bar's
// colour profile label, read with a handful of small random reads (never the
// whole file, never the pixel data — a 6 GB PSB costs a few KiB):
//
//   JPEG            APP1 Exif / XMP (Ultra HDR hdrgm), APP2 ICC chunks / ISO 21496-1, SOF precision
//   TIFF + RAW      IFD0 -> Exif / GPS IFDs, ICC tag 34675, BitsPerSample / SampleFormat
//                   (DNG NEF NRW CR2 ARW SRF SR2 PEF SRW ORF RW2 3FR IIQ ERF KDC MRW RWL ...)
//   CR3             moov/uuid(Canon) CMT1 (IFD0) + CMT2 (Exif IFD) + CMT4 (GPS IFD)
//   RAF             the embedded JPEG's APP1 Exif
//   PNG             IHDR depth, eXIf, cICP, sRGB, iCCP (name only: profile data is deflated)
//   WebP            VP8X / EXIF / ICCP chunks
//   HEIF / AVIF     meta: iinf (Exif item, ISO 'tmap' gain map), iloc, ipco colr (nclx / ICC),
//                   pixi depth, auxC (Apple HDR gain map)
//   JPEG XL         container Exif box; codestream ImageMetadata (bit depth, colour
//                   encoding, tone-mapping intensity target)
//   PSD / PSB       header depth, resources 0x040F (ICC) and 0x0422 (Exif)
//   FITS            header cards (see fits_metadata.h)
//
// Serialised for the C ABI as "key\tvalue\n" lines (UTF-8, values sanitised):
//   container, color.profile, color.icc, color.space, color.transfer,
//   color.bit_depth, hdr.kind, hdr.intensity_nits,
//   exif.make / model / lens / datetime / exposure / fnumber / iso / focal /
//   focal35 / bias / wb / metering / program / flash / gps / gps_lat / gps_lon /
//   altitude / software,
//   fits.object / telescope / instrument / exposure / filter / gain / offset /
//   ccd_temp / set_temp / date_obs / bayer / bitpix / size / binning / focal / ra / dec
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yaiv/core/exif_reader.h"
#include "yaiv/core/fits_metadata.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/raw_preview_extractor.h"

namespace yaiv::core {

// ---- JPEG XL codestream header -------------------------------------------------------

struct JxlHeaderInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t bitsPerSample = 8;
    bool floatSamples = false;
    std::uint32_t extraChannels = 0;
    bool hasAlpha = false;
    bool xybEncoded = false;
    bool wantIcc = false;          // colour encoding is an embedded (compressed) ICC profile
    std::uint32_t colorSpace = 0;  // 0 RGB, 1 grey, 2 XYB, 3 unknown
    std::uint32_t whitePoint = 1;  // 1 D65, 2 custom, 10 E, 11 DCI
    std::uint32_t primaries = 1;   // 1 sRGB, 2 custom, 9 BT.2100, 11 P3
    std::uint32_t transfer = 13;   // 1 709, 2 unknown, 8 linear, 13 sRGB, 16 PQ, 17 DCI, 18 HLG; 0 = gamma
    double gamma = 0.0;            // when transfer == 0
    float intensityTargetNits = 255.0f;
};

// Parses SizeHeader + ImageMetadata of a naked codestream (starts with FF 0A).
// nullopt when the bytes are not a codestream or end before the colour encoding.
std::optional<JxlHeaderInfo> ParseJxlCodestreamHeader(const std::uint8_t* data, std::size_t size);

// ---- metadata ---------------------------------------------------------------------

struct ColorInfo {
    std::string iccDescription;     // ICC 'desc' (or a specific PNG iCCP name)
    bool iccEmbedded = false;       // an ICC profile is present (described or not)
    std::optional<CicpInfo> cicp;   // PNG cICP / HEIF nclx
    std::string space;              // "srgb", "display-p3", "dci-p3", "bt2020", "adobe-rgb", "linear", "xyb", ...
    std::string transfer;           // "srgb", "bt709", "linear", "pq", "hlg", "gamma2.2", ...
    std::uint32_t bitsPerSample = 0;  // 0 = unknown
    bool floatSamples = false;
    bool gainMap = false;           // Ultra HDR / ISO 21496-1 / Apple HDR gain map
    float intensityTargetNits = 0.0f;
};

struct ImageMetadata {
    ImageContainer container = ImageContainer::Unknown;
    std::string containerName;  // "JPEG", "PNG", "DNG", "CR3", "PSB", ...
    bool raw = false;           // camera RAW (by extension / container)
    ExifData exif;
    FitsHeader fits;
    ColorInfo color;
};

// `extensionHint` (e.g. "nef", no dot) refines RAW detection; content decides the rest.
ImageMetadata ReadImageMetadata(IByteSource& source, std::string_view extensionHint = {});
ImageMetadata ReadImageMetadataFile(std::string_view utf8Path);

// Ordered key / value pairs (see the header comment); empty values are omitted.
std::vector<std::pair<std::string, std::string>> MetadataEntries(const ImageMetadata& metadata);
// "key\tvalue\n" lines; tabs / newlines / control characters in values are replaced.
std::string SerializeMetadata(const ImageMetadata& metadata);

// True for the camera RAW extensions handled by the RAW pipeline ("nef", "cr3", ...).
bool IsRawExtension(std::string_view lowerCaseExtension) noexcept;

}  // namespace yaiv::core
