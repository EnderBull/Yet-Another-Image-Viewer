// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q6): original-file safety rules of the editor.
//
//   Overwritable plain raster formats: jpg / jpeg / jpe / jfif / png / webp /
//   bmp / dib / tif / tiff — "Save as" and (after a confirmation in the UI)
//   "Overwrite original" are both allowed.
//   Everything else is export-only: camera RAW (arw, cr2, cr3, nef, nrw, dng,
//   raf, orf, rw2, pef, srw, x3f, ...), psd / psb, fits / fit / fts, svg, ico,
//   gif, heic / heif / hif, avif, jxl, jxr / wdp / hdp, and any unknown
//   extension (safe default). Animated pictures are export-only too (the
//   caller knows whether the decoded picture is animated).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace yaiv::core {

enum class SourceSavePolicy : std::int32_t {
    Overwritable = 0,
    ExportOnly = 1,
};

enum class ExportFormat : std::int32_t {
    Jpeg = 0,  // SDR JPEG, or Ultra HDR JPEG (gain map) in HDR mode
    Png = 1,   // SDR 8-bit PNG, or 16-bit BT.2100 PQ PNG (cICP 9/16/0/1) in HDR mode
    Webp = 2,  // SDR only
    Tiff = 3,  // SDR only
    Bmp = 4,   // SDR only (pure C++20 writer)
    Jxl = 5,   // SDR 8-bit, or 16-bit PQ in HDR mode
    Avif = 6,  // reserved: needs an AV1 encoder (not in the current vcpkg build)
};

inline constexpr std::int32_t kExportFormatCount = 7;

// Lower-case extension without the dot ("JPG" / ".jpg" accepted).
bool IsOverwritableExtension(std::string_view extension);
// True for camera RAW / layered / scientific / vector / multi-image sources
// (the professional formats the UI names in its "protected" hint).
// (Camera RAW detection itself is image_metadata.h's IsRawExtension.)
bool IsProtectedSourceExtension(std::string_view extension);

SourceSavePolicy ClassifySourcePath(std::string_view utf8Path);
inline bool IsOverwritablePath(std::string_view utf8Path) {
    return ClassifySourcePath(utf8Path) == SourceSavePolicy::Overwritable;
}

// "jpg", "png", "webp", "tiff", "bmp", "jxl", "avif".
std::string_view ExportFormatExtension(ExportFormat format) noexcept;
bool IsValidExportFormat(std::int32_t value) noexcept;
// Formats that can carry an HDR rendition (HDR export mode).
bool ExportFormatSupportsHdr(ExportFormat format) noexcept;
bool ExportFormatSupportsAlpha(ExportFormat format, bool hdr) noexcept;
bool ExportFormatIsLossy(ExportFormat format) noexcept;

// Format written when the original is overwritten (keeps the file type);
// nullopt for export-only sources.
std::optional<ExportFormat> OverwriteFormatForPath(std::string_view utf8Path);

// Export format implied by a destination path's extension, if any.
std::optional<ExportFormat> ExportFormatForPath(std::string_view utf8Path);

// "IMG_0001.CR3" + Jpeg -> "IMG_0001_edited.jpg" (file name only, UTF-8).
std::string SuggestEditedFileName(std::string_view utf8FileName, ExportFormat format);

// True when both UTF-8 paths name the same existing file (case / separator /
// hard link aware through std::filesystem::equivalent), or are lexically
// identical after normalisation.
bool PathsReferToSameFile(std::string_view utf8A, std::string_view utf8B);

}  // namespace yaiv::core
