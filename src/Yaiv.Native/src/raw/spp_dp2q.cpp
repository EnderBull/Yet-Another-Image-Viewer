// SPDX-License-Identifier: GPL-3.0-or-later
#include "raw/spp_dp2q.h"

#if defined(YAIV_HAVE_LIBRAW) && defined(YAIV_HAVE_LIBTIFF)
#include <windows.h>
#include <objbase.h>

#include <filesystem>
#include <memory>

#include "codecs/codec_common.h"
#include "codecs/tiff_decoder.h"
#include "yaiv/core/utf8.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace yaiv::native::raw {
namespace {

using core::DecodeStatus;
using Path = std::filesystem::path;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

Path ConfigPath(const Path& ini, const wchar_t* key) {
    wchar_t buffer[32768];
    const auto n = GetPrivateProfileStringW(L"renderer", key, L"", buffer, 32768, ini.c_str());
    if (!n || n == 32767) return {};
    Path value(buffer);
    return value.is_absolute() ? value : Path{};
}

struct TemporaryJob {
    Path directory;
    ~TemporaryJob() {
        if (!directory.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(directory, ignored);
        }
    }
};

std::wstring QuoteFile(const Path& file) {
    // Every argument is a file path, so it has neither a literal quote nor
    // a trailing directory separator.
    return L"\"" + file.wstring() + L"\"";
}

bool RunWorker(const Path& python, const Path& script, const Path& sigma, const Path& source,
               const Path& output, const core::CancellationToken& cancel) {
    auto args = QuoteFile(python) + L" -B " + QuoteFile(script) + L" " + QuoteFile(sigma) +
                L" " + QuoteFile(source) + L" " + QuoteFile(output);
    Handle job(CreateJobObjectW(nullptr, nullptr), CloseHandle);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        return false;
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(python.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        nullptr, script.parent_path().c_str(), &si, &pi)) {
        return false;
    }
    Handle process(pi.hProcess, CloseHandle), thread(pi.hThread, CloseHandle);
    if (!AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == DWORD(-1)) {
        TerminateProcess(process.get(), 1);
        return false;
    }

    bool success = false;
    const auto start = GetTickCount64();
    while (!cancel.IsCancelled() && GetTickCount64() - start < 150000) {
        const auto result = WaitForSingleObject(process.get(), 30);
        if (result == WAIT_TIMEOUT) continue;
        DWORD code = 1;
        success = result == WAIT_OBJECT_0 && GetExitCodeProcess(process.get(), &code) && code == 0;
        break;
    }
    // Also collect subprocesses started by SPP's export dialog.
    TerminateJobObject(job.get(), 1);
    WaitForSingleObject(process.get(), 3000);
    return success;
}

}  // namespace

core::DecodeResult DecodeSppDp2Quattro(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) return codecs::Fail(DecodeStatus::Cancelled, "cancelled");
    wchar_t module[32768];
    const auto count = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), module, 32768);
    if (!count || count == 32768) return codecs::Fail(DecodeStatus::Unsupported, "SPP: no module path");
    const auto folder = Path(module).parent_path();
    const auto ini = folder / L"Yaiv.SppDp2Quattro.ini";
    const auto script = folder / L"render_spp_dp2q.py";
    const auto python = ConfigPath(ini, L"python");
    const auto sigma = ConfigPath(ini, L"sigma");
    const auto cache = ConfigPath(ini, L"cache");
    std::error_code error;
    if (cache.empty() || !std::filesystem::is_regular_file(python, error) ||
        !std::filesystem::is_regular_file(sigma, error) || !std::filesystem::is_regular_file(script, error)) {
        return codecs::Fail(DecodeStatus::Unsupported, "SPP: renderer is not configured");
    }
    std::filesystem::create_directories(cache, error);
    if (error) return codecs::Fail(DecodeStatus::Unsupported, "SPP: cannot use the cache directory");

    GUID guid{};
    wchar_t id[40];
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, id, 40)) {
        return codecs::Fail(DecodeStatus::Unsupported, "SPP: could not create job identity");
    }
    const auto directory = cache / (std::wstring(L"job-") + std::wstring(id + 1, 8));
    if (!std::filesystem::create_directory(directory, error)) {
        return codecs::Fail(DecodeStatus::Unsupported, "SPP: could not create job directory");
    }
    TemporaryJob job{directory};
    const auto output = directory / L"output.tif";
    const auto source = std::filesystem::absolute(core::PathFromUtf8(utf8Path), error);
    if (error || !RunWorker(python, script, sigma, source, output, request.cancel)) {
        return codecs::Fail(request.cancel.IsCancelled() ? DecodeStatus::Cancelled : DecodeStatus::Unsupported,
                            "SPP: export did not complete");
    }

    codecs::TiffDecoder tiff;
    auto decoded = tiff.Decode(core::PathToUtf8(output), request);
    if (decoded.status != DecodeStatus::Ok) return decoded;
    if ((decoded.image.flags & core::kImageFlagHighBitDepth) == 0) {
        return codecs::Fail(DecodeStatus::Unsupported, "SPP: expected 16-bit TIFF");
    }
    decoded.image.flags |= core::kImageFlagSppDeveloped;
    decoded.image.formatName = "X3F";
    return decoded;
}

}  // namespace yaiv::native::raw
#endif
