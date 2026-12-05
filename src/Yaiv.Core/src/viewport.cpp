// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/viewport.h"

#include <algorithm>
#include <cmath>

namespace yaiv::core {
namespace {

constexpr double kRelativeEpsilon = 1e-9;

bool NearlyEqual(double a, double b) noexcept {
    return std::abs(a - b) <= kRelativeEpsilon * std::max({1.0, std::abs(a), std::abs(b)});
}

bool IsFinitePositive(double v) noexcept {
    return std::isfinite(v) && v > 0.0;
}

}  // namespace

bool Viewport::HasContent() const noexcept {
    return IsFinitePositive(state_.imageWidth) && IsFinitePositive(state_.imageHeight) &&
           IsFinitePositive(state_.viewWidth) && IsFinitePositive(state_.viewHeight);
}

void Viewport::SetImageSize(double width, double height) noexcept {
    state_.imageWidth = std::isfinite(width) ? std::max(0.0, width) : 0.0;
    state_.imageHeight = std::isfinite(height) ? std::max(0.0, height) : 0.0;
    state_.scale = 1.0;
    state_.offsetX = 0.0;
    state_.offsetY = 0.0;
    state_.mode = ZoomMode::Fit;
    if (HasContent()) {
        FitToView();
    }
}

void Viewport::SetViewSize(double width, double height) noexcept {
    width = std::isfinite(width) ? std::max(0.0, width) : 0.0;
    height = std::isfinite(height) ? std::max(0.0, height) : 0.0;

    const bool hadContent = HasContent();
    const Point centre = hadContent ? ViewToImage(state_.viewWidth / 2.0, state_.viewHeight / 2.0) : Point{};

    state_.viewWidth = width;
    state_.viewHeight = height;
    if (!HasContent()) {
        return;
    }
    if (state_.mode == ZoomMode::Fit || !hadContent) {
        FitToView();
        return;
    }
    state_.offsetX = width / 2.0 - centre.x * state_.scale;
    state_.offsetY = height / 2.0 - centre.y * state_.scale;
    ClampOffsets();
}

double Viewport::FitScale() const noexcept {
    if (!HasContent()) {
        return 1.0;
    }
    double fit = std::min(state_.viewWidth / state_.imageWidth, state_.viewHeight / state_.imageHeight);
    if (!limits_.upscaleOnFit) {
        fit = std::min(fit, 1.0);
    }
    return fit;
}

double Viewport::MinScale() const noexcept {
    return std::max(limits_.absoluteMinScale, std::min(FitScale(), 1.0) * limits_.minScaleOfFit);
}

double Viewport::MaxScale() const noexcept {
    return std::max(limits_.maxScale, FitScale());
}

void Viewport::FitToView() noexcept {
    if (!HasContent()) {
        state_.mode = ZoomMode::Fit;
        return;
    }
    state_.scale = FitScale();
    state_.mode = ZoomMode::Fit;
    ClampOffsets();  // centres the image on both axes
}

void Viewport::ActualSize(double anchorX, double anchorY) noexcept {
    if (!HasContent()) {
        return;
    }
    ZoomTo(1.0, anchorX, anchorY);
    if (!NearlyEqual(FitScale(), 1.0)) {
        state_.mode = ZoomMode::ActualSize;
    }
    ClampOffsets();
}

void Viewport::ZoomTo(double newScale, double anchorX, double anchorY) noexcept {
    if (!HasContent() || !std::isfinite(newScale) || !std::isfinite(anchorX) || !std::isfinite(anchorY)) {
        return;
    }
    newScale = std::clamp(newScale, MinScale(), MaxScale());
    const Point anchored = ViewToImage(anchorX, anchorY);
    state_.scale = newScale;
    state_.offsetX = anchorX - anchored.x * newScale;
    state_.offsetY = anchorY - anchored.y * newScale;
    UpdateModeFromScale();
    ClampOffsets();
}

void Viewport::ZoomBy(double factor, double anchorX, double anchorY) noexcept {
    if (!IsFinitePositive(factor)) {
        return;
    }
    ZoomTo(state_.scale * factor, anchorX, anchorY);
}

void Viewport::Pan(double dx, double dy) noexcept {
    if (!HasContent() || !std::isfinite(dx) || !std::isfinite(dy)) {
        return;
    }
    state_.offsetX += dx;
    state_.offsetY += dy;
    ClampOffsets();
}

void Viewport::ToggleFitActual(double anchorX, double anchorY) noexcept {
    if (!HasContent()) {
        return;
    }
    if (state_.mode == ZoomMode::Fit) {
        if (!NearlyEqual(FitScale(), 1.0)) {
            ActualSize(anchorX, anchorY);
        }
    } else {
        FitToView();
    }
}

double Viewport::WheelTargetScale(double fromScale, double wheelDelta) const noexcept {
    if (!IsFinitePositive(fromScale)) {
        fromScale = state_.scale;
    }
    if (!std::isfinite(wheelDelta) || wheelDelta == 0.0) {
        return std::clamp(fromScale, MinScale(), MaxScale());
    }
    double target = fromScale * std::pow(limits_.wheelStepBase, wheelDelta / 120.0);

    // Snap to "fit" and to 100 % when the step crosses them (nearest first).
    const double snaps[2] = {FitScale(), 1.0};
    double bestDistance = -1.0;
    double snapped = target;
    for (double s : snaps) {
        const bool crossesUp = fromScale < s && target > s && !NearlyEqual(fromScale, s);
        const bool crossesDown = fromScale > s && target < s && !NearlyEqual(fromScale, s);
        if (crossesUp || crossesDown) {
            const double distance = std::abs(s - fromScale);
            if (bestDistance < 0.0 || distance < bestDistance) {
                bestDistance = distance;
                snapped = s;
            }
        }
    }
    return std::clamp(snapped, MinScale(), MaxScale());
}

Point Viewport::ViewToImage(double x, double y) const noexcept {
    const double s = state_.scale > 0.0 ? state_.scale : 1.0;
    return {(x - state_.offsetX) / s, (y - state_.offsetY) / s};
}

Point Viewport::ImageToView(double x, double y) const noexcept {
    return {state_.offsetX + x * state_.scale, state_.offsetY + y * state_.scale};
}

bool Viewport::CanPan() const noexcept {
    if (!HasContent()) {
        return false;
    }
    return state_.imageWidth * state_.scale > state_.viewWidth + 0.5 ||
           state_.imageHeight * state_.scale > state_.viewHeight + 0.5;
}

void Viewport::UpdateModeFromScale() noexcept {
    if (NearlyEqual(state_.scale, FitScale())) {
        state_.mode = ZoomMode::Fit;
    } else if (NearlyEqual(state_.scale, 1.0)) {
        state_.mode = ZoomMode::ActualSize;
    } else {
        state_.mode = ZoomMode::Custom;
    }
}

void Viewport::ClampOffsets() noexcept {
    auto clampAxis = [](double offset, double imageExtent, double viewExtent) {
        if (imageExtent <= viewExtent) {
            return (viewExtent - imageExtent) / 2.0;  // centre
        }
        return std::clamp(offset, viewExtent - imageExtent, 0.0);
    };
    state_.offsetX = clampAxis(state_.offsetX, state_.imageWidth * state_.scale, state_.viewWidth);
    state_.offsetY = clampAxis(state_.offsetY, state_.imageHeight * state_.scale, state_.viewHeight);

    if (NearlyEqual(state_.scale, 1.0)) {
        // Pixel-exact 1:1 rendering: snap to whole physical pixels.
        state_.offsetX = std::round(state_.offsetX);
        state_.offsetY = std::round(state_.offsetY);
    }
}

}  // namespace yaiv::core
