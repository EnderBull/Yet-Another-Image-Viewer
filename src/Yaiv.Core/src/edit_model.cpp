// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/edit_model.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace yaiv::core {

namespace {

constexpr float kMinCropSize = 1.0f / 4096.0f;

float ClampSym(float v, float limit) noexcept {
    return std::isfinite(v) ? std::clamp(v, -limit, limit) : 0.0f;
}

double Radians(float deg) noexcept {
    return static_cast<double>(deg) * std::numbers::pi / 180.0;
}

// Remaps every canvas-space coordinate of the state (crop + annotations).
template <typename PointFn, typename RectFn>
void RemapCanvas(EditState& s, PointFn point, RectFn rect) {
    s.crop = rect(s.crop);
    for (EditAnnotation& a : s.annotations) {
        for (EditPoint& p : a.points) {
            p = point(p);
        }
    }
}

NormRect CenteredCrop(float cx, float cy, float w, float h) noexcept {
    NormRect r{cx - w * 0.5f, cy - h * 0.5f, w, h};
    r.x = std::clamp(r.x, 0.0f, 1.0f - r.w);
    r.y = std::clamp(r.y, 0.0f, 1.0f - r.h);
    return r;
}

}  // namespace

bool EditState::HasGeometry() const noexcept {
    return (rotateQuarter & 3) != 0 || flipH || flipV || straightenDeg != 0.0f || !(crop == NormRect{});
}

bool EditState::HasColor() const noexcept {
    return brightness != 0.0f || contrast != 0.0f || saturation != 0.0f;
}

void SanitizeEditState(EditState& s) noexcept {
    s.rotateQuarter = ((s.rotateQuarter % 4) + 4) % 4;
    s.straightenDeg = ClampSym(s.straightenDeg, kMaxStraightenDeg);
    s.crop.w = std::clamp(std::isfinite(s.crop.w) ? s.crop.w : 1.0f, kMinCropSize, 1.0f);
    s.crop.h = std::clamp(std::isfinite(s.crop.h) ? s.crop.h : 1.0f, kMinCropSize, 1.0f);
    s.crop.x = std::clamp(std::isfinite(s.crop.x) ? s.crop.x : 0.0f, 0.0f, 1.0f - s.crop.w);
    s.crop.y = std::clamp(std::isfinite(s.crop.y) ? s.crop.y : 0.0f, 0.0f, 1.0f - s.crop.h);
    if (static_cast<int>(s.aspect) < 0 || static_cast<int>(s.aspect) > static_cast<int>(CropAspect::R16x9)) {
        s.aspect = CropAspect::Free;
    }
    s.brightness = ClampSym(s.brightness, 1.0f);
    s.contrast = ClampSym(s.contrast, 1.0f);
    s.saturation = ClampSym(s.saturation, 1.0f);
    for (EditAnnotation& a : s.annotations) {
        if (static_cast<int>(a.type) < 0 || static_cast<int>(a.type) > static_cast<int>(AnnotationType::Blur)) {
            a.type = AnnotationType::Brush;
        }
        for (EditPoint& p : a.points) {
            // Points may legitimately sit slightly outside the canvas (strokes
            // that leave the picture); only non-finite values are repaired.
            p.x = std::isfinite(p.x) ? std::clamp(p.x, -1.0f, 2.0f) : 0.0f;
            p.y = std::isfinite(p.y) ? std::clamp(p.y, -1.0f, 2.0f) : 0.0f;
        }
        a.size = std::clamp(std::isfinite(a.size) ? a.size : 0.006f, 0.0005f, 0.25f);
        a.strength = std::clamp(std::isfinite(a.strength) ? a.strength : 0.02f, 0.001f, 0.25f);
        a.fontSize = std::clamp(std::isfinite(a.fontSize) ? a.fontSize : 0.04f, 0.004f, 0.5f);
        a.textOutlineWidth = std::clamp(std::isfinite(a.textOutlineWidth) ? a.textOutlineWidth : 0.0f, 0.0f, 0.30f);
    }
}

std::pair<std::uint32_t, std::uint32_t> OrientedSize(std::uint32_t width, std::uint32_t height,
                                                     std::int32_t rotateQuarter) noexcept {
    return (rotateQuarter & 1) != 0 ? std::pair{height, width} : std::pair{width, height};
}

std::pair<std::uint32_t, std::uint32_t> OrientedToSourcePixel(std::uint32_t ox, std::uint32_t oy, std::uint32_t width,
                                                              std::uint32_t height, std::int32_t rotateQuarter,
                                                              bool flipH, bool flipV) noexcept {
    const auto [ow, oh] = OrientedSize(width, height, rotateQuarter);
    // Undo the mirrors (applied last), then the clockwise quarter turns.
    if (flipV) {
        oy = oh - 1 - oy;
    }
    if (flipH) {
        ox = ow - 1 - ox;
    }
    switch (rotateQuarter & 3) {
        case 1: return {oy, height - 1 - ox};               // 90 CW: (x, y) <- (H-1-sy, sx)
        case 2: return {width - 1 - ox, height - 1 - oy};   // 180
        case 3: return {width - 1 - oy, ox};                // 270 CW
        default: return {ox, oy};
    }
}

float CropAspectRatio(CropAspect aspect, std::uint32_t ow, std::uint32_t oh) noexcept {
    float r = 0.0f;
    switch (aspect) {
        case CropAspect::Free: return 0.0f;
        case CropAspect::Original:
            return oh > 0 ? static_cast<float>(ow) / static_cast<float>(oh) : 1.0f;
        case CropAspect::Square: return 1.0f;
        case CropAspect::R4x3: r = 4.0f / 3.0f; break;
        case CropAspect::R3x2: r = 3.0f / 2.0f; break;
        case CropAspect::R16x9: r = 16.0f / 9.0f; break;
    }
    return oh > ow ? 1.0f / r : r;
}

NormRect MaxInscribedCrop(std::uint32_t ow, std::uint32_t oh, float angleDeg, float aspectRatio,
                          float insetPx) noexcept {
    if (ow == 0 || oh == 0) {
        return {};
    }
    const double W = ow;
    const double H = oh;
    const double a = aspectRatio > 0.0f && std::isfinite(aspectRatio) ? aspectRatio : W / H;
    const double t = Radians(ClampSym(angleDeg, kMaxStraightenDeg));
    const double c = std::fabs(std::cos(t));
    const double s = std::fabs(std::sin(t));
    // Rectangle (a*h) x h centred: its rotation into picture space must fit
    // W x H (minus the inset):  a*h*c + h*s <= W'  and  a*h*s + h*c <= H'.
    const double inset = s > 1e-9 && insetPx > 0.0f && std::isfinite(insetPx) ? insetPx : 0.0;
    const double fitW = std::max(1.0, W - 2.0 * inset);
    const double fitH = std::max(1.0, H - 2.0 * inset);
    double h = std::min(fitW / (a * c + s), fitH / (a * s + c));
    double w = a * h;
    if (w > W) {
        h *= W / w;
        w = W;
    }
    if (h > H) {
        w *= H / h;
        h = H;
    }
    const auto nw = static_cast<float>(std::clamp(w / W, 0.0, 1.0));
    const auto nh = static_cast<float>(std::clamp(h / H, 0.0, 1.0));
    return {(1.0f - nw) * 0.5f, (1.0f - nh) * 0.5f, nw, nh};
}

bool CropInsideRotatedImage(const NormRect& crop, std::uint32_t ow, std::uint32_t oh, float angleDeg,
                            float tolerancePx) noexcept {
    if (ow == 0 || oh == 0) {
        return false;
    }
    const double W = ow;
    const double H = oh;
    const double t = Radians(angleDeg);
    const double c = std::cos(t);
    const double s = std::sin(t);
    const double xs[2] = {crop.x * W, (crop.x + crop.w) * W};
    const double ys[2] = {crop.y * H, (crop.y + crop.h) * H};
    for (double x : xs) {
        for (double y : ys) {
            // Canvas -> oriented picture: rotate back by -angle around the centre.
            const double dx = x - W * 0.5;
            const double dy = y - H * 0.5;
            const double px = c * dx + s * dy + W * 0.5;
            const double py = -s * dx + c * dy + H * 0.5;
            if (px < -tolerancePx || py < -tolerancePx || px > W + tolerancePx || py > H + tolerancePx) {
                return false;
            }
        }
    }
    return true;
}

NormRect ApplyCropAspect(const NormRect& current, CropAspect aspect, std::uint32_t ow, std::uint32_t oh,
                         float angleDeg) noexcept {
    if (aspect == CropAspect::Free || ow == 0 || oh == 0) {
        return current;
    }
    const NormRect best = MaxInscribedCrop(ow, oh, angleDeg, CropAspectRatio(aspect, ow, oh));
    // Prefer the current centre when the largest crop still fits there.
    const NormRect moved = CenteredCrop(current.x + current.w * 0.5f, current.y + current.h * 0.5f, best.w, best.h);
    if (CropInsideRotatedImage(moved, ow, oh, angleDeg)) {
        return moved;
    }
    return best;
}

void RotateQuarterTurn(EditState& s, int direction) noexcept {
    if (direction == 0) {
        return;
    }
    const bool cw = direction > 0;
    // R o FV o FH o Rq == FH' o FV' o R o Rq with the mirror flags exchanged.
    std::swap(s.flipH, s.flipV);
    s.rotateQuarter = (((s.rotateQuarter + (cw ? 1 : 3)) % 4) + 4) % 4;
    if (cw) {
        RemapCanvas(
            s, [](EditPoint p) { return EditPoint{1.0f - p.y, p.x}; },
            [](NormRect r) { return NormRect{1.0f - (r.y + r.h), r.x, r.h, r.w}; });
    } else {
        RemapCanvas(
            s, [](EditPoint p) { return EditPoint{p.y, 1.0f - p.x}; },
            [](NormRect r) { return NormRect{r.y, 1.0f - (r.x + r.w), r.h, r.w}; });
    }
}

void FlipHorizontal(EditState& s) noexcept {
    s.flipH = !s.flipH;
    s.straightenDeg = -s.straightenDeg;
    RemapCanvas(
        s, [](EditPoint p) { return EditPoint{1.0f - p.x, p.y}; },
        [](NormRect r) { return NormRect{1.0f - (r.x + r.w), r.y, r.w, r.h}; });
}

void FlipVertical(EditState& s) noexcept {
    s.flipV = !s.flipV;
    s.straightenDeg = -s.straightenDeg;
    RemapCanvas(
        s, [](EditPoint p) { return EditPoint{p.x, 1.0f - p.y}; },
        [](NormRect r) { return NormRect{r.x, 1.0f - (r.y + r.h), r.w, r.h}; });
}

void ResetColor(EditState& s) noexcept {
    s.brightness = 0.0f;
    s.contrast = 0.0f;
    s.saturation = 0.0f;
}

void ResetGeometry(EditState& s) noexcept {
    // Undo the visible operations one by one so the annotations follow.
    if (s.flipH) {
        FlipHorizontal(s);
    }
    if (s.flipV) {
        FlipVertical(s);
    }
    while ((s.rotateQuarter & 3) != 0) {
        RotateQuarterTurn(s, -1);
    }
    s.rotateQuarter = 0;
    s.straightenDeg = 0.0f;
    s.crop = NormRect{};
    s.aspect = CropAspect::Free;
}

}  // namespace yaiv::core
