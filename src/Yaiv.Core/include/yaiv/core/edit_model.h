// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decisions Q13 / Q14): non-destructive edit state of the secondary
// editor — geometry, basic colour and annotations — plus the pure geometry
// math the UI and the render pipeline share.
//
// Coordinate spaces (all normalised to [0, 1], origin top-left, y down)
//   source     the decoded picture (EXIF orientation already applied).
//   oriented   source after the lossless quarter turn and flips:
//                1. rotate clockwise by rotateQuarter * 90 degrees,
//                2. mirror left/right (flipH), 3. mirror top/bottom (flipV).
//   canvas     oriented picture rotated clockwise by straightenDeg around its
//              centre, same size as the oriented picture (corners that leave
//              the picture become transparent). The crop rectangle and every
//              annotation live in this space, so annotations stay glued to the
//              picture when the crop changes; quarter turns and flips remap
//              them (RotateQuarterTurn / FlipHorizontal / FlipVertical).
//   output     the crop rectangle of the canvas, at output resolution.
// Sizes of annotations (stroke width, font size, mosaic block, blur radius)
// are fractions of the long edge of the oriented picture, so they scale with
// the export / preview resolution.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace yaiv::core {

inline constexpr float kMaxStraightenDeg = 45.0f;

enum class CropAspect : std::int32_t {
    Free = 0,
    Original = 1,  // aspect ratio of the oriented picture
    Square = 2,    // 1:1
    R4x3 = 3,
    R3x2 = 4,
    R16x9 = 5,
};

enum class AnnotationType : std::int32_t {
    Brush = 0,      // polyline (>= 1 point)
    Arrow = 1,      // points[0] tail -> points[1] tip
    Rectangle = 2,  // points[0], points[1]: opposite corners
    Ellipse = 3,    // bounding box corners
    Text = 4,       // points[0]: top-left anchor
    Mosaic = 5,     // rectangle (2 points) or brush stroke region (strokeRegion)
    Blur = 6,       // rectangle (2 points) or brush stroke region (strokeRegion)
};

struct NormRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 1.0f;
    float h = 1.0f;
    bool operator==(const NormRect&) const = default;
};

struct EditPoint {
    float x = 0.0f;
    float y = 0.0f;
    bool operator==(const EditPoint&) const = default;
};

// 8-bit sRGB-encoded colour with straight alpha.
struct ColorRgba8 {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 255;
    bool operator==(const ColorRgba8&) const = default;
};

struct EditAnnotation {
    AnnotationType type = AnnotationType::Brush;
    std::vector<EditPoint> points;            // canvas space
    ColorRgba8 color{255, 59, 48, 255};
    float size = 0.006f;                      // stroke width (Brush / Arrow / shapes / stroke regions)
    float strength = 0.02f;                   // Mosaic block size / Blur radius
    bool filled = false;                      // Rectangle / Ellipse
    bool strokeRegion = false;                // Mosaic / Blur: brush stroke of width `size`
    // Text
    std::string text;                         // UTF-8, '\n' separates lines
    float fontSize = 0.04f;                   // em size, fraction of the long edge
    bool textOutline = false;                 // outline around text glyphs
    bool textBackground = false;              // filled box behind the text
    ColorRgba8 backgroundColor{0, 0, 0, 160};
    float textOutlineWidth = 0.0f;            // outline radius fraction of fontPx (0 = default 0.06)
    ColorRgba8 outlineColor{0, 0, 0, 0};      // a == 0: auto-contrast black/white; a > 0: explicit colour
    bool operator==(const EditAnnotation&) const = default;
};

struct EditState {
    // Geometry
    std::int32_t rotateQuarter = 0;  // 0..3, clockwise
    bool flipH = false;
    bool flipV = false;
    float straightenDeg = 0.0f;      // [-45, +45], positive = clockwise
    NormRect crop{};                 // canvas space
    CropAspect aspect = CropAspect::Free;
    // Basic colour, each in [-1, +1]
    float brightness = 0.0f;
    float contrast = 0.0f;
    float saturation = 0.0f;
    // Annotations, drawn in order
    std::vector<EditAnnotation> annotations;

    bool operator==(const EditState&) const = default;

    bool HasGeometry() const noexcept;
    bool HasColor() const noexcept;
    bool IsIdentity() const noexcept { return !HasGeometry() && !HasColor() && annotations.empty(); }
};

// Clamps every field into its valid range (quarter turn mod 4, angle, crop
// inside [0,1] with a minimum size, colour sliders, annotation sizes).
void SanitizeEditState(EditState& state) noexcept;

// Size of the oriented picture (quarter turns swap the axes).
std::pair<std::uint32_t, std::uint32_t> OrientedSize(std::uint32_t width, std::uint32_t height,
                                                     std::int32_t rotateQuarter) noexcept;

// Source pixel (sx, sy) shown at oriented pixel (ox, oy) for a source of
// width x height. Used by the lossless reorder fast path.
std::pair<std::uint32_t, std::uint32_t> OrientedToSourcePixel(std::uint32_t ox, std::uint32_t oy, std::uint32_t width,
                                                              std::uint32_t height, std::int32_t rotateQuarter,
                                                              bool flipH, bool flipV) noexcept;

// Pixel aspect ratio (w / h) of a preset for an oriented picture of
// orientedWidth x orientedHeight; portrait pictures get the portrait variant
// (4:3 -> 3:4). 0 for Free.
float CropAspectRatio(CropAspect aspect, std::uint32_t orientedWidth, std::uint32_t orientedHeight) noexcept;

// Largest centred crop of pixel aspect `aspectRatio` (0 = the picture's own
// aspect) that stays fully inside the picture once it is rotated by
// angleDeg — i.e. no transparent corner ("no black edge") is visible.
// insetPx (> 0, rotated pictures only) keeps that many pixels away from the
// picture border so resampling kernels never reach outside it.
NormRect MaxInscribedCrop(std::uint32_t orientedWidth, std::uint32_t orientedHeight, float angleDeg,
                          float aspectRatio = 0.0f, float insetPx = 0.0f) noexcept;

// True when every corner of `crop` lies inside the rotated picture (tolerance in pixels).
bool CropInsideRotatedImage(const NormRect& crop, std::uint32_t orientedWidth, std::uint32_t orientedHeight,
                            float angleDeg, float tolerancePx = 0.5f) noexcept;

// Applies an aspect preset: the largest crop of that aspect inside the rotated
// picture, centred on the current crop centre when it fits there, otherwise
// on the picture centre. Free keeps the crop.
NormRect ApplyCropAspect(const NormRect& current, CropAspect aspect, std::uint32_t orientedWidth,
                         std::uint32_t orientedHeight, float angleDeg) noexcept;

// Visible quarter turn of the whole result (+1 clockwise, -1 anticlockwise):
// updates rotateQuarter / flips and remaps the crop and every annotation.
void RotateQuarterTurn(EditState& state, int direction) noexcept;
// Visible left/right (top/bottom) mirror of the whole result: toggles the
// flag, negates the straighten angle and mirrors the crop and annotations.
void FlipHorizontal(EditState& state) noexcept;
void FlipVertical(EditState& state) noexcept;

// Resets only the colour sliders / only the geometry (annotations are kept).
void ResetColor(EditState& state) noexcept;
void ResetGeometry(EditState& state) noexcept;

}  // namespace yaiv::core
