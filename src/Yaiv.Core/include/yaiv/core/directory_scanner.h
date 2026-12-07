// SPDX-License-Identifier: GPL-3.0-or-later
// Non-recursive, error-tolerant directory scan used when an image or a folder
// is opened. Uses std::filesystem only (cross-platform).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "yaiv/core/extension_filter.h"

namespace yaiv::core {

enum class ScanStatus : std::int32_t {
    Ok = 0,
    NotFound = 1,     // target does not exist
    Unsupported = 2,  // target is a file whose extension is not supported
    Empty = 3,        // target is a directory without supported images
    IoError = 4,      // directory could not be enumerated
};

// Phase 4: cheap per-file facts captured while enumerating (on Windows the
// directory iterator already holds them, no extra I/O), used by the
// modified-time / file-size sort orders. 0 when unknown.
struct ImageFileInfo {
    std::uint64_t size = 0;
    // Phase 6: nanoseconds since the Unix epoch (UTC), converted from the file
    // clock (FILETIME on Windows) so it can be handed out as yaiv_list_get_item_meta.
    std::int64_t modifiedTime = 0;

    friend bool operator==(const ImageFileInfo&, const ImageFileInfo&) = default;
};

// Phase 6: file clock time -> nanoseconds since the Unix epoch (UTC), and back.
std::int64_t FileTimeToUnixNs(std::filesystem::file_time_type time) noexcept;
std::filesystem::file_time_type UnixNsToFileTime(std::int64_t unixNs) noexcept;

struct ScanResult {
    ScanStatus status = ScanStatus::NotFound;
    std::string directory;           // UTF-8, absolute
    std::vector<std::string> files;  // UTF-8, absolute, unsorted
    std::vector<ImageFileInfo> infos;  // Phase 4: parallel to `files` (same size)
    std::string selectedPath;        // the opened file, or empty for a folder
};

// `utf8Target` may be an image file (its directory is scanned and the file is
// selected) or a directory (scanned, nothing selected -> caller picks first).
// Never throws filesystem errors; unreadable entries are skipped.
ScanResult ScanImageTarget(std::string_view utf8Target, const ExtensionFilter& filter);

}  // namespace yaiv::core
