// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/animation.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {

namespace {

struct ClipRect {
    std::uint32_t x0 = 0;
    std::uint32_t y0 = 0;
    std::uint32_t x1 = 0;  // exclusive
    std::uint32_t y1 = 0;
    bool Empty() const noexcept { return x0 >= x1 || y0 >= y1; }
};

ClipRect FrameRect(std::int64_t l, std::int64_t t, std::uint32_t width, std::uint32_t height,
                   std::uint32_t canvasW, std::uint32_t canvasH) noexcept {
    const std::int64_t r = l + width;
    const std::int64_t b = t + height;
    ClipRect c;
    c.x0 = static_cast<std::uint32_t>(std::clamp<std::int64_t>(l, 0, canvasW));
    c.y0 = static_cast<std::uint32_t>(std::clamp<std::int64_t>(t, 0, canvasH));
    c.x1 = static_cast<std::uint32_t>(std::clamp<std::int64_t>(r, 0, canvasW));
    c.y1 = static_cast<std::uint32_t>(std::clamp<std::int64_t>(b, 0, canvasH));
    return c;
}

void CopyCanvas(const FrameBuffer& from, FrameBuffer& to) noexcept {
    std::memcpy(to.Data(), from.Data(), std::min(from.SizeBytes(), to.SizeBytes()));
}

void BlendScRgb(const std::byte* src, std::byte* dst, std::size_t width) noexcept {
    for (std::size_t x = 0; x < width; ++x, src += 8, dst += 8) {
        std::uint16_t foreground[4];
        std::memcpy(foreground, src, sizeof(foreground));
        const float alpha = HalfToFloat(foreground[3]);
        if (alpha >= 1.0f) {
            std::memcpy(dst, src, sizeof(foreground));
        } else if (alpha > 0.0f) {
            std::uint16_t background[4];
            std::memcpy(background, dst, sizeof(background));
            for (int channel = 0; channel < 4; ++channel) {
                background[channel] = FloatToHalf(HalfToFloat(foreground[channel]) +
                                                    HalfToFloat(background[channel]) * (1.0f - alpha));
            }
            std::memcpy(dst, background, sizeof(background));
        }
    }
}

}  // namespace

std::size_t AnimationData::RawBytes() const noexcept {
    std::size_t total = 0;
    for (const AnimationFrame& f : frames) {
        total += f.pixels.SizeBytes();
    }
    return total;
}

std::uint32_t GifTotalPlays(bool hasLoopExtension, std::uint32_t loopCount) noexcept {
    if (!hasLoopExtension) {
        return 1;
    }
    if (loopCount == 0) {
        return 0;
    }
    return loopCount == std::numeric_limits<std::uint32_t>::max() ? loopCount : loopCount + 1;
}

std::uint32_t WebPTotalPlays(std::uint32_t loopCount) noexcept {
    return loopCount;
}

// ---- GifCompositor ---------------------------------------------------------------

GifCompositor::GifCompositor(const AnimationData& data, std::size_t snapshotBudgetBytes) : data_(&data) {
    if (data.canvasWidth == 0 || data.canvasHeight == 0 || data.frames.empty()) {
        return;
    }
    const PixelFormat format = data.frames.front().pixels.Format();
    if (format != PixelFormat::Bgra8Premultiplied && format != PixelFormat::Rgba16FloatPremultiplied) {
        return;
    }
    canvas_ = FrameBuffer::Allocate(data.canvasWidth, data.canvasHeight, format);
    if (!canvas_.Valid()) {
        return;
    }
    const bool needsPrevious = std::any_of(data.frames.begin(), data.frames.end(), [](const AnimationFrame& f) {
        return f.disposal == DisposalMethod::RestorePrevious;
    });
    if (needsPrevious) {
        previous_ = FrameBuffer::Allocate(data.canvasWidth, data.canvasHeight, format);
        if (!previous_.Valid()) {
            canvas_ = FrameBuffer();
            return;
        }
    }
    const std::size_t canvasBytes = canvas_.SizeBytes();
    maxSnapshots_ = canvasBytes > 0 ? snapshotBudgetBytes / canvasBytes : 0;
    const std::size_t n = data.frames.size();
    if (maxSnapshots_ == 0 || n <= 1) {
        interval_ = std::max<std::size_t>(n, 1);  // no snapshots: replay from frame 0
        maxSnapshots_ = 0;
    } else {
        interval_ = std::max<std::size_t>(1, (n - 1 + maxSnapshots_ - 1) / maxSnapshots_);
    }
    ResetToBlank();
}

std::size_t GifCompositor::SnapshotCount() const noexcept {
    return snapshots_.size();
}

void GifCompositor::ResetToBlank() noexcept {
    std::memset(canvas_.Data(), 0, canvas_.SizeBytes());
    previousValid_ = false;
    current_ = npos;
}

bool GifCompositor::BeginFrame(std::size_t index) {
    const AnimationFrame& f = data_->frames[index];
    if (index != 0 && maxSnapshots_ != 0 && index % interval_ == 0 && snapshots_.size() < maxSnapshots_) {
        const auto it = std::lower_bound(snapshots_.begin(), snapshots_.end(), index,
                                         [](const Snapshot& s, std::size_t i) { return s.frame < i; });
        if (it == snapshots_.end() || it->frame != index) {
            Snapshot s;
            s.frame = index;
            s.canvas = FrameBuffer::Allocate(canvas_.Width(), canvas_.Height(), canvas_.Format());
            if (s.canvas.Valid()) {  // snapshots are an optimisation: failure is not an error
                CopyCanvas(canvas_, s.canvas);
                snapshots_.insert(it, std::move(s));
            }
        }
    }
    if (f.disposal == DisposalMethod::RestorePrevious) {
        if (!previous_.Valid()) {
            return false;
        }
        CopyCanvas(canvas_, previous_);
        previousValid_ = true;
    }
    return true;
}

void DrawAnimationFrame(FrameBuffer& canvas, const AnimationFrame& f) noexcept {
    if (!f.pixels.Valid() || f.pixels.Format() != canvas.Format()) {
        return;
    }
    const ClipRect r = FrameRect(f.left, f.top, f.pixels.Width(), f.pixels.Height(), canvas.Width(), canvas.Height());
    if (r.Empty()) {
        return;
    }
    // Source offset of the clipped rect inside the frame.
    const auto sx0 = static_cast<std::uint32_t>(static_cast<std::int64_t>(r.x0) - f.left);
    const auto sy0 = static_cast<std::uint32_t>(static_cast<std::int64_t>(r.y0) - f.top);
    const std::size_t width = r.x1 - r.x0;
    const auto bpp = BytesPerPixel(canvas.Format());
    for (std::uint32_t y = r.y0; y < r.y1; ++y) {
        const auto* source = f.pixels.Row(sy0 + y - r.y0) + static_cast<std::size_t>(sx0) * bpp;
        auto* destination = canvas.Row(y) + static_cast<std::size_t>(r.x0) * bpp;
        if (f.blend == BlendMode::Replace) {
            std::memcpy(destination, source, width * bpp);
            continue;
        }
        if (canvas.Format() == PixelFormat::Rgba16FloatPremultiplied) {
            BlendScRgb(source, destination, width);
            continue;
        }
        const auto* src = reinterpret_cast<const std::uint8_t*>(source);
        auto* dst = reinterpret_cast<std::uint8_t*>(destination);
        for (std::size_t x = 0; x < width; ++x, src += 4, dst += 4) {
            const std::uint32_t sa = src[3];
            if (sa == 255) {
                std::memcpy(dst, src, 4);
            } else if (sa != 0) {
                const std::uint32_t inv = 255u - sa;
                for (int c = 0; c < 4; ++c) {
                    const std::uint32_t v = src[c] + (dst[c] * inv + 127u) / 255u;
                    dst[c] = static_cast<std::uint8_t>(std::min<std::uint32_t>(v, 255u));
                }
            }
        }
    }
}

void DisposeAnimationArea(FrameBuffer& canvas, std::int32_t left, std::int32_t top,
                          std::uint32_t width, std::uint32_t height, DisposalMethod method,
                          const FrameBuffer* previous) noexcept {
    const ClipRect r = FrameRect(left, top, width, height, canvas.Width(), canvas.Height());
    if (r.Empty()) {
        return;
    }
    const auto bpp = BytesPerPixel(canvas.Format());
    const std::size_t bytes = static_cast<std::size_t>(r.x1 - r.x0) * bpp;
    const std::size_t offset = static_cast<std::size_t>(r.x0) * bpp;
    if (method == DisposalMethod::RestoreBackground) {
        for (std::uint32_t y = r.y0; y < r.y1; ++y) {
            std::memset(canvas.Row(y) + offset, 0, bytes);
        }
    } else if (method == DisposalMethod::RestorePrevious && previous != nullptr) {
        for (std::uint32_t y = r.y0; y < r.y1; ++y) {
            std::memcpy(canvas.Row(y) + offset, previous->Row(y) + offset, bytes);
        }
    }
}

void GifCompositor::DrawFrame(std::size_t index) noexcept {
    ++framesDrawn_;
    DrawAnimationFrame(canvas_, data_->frames[index]);
}

void GifCompositor::DisposeFrame(std::size_t index) noexcept {
    const auto& f = data_->frames[index];
    DisposeAnimationArea(canvas_, f.left, f.top, f.pixels.Width(), f.pixels.Height(), f.disposal,
                         previousValid_ ? &previous_ : nullptr);
}

bool GifCompositor::Advance() {
    const std::size_t next = current_ == npos ? 0 : current_ + 1;
    if (current_ != npos) {
        DisposeFrame(current_);
    }
    if (!BeginFrame(next)) {
        return false;
    }
    DrawFrame(next);
    current_ = next;
    return true;
}

bool GifCompositor::RestoreSnapshotAtOrBefore(std::size_t index) {
    const auto it = std::upper_bound(snapshots_.begin(), snapshots_.end(), index,
                                     [](std::size_t i, const Snapshot& s) { return i < s.frame; });
    if (it == snapshots_.begin()) {
        ResetToBlank();  // pre-draw state of frame 0
        return true;
    }
    const Snapshot& s = *(it - 1);
    // The snapshot already includes the disposal of frame s.frame - 1: draw directly.
    CopyCanvas(s.canvas, canvas_);
    previousValid_ = false;
    current_ = npos;
    if (!BeginFrame(s.frame)) {
        return false;
    }
    DrawFrame(s.frame);
    current_ = s.frame;
    return true;
}

const FrameBuffer* GifCompositor::Compose(std::size_t index) {
    if (!canvas_.Valid() || index >= data_->frames.size()) {
        return nullptr;
    }
    if (current_ == index) {
        return &canvas_;
    }
    bool restart = current_ == npos || index < current_;
    if (!restart) {
        // Jump forward through a snapshot when one lies between current_ and index.
        const auto it = std::upper_bound(snapshots_.begin(), snapshots_.end(), index,
                                         [](std::size_t i, const Snapshot& s) { return i < s.frame; });
        restart = it != snapshots_.begin() && (it - 1)->frame > current_ + 1;
    }
    if (restart && !RestoreSnapshotAtOrBefore(index)) {
        return nullptr;
    }
    while (current_ == npos || current_ < index) {
        if (!Advance()) {
            return nullptr;
        }
    }
    return &canvas_;
}

// ---- AnimationPlayer -------------------------------------------------------------------

AnimationPlayer::AnimationPlayer(std::vector<std::uint32_t> delaysMs, std::uint32_t totalPlays, AnimationTiming timing)
    : delays_(std::move(delaysMs)), totalPlays_(totalPlays), timing_(timing) {
    for (std::uint32_t& d : delays_) {
        if (d < timing_.minDelayMs) {
            d = timing_.replacementDelayMs;
        }
        d = std::max<std::uint32_t>(d, 1);
    }
    playing_ = delays_.size() > 1;
}

std::uint32_t AnimationPlayer::FrameDelay(std::size_t index) const noexcept {
    return index < delays_.size() ? delays_[index] : 0;
}

bool AnimationPlayer::Advance(double elapsedMs) noexcept {
    if (!playing_ || delays_.size() <= 1 || !(elapsedMs > 0.0)) {
        return false;
    }
    elapsed_ += std::min(elapsedMs, timing_.maxCatchUpMs);
    bool changed = false;
    while (elapsed_ >= static_cast<double>(delays_[frame_])) {
        elapsed_ -= static_cast<double>(delays_[frame_]);
        changed = AdvanceFrame() || changed;
        if (finished_) {
            break;
        }
    }
    return changed;
}

bool AnimationPlayer::AdvancePrepared(double elapsedMs, bool nextReady) noexcept {
    if (!playing_ || !(elapsedMs > 0.0)) {
        return false;
    }
    const double delay = delays_[frame_];
    elapsed_ += std::min(elapsedMs, timing_.maxCatchUpMs);
    if (elapsed_ < delay) {
        return false;
    }
    const bool finalFrame = frame_ + 1 == delays_.size() && totalPlays_ != 0 &&
                            completedPlays_ >= totalPlays_ - 1;
    if (!nextReady && !finalFrame) {
        elapsed_ = delay;
        return false;
    }
    elapsed_ = std::min(elapsed_ - delay, delay);
    return AdvanceFrame();
}

bool AnimationPlayer::AdvanceFrame() noexcept {
    if (frame_ + 1 < delays_.size()) {
        ++frame_;
        return true;
    }
    if (completedPlays_ < std::numeric_limits<std::uint32_t>::max()) {
        ++completedPlays_;
    }
    if (totalPlays_ != 0 && completedPlays_ >= totalPlays_) {
        finished_ = true;
        playing_ = false;
        elapsed_ = 0.0;
        return false;
    }
    frame_ = 0;
    return true;
}

void AnimationPlayer::Play() noexcept {
    if (delays_.size() <= 1) {
        return;
    }
    if (finished_) {
        Restart();
    }
    playing_ = true;
}

void AnimationPlayer::Pause() noexcept {
    playing_ = false;
}

void AnimationPlayer::TogglePlay() noexcept {
    if (playing_) {
        Pause();
    } else {
        Play();
    }
}

bool AnimationPlayer::StepForward() noexcept {
    if (delays_.size() <= 1) {
        return false;
    }
    Pause();
    finished_ = false;
    frame_ = (frame_ + 1) % delays_.size();
    elapsed_ = 0.0;
    return true;
}

bool AnimationPlayer::StepBackward() noexcept {
    if (delays_.size() <= 1) {
        return false;
    }
    Pause();
    finished_ = false;
    frame_ = frame_ == 0 ? delays_.size() - 1 : frame_ - 1;
    elapsed_ = 0.0;
    return true;
}

bool AnimationPlayer::Seek(std::size_t index) noexcept {
    if (index >= delays_.size()) {
        return false;
    }
    const bool changed = index != frame_;
    frame_ = index;
    elapsed_ = 0.0;
    finished_ = false;
    return changed;
}

void AnimationPlayer::Restart() noexcept {
    frame_ = 0;
    elapsed_ = 0.0;
    completedPlays_ = 0;
    finished_ = false;
}

}  // namespace yaiv::core
