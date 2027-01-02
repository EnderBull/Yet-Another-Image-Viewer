// SPDX-License-Identifier: GPL-3.0-or-later
// yaiv_renderer_* (ABI v3): platform-neutral half of the GPU renderer.
// Validates arguments, keeps the layer / display state, builds the shader
// constants with Yaiv.Core (BuildRenderConstants) and drives the platform
// backend (render/render_backend.h).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <string>

#include "abi_types.h"
#include "render/render_backend.h"
#include "yaiv_native.h"

static_assert(sizeof(yaiv_renderer_config) == 16, "yaiv_renderer_config layout is mirrored in C#");
static_assert(sizeof(yaiv_renderer_info) == 24, "yaiv_renderer_info layout is mirrored in C#");
static_assert(sizeof(yaiv_display_info) == 32, "yaiv_display_info layout is mirrored in C#");
static_assert(sizeof(yaiv_rect_f) == 16, "yaiv_rect_f layout is mirrored in C#");
static_assert(sizeof(yaiv_frosted_circle) == 32, "yaiv_frosted_circle layout is mirrored in C#");
static_assert(sizeof(yaiv_frosted_panel) == 32, "yaiv_frosted_panel layout is mirrored in C#");
static_assert(sizeof(yaiv_frosted_style) == 24, "yaiv_frosted_style layout is mirrored in C#");
static_assert(sizeof(yaiv_render_params) == 104, "yaiv_render_params layout is mirrored in C#");
static_assert(offsetof(yaiv_render_params, image_clip) == 88);
constexpr auto kRenderParamsWithoutTransition = offsetof(yaiv_render_params, astro_grid_progress);
static_assert(kRenderParamsWithoutTransition == 80);
static_assert(offsetof(yaiv_render_params, scale) == 8, "yaiv_render_params layout is mirrored in C#");
static_assert(offsetof(yaiv_render_params, dark_theme) == 48, "yaiv_render_params layout is mirrored in C#");
static_assert(offsetof(yaiv_render_params, tone_map_operator) == 72, "yaiv_render_params layout is mirrored in C#");

using yaiv::native::render::Texture;

struct yaiv_texture {
    std::shared_ptr<Texture> texture;
};

namespace {

struct LayerState {
    std::shared_ptr<Texture> texture;
    bool wholeImage = true;
    yaiv::core::RectF rect{};
    bool visible = true;
    bool vector = false;
};

}  // namespace

struct yaiv_renderer {
    mutable std::mutex mutex;
    std::unique_ptr<yaiv::native::render::IRenderBackend> backend;
    LayerState layers[2];
    std::array<yaiv::core::FrostedCircle, yaiv::core::kMaxFrostedCircles> frostedCircles{};
    std::array<yaiv::core::FrostedPanel, yaiv::core::kMaxFrostedPanels> frostedPanels{};
    yaiv::core::FrostedStyle frostedStyle{};
    yaiv::core::DisplayState display{};
    bool displayKnown = false;
    std::string lastError;
};

namespace {

void SetError(yaiv_renderer& r, const std::string& message) {
    try {
        r.lastError = message;
    } catch (...) {
    }
}

bool ValidLayer(int32_t layer) noexcept {
    return layer == YAIV_LAYER_BASE || layer == YAIV_LAYER_DETAIL;
}

bool Finite(double v) noexcept {
    return std::isfinite(v);
}

}  // namespace

extern "C" {

yaiv_status YAIV_CALL yaiv_renderer_create(const yaiv_renderer_config* config, yaiv_renderer** outRenderer) {
    if (outRenderer == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outRenderer = nullptr;
    if (config != nullptr && config->struct_size < sizeof(yaiv_renderer_config)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        auto renderer = std::make_unique<yaiv_renderer>();
        renderer->backend = yaiv::native::render::CreatePlatformRenderBackend();
        if (!renderer->backend) {
            return YAIV_E_UNSUPPORTED;
        }
        std::string error;
        const yaiv_status status = renderer->backend->Initialize(config != nullptr && config->force_warp != 0,
                                                                 config != nullptr && config->debug_layer != 0, error);
        if (status != YAIV_OK) {
            return status;
        }
        *outRenderer = renderer.release();
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

void YAIV_CALL yaiv_renderer_destroy(yaiv_renderer* renderer) {
    if (renderer == nullptr) {
        return;
    }
    {
        std::lock_guard lock(renderer->mutex);
        renderer->layers[0] = {};
        renderer->layers[1] = {};
        renderer->backend.reset();
    }
    delete renderer;
}

yaiv_status YAIV_CALL yaiv_renderer_get_info(const yaiv_renderer* renderer, yaiv_renderer_info* outInfo) {
    if (renderer == nullptr || outInfo == nullptr || outInfo->struct_size < sizeof(yaiv_renderer_info)) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    const yaiv::native::render::BackendInfo b = renderer->backend->Info();
    yaiv_renderer_info info{};
    info.struct_size = sizeof(yaiv_renderer_info);
    info.is_warp = b.isWarp ? 1 : 0;
    info.feature_level = b.featureLevel;
    info.max_texture_dimension = b.maxTextureDimension;
    info.device_resets = b.deviceResets;
    info.panel_attached = b.panelAttached ? 1 : 0;
    *outInfo = info;
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_renderer_get_last_error(const yaiv_renderer* renderer, char* buffer, int32_t bufferSize,
                                                   int32_t* requiredSize) {
    if (renderer == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(renderer->mutex);
        return yaiv::native::abi::CopyString(renderer->lastError, buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_renderer_attach_panel(yaiv_renderer* renderer, void* swapChainPanel) {
    if (renderer == nullptr || swapChainPanel == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(renderer->mutex);
        std::string error;
        const yaiv_status status = renderer->backend->AttachPanel(swapChainPanel, error);
        if (status != YAIV_OK) {
            SetError(*renderer, error);
        }
        return status;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_renderer_detach_panel(yaiv_renderer* renderer) {
    if (renderer == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    return renderer->backend->DetachPanel();
}

yaiv_status YAIV_CALL yaiv_renderer_resize(yaiv_renderer* renderer, uint32_t width, uint32_t height,
                                           float compositionScaleX, float compositionScaleY) {
    if (renderer == nullptr || !(compositionScaleX > 0.0f) || !(compositionScaleY > 0.0f) ||
        !std::isfinite(compositionScaleX) || !std::isfinite(compositionScaleY)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(renderer->mutex);
        std::string error;
        // A collapsed panel still needs a valid swap chain: clamp to 1 x 1.
        const yaiv_status status = renderer->backend->Resize(std::clamp<uint32_t>(width, 1u, 16384u),
                                                             std::clamp<uint32_t>(height, 1u, 16384u),
                                                             compositionScaleX, compositionScaleY, error);
        if (status != YAIV_OK) {
            SetError(*renderer, error);
        }
        return status;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_renderer_create_texture(yaiv_renderer* renderer, const yaiv_image* image,
                                                   yaiv_texture** outTexture) {
    if (outTexture == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outTexture = nullptr;
    if (renderer == nullptr || image == nullptr || !image->image || !image->image->frame.Valid()) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const auto& decoded = *image->image;
        auto texture = std::make_shared<Texture>();
        texture->source = image->image;
        texture->nextFrame = image->nextFrame;
        texture->width = decoded.frame.Width();
        texture->height = decoded.frame.Height();
        texture->format = decoded.frame.Format();
        texture->flags = decoded.flags;
        texture->contentPeakNits = decoded.contentPeakNits;
        std::string error;
        // No renderer lock: the backend's CreateTexture is thread-safe and may
        // run on a worker while the UI thread renders.
        const yaiv_status status = renderer->backend->CreateTexture(*texture, error);
        if (status != YAIV_OK) {
            std::lock_guard lock(renderer->mutex);
            SetError(*renderer, error);
            return status;
        }
        *outTexture = new yaiv_texture{std::move(texture)};
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

void YAIV_CALL yaiv_texture_release(yaiv_texture* texture) {
    delete texture;
}

yaiv_status YAIV_CALL yaiv_renderer_set_layer(yaiv_renderer* renderer, int32_t layer, const yaiv_texture* texture,
                                              const yaiv_rect_f* imageRect, int32_t isVector) {
    if (renderer == nullptr || !ValidLayer(layer) || (texture != nullptr && !texture->texture)) {
        return YAIV_E_INVALID_ARG;
    }
    if (imageRect != nullptr &&
        (!(imageRect->width > 0.0f) || !(imageRect->height > 0.0f) || !std::isfinite(imageRect->x) ||
         !std::isfinite(imageRect->y) || !std::isfinite(imageRect->width) || !std::isfinite(imageRect->height))) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    LayerState& l = renderer->layers[layer];
    if (texture == nullptr) {
        l = LayerState{};
        return YAIV_OK;
    }
    l.texture = texture->texture;
    l.wholeImage = imageRect == nullptr;
    l.rect = imageRect != nullptr ? yaiv::core::RectF{imageRect->x, imageRect->y, imageRect->width, imageRect->height}
                                  : yaiv::core::RectF{};
    l.vector = isVector != 0;
    l.visible = true;
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_renderer_set_layer_visible(yaiv_renderer* renderer, int32_t layer, int32_t visible) {
    if (renderer == nullptr || !ValidLayer(layer)) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    renderer->layers[layer].visible = visible != 0;
    return YAIV_OK;
}

static yaiv_status RenderFrame(yaiv_renderer* renderer, const yaiv_render_params* params,
                                const yaiv::native::render::FrameTarget* target) {
    if (renderer == nullptr || params == nullptr || params->struct_size < kRenderParamsWithoutTransition) {
        return YAIV_E_INVALID_ARG;
    }
    if (!Finite(params->scale) || !(params->scale > 0.0) || !Finite(params->offset_x) || !Finite(params->offset_y) ||
        !Finite(params->image_width) || !Finite(params->image_height) || params->image_width < 0.0 ||
        params->image_height < 0.0 || params->background < YAIV_BACKGROUND_CHECKERBOARD ||
        params->background > YAIV_BACKGROUND_DARK_GRAY) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(renderer->mutex);
        yaiv::core::RenderInput in;
        in.targetWidth = renderer->backend->TargetWidth();
        in.targetHeight = renderer->backend->TargetHeight();
        in.scale = params->scale;
        in.offsetX = params->offset_x;
        in.offsetY = params->offset_y;
        in.imageWidth = params->image_width;
        in.imageHeight = params->image_height;
        if (params->struct_size >= offsetof(yaiv_render_params, image_clip) + sizeof(yaiv_rect_f)) {
            const auto& clip = params->image_clip;
            if (!Finite(clip.x) || !Finite(clip.y) || !Finite(clip.width) || !Finite(clip.height) ||
                clip.width < 0.0f || clip.height < 0.0f) return YAIV_E_INVALID_ARG;
            in.imageClip = {clip.x, clip.y, clip.width, clip.height};
        }
        in.astroGridProgress = params->struct_size >= kRenderParamsWithoutTransition + sizeof(float)
            ? params->astro_grid_progress : (params->astro_grid == 1 ? 1.0f : 0.0f);
        in.hdrOutputRequested = params->hdr_output != 0;
        in.background = static_cast<yaiv::core::BackgroundMode>(params->background);
        in.darkTheme = params->dark_theme != 0;
        in.checkerSizePx = params->checker_size_px > 0.0f ? params->checker_size_px : 8.0f;
        in.nearestMagnification = params->nearest_magnification > 0.0f ? params->nearest_magnification : 2.0f;
        in.toneMap = params->tone_map_operator == 1 ? yaiv::core::ToneMapOperator::AcesFitted
                                                    : yaiv::core::ToneMapOperator::ReinhardJodie;
        in.display = renderer->display;
        in.frostedCircles = renderer->frostedCircles;
        in.frostedPanels = renderer->frostedPanels;
        in.frostedStyle = renderer->frostedStyle;
        in.hdrContent = params->hdr_content != 0;
        in.contentPeakNits = params->content_peak_nits > 0.0f ? params->content_peak_nits : 0.0f;

        Texture* textures[2] = {nullptr, nullptr};
        for (int i = 0; i < 2; ++i) {
            const LayerState& l = renderer->layers[i];
            yaiv::core::RenderLayer& rl = in.layers[static_cast<std::size_t>(i)];
            if (!l.texture) {
                continue;
            }
            textures[i] = l.texture.get();
            rl.present = true;
            rl.visible = l.visible;
            rl.vector = l.vector;
            rl.textureWidth = l.texture->width;
            rl.textureHeight = l.texture->height;
            rl.encoding = l.texture->format == yaiv::core::PixelFormat::Rgba16FloatPremultiplied
                              ? yaiv::core::LayerEncoding::LinearHalf
                              : yaiv::core::LayerEncoding::Srgb8;
            rl.imageRect = l.wholeImage ? yaiv::core::RectF{0.0f, 0.0f, static_cast<float>(params->image_width),
                                                            static_cast<float>(params->image_height)}
                                        : l.rect;
            if (l.visible && (l.texture->flags & yaiv::core::kImageFlagHdr) != 0) {
                in.hdrContent = true;
                if (in.contentPeakNits <= 0.0f) {
                    in.contentPeakNits = l.texture->contentPeakNits;
                }
            }
        }
        const yaiv::core::RenderConstants constants = yaiv::core::BuildRenderConstants(in);
        std::string error;
        const yaiv_status status = renderer->backend->Render(constants, textures[0], textures[1], error, target);
        if (status != YAIV_OK) {
            SetError(*renderer, error);
        }
        return status;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_renderer_render(yaiv_renderer* renderer, const yaiv_render_params* params) {
    return RenderFrame(renderer, params, nullptr);
}

yaiv_status YAIV_CALL yaiv_renderer_hold_frame(yaiv_renderer* renderer, const yaiv_render_params* params,
                                               void* hwnd, int32_t quarterTurns) {
    if (!hwnd || quarterTurns < 0 || quarterTurns > 3) return YAIV_E_INVALID_ARG;
    const yaiv::native::render::FrameTarget target{hwnd, quarterTurns};
    return RenderFrame(renderer, params, &target);
}

void YAIV_CALL yaiv_renderer_release_frame(yaiv_renderer* renderer) {
    if (!renderer) return;
    std::lock_guard lock(renderer->mutex);
    renderer->backend->ReleaseFrame();
}

yaiv_status YAIV_CALL yaiv_renderer_update_display(yaiv_renderer* renderer, void* hwnd, yaiv_display_info* outInfo,
                                                   int32_t* outChanged) {
    if (outChanged != nullptr) {
        *outChanged = 0;
    }
    if (renderer == nullptr || (outInfo != nullptr && outInfo->struct_size < sizeof(yaiv_display_info))) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(renderer->mutex);
        yaiv::native::render::DisplayQuery q;
        std::string error;
        const yaiv_status status = renderer->backend->QueryDisplay(hwnd, q, error);
        if (status != YAIV_OK) {
            SetError(*renderer, error);
            return status;
        }
        const yaiv::core::DisplayState& old = renderer->display;
        const bool changed = q.outputChanged || !renderer->displayKnown || old.hdrEnabled != q.state.hdrEnabled ||
                             std::fabs(old.maxLuminanceNits - q.state.maxLuminanceNits) > 0.5f ||
                             std::fabs(old.sdrWhiteNits - q.state.sdrWhiteNits) > 0.5f;
        renderer->display = q.state;
        renderer->displayKnown = true;
        if (outChanged != nullptr) {
            *outChanged = changed ? 1 : 0;
        }
        if (outInfo != nullptr) {
            yaiv_display_info info{};
            info.struct_size = sizeof(yaiv_display_info);
            info.hdr_enabled = q.state.hdrEnabled ? 1 : 0;
            info.max_luminance_nits = q.state.maxLuminanceNits;
            info.min_luminance_nits = q.minLuminanceNits;
            info.max_full_frame_luminance_nits = q.maxFullFrameLuminanceNits;
            info.sdr_white_nits = q.state.sdrWhiteNits;
            info.bits_per_color = q.bitsPerColor;
            info.color_space = q.colorSpace;
            *outInfo = info;
        }
        return YAIV_OK;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_renderer_set_frosted_circles(yaiv_renderer* renderer,
                                                        const yaiv_frosted_circle* circles, int32_t count) {
    if (renderer == nullptr || count < 0 || (count > 0 && circles == nullptr)) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    renderer->frostedCircles = {};
    const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(count), yaiv::core::kMaxFrostedCircles);
    for (std::size_t i = 0; i < n; ++i) {
        const yaiv_frosted_circle& src = circles[i];
        if (!std::isfinite(src.center_x) || !std::isfinite(src.center_y) || !std::isfinite(src.radius) ||
            !std::isfinite(src.opacity) || !std::isfinite(src.hover)) {
            continue;
        }
        renderer->frostedCircles[i] = yaiv::core::FrostedCircle{
            src.center_x, src.center_y, std::max(src.radius, 0.0f),
            std::clamp(src.opacity, 0.0f, 1.0f), std::clamp(src.hover, 0.0f, 1.0f),
        };
    }
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_renderer_set_frosted_panels(yaiv_renderer* renderer,
                                                       const yaiv_frosted_panel* panels, int32_t count) {
    if (renderer == nullptr || count < 0 || (count > 0 && panels == nullptr)) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    renderer->frostedPanels = {};
    const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(count), yaiv::core::kMaxFrostedPanels);
    for (std::size_t i = 0; i < n; ++i) {
        const yaiv_frosted_panel& src = panels[i];
        if (!std::isfinite(src.left) || !std::isfinite(src.top) || !std::isfinite(src.right) ||
            !std::isfinite(src.bottom) || !std::isfinite(src.corner_radius) || !std::isfinite(src.opacity)) {
            continue;
        }
        renderer->frostedPanels[i] = yaiv::core::FrostedPanel{
            src.left, src.top, src.right, src.bottom,
            std::max(src.corner_radius, 0.0f), std::clamp(src.opacity, 0.0f, 1.0f),
        };
    }
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_renderer_set_frosted_style(yaiv_renderer* renderer, const yaiv_frosted_style* style) {
    if (renderer == nullptr || style == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    if (!std::isfinite(style->button_opacity) || !std::isfinite(style->button_blur) ||
        !std::isfinite(style->panel_opacity) || !std::isfinite(style->panel_blur) ||
        !std::isfinite(style->button_brightness) || !std::isfinite(style->panel_brightness)) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    renderer->frostedStyle = yaiv::core::FrostedStyle{
        std::clamp(style->button_opacity, 0.0f, 1.0f),
        std::clamp(style->button_blur, 0.0f, 2.0f),
        std::clamp(style->panel_opacity, 0.0f, 1.0f),
        std::clamp(style->panel_blur, 0.0f, 2.0f),
        std::clamp(style->button_brightness, 0.0f, 2.0f),
        std::clamp(style->panel_brightness, 0.0f, 2.0f),
    };
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_renderer_trim(yaiv_renderer* renderer) {
    if (renderer == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(renderer->mutex);
    renderer->backend->Trim();
    return YAIV_OK;
}

}  // extern "C"
