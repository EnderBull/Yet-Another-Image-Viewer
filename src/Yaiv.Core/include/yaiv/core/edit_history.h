// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q13): multi-step undo / redo of the editor as a linear
// list of EditState snapshots (states are small: geometry, three sliders and
// the annotation list).
//   - Push records a new state after the current one and drops the redo branch;
//     pushing a state equal to the current one is a no-op.
//   - At most `limit` undo steps are kept (default 100): the oldest snapshots
//     are discarded first.
//   - IsDirty compares the current state with the last saved one (Reset /
//     MarkSaved), so undoing back to the saved state is clean again.
#pragma once

#include <cstddef>
#include <deque>

#include "yaiv/core/edit_model.h"

namespace yaiv::core {

class EditHistory {
public:
    static constexpr std::size_t kDefaultLimit = 100;

    explicit EditHistory(EditState initial = {}, std::size_t limit = kDefaultLimit);

    // New session: only `initial`, which is also the saved state.
    void Reset(const EditState& initial);
    // Returns false when `state` equals the current state (nothing recorded).
    bool Push(const EditState& state);
    bool Undo();
    bool Redo();

    bool CanUndo() const noexcept { return index_ > 0; }
    bool CanRedo() const noexcept { return index_ + 1 < states_.size(); }
    std::size_t UndoDepth() const noexcept { return index_; }
    std::size_t RedoDepth() const noexcept { return states_.size() - 1 - index_; }
    std::size_t Limit() const noexcept { return limit_; }

    const EditState& Current() const noexcept { return states_[index_]; }
    const EditState& Saved() const noexcept { return saved_; }
    bool IsDirty() const { return !(Current() == saved_); }
    void MarkSaved() { saved_ = Current(); }

private:
    std::deque<EditState> states_;
    std::size_t index_ = 0;
    std::size_t limit_ = kDefaultLimit;
    EditState saved_;
};

}  // namespace yaiv::core
