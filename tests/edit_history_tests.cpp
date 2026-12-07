// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5: undo / redo stack of the editor (decision Q13).
#include "test_harness.h"
#include "yaiv/core/edit_history.h"

using namespace yaiv::core;

namespace {

EditState WithBrightness(float b) {
    EditState s;
    s.brightness = b;
    return s;
}

}  // namespace

TEST_CASE("EditHistory: push / undo / redo walk the snapshots") {
    EditHistory h;
    CHECK(!h.CanUndo());
    CHECK(!h.CanRedo());
    CHECK(!h.IsDirty());
    CHECK(h.Push(WithBrightness(0.1f)));
    CHECK(h.Push(WithBrightness(0.2f)));
    CHECK(h.Push(WithBrightness(0.3f)));
    CHECK_EQ(h.UndoDepth(), std::size_t{3});
    CHECK(h.IsDirty());
    CHECK(h.Undo());
    CHECK_NEAR(h.Current().brightness, 0.2f, 0);
    CHECK(h.CanRedo());
    CHECK(h.Undo());
    CHECK(h.Undo());
    CHECK(!h.Undo());
    CHECK(h.Current() == EditState{});
    CHECK(!h.IsDirty());  // back at the saved (initial) state
    CHECK(h.Redo());
    CHECK(h.Redo());
    CHECK_NEAR(h.Current().brightness, 0.2f, 0);
    CHECK_EQ(h.RedoDepth(), std::size_t{1});
}

TEST_CASE("EditHistory: equal states are not recorded") {
    EditHistory h;
    CHECK(!h.Push(EditState{}));
    CHECK(h.Push(WithBrightness(0.5f)));
    CHECK(!h.Push(WithBrightness(0.5f)));
    CHECK_EQ(h.UndoDepth(), std::size_t{1});
}

TEST_CASE("EditHistory: a new edit after undo replaces the redo branch") {
    EditHistory h;
    h.Push(WithBrightness(0.1f));
    h.Push(WithBrightness(0.2f));
    h.Push(WithBrightness(0.3f));
    h.Undo();
    h.Undo();
    CHECK_EQ(h.RedoDepth(), std::size_t{2});
    EditState branch = WithBrightness(0.1f);
    branch.contrast = 0.4f;
    CHECK(h.Push(branch));
    CHECK(!h.CanRedo());
    CHECK_EQ(h.UndoDepth(), std::size_t{2});
    CHECK(h.Current() == branch);
    h.Undo();
    CHECK_NEAR(h.Current().brightness, 0.1f, 0);
    CHECK_NEAR(h.Current().contrast, 0.0f, 0);
}

TEST_CASE("EditHistory: at most 100 undo steps, oldest dropped first") {
    EditHistory h;
    CHECK_EQ(h.Limit(), std::size_t{100});
    for (int i = 1; i <= 150; ++i) {
        h.Push(WithBrightness(static_cast<float>(i) / 1000.0f));
    }
    CHECK_EQ(h.UndoDepth(), std::size_t{100});
    int undone = 0;
    while (h.Undo()) {
        ++undone;
    }
    CHECK_EQ(undone, 100);
    CHECK_NEAR(h.Current().brightness, 50.0f / 1000.0f, 1e-7);  // states 0..49 trimmed
    CHECK(h.IsDirty());  // the saved initial state is gone from the list
    EditHistory small(EditState{}, 3);
    for (int i = 1; i <= 5; ++i) {
        small.Push(WithBrightness(static_cast<float>(i)));
    }
    CHECK_EQ(small.UndoDepth(), std::size_t{3});
}

TEST_CASE("EditHistory: dirty state follows MarkSaved and Reset") {
    EditHistory h;
    h.Push(WithBrightness(0.3f));
    CHECK(h.IsDirty());
    h.MarkSaved();
    CHECK(!h.IsDirty());
    h.Push(WithBrightness(0.4f));
    CHECK(h.IsDirty());
    h.Undo();
    CHECK(!h.IsDirty());
    h.Undo();
    CHECK(h.IsDirty());  // the initial state differs from the saved one
    EditState annotated;
    annotated.annotations.push_back(EditAnnotation{});
    h.Reset(annotated);
    CHECK(!h.IsDirty());
    CHECK(!h.CanUndo());
    CHECK(!h.CanRedo());
    CHECK(h.Current() == annotated);
    // Annotation edits are part of the snapshot comparison.
    EditState moved = annotated;
    moved.annotations[0].points.push_back({0.5f, 0.5f});
    CHECK(h.Push(moved));
    CHECK(h.IsDirty());
}

YAIV_TEST_MAIN()
