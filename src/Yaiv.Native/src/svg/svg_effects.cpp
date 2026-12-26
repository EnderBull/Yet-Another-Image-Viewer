// SPDX-License-Identifier: GPL-3.0-or-later
#include "svg/svg_decoder.h"

#include <windows.h>
#include <objbase.h>
#include <pugixml.hpp>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace yaiv::native::svg {
namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

bool Run(const std::wstring& name, size_t bytes, unsigned w, unsigned h, core::CancellationToken cancel) {
    wchar_t path[32768];
    const auto n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, 32768);
    if (!n || n >= 32768 || cancel.IsCancelled()) return false;
    const auto program = std::filesystem::path(path).parent_path() / L"Yaiv.Svg.exe";
    auto args = L"\"" + program.wstring() + L"\" " + name + L" " + std::to_wstring(bytes) +
                L" " + std::to_wstring(w) + L" " + std::to_wstring(h);

    // Keep pathological filter surfaces and recursive patterns out of the
    // viewer / shell host. Job closure also stops work on navigation.
    Handle job(CreateJobObjectW(nullptr, nullptr), CloseHandle);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = 768ull << 20;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return false;
    PROCESS_INFORMATION pi{};
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    if (!CreateProcessW(program.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        nullptr, program.parent_path().c_str(), &si, &pi)) return false;
    Handle process(pi.hProcess, CloseHandle), thread(pi.hThread, CloseHandle);
    if (!AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == DWORD(-1)) {
        TerminateProcess(process.get(), 1);
        return false;
    }
    const auto start = GetTickCount64();
    while (!cancel.IsCancelled() && GetTickCount64() - start < 10000) {
        const auto status = WaitForSingleObject(process.get(), 10);
        if (status == WAIT_TIMEOUT) continue;
        DWORD code = 1;
        return status == WAIT_OBJECT_0 && GetExitCodeProcess(process.get(), &code) && code == 0;
    }
    return false;
}
} // namespace

bool NeedsEffects(const std::vector<std::uint8_t>& bytes) {
    const std::string_view xml(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    for (auto key : {"<mask", "<filter", "<marker", "<image", "filter=",
                     "filter:", "mix-blend-mode", "spreadMethod=", "gradientTransform="}) {
        if (xml.find(key) != xml.npos) return true;
    }
    // Exporters often leave unused patterns in <defs>. Direct2D already
    // supports ordinary clip paths, so avoid a worker for those documents.
    if (xml.find("<pattern") == xml.npos) return false;
    if (bytes.size() > (2u << 20) || xml.find("&#") != xml.npos) return true;
    pugi::xml_document tree;
    if (!tree.load_buffer(bytes.data(), bytes.size())) return true;
    unsigned count = 0;
    return !tree.find_node([&](pugi::xml_node node) {
        if (std::string_view(node.name()) != "pattern") return false;
        const auto id = node.attribute("id");
        if (++count > 16 || !id || std::strchr(id.value(), '&')) return true;
        return xml.find(std::string("#") + id.value()) != xml.npos;
    }).empty();
}

core::FrameBuffer RenderEffects(const std::vector<std::uint8_t>& bytes, unsigned w, unsigned h,
                                const float (&region)[4], core::CancellationToken cancel) {
    if (bytes.size() > (64u << 20) || !w || !h || w > 16384 || h > 16384 || cancel.IsCancelled()) return {};
    GUID id{};
    wchar_t guid[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, 40)) return {};
    const auto name = std::wstring(L"Local\\YaivSvg-") + guid;
    // Shared layout: four normalized region floats, UTF-8 XML, then BGRA8.
    const size_t offset = sizeof(region) + bytes.size();
    const auto total = static_cast<DWORD>(offset + size_t{w} * h * 4);
    Handle map(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, total, name.c_str()), CloseHandle);
    if (!map || GetLastError() == ERROR_ALREADY_EXISTS) return {};
    std::unique_ptr<void, decltype(&UnmapViewOfFile)> view(
        MapViewOfFile(map.get(), FILE_MAP_WRITE, 0, 0, total), UnmapViewOfFile);
    if (!view) return {};
    auto* data = static_cast<std::uint8_t*>(view.get());
    std::memcpy(data, region, sizeof(region));
    std::memcpy(data + sizeof(region), bytes.data(), bytes.size());
    if (!Run(name, bytes.size(), w, h, cancel) || cancel.IsCancelled()) return {};

    auto frame = core::FrameBuffer::Allocate(w, h, core::PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) return {};
    for (unsigned y = 0; y < h; ++y) {
        if (cancel.IsCancelled()) return {};
        std::memcpy(frame.Row(y), data + offset + size_t{y} * w * 4, size_t{w} * 4);
    }
    return frame;
}
} // namespace yaiv::native::svg
