// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>
#include <cstdint>
#include <cstdlib>
#include <string_view>

extern "C" int DecodeVc5(void*, size_t, void*, size_t, int, int);

// One request per process. No paths, shell commands or temporary RAW files.
int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc != 6 || !std::wstring_view(argv[1]).starts_with(L"Local\\YaivGpr-")) return 1;
    const auto input = std::wcstoul(argv[2], nullptr, 10);
    const auto output = std::wcstoul(argv[3], nullptr, 10);
    if (input < 16 || input > (128u << 20) || !output || output > (256u << 20)) return 1;
    HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, argv[1]);
    if (!mapping) return 2;
    auto* data = static_cast<std::uint8_t*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, input + output));
    CloseHandle(mapping);
    if (!data) return 3;
    int ok = DecodeVc5(data, input, data + input, output, argv[4][0] == '1', static_cast<int>(std::wcstoul(argv[5], nullptr, 10)));
    UnmapViewOfFile(data);
    return ok ? 0 : 4;
}
