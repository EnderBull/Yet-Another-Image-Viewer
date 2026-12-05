// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/image_list.h"

#include <algorithm>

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

}  // namespace

void ImageList::Assign(std::vector<std::string> utf8Paths, const ExtensionFilter* filter) {
    if (filter != nullptr && !filter->Empty()) {
        std::erase_if(utf8Paths, [filter](const std::string& p) { return !filter->Matches(p); });
    }
    std::sort(utf8Paths.begin(), utf8Paths.end(), [](const std::string& a, const std::string& b) {
        const int byName = NaturalCompare(FileNamePart(a), FileNamePart(b));
        if (byName != 0) {
            return byName < 0;
        }
        return NaturalCompare(a, b) < 0;
    });
    utf8Paths.erase(std::unique(utf8Paths.begin(), utf8Paths.end()), utf8Paths.end());
    paths_ = std::move(utf8Paths);
    current_ = paths_.empty() ? npos : 0;
}

void ImageList::Clear() noexcept {
    paths_.clear();
    current_ = npos;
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
