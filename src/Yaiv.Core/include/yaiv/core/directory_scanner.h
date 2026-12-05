// SPDX-License-Identifier: GPL-3.0-or-later
// Non-recursive, error-tolerant directory scan used when an image or a folder
// is opened. Uses std::filesystem only (cross-platform).
#pragma once

#include <cstdint>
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

struct ScanResult {
    ScanStatus status = ScanStatus::NotFound;
    std::string directory;           // UTF-8, absolute
    std::vector<std::string> files;  // UTF-8, absolute, unsorted
    std::string selectedPath;        // the opened file, or empty for a folder
};

// `utf8Target` may be an image file (its directory is scanned and the file is
// selected) or a directory (scanned, nothing selected -> caller picks first).
// Never throws filesystem errors; unreadable entries are skipped.
ScanResult ScanImageTarget(std::string_view utf8Target, const ExtensionFilter& filter);

}  // namespace yaiv::core
