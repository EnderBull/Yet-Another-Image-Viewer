// SPDX-License-Identifier: GPL-3.0-or-later
// Platform independent model of the D3D11 image renderer:
//   - RenderInput        : what the app wants on screen (viewport, layers,
//                          display HDR state, background, user toggles);
//   - RenderConstants    : the exact constant buffer the HLSL pixel shader
//                          reads (16-byte rows, mirrored in render/shaders.hlsl.h);
//   - ShadePixel         : CPU reference of the pixel shader (unit tested), so
//                          sampling, HDR / SDR output and the transparency
//                          background are specified and verified without a GPU.
//
// Coordinates: target pixels (swap chain, physical pixels); image space in
// source pixels; view = offset + image * scale (same as yaiv::core::Viewport).
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "yaiv/core/color_transfer.h"

namespace yaiv::core {

enum class BackgroundMode : std::int32_t {
    Checkerboard = 0,  // soft checkerboard following the light / dark theme (default)
    Black = 1,
    White = 2,
    DarkGray = 3,
};
inline constexpr std::int32_t kBackgroundModeCount = 4;

enum class LayerEncoding : std::int32_t {
    Srgb8 = 0,       // BGRA8 premultiplied in the sRGB-encoded domain
    LinearHalf = 1,  // RGBA16F premultiplied linear scRGB
};

enum class OutputMode : std::int32_t {
    SdrPassthrough = 0,  // SDR content: linear * SDR white scale
    HdrDisplay = 1,      // HDR content on an HDR display, highlights above SDR white
    SdrToneMapped = 2,   // HDR content tone mapped into SDR range
};

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct DisplayState {
    bool hdrEnabled = false;          // Windows HDR is on for the window's monitor
    float maxLuminanceNits = 0.0f;    // 0 = unknown (1000 assumed when HDR is on)
    float sdrWhiteNits = 80.0f;       // system "SDR content brightness" white level
};

struct RenderLayer {
    bool present = false;
    bool visible = true;
    bool vector = false;              // rasterised vector art: never nearest-neighbour
    std::uint32_t textureWidth = 0;
    std::uint32_t textureHeight = 0;
    LayerEncoding encoding = LayerEncoding::Srgb8;
    RectF imageRect{};                // area covered, in image (source) pixels
};

inline constexpr std::size_t kMaxFrostedCircles = 4;
inline constexpr std::size_t kMaxFrostedPanels = 3;

struct FrostedCircle {
    float centerX = 0.0f;  // swap chain physical pixels
    float centerY = 0.0f;
    float radius = 0.0f;
    float opacity = 0.0f;  // 0..1 proximity reveal
    float hover = 0.0f;    // 0..1 hover brighten
};

struct FrostedPanel {
    float left = 0.0f;     // swap chain physical pixels
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    float cornerRadius = 10.0f;
    float opacity = 0.0f;  // 0..1 visibility / morph alpha
};

struct FrostedStyle {
    float buttonOpacity = 0.50f;     // 0..1 tint opacity for the 4 circular buttons
    float buttonBlur = 1.0f;         // 0..2 blur strength for the 4 circular buttons
    float panelOpacity = 0.58f;      // 0..1 tint opacity for Dock + Left/Right panels
    float panelBlur = 1.0f;          // 0..2 blur strength for Dock + Left/Right panels
    float buttonBrightness = 1.0f;   // 0..2 perceptual brightness for the 4 circular buttons
    float panelBrightness = 1.0f;    // 0..2 perceptual brightness for Dock + Left/Right panels
};

struct RenderInput {
    std::uint32_t targetWidth = 0;
    std::uint32_t targetHeight = 0;
    double scale = 1.0;
    double offsetX = 0.0;
    double offsetY = 0.0;
    double imageWidth = 0.0;
    double imageHeight = 0.0;
    RectF imageClip{};             // empty means the full image
    float astroGridProgress = 0.0f;  // 0 = whole image, 1 = nine original-scale regions
    bool hdrContent = false;
    float contentPeakNits = 0.0f;     // 0 = unknown (1000 assumed)
    bool hdrOutputRequested = true;   // user HDR <-> SDR comparison toggle
    BackgroundMode background = BackgroundMode::Checkerboard;
    bool darkTheme = false;
    float checkerSizePx = 8.0f;
    float nearestMagnification = 2.0f;  // target px per texel at which sampling turns nearest
    ToneMapOperator toneMap = ToneMapOperator::ReinhardJodie;
    DisplayState display{};
    std::array<RenderLayer, 2> layers{};  // 0 = base (preview / frame), 1 = detail (full / vector region)
    std::array<FrostedCircle, kMaxFrostedCircles> frostedCircles{};
    std::array<FrostedPanel, kMaxFrostedPanels> frostedPanels{};
    FrostedStyle frostedStyle{};
};

// Constant buffer (HLSL cbuffer RenderConstants : register(b0)).
struct alignas(16) RenderConstants {
    float view[4];            // scale, offsetX, offsetY, anyLayer
    float image[4];           // width, height, 1/width, 1/height
    float layerRect[2][4];    // x, y, 1/width, 1/height (image space)
    float layerParams[2][4];  // enabled, nearest, encoding, 0
    float tone[4];            // outputMode, contentScale, whiteScale, toneMapOperator
    float peaks[4];           // contentPeakRel, displayPeakRel, bgWhiteScale, darkTheme
    float bgColorA[4];        // linear relative RGB, 1
    float bgColorB[4];
    float bgParams[4];        // checkerSize, originX, originY, checkerboard?
    float target[4];          // width, height, 1/width, 1/height
    float frostedCircles[kMaxFrostedCircles][4];    // cx, cy, radius, opacity (swap chain pixels)
    float frostedHover[kMaxFrostedCircles];         // hover brighten (0..1)
    float frostedPanelsRect[kMaxFrostedPanels][4];  // cx, cy, halfW, halfH (swap chain pixels)
    float frostedPanelsParam[kMaxFrostedPanels][4]; // cornerRadius, opacity, 0, 0
    float frostedStyle[4];                          // buttonOpacity, buttonBlur, panelOpacity, panelBlur
    float frostedBrightness[4];                     // buttonBrightness, panelBrightness, 0, sdrEncode (backend)
    float astroGrid[4];                             // cell width, cell height, gap, progress
    float astroColumns[4];                          // three moving left edges, tile scale
    float astroRows[4];                             // three moving top edges, backdrop opacity
    float imageClip[4];                             // left, top, right, bottom in source pixels
};
static_assert(sizeof(RenderConstants) == 29 * 16, "RenderConstants is mirrored in HLSL");

OutputMode SelectOutputMode(const RenderInput& input) noexcept;
// Target pixels per texel of a layer at the current zoom.
double LayerMagnification(const RenderInput& input, int layer) noexcept;
bool LayerUsesNearest(const RenderInput& input, int layer) noexcept;
// sRGB-encoded background colours of a mode / theme (A, B; B == A for solids).
std::array<std::array<float, 3>, 2> BackgroundColorsSrgb(BackgroundMode mode, bool darkTheme) noexcept;

RenderConstants BuildRenderConstants(const RenderInput& input) noexcept;

// Layer sampler of the CPU reference: (layer, u, v, nearest) -> premultiplied
// texel in the layer's own encoding, u / v in [0,1] texture space.
using LayerSampler = std::function<std::array<float, 4>(int layer, float u, float v, bool nearest)>;

// CPU reference of the pixel shader at target pixel centre (px, py).
// Returns premultiplied scRGB (what is written to the FP16 swap chain).
std::array<float, 4> ShadePixel(const RenderConstants& constants, float px, float py, const LayerSampler& sampler);

}  // namespace yaiv::core
