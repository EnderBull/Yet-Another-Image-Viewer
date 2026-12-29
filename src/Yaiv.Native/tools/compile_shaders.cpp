// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "render/shader_compiler.h"

int main(int argc, char** argv) {
    using namespace yaiv::native::render;
    if (argc != 2 && argc != 3) return 2;
    std::ostringstream output;
    output << "// Generated from d3d11_shaders.h. Do not edit.\n";
    for (const char* entry : kImagePrograms) {
        Microsoft::WRL::ComPtr<ID3DBlob> binary;
        std::string error;
        const HRESULT hr = CompileImageProgram(entry, &binary, error);
        if (FAILED(hr)) {
            std::cerr << entry << " (HRESULT " << std::hex << hr << ") " << error << '\n';
            return 1;
        }
        const auto* bytes = static_cast<const unsigned char*>(binary->GetBufferPointer());
        output << "alignas(4) static constexpr unsigned char k" << entry << "[] = {";
        for (size_t i = 0; i < binary->GetBufferSize(); ++i) {
            if (i % 32 == 0) output << '\n';
            output << static_cast<unsigned>(bytes[i]) << ',';
        }
        output << "\n};\n";
    }
    if (argc == 3) {
        if (std::string_view(argv[2]) != "--verify") return 2;
        std::ifstream file(argv[1], std::ios::binary);
        std::ostringstream previous;
        previous << file.rdbuf();
        return file && previous.str() == output.str() ? 0 : 1;
    }
    std::ofstream file(argv[1], std::ios::binary);
    file << output.str();
    file.close();
    return file ? 0 : 1;
}
