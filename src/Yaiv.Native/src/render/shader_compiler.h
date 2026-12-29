// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <string>
#include <string_view>

#include "d3d11_shaders.h"

namespace yaiv::native::render {

// Keep the build tool and the device compatibility path on exactly the same
// source, entry points, profiles and optimizer settings.
inline constexpr const char* kImagePrograms[] = {"VSMain", "PSMain", "PSSceneHalf", "PSBlurDown", "PSBlurUp"};

inline HRESULT CompileImageProgram(const char* entry, ID3DBlob** result, std::string& error) {
    const std::string source = std::string(kImageShaderHlsl) + kImageShaderMainHlsl;
    const char* profile = std::string_view(entry) == "VSMain" ? "vs_4_0" : "ps_4_0";
    Microsoft::WRL::ComPtr<ID3DBlob> messages;
    const HRESULT hr = ::D3DCompile(source.data(), source.size(), "yaiv_image.hlsl", nullptr, nullptr,
                                    entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS,
                                    0, result, &messages);
    if (FAILED(hr) && messages) {
        error.assign(static_cast<const char*>(messages->GetBufferPointer()), messages->GetBufferSize());
    }
    return hr;
}

}  // namespace yaiv::native::render
