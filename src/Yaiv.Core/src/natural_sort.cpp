// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/natural_sort.h"

#include <cstddef>

#include "yaiv/core/utf8.h"

namespace yaiv::core {
namespace {

int DigitValue(char32_t cp) noexcept {
    if (cp >= U'0' && cp <= U'9') {
        return static_cast<int>(cp - U'0');
    }
    if (cp >= 0xFF10 && cp <= 0xFF19) {  // full-width ０..９
        return static_cast<int>(cp - 0xFF10);
    }
    return -1;
}

// Character class ordering: 0 = whitespace / punctuation / symbols,
// 1 = digits (handled as runs), 2 = letters and everything else.
int CharRank(char32_t cp) noexcept {
    if (DigitValue(cp) >= 0) {
        return 1;
    }
    if (cp < 0x80) {
        const bool alpha = (cp >= U'a' && cp <= U'z') || (cp >= U'A' && cp <= U'Z');
        return alpha ? 2 : 0;
    }
    if ((cp >= 0x00A0 && cp <= 0x00BF) || cp == 0x00D7 || cp == 0x00F7) {
        return 0;  // Latin-1 punctuation, ×, ÷
    }
    if (cp >= 0x2000 && cp <= 0x206F) {
        return 0;  // General Punctuation
    }
    if (cp >= 0x3000 && cp <= 0x303F) {
        return 0;  // CJK Symbols and Punctuation (、。「」 …)
    }
    if ((cp >= 0xFF01 && cp <= 0xFF0F) || (cp >= 0xFF1A && cp <= 0xFF20) ||
        (cp >= 0xFF3B && cp <= 0xFF40) || (cp >= 0xFF5B && cp <= 0xFF65)) {
        return 0;  // Full-width punctuation
    }
    return 2;
}

struct DigitRun {
    std::size_t end = 0;           // byte offset one past the run
    std::size_t significant = 0;   // byte offset of first non-zero digit
    std::size_t digitCount = 0;    // total number of digits
    std::size_t leadingZeros = 0;  // number of leading zero digits
};

DigitRun ScanDigitRun(std::string_view text, std::size_t pos) noexcept {
    DigitRun run;
    bool inLeadingZeros = true;
    run.significant = pos;
    while (pos < text.size()) {
        std::size_t next = pos;
        const int value = DigitValue(DecodeUtf8(text, next));
        if (value < 0) {
            break;
        }
        ++run.digitCount;
        if (inLeadingZeros) {
            if (value == 0) {
                ++run.leadingZeros;
                run.significant = next;
            } else {
                inLeadingZeros = false;
            }
        }
        pos = next;
    }
    run.end = pos;
    if (inLeadingZeros) {
        run.significant = run.end;  // value is zero
    }
    return run;
}

// Compares two digit runs by numeric value. Arbitrary length is supported.
int CompareDigitRuns(std::string_view a, const DigitRun& ra, std::string_view b, const DigitRun& rb) noexcept {
    const std::size_t sigA = ra.digitCount - ra.leadingZeros;
    const std::size_t sigB = rb.digitCount - rb.leadingZeros;
    if (sigA != sigB) {
        return sigA < sigB ? -1 : 1;
    }
    std::size_t i = ra.significant;
    std::size_t j = rb.significant;
    while (i < ra.end && j < rb.end) {
        const int da = DigitValue(DecodeUtf8(a, i));
        const int db = DigitValue(DecodeUtf8(b, j));
        if (da != db) {
            return da < db ? -1 : 1;
        }
    }
    return 0;
}

}  // namespace

int NaturalCompare(std::string_view a, std::string_view b) noexcept {
    std::size_t i = 0;
    std::size_t j = 0;
    int tieBreak = 0;  // first secondary difference (case, leading zeros)

    while (i < a.size() && j < b.size()) {
        std::size_t ni = i;
        std::size_t nj = j;
        const char32_t ca = DecodeUtf8(a, ni);
        const char32_t cb = DecodeUtf8(b, nj);

        const bool digitA = DigitValue(ca) >= 0;
        const bool digitB = DigitValue(cb) >= 0;

        if (digitA && digitB) {
            const DigitRun ra = ScanDigitRun(a, i);
            const DigitRun rb = ScanDigitRun(b, j);
            if (const int c = CompareDigitRuns(a, ra, b, rb); c != 0) {
                return c;
            }
            if (tieBreak == 0 && ra.leadingZeros != rb.leadingZeros) {
                // Equal value: fewer leading zeros sorts first ("1" < "01").
                tieBreak = ra.leadingZeros < rb.leadingZeros ? -1 : 1;
            }
            i = ra.end;
            j = rb.end;
            continue;
        }

        const int rankA = CharRank(ca);
        const int rankB = CharRank(cb);
        if (rankA != rankB) {
            return rankA < rankB ? -1 : 1;
        }

        const char32_t fa = SimpleCaseFold(ca);
        const char32_t fb = SimpleCaseFold(cb);
        if (fa != fb) {
            return fa < fb ? -1 : 1;
        }
        if (tieBreak == 0 && ca != cb) {
            tieBreak = ca < cb ? -1 : 1;
        }
        i = ni;
        j = nj;
    }

    const bool endA = i >= a.size();
    const bool endB = j >= b.size();
    if (endA != endB) {
        return endA ? -1 : 1;  // prefix sorts first
    }
    if (tieBreak != 0) {
        return tieBreak;
    }
    // Final deterministic fallback (e.g. different invalid UTF-8 bytes).
    const int raw = a.compare(b);
    return raw < 0 ? -1 : (raw > 0 ? 1 : 0);
}

}  // namespace yaiv::core
