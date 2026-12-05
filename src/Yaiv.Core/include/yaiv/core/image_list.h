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

// State machine:
//   Empty  --Assign(non-empty)--> Browsing(current = 0)
//   Browsing --Navigate--> Browsing (Moved | AtStart | AtEnd)
//   any    --Assign(empty)--> Empty
class ImageList {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    // Replaces the content. If `filter` is non-null and non-empty only matching
    // paths are kept. Paths are ordered by NaturalCompare of their file name
    // (full path as tie-break) and exact duplicates are removed.
    // Selects the first image (or none when empty).
    void Assign(std::vector<std::string> utf8Paths, const ExtensionFilter* filter = nullptr);
    void Clear() noexcept;

    std::size_t Size() const noexcept { return paths_.size(); }
    bool Empty() const noexcept { return paths_.empty(); }
    std::size_t CurrentIndex() const noexcept { return current_; }
    const std::string* Current() const noexcept;
    const std::string& PathAt(std::size_t index) const { return paths_.at(index); }
    const std::vector<std::string>& Paths() const noexcept { return paths_; }

    // Exact match first, then a case-insensitive match that also treats '/'
    // and '\\' as equivalent (Windows paths are case-insensitive).
    std::optional<std::size_t> IndexOf(std::string_view utf8Path) const;

    bool Select(std::size_t index) noexcept;
    bool SelectPath(std::string_view utf8Path);

    NavResult Navigate(NavCommand command) noexcept;

    BoundaryPolicy Policy() const noexcept { return policy_; }
    void SetPolicy(BoundaryPolicy policy) noexcept { policy_ = policy; }

private:
    std::vector<std::string> paths_;
    std::size_t current_ = npos;
    BoundaryPolicy policy_ = BoundaryPolicy::Stop;
};

}  // namespace yaiv::core
