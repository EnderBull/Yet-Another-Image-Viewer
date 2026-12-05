// SPDX-License-Identifier: GPL-3.0-or-later
// Self-cleaning temporary directory for filesystem tests. Only ever removes the
// unique directory it created itself.
#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

#include "yaiv/core/utf8.h"

namespace yaiv::test {

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view tag) {
        std::error_code ec;
        std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec) {
            base = std::filesystem::current_path();
        }
        std::mt19937_64 rng(static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count()));
        path_ = base / ("yaiv-test-" + std::string(tag) + "-" + std::to_string(rng()));
        std::filesystem::create_directories(path_);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const std::filesystem::path& Path() const { return path_; }
    std::string Utf8() const { return core::PathToUtf8(path_); }

    // Creates a small file; `utf8Name` may contain non-ASCII characters.
    std::string Touch(std::string_view utf8Name) const {
        const std::filesystem::path p = path_ / core::PathFromUtf8(utf8Name);
        std::ofstream(p, std::ios::binary) << "x";
        return core::PathToUtf8(p);
    }
    std::string MakeDir(std::string_view utf8Name) const {
        const std::filesystem::path p = path_ / core::PathFromUtf8(utf8Name);
        std::filesystem::create_directories(p);
        return core::PathToUtf8(p);
    }

private:
    std::filesystem::path path_;
};

}  // namespace yaiv::test
