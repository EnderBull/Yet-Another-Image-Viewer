// SPDX-License-Identifier: GPL-3.0-or-later
#include "svg/svg_decoder.h"
#include "vector/worker_process.h"

#include <windows.h>
#include <objbase.h>
#include <pugixml.hpp>
#include <cstring>
#include <memory>
#include <string>

namespace yaiv::native::svg {
using worker::Handle;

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
    if (!worker::Run(L"Yaiv.Svg.exe", name + L" " + std::to_wstring(bytes.size()) +
                     L" " + std::to_wstring(w) + L" " + std::to_wstring(h), cancel) || cancel.IsCancelled()) return {};

    auto frame = core::FrameBuffer::Allocate(w, h, core::PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) return {};
    for (unsigned y = 0; y < h; ++y) {
        if (cancel.IsCancelled()) return {};
        std::memcpy(frame.Row(y), data + offset + size_t{y} * w * 4, size_t{w} * 4);
    }
    return frame;
}
} // namespace yaiv::native::svg
