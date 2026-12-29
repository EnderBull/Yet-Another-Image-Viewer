// SPDX-License-Identifier: GPL-3.0-or-later
// Direct3D 11 / DXGI 1.6 backend of yaiv_renderer (Windows only).
//
//   device     : hardware (BGRA support) -> automatic WARP fallback
//   swap chain : CreateSwapChainForComposition, R16G16B16A16_FLOAT,
//                FLIP_DISCARD (FLIP_SEQUENTIAL fallback), premultiplied alpha,
//                colour space RGB_FULL_G10_NONE_P709 (scRGB), bound to a WinUI 3
//                SwapChainPanel through ISwapChainPanelNative
//                {63AAD0B8-7C24-40FF-85A8-640D944CC325}; inverse DPI scale via
//                IDXGISwapChain2::SetMatrixTransform
//   textures   : uploaded with initial data on any thread (free-threaded
//                ID3D11Device), mip chain generated on the UI thread
//   device lost: DXGI_ERROR_DEVICE_REMOVED / RESET -> recreate the device,
//                shaders, swap chain (re-bound to the panel) and re-upload the
//                layer textures from their decoded pixels
//   displays   : window's dominant monitor, Windows Advanced Color / SDR white,
//                DXGI luminance and a device RGB transform for legacy SDR
#include "render/render_backend.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dxgi1_6.h>
#include <icm.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "color/icc_transform.h"
#include "render/d3d11_shaders.h"
#include "yaiv/core/color_transfer.h"

namespace yaiv::native::render {

namespace {

using Microsoft::WRL::ComPtr;

// WinUI 3 (Microsoft.UI.Xaml) ISwapChainPanelNative. NOT the UWP
// Windows.UI.Xaml interface {F92F19D2-3ADE-45A6-A20C-F6F1EA90554B}: a WinUI 3
// SwapChainPanel answers E_NOINTERFACE for that one.
struct ISwapChainPanelNativeWinUI3 : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetSwapChain(IDXGISwapChain* swapChain) = 0;
};
constexpr IID kIidSwapChainPanelNativeWinUI3 = {0x63aad0b8, 0x7c24, 0x40ff, {0x85, 0xa8, 0x64, 0x0d, 0x94, 0x4c, 0xc3, 0x25}};

constexpr DXGI_FORMAT kSwapChainFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr float kDefaultSdrWhiteNits = 80.0f;

enum class DisplayMode { Sdr, WideColorSdr, Hdr };

std::string HrMessage(const char* what, HRESULT hr) {
    char buffer[200];
    std::snprintf(buffer, sizeof(buffer), "D3D11 renderer: %s failed (HRESULT 0x%08lX)", what,
                  static_cast<unsigned long>(hr));
    ::OutputDebugStringA(buffer);
    ::OutputDebugStringA("\n");
    return buffer;
}

bool IsDeviceLost(HRESULT hr) noexcept {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

DXGI_FORMAT TextureFormat(core::PixelFormat format) noexcept {
    switch (format) {
        case core::PixelFormat::Bgra8Premultiplied: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case core::PixelFormat::Rgba16FloatPremultiplied: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

class D3D11Texture final : public BackendTexture {
public:
    ComPtr<ID3D11Texture2D> upload;          // one mip, initial data (any thread)
    ComPtr<ID3D11ShaderResourceView> srv;    // final view (mip chain when available)
    ComPtr<ID3D11ShaderResourceView> singleLevel;
    std::uint64_t generation = 0;            // device generation it was created on
    std::uint64_t textureId = 0;             // monotonic unique id for blur cache keying
};

std::atomic<std::uint64_t> gNextTextureId{1};

struct BlurTarget {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    void Reset() noexcept {
        srv.Reset();
        rtv.Reset();
        texture.Reset();
        width = 0;
        height = 0;
    }
};

struct BlurConstantsData {
    float srcInvW = 0.0f;
    float srcInvH = 0.0f;
    float dstInvW = 0.0f;
    float dstInvH = 0.0f;
};

struct BlurSceneKey {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t generation = 0;
    std::uint64_t layer0Id = 0;
    std::uint64_t layer1Id = 0;
    float view[4]{};
    float image[4]{};
    float layerRect[2][4]{};
    float layerParams[2][4]{};
    float tone[4]{};
    float peaks[4]{};
    float bgColorA[4]{};
    float bgColorB[4]{};
    float bgParams[4]{};
    float target[4]{};
    float astroGrid[4]{};

    bool operator==(const BlurSceneKey& other) const noexcept {
        return std::memcmp(this, &other, sizeof(BlurSceneKey)) == 0;
    }
};

bool NeedsFrostedBlur(const core::RenderConstants& c) noexcept {
    const float btnBlur = c.frostedStyle[1];
    const float panelBlur = c.frostedStyle[3];
    if (btnBlur > 0.005f) {
        for (int i = 0; i < 4; ++i) {
            if (c.frostedCircles[i][2] > 0.5f && c.frostedCircles[i][3] > 0.002f) {
                return true;
            }
        }
    }
    if (panelBlur > 0.005f) {
        for (int i = 0; i < 3; ++i) {
            if (c.frostedPanelsRect[i][2] > 0.5f && c.frostedPanelsRect[i][3] > 0.5f &&
                c.frostedPanelsParam[i][1] > 0.002f) {
                return true;
            }
        }
    }
    return false;
}

std::optional<DISPLAYCONFIG_PATH_INFO> DisplayPathFor(HMONITOR monitor) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (monitor == nullptr || !::GetMonitorInfoW(monitor, &info)) {
        return std::nullopt;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG rc = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 4; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        rc = ::GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (rc != ERROR_SUCCESS) {
            return std::nullopt;
        }
        paths.resize(pathCount);
        modes.resize(modeCount);
        rc = ::QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (rc == ERROR_SUCCESS) {
            paths.resize(pathCount);
            break;
        }
        if (rc != ERROR_INSUFFICIENT_BUFFER) {
            return std::nullopt;
        }
    }
    if (rc != ERROR_SUCCESS) {
        return std::nullopt;
    }
    for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (::DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) {
            continue;
        }
        return path;
    }
    return std::nullopt;
}

float SdrWhiteNitsFor(const DISPLAYCONFIG_PATH_TARGET_INFO& target) {
    DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
    white.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white), target.adapterId, target.id};
    if (::DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0) {
        return static_cast<float>(white.SDRWhiteLevel) / 1000.0f * kDefaultSdrWhiteNits;
    }
    return kDefaultSdrWhiteNits;
}

DisplayMode DisplayModeFor(const DISPLAYCONFIG_PATH_TARGET_INFO& target, bool dxgiHdr) {
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 current{};
    current.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof(current), target.adapterId, target.id};
    if (::DisplayConfigGetDeviceInfo(&current.header) == ERROR_SUCCESS) {
        if (current.activeColorMode == DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR) {
            return DisplayMode::Hdr;
        }
        return current.activeColorMode == DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG
            ? DisplayMode::WideColorSdr : DisplayMode::Sdr;
    }
    // Older Windows reports HDR and automatic SDR color management with one flag.
    if (dxgiHdr) {
        return DisplayMode::Hdr;
    }
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO legacy{};
    legacy.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(legacy), target.adapterId, target.id};
    return ::DisplayConfigGetDeviceInfo(&legacy.header) == ERROR_SUCCESS && legacy.advancedColorEnabled
        ? DisplayMode::WideColorSdr : DisplayMode::Sdr;
}

std::filesystem::path LegacyDisplayProfile(const DISPLAYCONFIG_PATH_INFO& display) {
    WCS_PROFILE_MANAGEMENT_SCOPE scope{};
    const auto adapter = display.targetInfo.adapterId;
    const auto source = display.sourceInfo.id;
    if (FAILED(::ColorProfileGetDisplayUserScope(adapter, source, &scope))) {
        return {};
    }
    wchar_t* name = nullptr;
    const auto status = ::ColorProfileGetDisplayDefault(scope, adapter, source, CPT_ICC,
                                                         CPST_STANDARD_DISPLAY_COLOR_MODE, &name);
    const std::unique_ptr<wchar_t, decltype(&::LocalFree)> profile(name, &::LocalFree);
    if (FAILED(status) || !profile || *profile.get() == L'\0') {
        return {};
    }
    return std::filesystem::path(profile.get());
}

std::vector<std::uint8_t> ReadDisplayProfile(const std::filesystem::path& path) {
    // WCS resolves both a filename in the Windows color directory and a full path.
    const auto& name = path.native();
    PROFILE input{PROFILE_FILENAME, const_cast<wchar_t*>(name.c_str()),
                  static_cast<DWORD>((name.size() + 1) * sizeof(wchar_t))};
    const auto profile = ::OpenColorProfileW(&input, PROFILE_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
    if (!profile) {
        return {};
    }
    // HPROFILE is a Windows handle, but must be closed via CloseColorProfile.
    const std::unique_ptr<void, decltype(&::CloseColorProfile)> handle(profile, &::CloseColorProfile);
    DWORD bytes = 0;
    ::GetColorProfileFromHandle(handle.get(), nullptr, &bytes);
    constexpr auto maxProfileBytes = 32u * 1024 * 1024;
    if (bytes == 0 || bytes > maxProfileBytes) {
        return {};
    }
    std::vector<std::uint8_t> data(bytes);
    if (!::GetColorProfileFromHandle(handle.get(), data.data(), &bytes)) {
        return {};
    }
    data.resize(bytes);
    return data;
}

class D3D11Backend final : public IRenderBackend {
public:
    ~D3D11Backend() override {
        if (panelNative_) {
            panelNative_->SetSwapChain(nullptr);
        }
        if (context_) {
            context_->ClearState();
            context_->Flush();
        }
    }

    yaiv_status Initialize(bool forceWarp, bool debugLayer, std::string& error) override {
        forceWarp_ = forceWarp;
        debug_ = debugLayer;
        if (!CompileShaders(error)) {
            return YAIV_E_FAILED;
        }
        return CreateDeviceObjects(error) ? YAIV_OK : YAIV_E_FAILED;
    }

    BackendInfo Info() const override {
        BackendInfo info;
        info.isWarp = warp_;
        info.featureLevel = static_cast<std::uint32_t>(featureLevel_);
        info.maxTextureDimension = MaxTextureDimension();
        info.deviceResets = resets_;
        info.panelAttached = static_cast<bool>(panelNative_);
        return info;
    }

    yaiv_status AttachPanel(void* swapChainPanel, std::string& error) override {
        auto* unknown = static_cast<IUnknown*>(swapChainPanel);
        ComPtr<ISwapChainPanelNativeWinUI3> native;
        HRESULT hr = unknown->QueryInterface(kIidSwapChainPanelNativeWinUI3,
                                             reinterpret_cast<void**>(native.GetAddressOf()));
        if (FAILED(hr) || !native) {
            error = HrMessage("QueryInterface(WinUI 3 ISwapChainPanelNative)", hr);
            return YAIV_E_UNSUPPORTED;
        }
        if (!swapChain_ && !CreateSwapChain(error)) {
            return YAIV_E_FAILED;
        }
        hr = native->SetSwapChain(swapChain_.Get());
        if (FAILED(hr)) {
            error = HrMessage("ISwapChainPanelNative::SetSwapChain", hr);
            return YAIV_E_FAILED;
        }
        panelNative_ = native;
        return YAIV_OK;
    }

    yaiv_status DetachPanel() override {
        if (panelNative_) {
            panelNative_->SetSwapChain(nullptr);
            panelNative_.Reset();
        }
        return YAIV_OK;
    }

    yaiv_status Resize(std::uint32_t width, std::uint32_t height, float scaleX, float scaleY,
                       std::string& error) override {
        requestedWidth_ = std::max(width, 1u);
        requestedHeight_ = std::max(height, 1u);
        scaleX_ = scaleX;
        scaleY_ = scaleY;
        if (!swapChain_) {
            return !panelNative_ || Recover(error) ? YAIV_OK : YAIV_E_DEVICE_LOST;
        }
        if (requestedWidth_ != width_ || requestedHeight_ != height_ || !rtv_) {
            ReleaseBlurPyramid();
            rtv_.Reset();
            context_->OMSetRenderTargets(0, nullptr, nullptr);
            context_->Flush();
            const HRESULT hr = swapChain_->ResizeBuffers(0, requestedWidth_, requestedHeight_, DXGI_FORMAT_UNKNOWN, 0);
            if (IsDeviceLost(hr)) {
                return Recover(error) ? YAIV_OK : YAIV_E_DEVICE_LOST;
            }
            if (FAILED(hr)) {
                error = HrMessage("IDXGISwapChain::ResizeBuffers", hr);
                return YAIV_E_FAILED;
            }
            if (!CreateRenderTarget(swapChain_.Get(), rtv_.GetAddressOf(), error)) {
                return YAIV_E_FAILED;
            }
            width_ = requestedWidth_;
            height_ = requestedHeight_;
            SetColorSpace(swapChain_.Get(), swapChainMode_);
        }
        ApplyMatrix();
        return YAIV_OK;
    }

    std::uint32_t TargetWidth() const override { return swapChain_ ? width_ : 0u; }
    std::uint32_t TargetHeight() const override { return swapChain_ ? height_ : 0u; }

    yaiv_status CreateTexture(Texture& texture, std::string& error) override {
        ComPtr<ID3D11Device> device;
        std::uint64_t generation = 0;
        std::future<ComPtr<ID3D11Texture2D>> prepared;
        {
            std::lock_guard lock(deviceMutex_);
            device = device_;
            generation = generation_;
            // Compare ownership, never just a pixel address that can be recycled.
            if (uploadAhead_.valid() && uploadGeneration_ == generation &&
                !uploadSource_.owner_before(texture.source) && !texture.source.owner_before(uploadSource_)) {
                prepared = std::move(uploadAhead_);
            } else {
                DiscardCompletedUpload();
            }
        }
        if (!device) {
            error = "D3D11 renderer: no device";
            return YAIV_E_DEVICE_LOST;
        }
        auto gpu = std::make_shared<D3D11Texture>();
        if (prepared.valid()) {
            gpu->upload = prepared.get();  // only wait for the exact requested frame
        }
        if (!gpu->upload) {
            const yaiv_status status = Upload(device.Get(), texture.source->frame, *gpu, error);
            if (status != YAIV_OK) {
                return status;
            }
        }
        gpu->generation = generation;
        gpu->textureId = gNextTextureId.fetch_add(1, std::memory_order_relaxed);
        texture.gpu = std::move(gpu);
        if (texture.nextFrame) {
            UploadAhead(device, generation, std::move(texture.nextFrame));
        }
        return YAIV_OK;
    }

    yaiv_status Render(const core::RenderConstants& constants, Texture* layer0, Texture* layer1,
                       std::string& error, const FrameTarget* target) override {
        if (target && (!swapChain_ || !rtv_ || !layer0)) return YAIV_E_FAILED;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!swapChain_ || !rtv_) {
                if (!panelNative_) {
                    return YAIV_OK;  // not attached yet
                }
                const yaiv_status rebuilt = Resize(requestedWidth_, requestedHeight_, scaleX_, scaleY_, error);
                if (rebuilt != YAIV_OK) {
                    return rebuilt;
                }
            }
            const bool singleLevel = constants.astroGrid[3] > 0.0f;
            ID3D11ShaderResourceView* views[2] = {Prepare(layer0, singleLevel, error), Prepare(layer1, singleLevel, error)};
            const std::uint64_t layer0Id =
                (layer0 && layer0->gpu) ? static_cast<const D3D11Texture*>(layer0->gpu.get())->textureId : 0;
            const std::uint64_t layer1Id =
                (layer1 && layer1->gpu) ? static_cast<const D3D11Texture*>(layer1->gpu.get())->textureId : 0;

            core::RenderConstants gpuConstants = constants;
            // The render call can rebuild the swap chain after constants were prepared.
            gpuConstants.target[0] = static_cast<float>(width_);
            gpuConstants.target[1] = static_cast<float>(height_);
            gpuConstants.target[2] = 1.0f / gpuConstants.target[0];
            gpuConstants.target[3] = 1.0f / gpuConstants.target[1];
            // Signal swap-chain output mode to PSMain:
            //   z = premultiplied alpha output (for DXGI_ALPHA_MODE_PREMULTIPLIED over Mica)
            //   w = device RGB or sRGB encoding (legacy SDR swap chains)
            const bool linearOutput = swapChainMode_ != DisplayMode::Sdr;
            auto* displayLut = !linearOutput && displayMode_ == DisplayMode::Sdr ? displayLutView_.Get() : nullptr;
            gpuConstants.frostedBrightness[2] = alphaIgnored_ ? 0.0f : 1.0f;
            gpuConstants.frostedBrightness[3] = linearOutput ? 0.0f : 1.0f;
            gpuConstants.bgColorA[3] = displayLut ? 1.0f : 0.0f;

            D3D11_MAPPED_SUBRESOURCE mapped{};
            HRESULT hr = context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
            if (FAILED(hr)) {
                if (IsDeviceLost(hr) && attempt == 0 && Recover(error)) {
                    continue;
                }
                error = HrMessage("Map(constants)", hr);
                return IsDeviceLost(hr) ? YAIV_E_DEVICE_LOST : YAIV_E_FAILED;
            }
            std::memcpy(mapped.pData, &gpuConstants, sizeof(gpuConstants));
            context_->Unmap(constants_.Get(), 0);

            const bool useBlur = NeedsFrostedBlur(gpuConstants) && EnsureBlurPyramid(gpuConstants, views, layer0Id, layer1Id);

            ID3D11RenderTargetView* rtv = rtv_.Get();
            const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
            // When the swap chain uses DXGI_ALPHA_MODE_IGNORE, clear to a clean theme-matched
            // matte canvas (linear scaled to SDR white on FP16 HDR, direct sRGB on G22 SDR);
            // in PREMULTIPLIED fallback, clear to 0.
            float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (alphaIgnored_ || target) {
                const bool dark = gpuConstants.peaks[3] > 0.5f;
                const float srgbLevel = dark ? (0x1C / 255.0f) : (0xF3 / 255.0f);
                const float bgScale = gpuConstants.peaks[2] > 0.0f ? gpuConstants.peaks[2] : gpuConstants.tone[2];
                const float clearVal = linearOutput ? (core::SrgbToLinear(srgbLevel) * bgScale) : srgbLevel;
                clear[0] = clearVal;
                clear[1] = clearVal;
                clear[2] = clearVal;
                clear[3] = 1.0f;
            }
            ID3D11SamplerState* samplers[3] = {linear_.Get(), point_.Get(), bilinear_.Get()};
            ID3D11Buffer* cb = constants_.Get();
            ID3D11ShaderResourceView* mainViews[] = {
                views[0],
                views[1],
                useBlur ? blurSceneHalf_.srv.Get() : nullptr,
                useBlur ? blurMid_.srv.Get() : nullptr,
                useBlur ? blurHigh_.srv.Get() : nullptr,
                displayLut,
            };
            context_->OMSetRenderTargets(1, &rtv, nullptr);
            context_->RSSetViewports(1, &viewport);
            context_->RSSetState(raster_.Get());
            context_->ClearRenderTargetView(rtv, clear);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(vs_.Get(), nullptr, 0);
            context_->PSSetShader(ps_.Get(), nullptr, 0);
            context_->PSSetConstantBuffers(0, 1, &cb);
            context_->PSSetSamplers(0, 3, samplers);
            context_->PSSetShaderResources(0, static_cast<UINT>(std::size(mainViews)), mainViews);
            context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* none[std::size(mainViews)]{};
            context_->PSSetShaderResources(0, static_cast<UINT>(std::size(none)), none);

            if (target) {
                // Keep the panel's front buffer intact. No readback, conversion,
                // or cache of the picture is needed for ordinary presentation.
                context_->OMSetRenderTargets(0, nullptr, nullptr);
                hr = HoldFrame(*target);
                if (FAILED(hr)) {
                    error = HrMessage("HoldFrame", hr);
                    return YAIV_E_FAILED;
                }
                return YAIV_OK;
            }

            // Sync interval 0: the compositor picks the newest frame at the next
            // vblank; the UI thread is never blocked on vsync.
            hr = swapChain_->Present(0, 0);
            if (IsDeviceLost(hr)) {
                if (attempt == 0 && Recover(error)) {
                    continue;  // draw once more on the new device
                }
                return YAIV_E_DEVICE_LOST;
            }
            if (FAILED(hr)) {
                error = HrMessage("IDXGISwapChain::Present", hr);
                return YAIV_E_FAILED;
            }
            return YAIV_OK;
        }
        return YAIV_E_DEVICE_LOST;
    }

    void ReleaseFrame() override {
        frameTarget_.Reset();
        frameDevice_.Reset();
    }

    // A single, immutable composition surface survives both ResizeBuffers
    // and clearing the outgoing photo. Copy the finished draw on the same
    // GPU, including the calibrated SDR / FP16 scRGB output of the shader.
    HRESULT HoldFrame(const FrameTarget& target) {
        const HWND hwnd = static_cast<HWND>(target.window);
        RECT client{};
        if (!GetClientRect(hwnd, &client)) return E_INVALIDARG;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDCompositionDevice> device;
        ComPtr<IDCompositionTarget> window;
        ComPtr<IDCompositionVisual> visual;
        ComPtr<IDCompositionSurface> surface;
        HRESULT hr = device_.As(&dxgi);
        if (SUCCEEDED(hr)) hr = DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&device));
        if (SUCCEEDED(hr)) hr = device->CreateTargetForHwnd(hwnd, TRUE, &window);
        if (SUCCEEDED(hr)) hr = device->CreateVisual(&visual);
        const auto format = swapChainMode_ == DisplayMode::Sdr ? DXGI_FORMAT_B8G8R8A8_UNORM : kSwapChainFormat;
        if (SUCCEEDED(hr)) hr = device->CreateSurface(width_, height_, format, DXGI_ALPHA_MODE_PREMULTIPLIED, &surface);
        if (FAILED(hr)) return hr;

        POINT origin{};
        ComPtr<IDXGISurface> buffer;
        hr = surface->BeginDraw(nullptr, IID_PPV_ARGS(&buffer), &origin);
        if (FAILED(hr)) return hr;
        ComPtr<ID3D11Texture2D> dst;
        hr = buffer.As(&dst);
        if (SUCCEEDED(hr)) {
            ComPtr<ID3D11Resource> src;
            rtv_->GetResource(&src);
            context_->CopySubresourceRegion(dst.Get(), 0, origin.x, origin.y, 0, src.Get(), 0, nullptr);
        }
        const HRESULT end = surface->EndDraw();
        if (FAILED(hr) || FAILED(end)) return FAILED(hr) ? hr : end;

        // Integer translations and quarter turns only. The borderless
        // window crops the work-area-sized surface around its pixel centre.
        const float w = static_cast<float>(width_), h = static_cast<float>(height_);
        const D2D_MATRIX_3X2_F rotations[] = {
            {1, 0, 0, 1, 0, 0}, {0, 1, -1, 0, h, 0},
            {-1, 0, 0, -1, w, h}, {0, -1, 1, 0, 0, w}
        };
        auto transform = rotations[target.turns];
        const bool odd = (target.turns & 1) != 0;
        transform._31 += static_cast<float>(client.right / 2 - static_cast<int>(odd ? height_ : width_) / 2);
        transform._32 += static_cast<float>(client.bottom / 2 - static_cast<int>(odd ? width_ : height_) / 2);
        hr = visual->SetTransform(transform);
        if (SUCCEEDED(hr)) hr = visual->SetContent(surface.Get());
        if (SUCCEEDED(hr)) hr = window->SetRoot(visual.Get());
        if (SUCCEEDED(hr)) hr = device->Commit();
        if (SUCCEEDED(hr)) hr = device->WaitForCommitCompletion();
        if (FAILED(hr)) return hr;
        frameTarget_ = std::move(window);
        frameDevice_ = std::move(device);
        return S_OK;
    }

    yaiv_status QueryDisplay(void* hwnd, DisplayQuery& out, std::string& error) override {
        const HWND window = static_cast<HWND>(hwnd);
        HMONITOR monitor = window != nullptr ? ::MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
                                             : ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        const bool monitorChanged = monitor != lastMonitor_ || !displayValid_;
        const auto now = ::GetTickCount64();
        if (monitorChanged || now >= nextDisplayQuery_) {
            const bool factoryChanged = !displayFactory_ || !displayFactory_->IsCurrent();
            if (factoryChanged) {
                displayFactory_.Reset();
                const HRESULT hr = ::CreateDXGIFactory1(IID_PPV_ARGS(&displayFactory_));
                if (FAILED(hr)) {
                    error = HrMessage("CreateDXGIFactory1", hr);
                    return YAIV_E_FAILED;
                }
            }
            DisplayQuery current{};
            FindOutput(monitor, current);
            auto mode = current.state.hdrEnabled ? DisplayMode::Hdr : DisplayMode::Sdr;
            const auto path = DisplayPathFor(monitor);
            if (path) {
                mode = DisplayModeFor(path->targetInfo, current.state.hdrEnabled);
            }
            current.state.hdrEnabled = mode == DisplayMode::Hdr;
            current.state.sdrWhiteNits = current.state.hdrEnabled && path
                ? SdrWhiteNitsFor(path->targetInfo) : kDefaultSdrWhiteNits;

            const bool refresh = monitorChanged || factoryChanged || mode != displayMode_ || !path;
            if (refresh) {
                discardProfileQuery_ = true;
            }
            const bool profileChanged = mode == DisplayMode::Sdr && PollDisplayProfile(path, refresh);
            current.outputChanged = monitorChanged || factoryChanged || mode != displayMode_ || profileChanged;
            lastMonitor_ = monitor;
            displayMode_ = mode;
            lastDisplay_ = current;
            displayValid_ = true;
            nextDisplayQuery_ = now + 1000;

            if (swapChain_ && mode != swapChainMode_) {
                std::string swapError;
                if (CreateSwapChainForMode(mode, swapError)) {
                    lastDisplay_.outputChanged = true;
                }
            }
        }
        out = lastDisplay_;
        if (swapChain_ && displayMode_ != swapChainMode_) {
            // Creation is transactional. Render for the retained surface until the next retry.
            out.state.hdrEnabled = false;
        }
        lastDisplay_.outputChanged = false;
        return YAIV_OK;
    }

    void Trim() override {
        {
            std::lock_guard lock(deviceMutex_);
            DiscardCompletedUpload();
        }
        ReleaseBlurPyramid();
        if (!context_) {
            return;
        }
        context_->ClearState();
        ComPtr<IDXGIDevice3> dxgi;
        if (SUCCEEDED(device_.As(&dxgi))) {
            dxgi->Trim();
        }
    }

private:
    // Keep the initial profile and monitor transitions synchronous. Windows
    // color management can block for several frame intervals on routine polls.
    // Only the renderer thread applies a result and rebuilds the device LUT.
    bool PollDisplayProfile(const std::optional<DISPLAYCONFIG_PATH_INFO>& path, bool refresh) {
        if (refresh) {
            return UpdateDisplayProfile(path ? LegacyDisplayProfile(*path) : std::filesystem::path{});
        }
        bool changed = false;
        if (profileQuery_.valid()) {
            if (profileQuery_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                return false;
            }
            auto profile = profileQuery_.get();
            if (!discardProfileQuery_) {
                changed = UpdateDisplayProfile(std::move(profile));
            }
        }
        try {
            profileQuery_ = std::async(std::launch::async, [display = *path] { return LegacyDisplayProfile(display); });
            discardProfileQuery_ = false;
        } catch (const std::system_error&) {
            return UpdateDisplayProfile(LegacyDisplayProfile(*path)) || changed;
        }
        return changed;
    }

    bool UpdateDisplayProfile(std::filesystem::path path) {
        std::filesystem::file_time_type modified{};
        if (path.is_absolute()) {
            std::error_code error;
            modified = std::filesystem::last_write_time(path, error);
            if (error) {
                path.clear();
                modified = {};
            }
        }
        if (path == displayProfilePath_ && modified == displayProfileModified_) {
            return false;
        }
        displayLutPixels_.clear();
        if (!path.empty()) {
            displayLutPixels_ = color::MakeDisplayLut(ReadDisplayProfile(path));
        }
        displayProfilePath_ = std::move(path);
        displayProfileModified_ = modified;
        CreateDisplayLutView();
        return true;
    }

    void CreateDisplayLutView() {
        displayLutView_.Reset();
        if (!device_ || displayLutPixels_.empty()) {
            return;
        }
        constexpr UINT edge = color::kDisplayLutEdge;
        const D3D11_TEXTURE3D_DESC desc{edge, edge, edge, 1, DXGI_FORMAT_R16G16B16A16_UNORM,
                                         D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA pixels{displayLutPixels_.data(), edge * 8, edge * edge * 8};
        ComPtr<ID3D11Texture3D> lut;
        HRESULT hr = device_->CreateTexture3D(&desc, &pixels, &lut);
        if (SUCCEEDED(hr)) {
            hr = device_->CreateShaderResourceView(lut.Get(), nullptr, &displayLutView_);
        }
        if (FAILED(hr)) {
            HrMessage("Create SDR display profile texture", hr);
        }
    }

    std::uint32_t MaxTextureDimension() const noexcept {
        return featureLevel_ >= D3D_FEATURE_LEVEL_11_0 ? 16384u : 8192u;
    }

    bool CompileShaders(std::string& error) {
        std::string source(kImageShaderHlsl);
        source += kImageShaderMainHlsl;
        const auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
            ComPtr<ID3DBlob> messages;
            const HRESULT hr = ::D3DCompile(source.data(), source.size(), "yaiv_image.hlsl", nullptr,
                                            nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS,
                                            0, &blob, &messages);
            if (FAILED(hr)) {
                error = HrMessage("D3DCompile", hr);
                if (messages) {
                    error.append(": ");
                    error.append(static_cast<const char*>(messages->GetBufferPointer()), messages->GetBufferSize());
                    ::OutputDebugStringA(error.c_str());
                }
                return false;
            }
            return true;
        };
        return compile("VSMain", "vs_4_0", vsBlob_) && compile("PSMain", "ps_4_0", psBlob_) &&
               compile("PSSceneHalf", "ps_4_0", psSceneHalfBlob_) &&
               compile("PSBlurDown", "ps_4_0", psBlurDownBlob_) &&
               compile("PSBlurUp", "ps_4_0", psBlurUpBlob_);
    }

    bool CreateDeviceObjects(std::string& error) {
        static constexpr D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        D3D_FEATURE_LEVEL level{};
        const auto attempt = [&](D3D_DRIVER_TYPE type, UINT flags) {
            HRESULT hr = ::D3D11CreateDevice(nullptr, type, nullptr, flags, kLevels, ARRAYSIZE(kLevels),
                                             D3D11_SDK_VERSION, &device, &level, &context);
            if (hr == E_INVALIDARG) {  // runtime without 11_1
                hr = ::D3D11CreateDevice(nullptr, type, nullptr, flags, kLevels + 1, ARRAYSIZE(kLevels) - 1,
                                         D3D11_SDK_VERSION, &device, &level, &context);
            }
            if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG) != 0) {  // SDK layers not installed
                hr = ::D3D11CreateDevice(nullptr, type, nullptr, flags & ~static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG),
                                         kLevels + 1, ARRAYSIZE(kLevels) - 1, D3D11_SDK_VERSION, &device, &level, &context);
            }
            return hr;
        };
        const UINT flags = static_cast<UINT>(D3D11_CREATE_DEVICE_BGRA_SUPPORT) | (debug_ ? static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG) : 0u);
        bool warp = forceWarp_;
        HRESULT hr = E_FAIL;
        if (!warp) {
            hr = attempt(D3D_DRIVER_TYPE_HARDWARE, flags);
        }
        if (warp || FAILED(hr)) {
            warp = true;  // no usable GPU (remote session, broken driver): software rasteriser, never a black window
            hr = attempt(D3D_DRIVER_TYPE_WARP, flags);
        }
        if (FAILED(hr)) {
            error = HrMessage("D3D11CreateDevice (hardware and WARP)", hr);
            return false;
        }

        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
        ComPtr<ID3D11PixelShader> psSceneHalf;
        ComPtr<ID3D11PixelShader> psBlurDown;
        ComPtr<ID3D11PixelShader> psBlurUp;
        hr = device->CreateVertexShader(vsBlob_->GetBufferPointer(), vsBlob_->GetBufferSize(), nullptr, &vs);
        if (SUCCEEDED(hr)) {
            hr = device->CreatePixelShader(psBlob_->GetBufferPointer(), psBlob_->GetBufferSize(), nullptr, &ps);
        }
        if (SUCCEEDED(hr)) {
            hr = device->CreatePixelShader(psSceneHalfBlob_->GetBufferPointer(), psSceneHalfBlob_->GetBufferSize(), nullptr,
                                           &psSceneHalf);
        }
        if (SUCCEEDED(hr)) {
            hr = device->CreatePixelShader(psBlurDownBlob_->GetBufferPointer(), psBlurDownBlob_->GetBufferSize(), nullptr,
                                           &psBlurDown);
        }
        if (SUCCEEDED(hr)) {
            hr = device->CreatePixelShader(psBlurUpBlob_->GetBufferPointer(), psBlurUpBlob_->GetBufferSize(), nullptr,
                                           &psBlurUp);
        }
        if (FAILED(hr)) {
            error = HrMessage("Create*Shader", hr);
            return false;
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(core::RenderConstants);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Buffer> cb;
        hr = device->CreateBuffer(&cbDesc, nullptr, &cb);
        ComPtr<ID3D11Buffer> blurCb;
        if (SUCCEEDED(hr)) {
            cbDesc.ByteWidth = sizeof(BlurConstantsData);
            hr = device->CreateBuffer(&cbDesc, nullptr, &blurCb);
        }
        if (FAILED(hr)) {
            error = HrMessage("CreateBuffer(constants)", hr);
            return false;
        }

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxAnisotropy = 8;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ComPtr<ID3D11SamplerState> linear;
        ComPtr<ID3D11SamplerState> point;
        ComPtr<ID3D11SamplerState> bilinear;
        hr = device->CreateSamplerState(&sd, &linear);
        if (FAILED(hr)) {
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.MaxAnisotropy = 1;
            hr = device->CreateSamplerState(&sd, &linear);
        }
        if (SUCCEEDED(hr)) {
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.MaxAnisotropy = 1;
            hr = device->CreateSamplerState(&sd, &bilinear);
        }
        if (SUCCEEDED(hr)) {
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
            sd.MaxAnisotropy = 1;
            hr = device->CreateSamplerState(&sd, &point);
        }
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ComPtr<ID3D11RasterizerState> raster;
        if (SUCCEEDED(hr)) {
            hr = device->CreateRasterizerState(&rd, &raster);
        }
        if (FAILED(hr)) {
            error = HrMessage("Create*State", hr);
            return false;
        }

        ComPtr<IDXGIDevice1> dxgiDevice;
        if (SUCCEEDED(device.As(&dxgiDevice))) {
            dxgiDevice->SetMaximumFrameLatency(1);
        }

        {
            std::lock_guard lock(deviceMutex_);
            device_ = device;
            ++generation_;
        }
        context_ = context;
        featureLevel_ = level;
        warp_ = warp;
        vs_ = vs;
        ps_ = ps;
        psSceneHalf_ = psSceneHalf;
        psBlurDown_ = psBlurDown;
        psBlurUp_ = psBlurUp;
        constants_ = cb;
        blurConstants_ = blurCb;
        linear_ = linear;
        bilinear_ = bilinear;
        point_ = point;
        raster_ = raster;
        CreateDisplayLutView();
        return true;
    }

    bool CreateSwapChain(std::string& error) {
        if (!displayValid_) {
            DisplayQuery init{};
            std::string ignored;
            QueryDisplay(nullptr, init, ignored);
        }
        return CreateSwapChainForMode(displayMode_, error) ||
            (displayMode_ != DisplayMode::Sdr && CreateSwapChainForMode(DisplayMode::Sdr, error));
    }

    bool CreateSwapChainForMode(DisplayMode mode, std::string& error) {
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        HRESULT hr = device_.As(&dxgiDevice);
        if (SUCCEEDED(hr)) {
            hr = dxgiDevice->GetAdapter(&adapter);
        }
        if (SUCCEEDED(hr)) {
            hr = adapter->GetParent(IID_PPV_ARGS(&factory));
        }
        if (FAILED(hr)) {
            error = HrMessage("IDXGIFactory2 from device", hr);
            return false;
        }

        // Advanced Color consumes scRGB. Legacy SDR preserves the WinUI-native
        // BGRA8 composition path, including its SDR brightness stability.
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = requestedWidth_;
        desc.Height = requestedHeight_;
        desc.Format = mode == DisplayMode::Sdr ? DXGI_FORMAT_B8G8R8A8_UNORM : kSwapChainFormat;
        desc.Stereo = FALSE;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;  // the only scaling composition swap chains accept

        ComPtr<IDXGISwapChain1> swapChain;
        hr = E_FAIL;
        const DXGI_ALPHA_MODE hdrAlphas[] = {DXGI_ALPHA_MODE_IGNORE, DXGI_ALPHA_MODE_PREMULTIPLIED};
        const DXGI_ALPHA_MODE sdrAlphas[] = {DXGI_ALPHA_MODE_PREMULTIPLIED, DXGI_ALPHA_MODE_IGNORE};
        const auto& alphas = mode == DisplayMode::Hdr ? hdrAlphas : sdrAlphas;
        const DXGI_SWAP_EFFECT effects[] = {DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL};
        for (const auto effect : effects) {
            desc.SwapEffect = effect;
            for (const auto alpha : alphas) {
                desc.AlphaMode = alpha;
                hr = factory->CreateSwapChainForComposition(device_.Get(), &desc, nullptr, &swapChain);
                if (SUCCEEDED(hr)) {
                    break;
                }
            }
            if (SUCCEEDED(hr)) {
                break;
            }
        }
        if (FAILED(hr)) {
            error = HrMessage("CreateSwapChainForComposition", hr);
            return false;
        }
        hr = SetColorSpace(swapChain.Get(), mode);
        if (FAILED(hr) && mode != DisplayMode::Sdr) {
            error = HrMessage("SetColorSpace1(scRGB)", hr);
            return false;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        if (!CreateRenderTarget(swapChain.Get(), rtv.GetAddressOf(), error)) {
            return false;
        }
        if (panelNative_) {
            hr = panelNative_->SetSwapChain(swapChain.Get());
            if (FAILED(hr)) {
                error = HrMessage("ISwapChainPanelNative::SetSwapChain", hr);
                return false;
            }
        }
        ReleaseBlurPyramid();
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        alphaIgnored_ = desc.AlphaMode == DXGI_ALPHA_MODE_IGNORE;
        swapChainMode_ = mode;
        swapChain_ = std::move(swapChain);
        rtv_ = std::move(rtv);
        width_ = desc.Width;
        height_ = desc.Height;
        ApplyMatrix();
        return true;
    }

    static HRESULT SetColorSpace(IDXGISwapChain1* swapChain, DisplayMode mode) {
        ComPtr<IDXGISwapChain3> swapChain3;
        const HRESULT hr = swapChain->QueryInterface(IID_PPV_ARGS(&swapChain3));
        const auto space = mode == DisplayMode::Sdr ? DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
                                                   : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        return FAILED(hr) ? hr : swapChain3->SetColorSpace1(space);
    }

    bool CreateRenderTarget(IDXGISwapChain1* swapChain, ID3D11RenderTargetView** rtv, std::string& error) {
        ComPtr<ID3D11Texture2D> backBuffer;
        HRESULT hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
        if (SUCCEEDED(hr)) {
            hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, rtv);
        }
        if (FAILED(hr)) {
            error = HrMessage("CreateRenderTargetView(back buffer)", hr);
            return false;
        }
        return true;
    }

    // The swap chain is sized in physical pixels; the panel lives in DIPs.
    void ApplyMatrix() {
        ComPtr<IDXGISwapChain2> swapChain2;
        if (!swapChain_ || FAILED(swapChain_.As(&swapChain2))) {
            return;
        }
        DXGI_MATRIX_3X2_F inverseScale{};
        inverseScale._11 = scaleX_ > 0.0f ? 1.0f / scaleX_ : 1.0f;
        inverseScale._22 = scaleY_ > 0.0f ? 1.0f / scaleY_ : 1.0f;
        swapChain2->SetMatrixTransform(&inverseScale);
    }

    // deviceMutex_ protects the single slot. Never wait for a stale upload
    // during navigation. The worker uses the free-threaded device only, and
    // owns both the immutable source and device until CreateTexture2D returns.
    void DiscardCompletedUpload() {
        if (uploadAhead_.valid() && uploadAhead_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            uploadAhead_ = {};
        }
    }

    void UploadAhead(ComPtr<ID3D11Device> device, std::uint64_t generation,
                     std::shared_ptr<const core::DecodedImage> next) {
        std::lock_guard lock(deviceMutex_);
        if (uploadAhead_.valid() || generation != generation_) {
            return;
        }
        uploadSource_ = next;
        uploadGeneration_ = generation;
        try {
            uploadAhead_ = std::async(std::launch::async, [device, next = std::move(next)] {
                D3D11Texture gpu;
                try {
                    std::string ignored;
                    Upload(device.Get(), next->frame, gpu, ignored);
                } catch (...) {
                    return ComPtr<ID3D11Texture2D>{};
                }
                return std::move(gpu.upload);
            });
        } catch (...) {
            // Optional work. CreateTexture falls back to the normal upload.
        }
    }

    static yaiv_status Upload(ID3D11Device* device, const core::FrameBuffer& fb, D3D11Texture& gpu, std::string& error) {
        const DXGI_FORMAT format = TextureFormat(fb.Format());
        if (format == DXGI_FORMAT_UNKNOWN || !fb.Valid()) {
            error = "D3D11 renderer: unsupported pixel format";
            return YAIV_E_UNSUPPORTED;
        }
        const std::uint32_t limit = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ? 16384u : 8192u;
        if (fb.Width() > limit || fb.Height() > limit) {
            error = "D3D11 renderer: image exceeds the maximum texture size";
            return YAIV_E_UNSUPPORTED;
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = fb.Width();
        desc.Height = fb.Height();
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = fb.Data();
        init.SysMemPitch = fb.Stride();
        gpu.srv.Reset();
        gpu.upload.Reset();
        const HRESULT hr = device->CreateTexture2D(&desc, &init, &gpu.upload);
        if (FAILED(hr)) {
            error = HrMessage("CreateTexture2D(upload)", hr);
            return hr == E_OUTOFMEMORY ? YAIV_E_OUT_OF_MEMORY : (IsDeviceLost(hr) ? YAIV_E_DEVICE_LOST : YAIV_E_FAILED);
        }
        return YAIV_OK;
    }

    // UI thread: makes the texture current on this device and builds the mip chain.
    ID3D11ShaderResourceView* Prepare(Texture* texture, bool singleLevel, std::string& error) {
        if (texture == nullptr || !texture->source) {
            return nullptr;
        }
        auto* gpu = static_cast<D3D11Texture*>(texture->gpu.get());
        if (gpu == nullptr || gpu->generation != generation_) {
            auto fresh = std::make_shared<D3D11Texture>();
            if (Upload(device_.Get(), texture->source->frame, *fresh, error) != YAIV_OK) {
                return nullptr;
            }
            fresh->generation = generation_;
            fresh->textureId = gNextTextureId.fetch_add(1, std::memory_order_relaxed);
            texture->gpu = fresh;
            gpu = fresh.get();
        }
        if (gpu->srv) {
            return gpu->srv.Get();
        }
        if (singleLevel) {
            if (!gpu->singleLevel) {
                const HRESULT hr = device_->CreateShaderResourceView(gpu->upload.Get(), nullptr, &gpu->singleLevel);
                if (FAILED(hr)) {
                    error = HrMessage("CreateShaderResourceView", hr);
                    return nullptr;
                }
            }
            return gpu->singleLevel.Get();
        }
        D3D11_TEXTURE2D_DESC desc{};
        gpu->upload->GetDesc(&desc);
        UINT support = 0;
        const bool canMip = std::max(desc.Width, desc.Height) > 1 &&
                            SUCCEEDED(device_->CheckFormatSupport(desc.Format, &support)) &&
                            (support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN) != 0;
        if (canMip) {
            D3D11_TEXTURE2D_DESC mipDesc = desc;
            mipDesc.MipLevels = 0;  // full chain
            mipDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            mipDesc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            ComPtr<ID3D11Texture2D> mipped;
            ComPtr<ID3D11ShaderResourceView> view;
            if (SUCCEEDED(device_->CreateTexture2D(&mipDesc, nullptr, &mipped)) &&
                SUCCEEDED(device_->CreateShaderResourceView(mipped.Get(), nullptr, &view))) {
                context_->CopySubresourceRegion(mipped.Get(), 0, 0, 0, 0, gpu->upload.Get(), 0, nullptr);
                context_->GenerateMips(view.Get());
                gpu->srv = view;
                gpu->singleLevel.Reset();
                gpu->upload.Reset();  // the mip chain holds the pixels now
                return gpu->srv.Get();
            }
        }
        const HRESULT hr = device_->CreateShaderResourceView(gpu->upload.Get(), nullptr, &gpu->srv);
        if (FAILED(hr)) {
            error = HrMessage("CreateShaderResourceView", hr);
            return nullptr;
        }
        return gpu->srv.Get();
    }

    bool CreateBlurTarget(BlurTarget& target, std::uint32_t w, std::uint32_t h) {
        w = std::max<std::uint32_t>(w, 1u);
        h = std::max<std::uint32_t>(h, 1u);
        if (target.texture && target.width == w && target.height == h) {
            return true;
        }
        target.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = kSwapChainFormat;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &target.texture)) ||
            FAILED(device_->CreateRenderTargetView(target.texture.Get(), nullptr, &target.rtv)) ||
            FAILED(device_->CreateShaderResourceView(target.texture.Get(), nullptr, &target.srv))) {
            target.Reset();
            return false;
        }
        target.width = w;
        target.height = h;
        return true;
    }

    void ReleaseBlurPyramid() noexcept {
        blurSceneHalf_.Reset();
        blurDown1_.Reset();
        blurDown2_.Reset();
        blurDown3_.Reset();
        blurDown4_.Reset();
        blurMid_.Reset();
        blurUp3_.Reset();
        blurUp2_.Reset();
        blurHigh_.Reset();
        blurCacheValid_ = false;
    }

    void RunBlurPass(ID3D11PixelShader* shader, ID3D11ShaderResourceView* const* srvs, UINT srvCount,
                     std::uint32_t srcW, std::uint32_t srcH, BlurTarget& dst) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(blurConstants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            BlurConstantsData data{};
            data.srcInvW = 1.0f / static_cast<float>(std::max<std::uint32_t>(srcW, 1u));
            data.srcInvH = 1.0f / static_cast<float>(std::max<std::uint32_t>(srcH, 1u));
            data.dstInvW = 1.0f / static_cast<float>(std::max<std::uint32_t>(dst.width, 1u));
            data.dstInvH = 1.0f / static_cast<float>(std::max<std::uint32_t>(dst.height, 1u));
            std::memcpy(mapped.pData, &data, sizeof(data));
            context_->Unmap(blurConstants_.Get(), 0);
        }
        ID3D11RenderTargetView* rtv = dst.rtv.Get();
        const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dst.width), static_cast<float>(dst.height), 0.0f, 1.0f};
        context_->OMSetRenderTargets(1, &rtv, nullptr);
        context_->RSSetViewports(1, &vp);
        context_->PSSetShader(shader, nullptr, 0);
        context_->PSSetShaderResources(0, srvCount, srvs);
        context_->Draw(3, 0);
        ID3D11ShaderResourceView* clearSrvs[3] = {nullptr, nullptr, nullptr};
        context_->PSSetShaderResources(0, srvCount, clearSrvs);
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }

    bool EnsureBlurPyramid(const core::RenderConstants& constants, ID3D11ShaderResourceView* views[2],
                           std::uint64_t layer0Id, std::uint64_t layer1Id) {
        if (!psSceneHalf_ || !psBlurDown_ || !psBlurUp_ || !blurConstants_ || !bilinear_ || width_ < 2 || height_ < 2) {
            return false;
        }
        const std::uint32_t w2 = std::max<std::uint32_t>(width_ / 2, 1u);
        const std::uint32_t h2 = std::max<std::uint32_t>(height_ / 2, 1u);
        const std::uint32_t w4 = std::max<std::uint32_t>(w2 / 2, 1u);
        const std::uint32_t h4 = std::max<std::uint32_t>(h2 / 2, 1u);
        const std::uint32_t w8 = std::max<std::uint32_t>(w4 / 2, 1u);
        const std::uint32_t h8 = std::max<std::uint32_t>(h4 / 2, 1u);
        const std::uint32_t w16 = std::max<std::uint32_t>(w8 / 2, 1u);
        const std::uint32_t h16 = std::max<std::uint32_t>(h8 / 2, 1u);
        const std::uint32_t w32 = std::max<std::uint32_t>(w16 / 2, 1u);
        const std::uint32_t h32 = std::max<std::uint32_t>(h16 / 2, 1u);

        if (!CreateBlurTarget(blurSceneHalf_, w2, h2) || !CreateBlurTarget(blurDown1_, w4, h4) ||
            !CreateBlurTarget(blurDown2_, w8, h8) || !CreateBlurTarget(blurDown3_, w16, h16) ||
            !CreateBlurTarget(blurDown4_, w32, h32) || !CreateBlurTarget(blurMid_, w4, h4) ||
            !CreateBlurTarget(blurUp3_, w16, h16) || !CreateBlurTarget(blurUp2_, w8, h8) ||
            !CreateBlurTarget(blurHigh_, w4, h4)) {
            ReleaseBlurPyramid();
            return false;
        }

        BlurSceneKey key{};
        key.width = width_;
        key.height = height_;
        key.generation = generation_;
        key.layer0Id = layer0Id;
        key.layer1Id = layer1Id;
        std::memcpy(key.view, constants.view, sizeof(key.view));
        std::memcpy(key.image, constants.image, sizeof(key.image));
        std::memcpy(key.layerRect, constants.layerRect, sizeof(key.layerRect));
        std::memcpy(key.layerParams, constants.layerParams, sizeof(key.layerParams));
        std::memcpy(key.tone, constants.tone, sizeof(key.tone));
        std::memcpy(key.peaks, constants.peaks, sizeof(key.peaks));
        std::memcpy(key.bgColorA, constants.bgColorA, sizeof(key.bgColorA));
        std::memcpy(key.bgColorB, constants.bgColorB, sizeof(key.bgColorB));
        std::memcpy(key.bgParams, constants.bgParams, sizeof(key.bgParams));
        std::memcpy(key.target, constants.target, sizeof(key.target));
        std::memcpy(key.astroGrid, constants.astroGrid, sizeof(key.astroGrid));

        if (blurCacheValid_ && key == lastBlurKey_) {
            return true;  // Static scene during panel/dock/button animations: zero blur passes!
        }

        ID3D11SamplerState* samplers[3] = {linear_.Get(), point_.Get(), bilinear_.Get()};
        ID3D11Buffer* cbs[2] = {constants_.Get(), blurConstants_.Get()};
        context_->RSSetState(raster_.Get());
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(vs_.Get(), nullptr, 0);
        context_->PSSetConstantBuffers(0, 2, cbs);
        context_->PSSetSamplers(0, 3, samplers);
        context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);

        // Pass 0: render pre-filtered 1/2-res scene with HDR soft-cap.
        ID3D11ShaderResourceView* sceneSrvs[3] = {views[0], views[1], nullptr};
        RunBlurPass(psSceneHalf_.Get(), sceneSrvs, 3, width_, height_, blurSceneHalf_);

        // Downsample pyramid: 1/2 -> 1/4 -> 1/8 -> 1/16 -> 1/32.
        auto blurPass = [&](ID3D11PixelShader* ps, BlurTarget& src, BlurTarget& dst) {
            ID3D11ShaderResourceView* srvs[3] = {nullptr, nullptr, src.srv.Get()};
            RunBlurPass(ps, srvs, 3, src.width, src.height, dst);
        };
        blurPass(psBlurDown_.Get(), blurSceneHalf_, blurDown1_);
        blurPass(psBlurDown_.Get(), blurDown1_, blurDown2_);
        blurPass(psBlurDown_.Get(), blurDown2_, blurDown3_);
        blurPass(psBlurDown_.Get(), blurDown3_, blurDown4_);

        // Mid frosted level (~14px silky blur): 1/8 -> 1/4.
        blurPass(psBlurUp_.Get(), blurDown2_, blurMid_);

        // Deep frosted level (~38px velvety macOS/Win11 acrylic blur): 1/32 -> 1/16 -> 1/8 -> 1/4.
        blurPass(psBlurUp_.Get(), blurDown4_, blurUp3_);
        blurPass(psBlurUp_.Get(), blurUp3_, blurUp2_);
        blurPass(psBlurUp_.Get(), blurUp2_, blurHigh_);

        lastBlurKey_ = key;
        blurCacheValid_ = true;
        return true;
    }

    bool Recover(std::string& error) {
        ++resets_;
        ::OutputDebugStringA("D3D11 renderer: device lost, recreating\n");
        ReleaseBlurPyramid();
        rtv_.Reset();
        swapChain_.Reset();
        if (context_) {
            context_->ClearState();
        }
        context_.Reset();
        vs_.Reset();
        ps_.Reset();
        psSceneHalf_.Reset();
        psBlurDown_.Reset();
        psBlurUp_.Reset();
        constants_.Reset();
        blurConstants_.Reset();
        linear_.Reset();
        bilinear_.Reset();
        point_.Reset();
        raster_.Reset();
        displayLutView_.Reset();
        {
            std::lock_guard lock(deviceMutex_);
            device_.Reset();
        }
        if (!CreateDeviceObjects(error)) {  // bumps generation_: textures re-upload lazily
            return false;
        }
        if (panelNative_) {
            if (!CreateSwapChain(error)) {
                return false;
            }
        }
        return true;
    }

    void FindOutput(HMONITOR monitor, DisplayQuery& out) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; SUCCEEDED(displayFactory_->EnumAdapters1(a, &adapter)); ++a) {
            ComPtr<IDXGIOutput> output;
            for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, &output)); ++o) {
                DXGI_OUTPUT_DESC desc{};
                if (FAILED(output->GetDesc(&desc)) || desc.Monitor != monitor) {
                    continue;
                }
                ComPtr<IDXGIOutput6> output6;
                DXGI_OUTPUT_DESC1 desc1{};
                if (SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&desc1))) {
                    out.state.hdrEnabled = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                    out.state.maxLuminanceNits = desc1.MaxLuminance;
                    out.minLuminanceNits = desc1.MinLuminance;
                    out.maxFullFrameLuminanceNits = desc1.MaxFullFrameLuminance;
                    out.bitsPerColor = desc1.BitsPerColor;
                    out.colorSpace = static_cast<std::int32_t>(desc1.ColorSpace);
                }
                return;
            }
        }
    }

    // Device (guarded by deviceMutex_ where worker threads read it).
    mutable std::mutex deviceMutex_;
    ComPtr<ID3D11Device> device_;
    std::uint64_t generation_ = 0;
    std::future<ComPtr<ID3D11Texture2D>> uploadAhead_;
    std::weak_ptr<const core::DecodedImage> uploadSource_;
    std::uint64_t uploadGeneration_ = 0;
    ComPtr<ID3D11DeviceContext> context_;
    D3D_FEATURE_LEVEL featureLevel_ = D3D_FEATURE_LEVEL_10_0;
    bool warp_ = false;
    bool forceWarp_ = false;
    bool debug_ = false;
    std::uint32_t resets_ = 0;
    ComPtr<ID3DBlob> vsBlob_;
    ComPtr<ID3DBlob> psBlob_;
    ComPtr<ID3DBlob> psSceneHalfBlob_;
    ComPtr<ID3DBlob> psBlurDownBlob_;
    ComPtr<ID3DBlob> psBlurUpBlob_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11PixelShader> psSceneHalf_;
    ComPtr<ID3D11PixelShader> psBlurDown_;
    ComPtr<ID3D11PixelShader> psBlurUp_;
    ComPtr<ID3D11Buffer> constants_;
    ComPtr<ID3D11Buffer> blurConstants_;
    ComPtr<ID3D11SamplerState> linear_;
    ComPtr<ID3D11SamplerState> bilinear_;
    ComPtr<ID3D11SamplerState> point_;
    ComPtr<ID3D11RasterizerState> raster_;

    // Dual Kawase frosted-glass blur pyramid + static-scene cache (UI thread).
    BlurTarget blurSceneHalf_;
    BlurTarget blurDown1_;
    BlurTarget blurDown2_;
    BlurTarget blurDown3_;
    BlurTarget blurDown4_;
    BlurTarget blurMid_;
    BlurTarget blurUp3_;
    BlurTarget blurUp2_;
    BlurTarget blurHigh_;
    BlurSceneKey lastBlurKey_{};
    bool blurCacheValid_ = false;

    // Swap chain / panel (UI thread).
    ComPtr<IDCompositionDevice> frameDevice_;
    ComPtr<IDCompositionTarget> frameTarget_;
    ComPtr<ISwapChainPanelNativeWinUI3> panelNative_;
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    std::uint32_t requestedWidth_ = 1;
    std::uint32_t requestedHeight_ = 1;
    std::uint32_t width_ = 1;
    std::uint32_t height_ = 1;
    float scaleX_ = 1.0f;
    float scaleY_ = 1.0f;
    bool alphaIgnored_ = false;
    DisplayMode swapChainMode_ = DisplayMode::Sdr;

    // Display (UI thread).
    ComPtr<IDXGIFactory1> displayFactory_;
    HMONITOR lastMonitor_ = nullptr;
    DisplayQuery lastDisplay_{};
    bool displayValid_ = false;
    DisplayMode displayMode_ = DisplayMode::Sdr;
    ULONGLONG nextDisplayQuery_ = 0;
    std::filesystem::path displayProfilePath_;
    std::future<std::filesystem::path> profileQuery_;
    bool discardProfileQuery_ = false;
    std::filesystem::file_time_type displayProfileModified_{};
    std::vector<std::uint16_t> displayLutPixels_;
    ComPtr<ID3D11ShaderResourceView> displayLutView_;
};

}  // namespace

std::unique_ptr<IRenderBackend> CreatePlatformRenderBackend() {
    return std::make_unique<D3D11Backend>();
}

}  // namespace yaiv::native::render
