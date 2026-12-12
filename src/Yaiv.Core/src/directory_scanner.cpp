// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/directory_scanner.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <system_error>

#include "yaiv/core/utf8.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace yaiv::core {

namespace fs = std::filesystem;

namespace {

ImageFileInfo InfoOf(const fs::directory_entry& entry) noexcept {
    ImageFileInfo info;
    std::error_code ec;
    const std::uintmax_t size = entry.file_size(ec);
    if (!ec) {
        info.size = static_cast<std::uint64_t>(size);
    }
    ec.clear();
    const fs::file_time_type time = entry.last_write_time(ec);
    if (!ec) {
        info.modifiedTime = FileTimeToUnixNs(time);
    }
    return info;
}

ImageFileInfo InfoOfPath(const fs::path& path) noexcept {
    std::error_code ec;
    const fs::directory_entry entry(path, ec);
    return ec ? ImageFileInfo{} : InfoOf(entry);
}

// Resolve a differently cased open request to the spelling returned by the
// directory. Only check file identity for plausible aliases, not every photo.
bool IsSpellingOf(const fs::path& target, const fs::path& listed) {
#if defined(_WIN32)
    if (::CompareStringOrdinal(target.c_str(), -1, listed.c_str(), -1, TRUE) != CSTR_EQUAL) {
        return false;
    }
#else
    const auto& a = target.native();
    const auto& b = listed.native();
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (SimpleCaseFold(DecodeUtf8(a, i)) != SimpleCaseFold(DecodeUtf8(b, j))) {
            return false;
        }
    }
    if (i != a.size() || j != b.size()) {
        return false;
    }
#endif
    std::error_code ec;
    return fs::equivalent(target, listed, ec) && !ec;
}

}  // namespace

std::int64_t FileTimeToUnixNs(fs::file_time_type time) noexcept {
    // clock_cast keeps the arithmetic in the file clock's own resolution (100 ns
    // FILETIME ticks on Windows, whose 1601 epoch would overflow int64 ns).
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(time);
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(sys.time_since_epoch()).count());
}

fs::file_time_type UnixNsToFileTime(std::int64_t unixNs) noexcept {
    const std::chrono::system_clock::time_point sys(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds(unixNs)));
    return std::chrono::clock_cast<fs::file_time_type::clock>(sys);
}

ScanResult ScanImageTarget(std::string_view utf8Target, const ExtensionFilter& filter) {
    ScanResult result;
    std::error_code ec;

    fs::path target = PathFromUtf8(utf8Target);
    fs::path absolute = fs::absolute(target, ec);
    if (!ec) {
        target = absolute.lexically_normal();
    }
    ec.clear();

    const fs::file_status status = fs::status(target, ec);
    if (ec || !fs::exists(status)) {
        result.status = ScanStatus::NotFound;
        return result;
    }

    fs::path directory;
    if (fs::is_directory(status)) {
        directory = target;
    } else {
        if (!filter.Matches(PathToUtf8(target.filename()))) {
            result.status = ScanStatus::Unsupported;
            return result;
        }
        directory = target.parent_path();
        result.selectedPath = PathToUtf8(target);
    }
    result.directory = PathToUtf8(directory);

    fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        // The directory itself cannot be listed. If a single file was opened we
        // still show that file alone.
        if (!result.selectedPath.empty()) {
            result.files.push_back(result.selectedPath);
            result.infos.push_back(InfoOfPath(target));
            result.status = ScanStatus::Ok;
        } else {
            result.status = ScanStatus::IoError;
        }
        return result;
    }

    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            break;  // stop on iteration error, keep what we have
        }
        std::error_code entryEc;
        if (!it->is_regular_file(entryEc) || entryEc) {
            continue;
        }
        const fs::path& p = it->path();
        std::string name = PathToUtf8(p.filename());
        if (!filter.Matches(name)) {
            continue;
        }
        result.files.push_back(PathToUtf8(p));
        result.infos.push_back(InfoOf(*it));
    }

    if (!result.selectedPath.empty() &&
        std::find(result.files.begin(), result.files.end(), result.selectedPath) == result.files.end()) {
        const auto alias = std::find_if(result.files.begin(), result.files.end(), [&](const std::string& file) {
            return IsSpellingOf(target, PathFromUtf8(file));
        });
        if (alias != result.files.end()) {
            result.selectedPath = *alias;
        } else {
            // The listing may be incomplete even when the requested file can be opened.
            result.files.push_back(result.selectedPath);
            result.infos.push_back(InfoOfPath(target));
        }
    }

    result.status = result.files.empty() ? ScanStatus::Empty : ScanStatus::Ok;
    return result;
}

}  // namespace yaiv::core
