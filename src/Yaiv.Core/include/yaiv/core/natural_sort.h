// SPDX-License-Identifier: GPL-3.0-or-later
// Windows Explorer style "natural" (logical) file name ordering.
#pragma once

#include <string_view>

namespace yaiv::core {

// Compares two UTF-8 strings the way Windows Explorer orders file names:
//   * runs of digits are compared by numeric value (IMG_2 < IMG_10),
//     with arbitrary length (no integer overflow);
//   * comparison is case-insensitive (simple Unicode case folding);
//   * punctuation / symbols < digits < letters and other characters
//     (so "a.jpg" < "a1.jpg" and "a_1" < "aa");
//   * ASCII and full-width digits (０-９) are both treated as digits.
// Strings that are equal under these rules are ordered deterministically
// (fewer leading zeros first, then by raw code point), so the result is a
// strict weak ordering usable with std::sort.
//
// Returns <0, 0 or >0. Returns 0 only for byte-identical strings.
int NaturalCompare(std::string_view a, std::string_view b) noexcept;

struct NaturalLess {
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        return NaturalCompare(a, b) < 0;
    }
};

}  // namespace yaiv::core
