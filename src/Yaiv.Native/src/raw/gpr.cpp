// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpr.h"
#include "codecs/codec_common.h"

#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace yaiv::native::raw {
namespace {
using core::DecodeStatus;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

struct Tile {
    std::uint32_t width{}, height{}, orientation{1}, pattern{}, offset{}, size{};
    std::size_t compressionField{}, sizeField{}, offsetField{};
};

std::uint32_t U32(const std::uint8_t* p) {
    std::uint32_t value;
    std::memcpy(&value, p, 4);
    return value;
}

// GoPro stores a single VC-5 tile in a little-endian DNG IFD. Do not guess
// a payload from magic bytes in metadata or an unrelated embedded preview.
bool ReadTile(std::span<const std::uint8_t> data, Tile& t) {
    if (data.size() < 16 || std::memcmp(data.data(), "II*\0", 4)) return false;
    const std::size_t start = U32(&data[4]);
    if (start < 8 || start > data.size() - 2) return false;
    const auto count = data[start] + 256u * data[start + 1];
    if (count > (data.size() - start - 2) / 12) return false;
    unsigned tileW = 0, tileH = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto entry = start + 2 + i * 12;
        const auto* p = data.data() + entry;
        const unsigned tag = p[0] + 256u * p[1];
        const auto type = p[2] + 256u * p[3];
        const auto n = U32(p + 4);
        const auto value = U32(p + 8);
        if (tag == 33422 && n == 4 && type == 1) t.pattern = value;
        if (n != 1 || (type != 3 && type != 4)) continue;
        const auto v = type == 3 ? value & 65535u : value;
        switch (tag) {
            case 256: t.width = v; break;
            case 257: t.height = v; break;
            case 259: if (v == 9) t.compressionField = entry + 8; break;
            case 274: t.orientation = v; break;
            case 322: tileW = v; break;
            case 323: tileH = v; break;
            case 324: if (type == 4) { t.offsetField = entry + 8; t.offset = v; } break;
            case 325: if (type == 4) { t.sizeField = entry + 8; t.size = v; } break;
        }
    }
    if (!t.compressionField || !t.sizeField || !t.offsetField || t.offset > data.size() ||
        t.size < 16 || t.size > data.size() - t.offset || t.size > (128u << 20) ||
        t.width != tileW || t.height != tileH || !tileW || !tileH || tileW > 16384 || tileH > 16384 ||
        tileW * tileH > (64u << 20) || tileW % 4 || tileH % 4 ||
        (t.pattern != 0x02010100 && t.pattern != 0x01000201)) return false;
    auto* p = data.data() + t.offset;
    return std::memcmp(p, "VC-5", 4) == 0 && p[8] == 0 && p[9] == 20 && p[12] == 0 && p[13] == 21 &&
           p[10] * 256u + p[11] == tileW && p[14] * 256u + p[15] == tileH;
}

bool RunWorker(const std::wstring& name, const Tile& t, unsigned output, unsigned divisor,
               const core::CancellationToken& cancel) {
    wchar_t path[32768];
    const auto n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, 32768);
    if (!n || n >= 32768) return false;
    auto program = std::filesystem::path(path).parent_path() / L"Yaiv.Gpr.exe";
    auto args = L"\"" + program.wstring() + L"\" " + name + L" " + std::to_wstring(t.size) +
                L" " + std::to_wstring(output) + (t.pattern == 0x02010100 ? L" 1" : L" 0") +
                L" " + std::to_wstring(divisor);
    Handle job(CreateJobObjectW(nullptr, nullptr), CloseHandle);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = 1024ull << 20;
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
    while (!cancel.IsCancelled() && GetTickCount64() - start < 30000) {
        const auto status = WaitForSingleObject(process.get(), 15);
        if (status == WAIT_TIMEOUT) continue;
        DWORD code = 1;
        return status == WAIT_OBJECT_0 && GetExitCodeProcess(process.get(), &code) && code == 0;
    }
    return false; // job close terminates a cancelled or stalled decoder
}
}  // namespace

core::DecodeResult DecodeGpr(std::vector<std::uint8_t>& file, const core::DecodeRequest& request) {
    Tile t;
    if (!ReadTile(file, t)) return codecs::Fail(DecodeStatus::Unsupported, "unsupported GPR layout");
    const bool preview = request.quality == core::QualityTier::Preview;
    // Skip high-frequency wavelet bands for the gallery and Dock.
    unsigned divisor = preview ? 4u : 1u;
    if (preview && request.maxWidth && request.maxHeight &&
        t.width % 8 == 0 && t.height % 8 == 0 &&
        std::max(request.maxWidth, request.maxHeight) <= std::max(t.width, t.height) / 8) divisor = 8;
#ifdef YAIV_SHELL_EXTENDED
    if (divisor == 8 &&
        std::max(request.maxWidth, request.maxHeight) <= std::max(t.width, t.height) / 16) divisor = 16;
#endif
    // VC-5 rounds odd wavelet dimensions up at each level (e.g. 3000 -> 188).
    const auto previewWidth = (t.width + divisor - 1) / divisor;
    const auto previewHeight = (t.height + divisor - 1) / divisor;
    const unsigned output = preview ? previewWidth * previewHeight * 3 : t.width * t.height * 2;
    GUID id{};
    wchar_t guid[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, 40))
        return codecs::Fail(DecodeStatus::Failed, "GPR session");
    auto name = std::wstring(L"Local\\YaivGpr-") + guid;
    Handle map(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, t.size + output,
                                  name.c_str()), CloseHandle);
    if (!map || GetLastError() == ERROR_ALREADY_EXISTS) return codecs::Fail(DecodeStatus::Failed, "GPR mapping");
    std::unique_ptr<void, decltype(&UnmapViewOfFile)> view(
        MapViewOfFile(map.get(), FILE_MAP_WRITE, 0, 0, t.size + output), UnmapViewOfFile);
    if (!view) return codecs::Fail(DecodeStatus::OutOfMemory, "GPR mapping");
    std::memcpy(view.get(), file.data() + t.offset, t.size);
    if (!RunWorker(name, t, output, divisor, request.cancel))
        return codecs::Fail(request.cancel.IsCancelled() ? DecodeStatus::Cancelled : DecodeStatus::Unsupported,
                            "GPR tile decode failed");
    const auto* pixels = static_cast<const std::uint8_t*>(view.get()) + t.size;
    if (preview) {
        core::DecodedImage image;
        image.formatName = "GPR";
        auto status = codecs::PackInto(image, {pixels, previewWidth * 3, previewWidth, previewHeight}, {}, false, false);
        if (status != DecodeStatus::Ok) return codecs::Fail(status, "GPR preview");
        // The SDK RGB preview already mirrors each row. Compose this with EXIF.
        constexpr int mirror[] = {2,2,1,4,3,8,7,6,5};
        const auto orient = request.applyExifOrientation && t.orientation <= 8 ? t.orientation : 1;
        auto adjusted = request;
        adjusted.applyExifOrientation = true;
        status = codecs::FinishFrame(image, mirror[orient], t.width, t.height, adjusted);
        if (status != DecodeStatus::Ok || !codecs::ApplyFormatPolicy(image, request))
            return codecs::Fail(DecodeStatus::OutOfMemory, "GPR preview");
        image.exifOrientation = static_cast<int>(orient);
        image.flags |= core::kImageFlagEmbeddedPreview;
        return {DecodeStatus::Ok, std::move(image), {}};
    }

    // Keep all original offsets valid, including calibration tags after the tile.
    const auto append = static_cast<std::uint32_t>((file.size() + 1) & ~std::size_t{1});
    file.resize(std::size_t{append} + output);
    const std::uint32_t uncompressed = 1;
    std::memcpy(file.data() + t.compressionField, &uncompressed, 4);
    std::memcpy(file.data() + t.offsetField, &append, 4);
    std::memcpy(file.data() + t.sizeField, &output, 4);
    std::memcpy(file.data() + append, pixels, output);
    return {DecodeStatus::Ok, {}, {}};
}

}  // namespace yaiv::native::raw
