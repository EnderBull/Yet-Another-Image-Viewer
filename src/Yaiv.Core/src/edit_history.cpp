// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/edit_history.h"

#include <utility>

namespace yaiv::core {

EditHistory::EditHistory(EditState initial, std::size_t limit) : limit_(limit == 0 ? 1 : limit) {
    Reset(initial);
}

void EditHistory::Reset(const EditState& initial) {
    states_.clear();
    states_.push_back(initial);
    index_ = 0;
    saved_ = initial;
}

bool EditHistory::Push(const EditState& state) {
    if (state == Current()) {
        return false;
    }
    // A new edit after some undos replaces the redo branch.
    states_.erase(states_.begin() + static_cast<std::ptrdiff_t>(index_ + 1), states_.end());
    states_.push_back(state);
    ++index_;
    while (index_ > limit_) {
        states_.pop_front();
        --index_;
    }
    return true;
}

bool EditHistory::Undo() {
    if (!CanUndo()) {
        return false;
    }
    --index_;
    return true;
}

bool EditHistory::Redo() {
    if (!CanRedo()) {
        return false;
    }
    ++index_;
    return true;
}

}  // namespace yaiv::core
