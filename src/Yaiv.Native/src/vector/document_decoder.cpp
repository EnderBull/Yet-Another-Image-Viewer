// SPDX-License-Identifier: GPL-3.0-or-later
#include "document_decoder.h"
#include "protocol.h"
#include "worker_process.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/extension_filter.h"
#include <objbase.h>
#include <algorithm>
#include <cstring>

namespace yaiv::native::document {
using core::DecodeStatus;
core::DecodeResult Decoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) return {DecodeStatus::Cancelled, {}, {}};
    const auto bytes = core::ReadFileBytes(path, MaxInput);
    if (!bytes) return {DecodeStatus::Unsupported, {}, "Unreadable document or larger than 256 MiB"};
    return Render(*bytes, core::ExtractExtension(path), request);
}

core::DecodeResult Render(const std::vector<std::uint8_t>& bytes, std::string_view ext,
                          const core::DecodeRequest& r) {
    core::DecodeResult unsupported{DecodeStatus::Unsupported, {}, "No supported document content"};
    if (bytes.empty() || bytes.size() > MaxInput) return unsupported;
    const Kind kind = ext == "ai" ? Kind::Ai : ext == "pdf" ? Kind::Pdf : ext == "eps" ? Kind::Eps :
                      ext == "emf" ? Kind::Emf : Kind::Wmf;
    const auto cap = static_cast<unsigned>(std::min<std::uint64_t>(MaxPixels,
        std::uint64_t(r.maxWidth ? r.maxWidth : MaxEdge) * (r.maxHeight ? r.maxHeight : MaxEdge)));
    Job input{kind, static_cast<unsigned>(bytes.size()), cap, static_cast<unsigned>(std::max(0,r.subImageIndex)),
              r.maxWidth, r.maxHeight, r.vectorScale, r.regionX, r.regionY, r.regionWidth, r.regionHeight};
    GUID id{};
    wchar_t guid[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, 40)) return unsupported;
    const auto name = std::wstring(Prefix) + guid;
    worker::Handle map(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, input.Size(),
                                          name.c_str()), CloseHandle);
    if (!map || GetLastError() == ERROR_ALREADY_EXISTS) return {DecodeStatus::OutOfMemory, {}, {}};
    std::unique_ptr<void, decltype(&UnmapViewOfFile)> view(
        MapViewOfFile(map.get(), FILE_MAP_WRITE, 0, 0, input.Size()), UnmapViewOfFile);
    if (!view) return {DecodeStatus::OutOfMemory, {}, {}};
    auto* data = static_cast<std::uint8_t*>(view.get());
    // Avoid one long uncancellable copy when browsing large documents.
    constexpr size_t chunk = 1u << 20;
    for (size_t offset = 0; offset < bytes.size(); offset += chunk) {
        if (r.cancel.IsCancelled()) return {DecodeStatus::Cancelled, {}, {}};
        std::memcpy(data + sizeof(Job) + offset, bytes.data()+offset, std::min(chunk, bytes.size()-offset));
    }
    const auto run = [&]() {
        std::memcpy(data, &input, sizeof(Job));
        return worker::Run(L"Yaiv.Vector.exe", name + L" " + std::to_wstring(input.Size()), r.cancel);
    };
    bool ok = run();
    if (!ok && kind == Kind::Ai && !input.page && !r.cancel.IsCancelled() &&
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).find("GImg:image>") != std::string_view::npos) {
        input.kind = Kind::Preview;
        ok = run();
    }
    if (r.cancel.IsCancelled()) return {DecodeStatus::Cancelled, {}, {}};
    if (!ok) return unsupported;
    Job out;
    std::memcpy(&out, data, sizeof(out));
    if (!out.width || !out.height || out.width > MaxEdge || out.height > MaxEdge ||
        out.width * out.height > cap || !out.sourceWidth || !out.sourceHeight ||
        out.sourceWidth > 1000000 || out.sourceHeight > 1000000 || out.count <= input.page ||
        out.count > 1000000) return unsupported;
    auto frame = core::FrameBuffer::Allocate(out.width, out.height, core::PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) return {DecodeStatus::OutOfMemory, {}, {}};
    for (unsigned y = 0; y < out.height; ++y) {
        if (r.cancel.IsCancelled()) return {DecodeStatus::Cancelled, {}, {}};
        std::memcpy(frame.Row(y), data + input.Offset() + y*out.width*4, out.width*4);
    }
    core::DecodeResult result;
    result.status = DecodeStatus::Ok;
    auto& image = result.image;
    image.frame = std::move(frame);
    image.sourceWidth = out.sourceWidth;
    image.sourceHeight = out.sourceHeight;
    image.frameCount = out.count;
    image.formatName = ext == "ai" ? "AI" : ext == "pdf" ? "PDF" : ext == "eps" ? "EPS" : ext == "emf" ? "EMF" : "WMF";
    image.flags = input.kind == Kind::Preview ? core::kImageFlagDocumentPreview :
                  core::kImageFlagVector | core::kImageFlagHasAlpha;
    if (r.regionWidth <= 0 && (out.width < out.sourceWidth || out.height < out.sourceHeight))
        image.flags |= core::kImageFlagDownscaled;
    return result;
}
} // namespace yaiv::native::document
