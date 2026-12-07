// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decisions Q19 / Q21 / Q22): thumbnail gallery model.
//
//   - FormatBadgeFromPath: short upper-case format badge of a file ("JPG",
//     "ARW", "TIFF", "FITS", ...), also the key of the YAIV_SORT_FORMAT order;
//   - BuildGalleryEntries: one gallery card per file, or — when RAW+JPG
//     combining is on — one card for a camera RAW and the JPEG with the same
//     case-insensitive stem in the same folder ("RAW+JPG": copy / move / delete
//     / rename act on both files, the thumbnail is decoded from the JPEG);
//     optional grouping by badge with an independent collapsed state per group.
// Pure C++20, no I/O.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/image_list.h"

namespace yaiv::core {

// Badge of a combined RAW + JPEG card (and its group key).
inline constexpr std::string_view kRawJpgBadge = "RAW+JPG";

// "C:/a/IMG_1.jpeg" -> "JPG", ".tif" -> "TIFF", ".fts" -> "FITS", ".nef" -> "NEF".
// Unknown extensions are upper-cased as is (ASCII); no extension -> "FILE".
std::string FormatBadgeFromPath(std::string_view utf8Path);

// Camera RAW (any extension known to the RAW pipeline, see IsRawExtension).
bool IsCameraRawPath(std::string_view utf8Path);
// JPEG family: jpg / jpeg / jpe / jfif.
bool IsJpegPath(std::string_view utf8Path);

struct GalleryItem {
    std::string path;     // UTF-8, absolute
    ImageFileInfo info;   // size / modified time (from the folder scan)
};

struct GalleryEntry {
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    std::string primaryPath;     // the file itself; RAW of a RAW+JPG pair
    std::string companionPath;   // JPEG of a pair, empty otherwise
    std::string thumbnailPath;   // file to decode the card from (the JPEG of a pair)
    std::string badge;           // FormatBadgeFromPath, or kRawJpgBadge
    std::size_t primaryIndex = npos;    // index into the input items
    std::size_t companionIndex = npos;  // npos when not a pair
    std::size_t groupIndex = npos;      // index into GalleryModel::groups (npos without grouping)
    ImageFileInfo info;          // primary's info (sort key)
    std::uint64_t totalSize = 0; // primary + companion bytes

    bool IsPair() const noexcept { return companionIndex != npos; }
};

struct GalleryGroup {
    std::string key;                 // badge, e.g. "ARW", "RAW+JPG"
    std::size_t first = 0;           // first entry of the group (entries are group-major)
    std::size_t totalCount = 0;      // entries in the group (collapsed or not)
    bool collapsed = false;
    std::vector<std::size_t> entryIndices;  // first .. first + totalCount - 1, in display order
};

struct GalleryModel {
    std::vector<GalleryEntry> entries;  // display order (group-major when grouped)
    std::vector<GalleryGroup> groups;   // empty when not grouped
};

struct GalleryOptions {
    bool combineRawJpg = false;
    SortOrder sort{};
    bool groupByFormat = false;
    // Group keys that start collapsed (compared case-insensitively).
    std::vector<std::string> collapsedFormats;
};

// Pairs, sorts (SortLess on the primary file; the badge for SortKey::Format)
// and groups the items. Groups are ordered by key (ascending; descending when
// sorting by format descending); entries keep the sort order inside a group.
GalleryModel BuildGalleryEntries(const std::vector<GalleryItem>& items, const GalleryOptions& options);

// Signature from the specification: same as above.
GalleryModel BuildGalleryEntries(const std::vector<GalleryItem>& items, bool combineRawJpg, SortKey sortKey,
                                 bool descending, bool groupByFormat,
                                 const std::vector<std::string>& collapsedFormats);

}  // namespace yaiv::core
