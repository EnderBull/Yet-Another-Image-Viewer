// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "yaiv/core/image_decoder.h"
#include <windows.h>
#include <filesystem>
#include <memory>
#include <string>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace yaiv::native::worker {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

inline bool Run(const wchar_t* executable, const std::wstring& parameters, core::CancellationToken cancel) {
    wchar_t path[32768];
    const auto n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, 32768);
    if (!n || n >= 32768 || cancel.IsCancelled()) return false;
    const auto program = std::filesystem::path(path).parent_path() / executable;
    auto args = L"\"" + program.wstring() + L"\" " + parameters;

    // Bound work outside the viewer and shell host. Closing the job cancels rendering.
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
} // namespace yaiv::native::worker
