// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/render_model.h"

#include <algorithm>
#include <cmath>

namespace yaiv::core {

namespace {

constexpr float kAssumedPeakNits = 1000.0f;

float Inv(double v) noexcept {
    return v > 0.0 ? static_cast<float>(1.0 / v) : 0.0f;
}

bool LayerActive(const RenderLayer& l) noexcept {
    return l.present && l.visible && l.textureWidth > 0 && l.textureHeight > 0 && l.imageRect.width > 0.0f &&
           l.imageRect.height > 0.0f;
}

float GridCoordinate(float pixel, float cell, float gap, float target, float source) noexcept {
    const float pitch = cell + gap;
    const float position = pixel - std::floor((target - (3.0f * cell + 2.0f * gap)) * 0.5f);
    const float index = std::floor(position / pitch);
    const float local = position - index * pitch;
    const float extent = std::min(cell, source);
    const float inner = local - std::floor((cell - extent) * 0.5f);
    if (index < 0.0f || index > 2.0f || inner < 0.0f || inner >= extent) {
        return -1.0f;
    }
    return std::floor((source - extent) * index * 0.5f) + inner;
}

void BuildMovingGridAxis(float (&edges)[4], float cell, float gap, float target, float source,
                         float viewOffset, float viewScale, float progress) noexcept {
    const float extent = std::min(cell, source);
    const float gridStart = std::floor((target - (3.0f * cell + 2.0f * gap)) * 0.5f) +
                            std::floor((cell - extent) * 0.5f);
    for (int i = 0; i < 3; ++i) {
        const float index = static_cast<float>(i);
        const float start = viewOffset + std::floor((source - extent) * index * 0.5f) * viewScale;
        edges[i] = std::lerp(start, gridStart + index * (cell + gap), progress);
    }
}

float MovingGridCoordinate(float pixel, float cell, float source, float scale, const float (&edges)[4]) noexcept {
    const float extent = std::min(cell, source);
    const float width = extent * scale;
    // Adjacent tiles can overlap when the source is small. Pick the closest centre.
    const int index = 2.0f * pixel < edges[0] + edges[1] + width ? 0 :
                      2.0f * pixel < edges[1] + edges[2] + width ? 1 : 2;
    const float inner = (pixel - edges[index]) / scale;
    return inner >= 0.0f && inner < extent
        ? std::floor((source - extent) * static_cast<float>(index) * 0.5f) + inner : -1.0f;
}

}  // namespace

OutputMode SelectOutputMode(const RenderInput& input) noexcept {
    if (!input.hdrContent) {
        return OutputMode::SdrPassthrough;
    }
    return input.display.hdrEnabled && input.hdrOutputRequested ? OutputMode::HdrDisplay : OutputMode::SdrToneMapped;
}

double LayerMagnification(const RenderInput& input, int layer) noexcept {
    if (layer < 0 || layer > 1) {
        return 0.0;
    }
    const RenderLayer& l = input.layers[static_cast<std::size_t>(layer)];
    if (l.textureWidth == 0) {
        return 0.0;
    }
    return input.scale * static_cast<double>(l.imageRect.width) / static_cast<double>(l.textureWidth);
}

bool LayerUsesNearest(const RenderInput& input, int layer) noexcept {
    if (layer < 0 || layer > 1 || input.layers[static_cast<std::size_t>(layer)].vector) {
        return false;
    }
    const double threshold = input.nearestMagnification > 0.0f ? input.nearestMagnification : 2.0;
    // Tiny epsilon: exactly 200 % must already be nearest.
    return LayerMagnification(input, layer) >= threshold - 1e-6;
}

std::array<std::array<float, 3>, 2> BackgroundColorsSrgb(BackgroundMode mode, bool darkTheme) noexcept {
    const auto grey = [](int v) {
        const float f = static_cast<float>(v) / 255.0f;
        return std::array<float, 3>{f, f, f};
    };
    switch (mode) {
        case BackgroundMode::Black: return {grey(0), grey(0)};
        case BackgroundMode::White: return {grey(255), grey(255)};
        case BackgroundMode::DarkGray: return {grey(0x33), grey(0x33)};
        case BackgroundMode::Checkerboard:
        default:
            // Low-contrast ("soft") squares that sit naturally on Mica.
            return darkTheme ? std::array<std::array<float, 3>, 2>{grey(0x3A), grey(0x2E)}
                             : std::array<std::array<float, 3>, 2>{grey(0xF7), grey(0xE3)};
    }
}

RenderConstants BuildRenderConstants(const RenderInput& in) noexcept {
    RenderConstants c{};
    const bool anyLayer = LayerActive(in.layers[0]) || LayerActive(in.layers[1]);
    c.view[0] = static_cast<float>(in.scale);
    c.view[1] = static_cast<float>(in.offsetX);
    c.view[2] = static_cast<float>(in.offsetY);
    c.view[3] = anyLayer ? 1.0f : 0.0f;

    c.image[0] = static_cast<float>(in.imageWidth);
    c.image[1] = static_cast<float>(in.imageHeight);
    c.image[2] = Inv(in.imageWidth);
    c.image[3] = Inv(in.imageHeight);
    c.imageClip[2] = c.image[0];
    c.imageClip[3] = c.image[1];
    if (in.imageClip.width > 0.0f && in.imageClip.height > 0.0f) {
        c.imageClip[0] = std::max(in.imageClip.x, 0.0f);
        c.imageClip[1] = std::max(in.imageClip.y, 0.0f);
        c.imageClip[2] = std::min(in.imageClip.x + in.imageClip.width, c.image[0]);
        c.imageClip[3] = std::min(in.imageClip.y + in.imageClip.height, c.image[1]);
    }
    if (in.astroGridProgress > 0.0f && in.targetWidth >= 12 && in.targetHeight >= 12) {
        constexpr float gap = 3.0f;
        c.astroGrid[0] = std::floor((static_cast<float>(in.targetWidth) - 2.0f * gap) / 3.0f);
        c.astroGrid[1] = std::floor((static_cast<float>(in.targetHeight) - 2.0f * gap) / 3.0f);
        c.astroGrid[2] = gap;
        const float progress = std::min(in.astroGridProgress, 1.0f);
        c.astroGrid[3] = progress;
        if (progress < 1.0f) {
            BuildMovingGridAxis(c.astroColumns, c.astroGrid[0], gap, static_cast<float>(in.targetWidth),
                                c.image[0], c.view[1], c.view[0], progress);
            BuildMovingGridAxis(c.astroRows, c.astroGrid[1], gap, static_cast<float>(in.targetHeight),
                                c.image[1], c.view[2], c.view[0], progress);
            c.astroColumns[3] = std::lerp(c.view[0], 1.0f, progress);
            // Keep the whole image behind the tiles until the motion is under way.
            const float fade = std::clamp((progress - 0.26f) / (0.94f - 0.26f), 0.0f, 1.0f);
            c.astroRows[3] = 1.0f - fade * fade * (3.0f - 2.0f * fade);
        }
    }

    for (int i = 0; i < 2; ++i) {
        const auto idx = static_cast<std::size_t>(i);
        const RenderLayer& l = in.layers[idx];
        const bool active = LayerActive(l);
        c.layerRect[idx][0] = l.imageRect.x;
        c.layerRect[idx][1] = l.imageRect.y;
        c.layerRect[idx][2] = active ? 1.0f / l.imageRect.width : 0.0f;
        c.layerRect[idx][3] = active ? 1.0f / l.imageRect.height : 0.0f;
        c.layerParams[idx][0] = active ? 1.0f : 0.0f;
        const bool nearest = c.astroGrid[3] >= 1.0f
            ? l.textureWidth == in.imageWidth && l.textureHeight == in.imageHeight
            : c.astroGrid[3] == 0.0f && LayerUsesNearest(in, i);
        c.layerParams[idx][1] = active && nearest ? 1.0f : 0.0f;
        c.layerParams[idx][2] = l.encoding == LayerEncoding::LinearHalf ? 1.0f : 0.0f;
    }

    const OutputMode mode = SelectOutputMode(in);
    const float sdrWhite = in.display.sdrWhiteNits > 0.0f ? in.display.sdrWhiteNits : kScRgbWhiteNits;
    const float whiteScale = in.display.hdrEnabled ? sdrWhite / kScRgbWhiteNits : 1.0f;
    // Absolute HDR content (1.0 scRGB == 80 nits, 203 nits diffuse white) should
    // never be dimmed below 1:1 absolute nits when the Windows SDR brightness
    // slider is set low; keep desktop SDR white for SDR content & backgrounds.
    const float hdrRefWhite = std::max(sdrWhite, kHdrReferenceWhiteNits);
    const float imageWhiteScale = mode == OutputMode::HdrDisplay ? hdrRefWhite / kScRgbWhiteNits : whiteScale;
    const float contentPeakNits = in.contentPeakNits > 0.0f ? in.contentPeakNits : kAssumedPeakNits;
    const float displayPeakNits = in.display.maxLuminanceNits > 0.0f ? in.display.maxLuminanceNits : kAssumedPeakNits;
    c.tone[0] = static_cast<float>(static_cast<std::int32_t>(mode));
    // scRGB (1.0 == 80 nits) -> relative to reference white (HDR: 203 nits).
    c.tone[1] = in.hdrContent ? kScRgbWhiteNits / kHdrReferenceWhiteNits : 1.0f;
    c.tone[2] = imageWhiteScale;
    c.tone[3] = static_cast<float>(static_cast<std::int32_t>(in.toneMap));
    c.peaks[0] = std::max(contentPeakNits / kHdrReferenceWhiteNits, 1.0f);
    c.peaks[1] = std::max(displayPeakNits / hdrRefWhite, 1.0f);
    c.peaks[2] = whiteScale;
    c.peaks[3] = in.darkTheme ? 1.0f : 0.0f;

    const auto colors = BackgroundColorsSrgb(in.background, in.darkTheme);
    for (int k = 0; k < 3; ++k) {
        const auto ki = static_cast<std::size_t>(k);
        c.bgColorA[ki] = SrgbToLinear(colors[0][ki]);
        c.bgColorB[ki] = SrgbToLinear(colors[1][ki]);
    }
    c.bgColorA[3] = 1.0f;
    c.bgColorB[3] = 1.0f;
    c.bgParams[0] = std::max(in.checkerSizePx, 1.0f);
    c.bgParams[1] = static_cast<float>(in.offsetX);
    c.bgParams[2] = static_cast<float>(in.offsetY);
    c.bgParams[3] = in.background == BackgroundMode::Checkerboard ? 1.0f : 0.0f;

    c.target[0] = static_cast<float>(in.targetWidth);
    c.target[1] = static_cast<float>(in.targetHeight);
    c.target[2] = Inv(in.targetWidth);
    c.target[3] = Inv(in.targetHeight);

    for (std::size_t i = 0; i < kMaxFrostedCircles; ++i) {
        const FrostedCircle& fc = in.frostedCircles[i];
        const bool active = fc.radius > 0.0f && fc.opacity > 0.001f;
        c.frostedCircles[i][0] = active ? fc.centerX : 0.0f;
        c.frostedCircles[i][1] = active ? fc.centerY : 0.0f;
        c.frostedCircles[i][2] = active ? fc.radius : 0.0f;
        c.frostedCircles[i][3] = active ? std::clamp(fc.opacity, 0.0f, 1.0f) : 0.0f;
        c.frostedHover[i] = active ? std::clamp(fc.hover, 0.0f, 1.0f) : 0.0f;
    }
    for (std::size_t i = 0; i < kMaxFrostedPanels; ++i) {
        const FrostedPanel& fp = in.frostedPanels[i];
        const float w = fp.right - fp.left;
        const float h = fp.bottom - fp.top;
        const bool active = w > 1.0f && h > 1.0f && fp.opacity > 0.001f;
        const float halfW = active ? w * 0.5f : 0.0f;
        const float halfH = active ? h * 0.5f : 0.0f;
        c.frostedPanelsRect[i][0] = active ? (fp.left + halfW) : 0.0f;
        c.frostedPanelsRect[i][1] = active ? (fp.top + halfH) : 0.0f;
        c.frostedPanelsRect[i][2] = halfW;
        c.frostedPanelsRect[i][3] = halfH;
        c.frostedPanelsParam[i][0] = active ? std::clamp(fp.cornerRadius, 0.0f, std::min(halfW, halfH)) : 0.0f;
        c.frostedPanelsParam[i][1] = active ? std::clamp(fp.opacity, 0.0f, 1.0f) : 0.0f;
        c.frostedPanelsParam[i][2] = 0.0f;
        c.frostedPanelsParam[i][3] = 0.0f;
    }
    c.frostedStyle[0] = std::clamp(in.frostedStyle.buttonOpacity, 0.0f, 1.0f);
    c.frostedStyle[1] = std::clamp(in.frostedStyle.buttonBlur, 0.0f, 2.0f);
    c.frostedStyle[2] = std::clamp(in.frostedStyle.panelOpacity, 0.0f, 1.0f);
    c.frostedStyle[3] = std::clamp(in.frostedStyle.panelBlur, 0.0f, 2.0f);
    c.frostedBrightness[0] = std::clamp(in.frostedStyle.buttonBrightness, 0.0f, 2.0f);
    c.frostedBrightness[1] = std::clamp(in.frostedStyle.panelBrightness, 0.0f, 2.0f);
    c.frostedBrightness[2] = 0.0f;
    c.frostedBrightness[3] = 0.0f;
    return c;
}

std::array<float, 4> ShadePixel(const RenderConstants& c, float px, float py, const LayerSampler& sampler) {
    if (c.view[3] == 0.0f || !(c.view[0] > 0.0f)) {
        return {0.0f, 0.0f, 0.0f, 0.0f};
    }
    float ix = (px - c.view[1]) / c.view[0];
    float iy = (py - c.view[2]) / c.view[0];
    float opacity = 1.0f;
    if (c.astroGrid[3] >= 1.0f) {
        ix = GridCoordinate(px, c.astroGrid[0], c.astroGrid[2], c.target[0], c.image[0]);
        iy = GridCoordinate(py, c.astroGrid[1], c.astroGrid[2], c.target[1], c.image[1]);
    } else if (c.astroGrid[3] > 0.0f) {
        const float gx = MovingGridCoordinate(px, c.astroGrid[0], c.image[0], c.astroColumns[3], c.astroColumns);
        const float gy = MovingGridCoordinate(py, c.astroGrid[1], c.image[1], c.astroColumns[3], c.astroRows);
        if (gx >= 0.0f && gy >= 0.0f) {
            ix = gx;
            iy = gy;
        } else {
            opacity = c.astroRows[3];
        }
    }
    if (opacity <= 0.0f || ix < c.imageClip[0] || iy < c.imageClip[1] ||
        ix >= c.imageClip[2] || iy >= c.imageClip[3]) {
        return {0.0f, 0.0f, 0.0f, 0.0f};  // outside the picture: transparent (Mica shows through)
    }

    // Detail layer wins where it has coverage, the base layer elsewhere.
    int layer = -1;
    float u = 0.0f;
    float v = 0.0f;
    for (int i = 1; i >= 0; --i) {
        const auto idx = static_cast<std::size_t>(i);
        if (c.layerParams[idx][0] == 0.0f) {
            continue;
        }
        const float lu = (ix - c.layerRect[idx][0]) * c.layerRect[idx][2];
        const float lv = (iy - c.layerRect[idx][1]) * c.layerRect[idx][3];
        if (lu >= 0.0f && lv >= 0.0f && lu < 1.0f && lv < 1.0f) {
            layer = i;
            u = lu;
            v = lv;
            break;
        }
    }

    std::array<float, 3> rgb = {0.0f, 0.0f, 0.0f};  // premultiplied linear relative
    float a = 0.0f;
    if (layer >= 0 && sampler) {
        const auto idx = static_cast<std::size_t>(layer);
        const std::array<float, 4> s = sampler(layer, u, v, c.layerParams[idx][1] != 0.0f);
        a = std::clamp(s[3], 0.0f, 1.0f);
        if (c.layerParams[idx][2] == 0.0f) {  // sRGB-encoded premultiplied
            for (std::size_t k = 0; k < 3; ++k) {
                rgb[k] = a > 0.0f ? SrgbToLinear(s[k] / a) * a : 0.0f;
            }
        } else {
            rgb = {s[0], s[1], s[2]};
        }
        for (float& x : rgb) {
            x *= c.tone[1];
        }
    }

    std::array<float, 3> out = {0.0f, 0.0f, 0.0f};
    if (a > 0.0f) {
        std::array<float, 3> straight = {rgb[0] / a, rgb[1] / a, rgb[2] / a};
        const auto mode = static_cast<OutputMode>(static_cast<std::int32_t>(c.tone[0]));
        if (mode == OutputMode::HdrDisplay) {
            straight = DisplayMap(straight, c.peaks[0], c.peaks[1]);
        } else if (mode == OutputMode::SdrToneMapped) {
            straight = ToneMap(straight, c.peaks[0], static_cast<ToneMapOperator>(static_cast<std::int32_t>(c.tone[3])));
        }
        for (std::size_t k = 0; k < 3; ++k) {
            out[k] = straight[k] * c.tone[2] * a;
        }
    }

    // Transparency background (inside the picture only), composited in linear light.
    const float* bg = c.bgColorA;
    if (c.bgParams[3] != 0.0f) {
        const float size = c.bgParams[0];
        const auto cx = static_cast<long long>(std::floor((px - c.bgParams[1]) / size));
        const auto cy = static_cast<long long>(std::floor((py - c.bgParams[2]) / size));
        bg = ((cx + cy) & 1) == 0 ? c.bgColorA : c.bgColorB;
    }
    const float inv = 1.0f - a;
    const float bgScale = c.peaks[2] > 0.0f ? c.peaks[2] : c.tone[2];
    const float matte = opacity < 1.0f ? SrgbToLinear((c.peaks[3] > 0.5f ? 28.0f : 243.0f) / 255.0f) * bgScale : 0.0f;
    return {std::lerp(matte, out[0] + bg[0] * bgScale * inv, opacity),
            std::lerp(matte, out[1] + bg[1] * bgScale * inv, opacity),
            std::lerp(matte, out[2] + bg[2] * bgScale * inv, opacity), 1.0f};
}

}  // namespace yaiv::core
