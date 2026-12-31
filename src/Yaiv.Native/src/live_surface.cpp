// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/client.h>

namespace {
using Microsoft::WRL::ComPtr;
struct Panel : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetSwapChain(IDXGISwapChain*) = 0;
};
constexpr IID panelId = {0x63aad0b8, 0x7c24, 0x40ff, {0x85, 0xa8, 0x64, 0x0d, 0x94, 0x4c, 0xc3, 0x25}};
void check(HRESULT hr) { if (FAILED(hr)) throw hr; }
}
extern "C" __declspec(dllexport) HRESULT __cdecl yaiv_live_attach(IUnknown* panel,
    unsigned width, unsigned height, IDXGISwapChain1** result, IInspectable** surface) noexcept {
    if (!panel || !result || !surface || !width || !height || width > 8192 || height > 8192) return E_INVALIDARG;
    try {
        ComPtr<Panel> host;
        check(panel->QueryInterface(panelId, &host));
        ComPtr<ID3D11Device> device;
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
              nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr));
        ComPtr<IDXGIDevice> dx;
        check(device.As(&dx));
        ComPtr<IDXGIAdapter> adapter;
        check(dx->GetAdapter(&adapter));
        ComPtr<IDXGIFactory2> factory;
        check(adapter->GetParent(IID_PPV_ARGS(&factory)));
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        ComPtr<IDXGISwapChain1> chain;
        check(factory->CreateSwapChainForComposition(device.Get(), &desc, nullptr, &chain));
        ComPtr<IDXGISurface> buffer;
        check(chain->GetBuffer(0, IID_PPV_ARGS(&buffer)));
        ComPtr<IInspectable> target;
        check(CreateDirect3D11SurfaceFromDXGISurface(buffer.Get(), &target));
        check(host->SetSwapChain(chain.Get()));
        *surface = target.Detach();
        *result = chain.Detach();
        return S_OK;
    } catch (HRESULT hr) { return hr; } catch (...) { return E_FAIL; }
}
extern "C" __declspec(dllexport) HRESULT __cdecl yaiv_live_present(IDXGISwapChain1* chain) noexcept {
    return chain ? chain->Present(0, 0) : E_INVALIDARG;
}
extern "C" __declspec(dllexport) void __cdecl yaiv_live_detach(IUnknown* panel) noexcept {
    ComPtr<Panel> host;
    if (panel && SUCCEEDED(panel->QueryInterface(panelId, &host))) host->SetSwapChain(nullptr);
}
