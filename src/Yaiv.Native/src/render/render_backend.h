// SPDX-License-Identifier: GPL-3.0-or-later
// GPU backend interface behind yaiv_renderer_* (ABI v3).
//
// native_render_abi.cpp owns the platform-neutral state (layers, display
// state, argument validation, RenderInput -> RenderConstants through
// Yaiv.Core); the backend only owns the device, swap chain and textures:
//   Windows DLL : Direct3D 11 / DXGI FP16 scRGB backend (d3d11_backend.cpp)
//   Unit tests  : a recording fake backend supplied by the test executable
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/render_model.h"
#include "yaiv_native.h"

namespace yaiv::native::render {

struct BackendInfo {
    bool isWarp = false;
    std::uint32_t featureLevel = 0;
    std::uint32_t maxTextureDimension = 0;
    std::uint32_t deviceResets = 0;
    bool panelAttached = false;
};

// GPU payload of a texture; owned by Texture, created by the backend.
class BackendTexture {
public:
    virtual ~BackendTexture() = default;
};

// A decoded image uploaded to the GPU. The decoded pixels stay referenced so
// the backend can re-create the GPU resource after a device reset.
struct Texture {
    std::shared_ptr<const core::DecodedImage> source;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    core::PixelFormat format = core::PixelFormat::Unknown;
    std::uint32_t flags = 0;          // core::ImageFlags of the source
    float contentPeakNits = 0.0f;
    std::shared_ptr<BackendTexture> gpu;
    std::shared_ptr<const core::DecodedImage> nextFrame{};  // consumed by CreateTexture
};

struct DisplayQuery {
    core::DisplayState state{};
    float minLuminanceNits = 0.0f;
    float maxFullFrameLuminanceNits = 0.0f;
    std::uint32_t bitsPerColor = 8;
    std::int32_t colorSpace = 0;
    bool outputChanged = false;       // monitor, composition mode or display ICC changed
};

struct FrameTarget {
    void* window;
    int turns;
};

class IRenderBackend {
public:
    virtual ~IRenderBackend() = default;

    // Any thread. `error` receives a diagnostic on failure.
    virtual yaiv_status Initialize(bool forceWarp, bool debugLayer, std::string& error) = 0;
    virtual BackendInfo Info() const = 0;

    // UI thread.
    virtual yaiv_status AttachPanel(void* swapChainPanel, std::string& error) = 0;
    virtual yaiv_status DetachPanel() = 0;
    virtual yaiv_status Resize(std::uint32_t width, std::uint32_t height, float compositionScaleX,
                               float compositionScaleY, std::string& error) = 0;
    // Current swap chain size in pixels (0 x 0 before the first resize).
    virtual std::uint32_t TargetWidth() const = 0;
    virtual std::uint32_t TargetHeight() const = 0;

    // Any thread (thread-safe). Fills texture.gpu.
    virtual yaiv_status CreateTexture(Texture& texture, std::string& error) = 0;

    // UI thread. A temporary target receives a still instead of advancing
    // the panel swap chain. Its lifetime is independent of the image layers.
    virtual yaiv_status Render(const core::RenderConstants& constants, Texture* layer0, Texture* layer1,
                               std::string& error, const FrameTarget* target) = 0;
    virtual void ReleaseFrame() = 0;

    // UI thread. HDR state of the monitor showing `hwnd`.
    virtual yaiv_status QueryDisplay(void* hwnd, DisplayQuery& out, std::string& error) = 0;
    virtual void Trim() = 0;
};

// Platform factory (Windows: D3D11; tests: fake). May return nullptr.
std::unique_ptr<IRenderBackend> CreatePlatformRenderBackend();

}  // namespace yaiv::native::render
