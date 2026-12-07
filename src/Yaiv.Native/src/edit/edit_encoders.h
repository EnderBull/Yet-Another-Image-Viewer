// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decisions Q6 / Q14): export encoders of the editor.
//
//   HDR mode (source picture is HDR):
//     JPEG -> Ultra HDR JPEG: tone mapped SDR base (libjpeg-turbo) + gain map
//             computed against the DECODED base (so JPEG error is partly
//             compensated) + ISO 21496-1 / hdrgm XMP / MPF (gainmap_encode.h)
//     PNG  -> 16-bit BT.2100 PQ, BT.2020 primaries, cICP 9/16/0/1 (libpng)
//     JXL  -> 16-bit PQ BT.2020 (libjxl), intensity target 10000 nits
//   SDR mode (HDR sources tone mapped with the viewer's shoulder curve):
//     JPEG (libjpeg-turbo), PNG 8-bit + sRGB chunk (libpng), WebP (libwebp,
//     quality 100 = lossless), TIFF 8-bit Deflate (libtiff), BMP (Yaiv.Core),
//     JXL 8-bit sRGB (libjxl).
//   EXIF (prepared TIFF block): JPEG APP1, PNG eXIf, WebP EXIF chunk (mux),
//   JXL Exif box. TIFF output does not carry EXIF yet.
// Every codec is optional (YAIV_HAVE_*), exactly like the decoders; BMP is
// always available. Platform neutral (no Win32).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "yaiv/core/edit_pipeline.h"
#include "yaiv/core/save_policy.h"

namespace yaiv::native::edit {

enum class EncodeStatus : std::int32_t {
    Ok = 0,
    Unsupported = 1,
    OutOfMemory = 2,
    Failed = 3,
};

struct ExportJob {
    core::ExportFormat format = core::ExportFormat::Jpeg;
    bool hdr = false;                       // write the HDR rendition (hdrContent must be set)
    bool hdrContent = false;                // image is HDR scRGB (203 nit white); SDR modes tone map it
    int quality = 90;                       // 1..100
    std::uint32_t gainmapDownscale = 2;     // Ultra HDR
    const core::FloatImage* image = nullptr;
    std::vector<std::uint8_t> exif;         // prepared EXIF TIFF block (may be empty)
};

struct EncodeOutcome {
    EncodeStatus status = EncodeStatus::Failed;
    std::vector<std::uint8_t> bytes;
    std::string message;
};

// What this build can write.
bool ExportFormatAvailable(core::ExportFormat format, bool hdr) noexcept;

EncodeOutcome EncodeExport(const ExportJob& job);

}  // namespace yaiv::native::edit
