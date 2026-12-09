// SPDX-License-Identifier: GPL-3.0-or-later
// Animated image support (GIF / animated WebP), platform independent:
//   - AnimationData   : canvas size, loop count and the raw (sub-rectangle) frames
//                       produced by a platform decoder;
//   - GifCompositor   : canvas compositing with GIF disposal methods 0-3 and
//                       WebP blend / dispose semantics, random access through
//                       budgeted snapshots (backward stepping stays cheap);
//   - AnimationPlayer : timing state machine (delay clamping, loop counting,
//                       play / pause, single-frame stepping).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "yaiv/core/frame_buffer.h"

namespace yaiv::core {

enum class DisposalMethod : std::uint8_t {
    Unspecified = 0,       // GIF 0: leave in place
    None = 1,              // GIF 1 / WebP "none": leave in place
    RestoreBackground = 2, // GIF 2 / WebP "dispose": clear the frame rect to transparent
    RestorePrevious = 3,   // GIF 3: restore the rect to the state before this frame
};

enum class BlendMode : std::uint8_t {
    AlphaOver = 0,  // GIF (binary alpha) and WebP "alpha blend"
    Replace = 1,    // WebP "do not blend"
};

struct AnimationFrame {
    FrameBuffer pixels;  // premultiplied, the frame's own rectangle
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::uint32_t delayMs = 0;  // as stored in the file (clamped by the player)
    DisposalMethod disposal = DisposalMethod::Unspecified;
    BlendMode blend = BlendMode::AlphaOver;
};

void DrawAnimationFrame(FrameBuffer& canvas, const AnimationFrame& frame) noexcept;
void DisposeAnimationArea(FrameBuffer& canvas, std::int32_t left, std::int32_t top,
                          std::uint32_t width, std::uint32_t height, DisposalMethod method,
                          const FrameBuffer* previous) noexcept;

struct AnimationData {
    std::uint32_t canvasWidth = 0;
    std::uint32_t canvasHeight = 0;
    // Total number of plays: 0 = loop forever, 1 = play once, n = n times.
    std::uint32_t totalPlays = 0;
    bool hasAlpha = true;
    bool hdr = false;
    float contentPeakNits = 0.0f;
    std::string formatName;
    std::vector<AnimationFrame> frames;

    std::size_t RawBytes() const noexcept;
};

// GIF NETSCAPE2.0 loop count -> total plays (browser behaviour: no extension
// plays once, 0 loops forever, n repeats n more times).
std::uint32_t GifTotalPlays(bool hasLoopExtension, std::uint32_t loopCount) noexcept;
// WebP ANIM loop count -> total plays (0 = forever, n = n plays).
std::uint32_t WebPTotalPlays(std::uint32_t loopCount) noexcept;

// Composes canvas frames. Not thread-safe (one owner); `data` must outlive it.
class GifCompositor {
public:
    // snapshotBudgetBytes bounds the memory spent on random-access snapshots.
    explicit GifCompositor(const AnimationData& data, std::size_t snapshotBudgetBytes = 64u << 20);

    GifCompositor(const GifCompositor&) = delete;
    GifCompositor& operator=(const GifCompositor&) = delete;

    bool Valid() const noexcept { return canvas_.Valid(); }
    std::size_t FrameCount() const noexcept { return data_->frames.size(); }

    // Composes frame `index` (0-based) and returns the premultiplied canvas
    // in the frames' pixel format. The pointer stays valid until the next call.
    // nullptr when the index is out of range or allocation failed.
    const FrameBuffer* Compose(std::size_t index);

    // Index currently held in the canvas (npos when nothing composed yet).
    std::size_t ComposedIndex() const noexcept { return current_; }
    std::size_t SnapshotInterval() const noexcept { return interval_; }
    std::size_t SnapshotCount() const noexcept;
    // Frames drawn since construction (instrumentation for tests).
    std::size_t FramesDrawn() const noexcept { return framesDrawn_; }

    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

private:
    // Canvas state *before* drawing frame k (after the disposal of k - 1).
    struct Snapshot {
        std::size_t frame = 0;
        FrameBuffer canvas;
    };

    void ResetToBlank() noexcept;
    bool BeginFrame(std::size_t index);   // snapshot bookkeeping + backup for RestorePrevious
    void DrawFrame(std::size_t index) noexcept;
    void DisposeFrame(std::size_t index) noexcept;
    bool Advance();                        // current_ -> current_ + 1
    bool RestoreSnapshotAtOrBefore(std::size_t index);

    const AnimationData* data_;
    FrameBuffer canvas_;
    FrameBuffer previous_;  // canvas backup for DisposalMethod::RestorePrevious
    bool previousValid_ = false;
    std::size_t current_ = npos;
    std::size_t interval_ = 1;
    std::size_t maxSnapshots_ = 0;
    std::vector<Snapshot> snapshots_;  // sorted by frame
    std::size_t framesDrawn_ = 0;
};

struct AnimationTiming {
    // Delays below minDelayMs (including 0) are replaced by replacementDelayMs,
    // like browsers do for "as fast as possible" GIFs.
    std::uint32_t minDelayMs = 20;
    std::uint32_t replacementDelayMs = 100;
    // Upper bound of the catch-up after a stall (UI thread busy).
    double maxCatchUpMs = 1000.0;
};

class AnimationPlayer {
public:
    AnimationPlayer() = default;
    AnimationPlayer(std::vector<std::uint32_t> delaysMs, std::uint32_t totalPlays, AnimationTiming timing = {});

    std::size_t FrameCount() const noexcept { return delays_.size(); }
    std::size_t CurrentFrame() const noexcept { return frame_; }
    bool Playing() const noexcept { return playing_; }
    bool Finished() const noexcept { return finished_; }
    std::uint32_t CompletedPlays() const noexcept { return completedPlays_; }
    std::uint32_t TotalPlays() const noexcept { return totalPlays_; }
    double ElapsedInFrameMs() const noexcept { return elapsed_; }
    // Effective (clamped) delay of a frame.
    std::uint32_t FrameDelay(std::size_t index) const noexcept;

    // Advances the clock while playing. Returns true when the visible frame
    // changed. Finishing the last play stops on the last frame.
    bool Advance(double elapsedMs) noexcept;
    // Streaming playback holds the current frame until the next one is ready.
    bool AdvancePrepared(double elapsedMs, bool nextReady) noexcept;

    void Play() noexcept;   // a finished animation restarts from frame 0
    void Pause() noexcept;
    void TogglePlay() noexcept;
    // Pause and move one frame (wraps around). Return true when the frame changed.
    bool StepForward() noexcept;
    bool StepBackward() noexcept;
    bool Seek(std::size_t index) noexcept;  // keeps the play state, resets the frame clock
    void Restart() noexcept;

private:
    bool AdvanceFrame() noexcept;
    std::vector<std::uint32_t> delays_;  // already clamped
    std::uint32_t totalPlays_ = 0;
    AnimationTiming timing_{};
    std::size_t frame_ = 0;
    double elapsed_ = 0.0;
    bool playing_ = false;
    bool finished_ = false;
    std::uint32_t completedPlays_ = 0;
};

}  // namespace yaiv::core
