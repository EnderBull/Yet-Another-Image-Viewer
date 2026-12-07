// SPDX-License-Identifier: GPL-3.0-or-later
#include "edit/atomic_file.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

#include "yaiv/core/utf8.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace yaiv::native::edit {

namespace {

std::filesystem::path TempPathFor(const std::filesystem::path& dest) {
    static std::atomic<std::uint64_t> counter{0};
    const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    const std::uint64_t pid = ::GetCurrentProcessId();
#else
    const std::uint64_t pid = static_cast<std::uint64_t>(::getpid());
#endif
    // ".<name>.yaiv-<pid>-<time>-<n>.tmp" next to the destination (same volume).
    std::filesystem::path name(".");
    name += dest.filename();
    name += ".yaiv-" + std::to_string(pid) + "-" + std::to_string(now) + "-" + std::to_string(n) + ".tmp";
    return dest.parent_path() / name;
}

WriteResult Fail(WriteStatus status, std::string message) {
    return WriteResult{status, std::move(message)};
}

}  // namespace

#if defined(_WIN32)

WriteResult WriteFileAtomic(std::string_view utf8Path, const std::uint8_t* data, std::size_t size,
                            bool replaceExisting) {
    if (utf8Path.empty() || (data == nullptr && size != 0)) {
        return Fail(WriteStatus::InvalidArgument, "invalid argument");
    }
    try {
        const std::filesystem::path dest = std::filesystem::absolute(core::PathFromUtf8(utf8Path));
        std::error_code ec;
        if (!std::filesystem::is_directory(dest.parent_path(), ec)) {
            return Fail(WriteStatus::NotFound, "destination folder does not exist");
        }
        if (!replaceExisting && std::filesystem::exists(dest, ec)) {
            return Fail(WriteStatus::Exists, "destination exists");
        }
        const std::filesystem::path tmp = TempPathFor(dest);
        HANDLE file = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return Fail(WriteStatus::IoError, "cannot create temporary file (" + std::to_string(::GetLastError()) + ")");
        }
        bool ok = true;
        std::size_t written = 0;
        while (ok && written < size) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - written, 1u << 30));
            DWORD done = 0;
            ok = ::WriteFile(file, data + written, chunk, &done, nullptr) != FALSE && done == chunk;
            written += done;
        }
        ok = ok && ::FlushFileBuffers(file) != FALSE;
        const DWORD writeError = ok ? 0 : ::GetLastError();
        ::CloseHandle(file);
        // The temporary file is ours: make it a normal file before it takes the final name.
        ::SetFileAttributesW(tmp.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!ok) {
            ::DeleteFileW(tmp.c_str());
            return Fail(WriteStatus::IoError, "write failed (" + std::to_string(writeError) + ")");
        }
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replaceExisting ? MOVEFILE_REPLACE_EXISTING : 0u);
        if (::MoveFileExW(tmp.c_str(), dest.c_str(), flags) == FALSE) {
            const DWORD moveError = ::GetLastError();
            ::DeleteFileW(tmp.c_str());
            if (moveError == ERROR_ALREADY_EXISTS || moveError == ERROR_FILE_EXISTS) {
                return Fail(WriteStatus::Exists, "destination exists");
            }
            return Fail(WriteStatus::IoError, "cannot replace the destination (" + std::to_string(moveError) + ")");
        }
        return WriteResult{WriteStatus::Ok, {}};
    } catch (const std::exception& e) {
        return Fail(WriteStatus::IoError, e.what());
    }
}

#else

WriteResult WriteFileAtomic(std::string_view utf8Path, const std::uint8_t* data, std::size_t size,
                            bool replaceExisting) {
    if (utf8Path.empty() || (data == nullptr && size != 0)) {
        return Fail(WriteStatus::InvalidArgument, "invalid argument");
    }
    try {
        const std::filesystem::path dest = std::filesystem::absolute(core::PathFromUtf8(utf8Path));
        std::error_code ec;
        if (!std::filesystem::is_directory(dest.parent_path(), ec)) {
            return Fail(WriteStatus::NotFound, "destination folder does not exist");
        }
        if (!replaceExisting && std::filesystem::exists(dest, ec)) {
            return Fail(WriteStatus::Exists, "destination exists");
        }
        const std::filesystem::path tmp = TempPathFor(dest);
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0) {
            return Fail(WriteStatus::IoError, std::string("cannot create temporary file: ") + std::strerror(errno));
        }
        bool ok = true;
        std::size_t written = 0;
        while (ok && written < size) {
            const ssize_t n = ::write(fd, data + written, size - written);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            ok = n > 0;
            if (ok) {
                written += static_cast<std::size_t>(n);
            }
        }
        ok = ok && ::fsync(fd) == 0;
        ok = (::close(fd) == 0) && ok;
        if (!ok) {
            ::unlink(tmp.c_str());
            return Fail(WriteStatus::IoError, "write failed");
        }
        if (!replaceExisting && std::filesystem::exists(dest, ec)) {
            ::unlink(tmp.c_str());
            return Fail(WriteStatus::Exists, "destination exists");
        }
        if (std::rename(tmp.c_str(), dest.c_str()) != 0) {
            const int err = errno;
            ::unlink(tmp.c_str());
            return Fail(WriteStatus::IoError, std::string("cannot replace the destination: ") + std::strerror(err));
        }
        return WriteResult{WriteStatus::Ok, {}};
    } catch (const std::exception& e) {
        return Fail(WriteStatus::IoError, e.what());
    }
}

#endif

}  // namespace yaiv::native::edit
