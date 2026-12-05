// SPDX-License-Identifier: GPL-3.0-or-later
// UTF-8 helpers shared by the natural sort and path handling code.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace yaiv::core {

inline constexpr char32_t kReplacementChar = U'�';

// Decodes one code point starting at `pos` and advances `pos`.
// Invalid / truncated sequences yield U+FFFD and consume exactly one byte,
// so the decoder always makes progress and never reads out of bounds.
char32_t DecodeUtf8(std::string_view text, std::size_t& pos) noexcept;

// Simple, locale-independent case folding (ASCII, Latin-1, Latin Extended-A,
// basic Greek, basic Cyrillic and full-width Latin letters).
char32_t SimpleCaseFold(char32_t cp) noexcept;

// ASCII-only lower-casing (used for file extensions).
std::string AsciiToLower(std::string_view text);

// UTF-8 <-> std::filesystem::path conversion that is correct on both
// Windows (wchar_t native) and POSIX (char native).
std::filesystem::path PathFromUtf8(std::string_view utf8);
std::string PathToUtf8(const std::filesystem::path& path);

}  // namespace yaiv::core
