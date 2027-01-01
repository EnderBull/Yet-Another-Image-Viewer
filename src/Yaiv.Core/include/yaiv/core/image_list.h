// SPDX-License-Identifier: GPL-3.0-or-later
// Naturally sorted image list of one directory + boundary-aware navigation
// state machine.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/extension_filter.h"

namespace yaiv::core {

enum class NavCommand : std::int32_t {
    Next = 0,
    Previous = 1,
    First = 2,
    Last = 3,
};

enum class NavResult : std::int32_t {
    Moved = 0,    // current index changed
    AtStart = 1,  // already at the first image (Stop policy), index unchanged
    AtEnd = 2,    // already at the last image (Stop policy), index unchanged
    Empty = 3,    // list is empty
};

enum class BoundaryPolicy : std::int32_t {
    Stop = 0,  // default: stop at the ends (best for holding an arrow key through a time-lapse)
    Wrap = 1,  // wrap around
};

// Phase 4 (decision Q11): folder sort orders.
enum class SortKey : std::int32_t {
    NaturalName = 0,   // default: Windows Explorer logical order (IMG_2 < IMG_10)
    ModifiedTime = 1,  // last write time
    FileSize = 2,      // bytes
    // Phase 6 (decision Q21): normalised upper-case format badge
    // (FormatBadgeFromPath: "ARW" < "JPG" < "PNG"), natural name inside a format.
    Format = 3,
};

struct SortOrder {
    SortKey key = SortKey::NaturalName;
    bool descending = false;

    friend bool operator==(const SortOrder&, const SortOrder&) = default;
};

// Strict weak ordering of two entries under `order`. The primary key follows
// `descending`; ties (same time / size) always fall back to the ascending
// natural name order (then the full path), so the result is deterministic.
bool SortLess(const SortOrder& order, std::string_view pathA, const ImageFileInfo& infoA, std::string_view pathB,
              const ImageFileInfo& infoB);

// State machine:
//   Empty  --Assign(non-empty)--> Browsing(current = 0)
//   Browsing --Navigate--> Browsing (Moved | AtStart | AtEnd)
//   any    --Assign(empty)--> Empty
class ImageList {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    // Replaces the content. If `filter` is non-null and non-empty only matching
    // paths are kept. Exact duplicates are removed and the paths are ordered by
    // the current SortOrder (default: NaturalCompare of the file name, full
    // path as tie-break). Selects the first image (or none when empty).
    void Assign(std::vector<std::string> utf8Paths, const ExtensionFilter* filter = nullptr);
    // Phase 4: same, with the size / time of every path (parallel vectors;
    // missing infos count as 0) for the time / size sort orders.
    void Assign(std::vector<std::string> utf8Paths, std::vector<ImageFileInfo> infos,
                const ExtensionFilter* filter = nullptr);
    // Explicit collections supply their own ordering and unique paths.
    void AssignOrdered(std::vector<std::string> utf8Paths);
    void Clear() noexcept;

    std::size_t Size() const noexcept { return paths_.size(); }
    bool Empty() const noexcept { return paths_.empty(); }
    std::size_t CurrentIndex() const noexcept { return current_; }
    const std::string* Current() const noexcept;
    const std::string& PathAt(std::size_t index) const { return paths_.at(index); }
    const std::vector<std::string>& Paths() const noexcept { return paths_; }
    // Unique per assignment, even if the paths, sizes and timestamps match.
    // Sorting and removing items leave the remaining files in the same scan.
    std::uint64_t ScanId() const noexcept { return scanId_; }

    // Exact match first, then a case-insensitive match that also treats '/'
    // and '\\' as equivalent (Windows paths are case-insensitive).
    std::optional<std::size_t> IndexOf(std::string_view utf8Path) const;

    bool Select(std::size_t index) noexcept;
    bool SelectPath(std::string_view utf8Path);

    NavResult Navigate(NavCommand command) noexcept;

    BoundaryPolicy Policy() const noexcept { return policy_; }
    void SetPolicy(BoundaryPolicy policy) noexcept { policy_ = policy; }

    // Phase 4: re-sorts in place. The current image stays selected (its index
    // is relocated). Returns true when the order changed.
    bool SetSortOrder(const SortOrder& order);
    const SortOrder& GetSortOrder() const noexcept { return sort_; }
    const std::vector<ImageFileInfo>& Infos() const noexcept { return infos_; }

    // Phase 4 (delete to recycle bin): removes one entry. The selection stays
    // on the same index (= the next image), or the new last one when the last
    // was removed; none when the list becomes empty. Returns false for an
    // invalid index.
    bool Remove(std::size_t index);

private:
    void SortEntries();
    void Replace(std::vector<std::string> paths, std::vector<ImageFileInfo> infos);

    std::vector<std::string> paths_;
    std::vector<ImageFileInfo> infos_;  // parallel to paths_
    std::uint64_t scanId_ = 0;
    SortOrder sort_{};
    std::size_t current_ = npos;
    BoundaryPolicy policy_ = BoundaryPolicy::Stop;
};

}  // namespace yaiv::core
