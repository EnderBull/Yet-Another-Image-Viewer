// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q14): full-precision linear floating point edit pipeline.
//
// Every stage works on FloatImage: RGBA float32, straight alpha, linear scRGB
// (BT.709 primaries, 1.0 == 80 nits). SDR pictures use 1.0 as SDR white, HDR
// pictures keep their absolute scale (BT.2408 diffuse white == 203 / 80) and
// highlights above 1.0 are NEVER clipped by an edit stage — only the explicit
// SDR output conversion (ToneMapToSdr) maps them into [0, 1].
//
// RenderEdit order (state in edit_model.h):
//   0. preview only: area-average downscale so the output fits the preview box
//   1. geometry: lossless quarter turn / mirrors (pixel reorder), then the
//      straighten rotation + crop (separable Mitchell-Netravali or bilinear
//      resampling, transparent outside the picture = anti-aliased border);
//      an unrotated crop is an exact integer copy
//   2. colour: exposure gain (brightness), mid-grey pivot power curve on
//      luminance (contrast), Rec.709 luminance preserving saturation
//   3. annotations: Mosaic (block mean) and Blur (3 box passes ~ Gaussian)
//      in place; Brush / Arrow / Rectangle / Ellipse as anti-aliased signed
//      distance fields; Text through a caller supplied rasteriser (DirectWrite
//      in Yaiv.Native, a fake in the unit tests) with optional outline / box.
//      Annotation colours are sRGB and composited in linear light at the
//      picture's reference white.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include "yaiv/core/edit_model.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_decoder.h"

namespace yaiv::core {

struct FloatImage {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<float> pixels;  // RGBA, straight alpha

    bool Valid() const noexcept {
        return width != 0 && height != 0 && pixels.size() == static_cast<std::size_t>(width) * height * 4u;
    }
    float* Row(std::uint32_t y) noexcept { return pixels.data() + static_cast<std::size_t>(y) * width * 4u; }
    const float* Row(std::uint32_t y) const noexcept {
        return pixels.data() + static_cast<std::size_t>(y) * width * 4u;
    }
    float* At(std::uint32_t x, std::uint32_t y) noexcept { return Row(y) + static_cast<std::size_t>(x) * 4u; }
    const float* At(std::uint32_t x, std::uint32_t y) const noexcept {
        return Row(y) + static_cast<std::size_t>(x) * 4u;
    }

    // Zero-filled (transparent black). Empty image on overflow / out of memory.
    static FloatImage Create(std::uint32_t width, std::uint32_t height);
};

// ---- conversions in ---------------------------------------------------------------

// BGRA8 premultiplied (sRGB, premultiplied in the encoded domain like the rest
// of the viewer) or RGBA16F premultiplied scRGB -> FloatImage.
FloatImage FloatFromFrame(const FrameBuffer& frame);

// Area-average (premultiplied) resize to exactly width x height (<= source).
FloatImage DownscaleFloat(const FloatImage& source, std::uint32_t width, std::uint32_t height);

// General high-precision linear-float resize to any target width x height
// (area-average when shrinking both axes, Mitchell-Netravali when upscaling).
FloatImage ResizeFloat(const FloatImage& source, std::uint32_t width, std::uint32_t height,
                       const CancellationToken& cancel = {});

// ---- geometry -------------------------------------------------------------------------

// Lossless quarter turn + mirrors (see edit_model.h for the order).
FloatImage OrientFloat(const FloatImage& source, std::int32_t rotateQuarter, bool flipH, bool flipV);

// Integer pixel rectangle of a canvas-space crop on a canvas of width x height.
struct PixelRect {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};
PixelRect CropToPixels(const NormRect& crop, std::uint32_t canvasWidth, std::uint32_t canvasHeight) noexcept;

enum class ResampleFilter : std::uint8_t {
    Bilinear = 0,  // previews
    Mitchell = 1,  // exports (B = C = 1/3: sharp, minimal ringing)
};

// Rotates the oriented picture clockwise by angleDeg around its centre and
// cuts `crop` (canvas space). angleDeg == 0 is an exact copy.
FloatImage StraightenAndCrop(const FloatImage& oriented, float angleDeg, const NormRect& crop,
                             ResampleFilter filter = ResampleFilter::Mitchell,
                             const CancellationToken& cancel = {});

// ---- colour ---------------------------------------------------------------------------------

struct ColorAdjust {
    float brightness = 0.0f;  // exposure, +-2 stops
    float contrast = 0.0f;    // power exp2(contrast) around mid grey (0.18 * reference white)
    float saturation = 0.0f;  // 1 + saturation around Rec.709 luminance
};

// referenceWhite: scRGB value of diffuse white (1 for SDR, 203 / 80 for HDR).
void ApplyColorAdjust(FloatImage& image, const ColorAdjust& adjust, float referenceWhite);

// ---- annotations --------------------------------------------------------------------------------

// Coverage mask of one rendered text block (alpha 0..255). (originX,
// originY) is the position of the annotation anchor (top-left of the text
// layout box) inside the mask, so glyph overhangs may extend past it.
// Returns false on failure.
struct TextMask {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::int32_t originX = 0;
    std::int32_t originY = 0;
    std::vector<std::uint8_t> alpha;
};
using TextRasterizer = std::function<bool(std::string_view utf8, float fontPx, TextMask& out)>;

// Mapping canvas space -> output pixels: px = u * canvasWidth - originX.
struct AnnotationSpace {
    double canvasWidth = 0.0;   // canvas size at output resolution (pixels)
    double canvasHeight = 0.0;
    double originX = 0.0;       // canvas pixel shown at output (0, 0)
    double originY = 0.0;
    double LongEdge() const noexcept { return canvasWidth > canvasHeight ? canvasWidth : canvasHeight; }
};

void RasterizeAnnotation(FloatImage& image, const EditAnnotation& annotation, const AnnotationSpace& space,
                         float referenceWhite, const TextRasterizer* text);

// ---- whole pipeline ---------------------------------------------------------------------------------

struct EditRenderOptions {
    std::uint32_t maxOutputEdge = 0;   // preview box for the output long edge (0 = full resolution)
    float referenceWhite = 1.0f;
    ResampleFilter filter = ResampleFilter::Mitchell;
    const TextRasterizer* text = nullptr;
    CancellationToken cancel{};
    bool skipAnnotations = false;
};

enum class EditRenderStatus : std::uint8_t {
    Ok = 0,
    InvalidArgument = 1,
    OutOfMemory = 2,
    Cancelled = 3,
};

struct EditRenderResult {
    EditRenderStatus status = EditRenderStatus::InvalidArgument;
    FloatImage image;
    AnnotationSpace space;  // mapping used for the annotations
};

EditRenderResult RenderEdit(const FloatImage& source, const EditState& state, const EditRenderOptions& options);

// ---- conversions out ------------------------------------------------------------------------

// Robust peak of an scRGB image in nits: 99.95th percentile of max(R,G,B)
// over visible pixels (same rule as MeasureContentPeakNits). 0 when empty.
float MeasurePeakNits(const FloatImage& image) noexcept;
bool HasTransparency(const FloatImage& image) noexcept;

// RGBA16F premultiplied scRGB frame (HDR preview / HDR export source).
FrameBuffer ToScRgbFrame(const FloatImage& image);

// In place: scRGB -> display-referred linear [0, 1] (1.0 == SDR white).
// HDR content is tone mapped with the viewer's Reinhard-Jodie shoulder
// (content peak -> 1.0, mid tones untouched: no grey veil, no blown
// highlights); SDR content is clamped.
void ToneMapToSdr(FloatImage& image, bool hdrContent, float contentPeakNits);

// In place: composites over an opaque background colour (linear, straight).
void FlattenAlpha(FloatImage& image, float r, float g, float b);

// SDR relative linear -> BGRA8 premultiplied (encoded domain) for previews.
FrameBuffer ToBgra8Frame(const FloatImage& sdrLinear);

// SDR relative linear -> interleaved 8-bit sRGB, RGB or RGBA (straight alpha).
std::vector<std::uint8_t> PackSrgb8(const FloatImage& sdrLinear, bool withAlpha);

// scRGB -> interleaved 16-bit BT.2100 PQ, BT.2020 primaries (absolute nits:
// scRGB * 80), RGB or RGBA (straight alpha). Native byte order.
std::vector<std::uint16_t> PackPq16Bt2020(const FloatImage& scRgb, bool withAlpha);

}  // namespace yaiv::core
