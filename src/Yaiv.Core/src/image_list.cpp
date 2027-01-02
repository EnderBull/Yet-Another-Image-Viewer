// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/image_list.h"

#include <algorithm>
#include <atomic>
#include <numeric>

#include "yaiv/core/gallery_model.h"
#include "yaiv/core/natural_sort.h"
#include "yaiv/core/utf8.h"

namespace yaiv::core {
namespace {

std::u32string FoldPathForCompare(std::string_view utf8Path) {
    std::u32string folded;
    folded.reserve(utf8Path.size());
    std::size_t pos = 0;
    while (pos < utf8Path.size()) {
        char32_t cp = DecodeUtf8(utf8Path, pos);
        if (cp == U'\\') {
            cp = U'/';
        }
        folded.push_back(SimpleCaseFold(cp));
    }
    return folded;
}

int NaturalByName(std::string_view a, std::string_view b) noexcept {
    const int byName = NaturalCompare(FileNamePart(a), FileNamePart(b));
    return byName != 0 ? byName : NaturalCompare(a, b);
}

template <typename T>
int Compare3(const T& a, const T& b) noexcept {
    return a < b ? -1 : (b < a ? 1 : 0);
}

}  // namespace

bool SortLess(const SortOrder& order, std::string_view pathA, const ImageFileInfo& infoA, std::string_view pathB,
              const ImageFileInfo& infoB) {
    int primary = 0;
    switch (order.key) {
        case SortKey::ModifiedTime: primary = Compare3(infoA.modifiedTime, infoB.modifiedTime); break;
        case SortKey::FileSize: primary = Compare3(infoA.size, infoB.size); break;
        case SortKey::Format: primary = FormatBadgeFromPath(pathA).compare(FormatBadgeFromPath(pathB)); break;
        case SortKey::NaturalName:
        default: primary = NaturalByName(pathA, pathB); break;
    }
    if (primary != 0) {
        return order.descending ? primary > 0 : primary < 0;
    }
    // Tie: ascending natural name, whatever the direction (stable, deterministic).
    return NaturalByName(pathA, pathB) < 0;
}

void ImageList::Assign(std::vector<std::string> utf8Paths, const ExtensionFilter* filter) {
    Assign(std::move(utf8Paths), {}, filter);
}

void ImageList::Assign(std::vector<std::string> utf8Paths, std::vector<ImageFileInfo> infos,
                       const ExtensionFilter* filter) {
    infos.resize(utf8Paths.size());
    std::vector<std::size_t> order;
    order.reserve(utf8Paths.size());
    for (std::size_t i = 0; i < utf8Paths.size(); ++i) {
        if (filter == nullptr || filter->Empty() || filter->Matches(utf8Paths[i])) {
            order.push_back(i);
        }
    }
    // Natural order first so exact duplicates become adjacent and are dropped.
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return NaturalByName(utf8Paths[a], utf8Paths[b]) < 0;
    });
    order.erase(std::unique(order.begin(), order.end(),
                            [&](std::size_t a, std::size_t b) { return utf8Paths[a] == utf8Paths[b]; }),
                order.end());
    std::vector<std::string> paths;
    std::vector<ImageFileInfo> kept;
    paths.reserve(order.size());
    kept.reserve(order.size());
    for (const std::size_t i : order) {
        paths.push_back(std::move(utf8Paths[i]));
        kept.push_back(infos[i]);
    }
    Replace(std::move(paths), std::move(kept));
    if (!(sort_ == SortOrder{})) {
        SortEntries();
    }
}

void ImageList::AssignOrdered(std::vector<std::string> utf8Paths) {
    std::vector<ImageFileInfo> infos(utf8Paths.size());
    Replace(std::move(utf8Paths), std::move(infos));
}

void ImageList::Replace(std::vector<std::string> paths, std::vector<ImageFileInfo> infos) {
    static std::atomic<std::uint64_t> nextScan{1};
    scanId_ = nextScan.fetch_add(1, std::memory_order_relaxed);
    paths_ = std::move(paths);
    infos_ = std::move(infos);
    current_ = paths_.empty() ? npos : 0;
}

void ImageList::Clear() noexcept {
    scanId_ = 0;
    paths_.clear();
    infos_.clear();
    current_ = npos;
}

void ImageList::SortEntries() {
    std::vector<std::size_t> order(paths_.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return SortLess(sort_, paths_[a], infos_[a], paths_[b], infos_[b]);
    });
    std::vector<std::string> paths;
    std::vector<ImageFileInfo> infos;
    paths.reserve(order.size());
    infos.reserve(order.size());
    for (const std::size_t i : order) {
        paths.push_back(std::move(paths_[i]));
        infos.push_back(infos_[i]);
    }
    paths_ = std::move(paths);
    infos_ = std::move(infos);
}

bool ImageList::SetSortOrder(const SortOrder& order) {
    if (order == sort_) {
        return false;
    }
    sort_ = order;
    if (paths_.empty()) {
        return true;
    }
    std::string currentPath = current_ < paths_.size() ? paths_[current_] : std::string();
    SortEntries();
    if (!currentPath.empty()) {
        for (std::size_t i = 0; i < paths_.size(); ++i) {
            if (paths_[i] == currentPath) {
                current_ = i;
                break;
            }
        }
    }
    return true;
}

bool ImageList::Remove(std::size_t index) {
    if (index >= paths_.size()) {
        return false;
    }
    paths_.erase(paths_.begin() + static_cast<std::ptrdiff_t>(index));
    infos_.erase(infos_.begin() + static_cast<std::ptrdiff_t>(index));
    if (paths_.empty()) {
        current_ = npos;
    } else if (current_ != npos && current_ > index) {
        --current_;
    } else if (current_ != npos && current_ >= paths_.size()) {
        current_ = paths_.size() - 1;
    }
    return true;
}

const std::string* ImageList::Current() const noexcept {
    return current_ < paths_.size() ? &paths_[current_] : nullptr;
}

std::optional<std::size_t> ImageList::IndexOf(std::string_view utf8Path) const {
    for (std::size_t i = 0; i < paths_.size(); ++i) {
        if (paths_[i] == utf8Path) {
            return i;
        }
    }
    const std::u32string wanted = FoldPathForCompare(utf8Path);
    for (std::size_t i = 0; i < paths_.size(); ++i) {
        if (FoldPathForCompare(paths_[i]) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

bool ImageList::Select(std::size_t index) noexcept {
    if (index >= paths_.size()) {
        return false;
    }
    current_ = index;
    return true;
}

bool ImageList::SelectPath(std::string_view utf8Path) {
    const auto index = IndexOf(utf8Path);
    return index.has_value() && Select(*index);
}

NavResult ImageList::Navigate(NavCommand command) noexcept {
    if (paths_.empty()) {
        return NavResult::Empty;
    }
    const std::size_t last = paths_.size() - 1;
    switch (command) {
        case NavCommand::Next:
            if (current_ >= last) {
                if (policy_ == BoundaryPolicy::Stop || paths_.size() == 1) {
                    return NavResult::AtEnd;
                }
                current_ = 0;
            } else {
                ++current_;
            }
            break;
        case NavCommand::Previous:
            if (current_ == 0) {
                if (policy_ == BoundaryPolicy::Stop || paths_.size() == 1) {
                    return NavResult::AtStart;
                }
                current_ = last;
            } else {
                --current_;
            }
            break;
        case NavCommand::First:
            if (current_ == 0) {
                return NavResult::AtStart;
            }
            current_ = 0;
            break;
        case NavCommand::Last:
            if (current_ == last) {
                return NavResult::AtEnd;
            }
            current_ = last;
            break;
        default:
            return current_ == 0 ? NavResult::AtStart : NavResult::AtEnd;  // unknown command: no-op
    }
    return NavResult::Moved;
}

}  // namespace yaiv::core
