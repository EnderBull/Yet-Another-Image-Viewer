// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/directory_scanner.h"

#include <filesystem>
#include <system_error>

#include "yaiv/core/utf8.h"

namespace yaiv::core {

namespace fs = std::filesystem;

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
    }

    if (!result.selectedPath.empty()) {
        bool found = false;
        for (const std::string& f : result.files) {
            if (f == result.selectedPath) {
                found = true;
                break;
            }
        }
        if (!found) {
            // e.g. the listing used a different spelling; ImageList::IndexOf
            // does a case-insensitive match, otherwise make sure it is present.
            result.files.push_back(result.selectedPath);
        }
    }

    result.status = result.files.empty() ? ScanStatus::Empty : ScanStatus::Ok;
    return result;
}

}  // namespace yaiv::core
