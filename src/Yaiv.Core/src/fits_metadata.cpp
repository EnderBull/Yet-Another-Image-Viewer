// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/fits_metadata.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <span>

#include "yaiv/core/exif_reader.h"

namespace yaiv::core {
namespace {

constexpr std::size_t kCardSize = 80;
constexpr std::size_t kBlockSize = 2880;
constexpr std::size_t kMaxCards = 8192;
constexpr std::size_t kMaxValueBytes = 256;

const char* const kTimes = "\xC3\x97";       // "×"
const char* const kDegree = "\xC2\xB0";      // "°"
const char* const kPrime = "\xE2\x80\xB2";   // "′"
const char* const kDPrime = "\xE2\x80\xB3";  // "″"

std::string_view Trim(std::string_view s) noexcept {
    const auto first = s.find_first_not_of(' ');
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = s.find_last_not_of(' ');
    return s.substr(first, last - first + 1);
}

std::string Clean(std::string_view s) {
    std::string out;
    out.reserve(std::min(s.size(), kMaxValueBytes));
    for (const char c : s) {
        if (out.size() >= kMaxValueBytes) {
            break;
        }
        const auto u = static_cast<unsigned char>(c);
        out.push_back(u < 0x20 || u == 0x7F ? ' ' : c);
    }
    return out;
}

std::optional<double> ParseNumber(std::string_view text) {
    std::string s(Trim(text));
    if (s.empty()) {
        return std::nullopt;
    }
    for (char& c : s) {
        if (c == 'D' || c == 'd') {
            c = 'E';
        }
    }
    std::size_t start = s[0] == '+' ? 1 : 0;
    double value = 0.0;
    const char* first = s.data() + start;
    const char* last = s.data() + s.size();
    const auto r = std::from_chars(first, last, value);
    if (r.ec != std::errc() || r.ptr != last || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

std::string TwoDigits(int v) {
    std::string s = std::to_string(std::abs(v));
    return s.size() < 2 ? "0" + s : s;
}

bool ReadHeaderAt(IByteSource& source, std::uint64_t offset, std::uint32_t maxBlocks, std::vector<FitsCard>& cards,
                  bool expectPrimary, std::uint64_t& endOffset) {
    std::array<char, kBlockSize> block{};
    bool first = true;
    for (std::uint32_t b = 0; b < maxBlocks; ++b) {
        const std::uint64_t at = offset + static_cast<std::uint64_t>(b) * kBlockSize;
        if (at > source.Size() || source.Size() - at < kBlockSize) {
            // Some writers truncate the last block: accept a partial final block.
            if (at >= source.Size()) {
                return false;
            }
            const auto n = static_cast<std::size_t>(source.Size() - at);
            block.fill(' ');
            if (!source.Read(at, block.data(), n)) {
                return false;
            }
        } else if (!source.Read(at, block.data(), kBlockSize)) {
            return false;
        }
        for (std::size_t c = 0; c < kBlockSize / kCardSize; ++c) {
            const std::string_view card(block.data() + c * kCardSize, kCardSize);
            if (first) {
                first = false;
                const std::string_view key = Trim(card.substr(0, 8));
                if (expectPrimary ? key != "SIMPLE" : key != "XTENSION") {
                    return false;
                }
            }
            if (Trim(card.substr(0, 8)) == "END") {
                endOffset = at + kBlockSize;
                return true;
            }
            if (cards.size() >= kMaxCards) {
                continue;
            }
            if (auto parsed = ParseFitsCard(card)) {
                cards.push_back(std::move(*parsed));
            }
        }
    }
    return false;
}

std::optional<std::string> TextOf(const std::vector<FitsCard>& cards, std::string_view keyword) {
    for (const FitsCard& c : cards) {
        if (c.keyword == keyword) {
            return c.value;
        }
    }
    return std::nullopt;
}

}  // namespace

const FitsCard* FitsHeader::Find(std::string_view keyword) const noexcept {
    for (const FitsCard& c : cards) {
        if (c.keyword == keyword) {
            return &c;
        }
    }
    return nullptr;
}

std::optional<std::string> FitsHeader::Text(std::string_view keyword) const {
    const FitsCard* c = Find(keyword);
    if (c == nullptr || c->value.empty()) {
        return std::nullopt;
    }
    return c->value;
}

std::optional<double> FitsHeader::Number(std::string_view keyword) const {
    const FitsCard* c = Find(keyword);
    if (c == nullptr || c->isString) {
        // Some writers quote numbers ('300.0'): accept them too.
        return c != nullptr ? ParseNumber(c->value) : std::nullopt;
    }
    return ParseNumber(c->value);
}

std::optional<FitsCard> ParseFitsCard(std::string_view raw) {
    std::string padded(raw.substr(0, std::min(raw.size(), kCardSize)));
    padded.resize(kCardSize, ' ');
    const std::string_view card(padded);

    FitsCard out;
    std::string_view rest;
    std::string keyword(Trim(card.substr(0, 8)));
    if (keyword.empty() || keyword == "COMMENT" || keyword == "HISTORY") {
        return std::nullopt;
    }
    if (keyword == "END") {
        out.keyword = keyword;
        return out;
    }
    if (keyword == "HIERARCH") {
        const auto eq = card.find('=', 8);
        if (eq == std::string_view::npos) {
            return std::nullopt;
        }
        keyword = std::string(Trim(card.substr(8, eq - 8)));
        rest = card.substr(eq + 1);
    } else {
        if (card.substr(8, 2) != "= ") {
            return std::nullopt;  // commentary keyword without a value
        }
        rest = card.substr(10);
    }
    if (keyword.empty()) {
        return std::nullopt;
    }
    out.keyword = Clean(keyword);

    std::size_t i = rest.find_first_not_of(' ');
    if (i == std::string_view::npos) {
        return out;  // undefined value
    }
    if (rest[i] == '\'') {
        std::string value;
        std::size_t j = i + 1;
        while (j < rest.size()) {
            if (rest[j] == '\'') {
                if (j + 1 < rest.size() && rest[j + 1] == '\'') {
                    value.push_back('\'');
                    j += 2;
                    continue;
                }
                break;
            }
            value.push_back(rest[j]);
            ++j;
        }
        out.isString = true;
        out.value = Clean(Trim(value));
        const auto slash = j < rest.size() ? rest.find('/', j + 1) : std::string_view::npos;
        if (slash != std::string_view::npos) {
            out.comment = Clean(Trim(rest.substr(slash + 1)));
        }
        return out;
    }
    const auto slash = rest.find('/', i);
    out.value = Clean(Trim(rest.substr(i, slash == std::string_view::npos ? std::string_view::npos : slash - i)));
    if (slash != std::string_view::npos) {
        out.comment = Clean(Trim(rest.substr(slash + 1)));
    }
    return out;
}

FitsHeader ReadFitsHeader(IByteSource& source, std::uint32_t maxBlocks) {
    FitsHeader header;
    std::uint64_t end = 0;
    if (!ReadHeaderAt(source, 0, std::max<std::uint32_t>(maxBlocks, 1), header.cards, true, end)) {
        header.cards.clear();
        return header;
    }
    const auto simple = TextOf(header.cards, "SIMPLE");
    if (!simple || Trim(*simple) != "T") {
        header.cards.clear();
        return header;
    }
    header.valid = true;

    // Primary HDU without an image (NAXIS = 0, data in an IMAGE / tile-compressed
    // extension): read the first extension header as well.
    const auto naxis = header.Number("NAXIS");
    if (!naxis || *naxis == 0.0) {
        std::vector<FitsCard> ext;
        std::uint64_t extEnd = 0;
        if (ReadHeaderAt(source, end, std::max<std::uint32_t>(maxBlocks, 1), ext, false, extEnd)) {
            const bool tiled = [&] {
                const auto z = TextOf(ext, "ZIMAGE");
                return z && Trim(*z) == "T";
            }();
            auto structural = [](std::string_view k) {
                return k == "BITPIX" || k == "NAXIS" || (k.size() > 5 && k.substr(0, 5) == "NAXIS");
            };
            for (FitsCard& c : ext) {
                std::string key = c.keyword;
                if (tiled && (key == "ZBITPIX" || key == "ZNAXIS" || (key.size() > 6 && key.substr(0, 6) == "ZNAXIS"))) {
                    key = key.substr(1);  // ZNAXIS1 -> NAXIS1: the uncompressed image
                } else if (tiled && structural(key)) {
                    continue;  // the binary table's own geometry
                }
                const bool override = structural(key);
                auto it = std::find_if(header.cards.begin(), header.cards.end(),
                                       [&](const FitsCard& h) { return h.keyword == key; });
                if (it == header.cards.end()) {
                    c.keyword = key;
                    header.cards.push_back(std::move(c));
                } else if (override) {
                    c.keyword = key;
                    *it = std::move(c);
                }
            }
        }
    }
    return header;
}

FitsHeader ParseFitsHeader(const std::uint8_t* data, std::size_t size, std::uint32_t maxBlocks) {
    if (data == nullptr) {
        return {};
    }
    MemoryByteSource source(std::as_bytes(std::span<const std::uint8_t>(data, size)));
    return ReadFitsHeader(source, maxBlocks);
}

std::string FormatRightAscension(double degrees) {
    if (!std::isfinite(degrees)) {
        return {};
    }
    double hours = std::fmod(degrees / 15.0, 24.0);
    if (hours < 0.0) {
        hours += 24.0;
    }
    // Round to 0.1 s first so 59.96 s carries into the minutes.
    long long tenths = std::llround(hours * 36000.0);
    tenths %= 24LL * 36000LL;
    const int h = static_cast<int>(tenths / 36000);
    const int m = static_cast<int>((tenths / 600) % 60);
    const int s10 = static_cast<int>(tenths % 600);
    std::string seconds = TwoDigits(s10 / 10) + "." + std::to_string(s10 % 10);
    return TwoDigits(h) + "h " + TwoDigits(m) + "m " + seconds + "s";
}

std::string FormatDeclination(double degrees) {
    if (!std::isfinite(degrees) || std::fabs(degrees) > 90.0 + 1e-9) {
        return {};
    }
    const bool negative = degrees < 0.0;
    long long arcsec = std::llround(std::fabs(degrees) * 3600.0);
    const int d = static_cast<int>(arcsec / 3600);
    const int m = static_cast<int>((arcsec / 60) % 60);
    const int s = static_cast<int>(arcsec % 60);
    return std::string(negative ? "-" : "+") + TwoDigits(d) + kDegree + " " + TwoDigits(m) + kPrime + " " +
           TwoDigits(s) + kDPrime;
}

std::string FormatSexagesimal(std::string_view text, bool rightAscension) {
    const std::string_view trimmed = Trim(text);
    std::array<double, 3> parts{};
    std::size_t count = 0;
    bool negative = false;
    std::size_t i = 0;
    while (i < trimmed.size() && count < 3) {
        while (i < trimmed.size() && (trimmed[i] == ' ' || trimmed[i] == ':' || trimmed[i] == 'h' ||
                                      trimmed[i] == 'm' || trimmed[i] == 'd' || trimmed[i] == 's')) {
            ++i;
        }
        if (i >= trimmed.size()) {
            break;
        }
        std::size_t j = i;
        while (j < trimmed.size() && trimmed[j] != ' ' && trimmed[j] != ':' && trimmed[j] != 'h' &&
               trimmed[j] != 'm' && trimmed[j] != 'd' && trimmed[j] != 's') {
            ++j;
        }
        std::string_view token = trimmed.substr(i, j - i);
        if (count == 0 && !token.empty() && token[0] == '-') {
            negative = true;
            token.remove_prefix(1);
        }
        const auto v = ParseNumber(token);
        if (!v || *v < 0.0) {
            return std::string(trimmed);
        }
        parts[count++] = *v;
        i = j;
    }
    if (count == 0) {
        return std::string(trimmed);
    }
    if (count == 1) {
        // A single number: degrees (RA in degrees as well, like the RA keyword).
        return rightAscension ? FormatRightAscension(parts[0]) : FormatDeclination(negative ? -parts[0] : parts[0]);
    }
    const double value = parts[0] + parts[1] / 60.0 + parts[2] / 3600.0;
    if (rightAscension) {
        return FormatRightAscension(value * 15.0);
    }
    return FormatDeclination(negative ? -value : value);
}

FitsSummary SummarizeFits(const FitsHeader& h) {
    FitsSummary s;
    if (!h.valid) {
        return s;
    }
    s.object = h.Text("OBJECT").value_or("");
    s.telescope = h.Text("TELESCOP").value_or("");
    s.instrument = h.Text("INSTRUME").value_or("");
    s.filter = h.Text("FILTER").value_or("");
    if (auto exposure = h.Number("EXPTIME"); exposure || (exposure = h.Number("EXPOSURE"))) {
        if (*exposure >= 0.0) {
            s.exposure = FormatTrimmedDecimal(*exposure, 3) + " s";
        }
    }
    auto numberOrText = [&](std::string_view key, int decimals) -> std::string {
        if (const auto n = h.Number(key)) {
            return FormatTrimmedDecimal(*n, decimals);
        }
        return h.Text(key).value_or("");
    };
    s.gain = numberOrText("GAIN", 2);
    s.offset = numberOrText("OFFSET", 2);
    auto temperature = [&](std::string_view key) -> std::string {
        if (const auto t = h.Number(key)) {
            char buf[32];
            const auto r = std::to_chars(buf, buf + sizeof buf, *t, std::chars_format::fixed, 1);
            std::string v = r.ec == std::errc() ? std::string(buf, r.ptr) : std::string();
            if (v == "-0.0") {
                v = "0.0";
            }
            return v.empty() ? v : v + " " + kDegree + "C";
        }
        return {};
    };
    s.ccdTemperature = temperature("CCD-TEMP");
    s.setTemperature = temperature("SET-TEMP");
    if (auto date = h.Text("DATE-OBS")) {
        std::string d = *date;
        const auto t = d.find('T');
        if (t != std::string::npos) {
            d[t] = ' ';
        }
        s.dateObs = d;
    }
    if (auto bayer = h.Text("BAYERPAT")) {
        std::string b;
        for (const char c : *bayer) {
            if (c != ' ') {
                b.push_back(static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c));
            }
        }
        s.bayerPattern = b;
    }
    if (const auto bitpix = h.Number("BITPIX")) {
        const auto v = static_cast<int>(*bitpix);
        if (v == 8 || v == 16 || v == 32 || v == 64 || v == -32 || v == -64) {
            s.bitpix = std::to_string(v);
            s.bitsPerSample = std::abs(v);
            s.floatingPoint = v < 0;
        }
    }
    const auto naxis = h.Number("NAXIS");
    const auto n1 = h.Number("NAXIS1");
    const auto n2 = h.Number("NAXIS2");
    if (naxis && *naxis >= 2 && n1 && n2) {
        s.dimensions = FormatTrimmedDecimal(*n1, 0) + " " + kTimes + " " + FormatTrimmedDecimal(*n2, 0);
        const auto n3 = h.Number("NAXIS3");
        if (*naxis >= 3 && n3 && *n3 > 1) {
            s.dimensions += std::string(" ") + kTimes + " " + FormatTrimmedDecimal(*n3, 0);
        }
    }
    const auto xb = h.Number("XBINNING");
    const auto yb = h.Number("YBINNING");
    if (xb || yb) {
        s.binning = FormatTrimmedDecimal(xb.value_or(yb.value_or(1)), 0) + " " + kTimes + " " +
                    FormatTrimmedDecimal(yb.value_or(xb.value_or(1)), 0);
    }
    if (const auto focal = h.Number("FOCALLEN"); focal && *focal > 0.0) {
        s.focalLength = FormatTrimmedDecimal(*focal, 1) + " mm";
    }
    if (const auto ra = h.Number("RA")) {
        s.rightAscension = FormatRightAscension(*ra);
    } else if (const auto raText = h.Text("RA")) {
        s.rightAscension = FormatSexagesimal(*raText, true);
    } else if (const auto objRa = h.Text("OBJCTRA")) {
        // OBJCTRA is sexagesimal hours: "05 35 17.3".
        s.rightAscension = FormatSexagesimal(*objRa, true);
    }
    if (const auto dec = h.Number("DEC")) {
        s.declination = FormatDeclination(*dec);
    } else if (const auto decText = h.Text("DEC")) {
        s.declination = FormatSexagesimal(*decText, false);
    } else if (const auto objDec = h.Text("OBJCTDEC")) {
        s.declination = FormatSexagesimal(*objDec, false);
    }
    return s;
}

}  // namespace yaiv::core
