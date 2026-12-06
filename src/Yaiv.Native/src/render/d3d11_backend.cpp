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
//   HDR display: MonitorFromWindow -> IDXGIOutput6::GetDesc1 (colour space,
//                luminance), QueryDisplayConfig SDR white level
#include "render/render_backend.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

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
    std::uint64_t generation = 0;            // device generation it was created on
};

float SdrWhiteNitsFor(HMONITOR monitor) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (monitor == nullptr || !::GetMonitorInfoW(monitor, &info)) {
        return kDefaultSdrWhiteNits;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG rc = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 4; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        rc = ::GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (rc != ERROR_SUCCESS) {
            return kDefaultSdrWhiteNits;
        }
        paths.resize(pathCount);
        modes.resize(modeCount);
        rc = ::QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (rc == ERROR_SUCCESS) {
            paths.resize(pathCount);
            break;
        }
        if (rc != ERROR_INSUFFICIENT_BUFFER) {
            return kDefaultSdrWhiteNits;
        }
    }
    if (rc != ERROR_SUCCESS) {
        return kDefaultSdrWhiteNits;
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
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = path.targetInfo.adapterId;
        white.header.id = path.targetInfo.id;
        if (::DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0) {
            // SDRWhiteLevel: 1000 == 80 nits.
            return static_cast<float>(white.SDRWhiteLevel) / 1000.0f * kDefaultSdrWhiteNits;
        }
    }
    return kDefaultSdrWhiteNits;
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
        ApplyColorSpace();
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
        const bool sizeChanged = width != width_ || height != height_;
        width_ = width;
        height_ = height;
        scaleX_ = scaleX;
        scaleY_ = scaleY;
        if (!swapChain_) {
            return YAIV_OK;  // created on attach with this size
        }
        if (sizeChanged) {
            rtv_.Reset();
            context_->OMSetRenderTargets(0, nullptr, nullptr);
            context_->Flush();
            const HRESULT hr = swapChain_->ResizeBuffers(0, width_, height_, DXGI_FORMAT_UNKNOWN, 0);
            if (IsDeviceLost(hr)) {
                return Recover(error) ? YAIV_OK : YAIV_E_DEVICE_LOST;
            }
            if (FAILED(hr)) {
                error = HrMessage("IDXGISwapChain::ResizeBuffers", hr);
                return YAIV_E_FAILED;
            }
            if (!CreateRenderTarget(error)) {
                return YAIV_E_FAILED;
            }
            ApplyColorSpace();
        }
        ApplyMatrix();
        return YAIV_OK;
    }

    std::uint32_t TargetWidth() const override { return swapChain_ ? width_ : 0u; }
    std::uint32_t TargetHeight() const override { return swapChain_ ? height_ : 0u; }

    yaiv_status CreateTexture(Texture& texture, std::string& error) override {
        ComPtr<ID3D11Device> device;
        std::uint64_t generation = 0;
        {
            std::lock_guard lock(deviceMutex_);
            device = device_;
            generation = generation_;
        }
        if (!device) {
            error = "D3D11 renderer: no device";
            return YAIV_E_DEVICE_LOST;
        }
        auto gpu = std::make_shared<D3D11Texture>();
        const yaiv_status status = Upload(device.Get(), texture, *gpu, error);
        if (status != YAIV_OK) {
            return status;
        }
        gpu->generation = generation;
        texture.gpu = std::move(gpu);
        return YAIV_OK;
    }

    yaiv_status Render(const core::RenderConstants& constants, Texture* layer0, Texture* layer1,
                       std::string& error) override {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!swapChain_ || !rtv_) {
                return YAIV_OK;  // not attached / sized yet: nothing to present
            }
            ID3D11ShaderResourceView* views[2] = {Prepare(layer0, error), Prepare(layer1, error)};
            D3D11_MAPPED_SUBRESOURCE mapped{};
            HRESULT hr = context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
            if (FAILED(hr)) {
                if (IsDeviceLost(hr) && attempt == 0 && Recover(error)) {
                    continue;
                }
                error = HrMessage("Map(constants)", hr);
                return IsDeviceLost(hr) ? YAIV_E_DEVICE_LOST : YAIV_E_FAILED;
            }
            std::memcpy(mapped.pData, &constants, sizeof(constants));
            context_->Unmap(constants_.Get(), 0);

            ID3D11RenderTargetView* rtv = rtv_.Get();
            const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
            // When the swap chain uses DXGI_ALPHA_MODE_IGNORE (for unclamped HDR
            // MPO scanout), clear to a clean theme-matched matte canvas scaled to
            // the desktop SDR white level; in PREMULTIPLIED fallback, clear to 0.
            float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (alphaIgnored_) {
                const bool dark = constants.peaks[3] > 0.5f;
                const float srgbLevel = dark ? (0x1C / 255.0f) : (0xF3 / 255.0f);
                const float bgScale = constants.peaks[2] > 0.0f ? constants.peaks[2] : constants.tone[2];
                const float linear = core::SrgbToLinear(srgbLevel) * bgScale;
                clear[0] = linear;
                clear[1] = linear;
                clear[2] = linear;
                clear[3] = 1.0f;
            }
            ID3D11SamplerState* samplers[2] = {linear_.Get(), point_.Get()};
            ID3D11Buffer* cb = constants_.Get();
            context_->OMSetRenderTargets(1, &rtv, nullptr);
            context_->RSSetViewports(1, &viewport);
            context_->RSSetState(raster_.Get());
            context_->ClearRenderTargetView(rtv, clear);
            context_->IASetInputLayout(nullptr);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context_->VSSetShader(vs_.Get(), nullptr, 0);
            context_->PSSetShader(ps_.Get(), nullptr, 0);
            context_->PSSetConstantBuffers(0, 1, &cb);
            context_->PSSetSamplers(0, 2, samplers);
            context_->PSSetShaderResources(0, 2, views);
            context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
            context_->Draw(3, 0);
            ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
            context_->PSSetShaderResources(0, 2, none);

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

    yaiv_status QueryDisplay(void* hwnd, DisplayQuery& out, std::string& error) override {
        const HWND window = static_cast<HWND>(hwnd);
        HMONITOR monitor = window != nullptr ? ::MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
                                             : ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        const bool stale = !displayFactory_ || !displayFactory_->IsCurrent() || monitor != lastMonitor_ || !displayValid_;
        if (stale) {
            if (!displayFactory_ || !displayFactory_->IsCurrent()) {
                displayFactory_.Reset();
                const HRESULT hr = ::CreateDXGIFactory1(IID_PPV_ARGS(&displayFactory_));
                if (FAILED(hr)) {
                    error = HrMessage("CreateDXGIFactory1", hr);
                    return YAIV_E_FAILED;
                }
            }
            lastDisplay_ = DisplayQuery{};
            lastDisplay_.state.sdrWhiteNits = kDefaultSdrWhiteNits;
            FindOutput(monitor, lastDisplay_);
            lastMonitor_ = monitor;
            displayValid_ = true;
        }
        out = lastDisplay_;
        // The SDR brightness slider does not invalidate the factory: re-read it every time.
        out.state.sdrWhiteNits = out.state.hdrEnabled ? SdrWhiteNitsFor(monitor) : kDefaultSdrWhiteNits;
        return YAIV_OK;
    }

    void Trim() override {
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
    std::uint32_t MaxTextureDimension() const noexcept {
        return featureLevel_ >= D3D_FEATURE_LEVEL_11_0 ? 16384u : 8192u;
    }

    bool CompileShaders(std::string& error) {
        const auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
            ComPtr<ID3DBlob> messages;
            const HRESULT hr = ::D3DCompile(kImageShaderHlsl, sizeof(kImageShaderHlsl) - 1, "yaiv_image.hlsl", nullptr,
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
        return compile("VSMain", "vs_4_0", vsBlob_) && compile("PSMain", "ps_4_0", psBlob_);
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
        hr = device->CreateVertexShader(vsBlob_->GetBufferPointer(), vsBlob_->GetBufferSize(), nullptr, &vs);
        if (SUCCEEDED(hr)) {
            hr = device->CreatePixelShader(psBlob_->GetBufferPointer(), psBlob_->GetBufferSize(), nullptr, &ps);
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
        hr = device->CreateSamplerState(&sd, &linear);
        if (FAILED(hr)) {
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.MaxAnisotropy = 1;
            hr = device->CreateSamplerState(&sd, &linear);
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
        constants_ = cb;
        linear_ = linear;
        point_ = point;
        raster_ = raster;
        return true;
    }

    bool CreateSwapChain(std::string& error) {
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
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = std::max<std::uint32_t>(width_, 1u);
        desc.Height = std::max<std::uint32_t>(height_, 1u);
        desc.Format = kSwapChainFormat;
        desc.Stereo = FALSE;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;  // the only scaling composition swap chains accept
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        // Prefer IGNORE over PREMULTIPLIED on FP16 HDR composition swap chains:
        // avoids WinUI 3 / DWM premultiplied RGB <= A clamping (which caps scRGB
        // highlights at 1.0 == 80 nits) and keeps MPO direct scanout eligible.
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        bool alphaIgnored = true;
        ComPtr<IDXGISwapChain1> swapChain;
        hr = factory->CreateSwapChainForComposition(device_.Get(), &desc, nullptr, &swapChain);
        if (FAILED(hr)) {
            desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            alphaIgnored = false;
            hr = factory->CreateSwapChainForComposition(device_.Get(), &desc, nullptr, &swapChain);
        }
        if (FAILED(hr)) {
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;  // older composition stacks
            desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            alphaIgnored = true;
            hr = factory->CreateSwapChainForComposition(device_.Get(), &desc, nullptr, &swapChain);
        }
        if (FAILED(hr)) {
            desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            alphaIgnored = false;
            hr = factory->CreateSwapChainForComposition(device_.Get(), &desc, nullptr, &swapChain);
        }
        if (FAILED(hr)) {
            error = HrMessage("CreateSwapChainForComposition(R16G16B16A16_FLOAT)", hr);
            return false;
        }
        width_ = desc.Width;
        height_ = desc.Height;
        alphaIgnored_ = alphaIgnored;
        swapChain_ = swapChain;
        ApplyColorSpace();
        if (!CreateRenderTarget(error)) {
            swapChain_.Reset();
            return false;
        }
        ApplyMatrix();
        return true;
    }

    void ApplyColorSpace() {
        ComPtr<IDXGISwapChain3> swapChain3;
        if (!swapChain_ || FAILED(swapChain_.As(&swapChain3))) {
            return;
        }
        // Always set scRGB unconditionally: CheckColorSpaceSupport can return 0
        // on composition swap chains before they are attached to an output.
        const HRESULT hr = swapChain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      "D3D11 renderer: SetColorSpace1(G10_NONE_P709) hr=0x%08lX alphaIgnored=%d\n",
                      static_cast<unsigned long>(hr), alphaIgnored_ ? 1 : 0);
        ::OutputDebugStringA(msg);
    }

    bool CreateRenderTarget(std::string& error) {
        ComPtr<ID3D11Texture2D> backBuffer;
        HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
        if (SUCCEEDED(hr)) {
            hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &rtv_);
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

    static yaiv_status Upload(ID3D11Device* device, const Texture& texture, D3D11Texture& gpu, std::string& error) {
        const core::FrameBuffer& fb = texture.source->frame;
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
    ID3D11ShaderResourceView* Prepare(Texture* texture, std::string& error) {
        if (texture == nullptr || !texture->source) {
            return nullptr;
        }
        auto* gpu = static_cast<D3D11Texture*>(texture->gpu.get());
        if (gpu == nullptr || gpu->generation != generation_) {
            auto fresh = std::make_shared<D3D11Texture>();
            if (Upload(device_.Get(), *texture, *fresh, error) != YAIV_OK) {
                return nullptr;
            }
            fresh->generation = generation_;
            texture->gpu = fresh;
            gpu = fresh.get();
        }
        if (gpu->srv) {
            return gpu->srv.Get();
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

    bool Recover(std::string& error) {
        ++resets_;
        ::OutputDebugStringA("D3D11 renderer: device lost, recreating\n");
        rtv_.Reset();
        swapChain_.Reset();
        if (context_) {
            context_->ClearState();
        }
        context_.Reset();
        vs_.Reset();
        ps_.Reset();
        constants_.Reset();
        linear_.Reset();
        point_.Reset();
        raster_.Reset();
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
            const HRESULT hr = panelNative_->SetSwapChain(swapChain_.Get());
            if (FAILED(hr)) {
                error = HrMessage("ISwapChainPanelNative::SetSwapChain (after device reset)", hr);
                return false;
            }
        }
        return true;
    }

    void FindOutput(HMONITOR monitor, DisplayQuery& out) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; displayFactory_->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
            ComPtr<IDXGIOutput> output;
            for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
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
    ComPtr<ID3D11DeviceContext> context_;
    D3D_FEATURE_LEVEL featureLevel_ = D3D_FEATURE_LEVEL_10_0;
    bool warp_ = false;
    bool forceWarp_ = false;
    bool debug_ = false;
    std::uint32_t resets_ = 0;
    ComPtr<ID3DBlob> vsBlob_;
    ComPtr<ID3DBlob> psBlob_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11Buffer> constants_;
    ComPtr<ID3D11SamplerState> linear_;
    ComPtr<ID3D11SamplerState> point_;
    ComPtr<ID3D11RasterizerState> raster_;

    // Swap chain / panel (UI thread).
    ComPtr<ISwapChainPanelNativeWinUI3> panelNative_;
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    std::uint32_t width_ = 1;
    std::uint32_t height_ = 1;
    float scaleX_ = 1.0f;
    float scaleY_ = 1.0f;
    bool alphaIgnored_ = false;

    // Display (UI thread).
    ComPtr<IDXGIFactory1> displayFactory_;
    HMONITOR lastMonitor_ = nullptr;
    DisplayQuery lastDisplay_{};
    bool displayValid_ = false;
};

}  // namespace

std::unique_ptr<IRenderBackend> CreatePlatformRenderBackend() {
    return std::make_unique<D3D11Backend>();
}

}  // namespace yaiv::native::render
