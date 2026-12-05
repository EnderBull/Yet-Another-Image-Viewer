// SPDX-License-Identifier: GPL-3.0-or-later
// Zoom / pan math model of the image view.
//
// Coordinate systems (all in *physical* pixels, double precision):
//   image space : (0,0) = top-left of the (orientation-corrected) image,
//                 1 unit = 1 source pixel.
//   view space  : (0,0) = top-left of the visible canvas.
//   view = offset + image * scale
//
// "Actual size" (100 %) therefore means 1 source pixel == 1 physical screen
// pixel; the UI layer divides by the DPI rasterization scale when it maps
// the result onto DIP based XAML transforms.
#pragma once

#include <cstdint>

namespace yaiv::core {

enum class ZoomMode : std::int32_t {
    Fit = 0,         // scale follows the view size (re-fits on resize)
    ActualSize = 1,  // 100 %, pixel-snapped
    Custom = 2,      // user zoom, keeps the centred image point on resize
};

struct Point {
    double x = 0.0;
    double y = 0.0;
};

struct ViewportLimits {
    double maxScale = 64.0;          // 6400 %
    double minScaleOfFit = 0.25;     // may zoom out to 25 % of the fit scale
    double absoluteMinScale = 1e-4;  // hard floor
    bool upscaleOnFit = false;       // "fit" never enlarges small images by default
    double wheelStepBase = 1.25;     // zoom factor per wheel notch (delta 120)
};

struct ViewportState {
    double imageWidth = 0.0;
    double imageHeight = 0.0;
    double viewWidth = 0.0;
    double viewHeight = 0.0;
    double scale = 1.0;
    double offsetX = 0.0;
    double offsetY = 0.0;
    ZoomMode mode = ZoomMode::Fit;
};

class Viewport {
public:
    Viewport() = default;
    explicit Viewport(const ViewportState& state, const ViewportLimits& limits = {}) noexcept
        : state_(state), limits_(limits) {}

    const ViewportState& State() const noexcept { return state_; }
    const ViewportLimits& Limits() const noexcept { return limits_; }
    bool HasContent() const noexcept;

    // New image: resets to Fit.
    void SetImageSize(double width, double height) noexcept;
    // Window / canvas resize: Fit re-fits, otherwise the image point at the
    // view centre stays at the view centre.
    void SetViewSize(double width, double height) noexcept;

    double FitScale() const noexcept;
    double MinScale() const noexcept;
    double MaxScale() const noexcept;

    void FitToView() noexcept;
    // 100 %, keeping the image point under (anchorX, anchorY) fixed.
    void ActualSize(double anchorX, double anchorY) noexcept;
    // Zoom so that the image point under the anchor stays under the anchor
    // (subject to pan clamping). Scale is clamped to [MinScale, MaxScale].
    void ZoomTo(double newScale, double anchorX, double anchorY) noexcept;
    void ZoomBy(double factor, double anchorX, double anchorY) noexcept;
    void Pan(double dx, double dy) noexcept;
    // Double-click behaviour: Fit <-> 100 % (anchored at the click point).
    void ToggleFitActual(double anchorX, double anchorY) noexcept;

    // Target scale for a wheel gesture (delta in WHEEL_DELTA units, 120 = one
    // notch; fractional deltas from precision touchpads are fine). Snaps to the
    // fit scale and to 100 % when the step would cross them, and clamps.
    double WheelTargetScale(double fromScale, double wheelDelta) const noexcept;

    Point ViewToImage(double x, double y) const noexcept;
    Point ImageToView(double x, double y) const noexcept;

    // True when the scaled image is larger than the view on either axis.
    bool CanPan() const noexcept;

private:
    void ClampOffsets() noexcept;
    void UpdateModeFromScale() noexcept;

    ViewportState state_{};
    ViewportLimits limits_{};
};

}  // namespace yaiv::core
