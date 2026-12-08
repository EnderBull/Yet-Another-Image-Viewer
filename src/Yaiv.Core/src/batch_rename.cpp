// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/batch_rename.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#include "yaiv/core/extension_filter.h"
#include "yaiv/core/gallery_model.h"
#include "yaiv/core/utf8.h"

namespace yaiv::core {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kMaxNameUtf16 = 255;

std::string_view DateFormatText(RenameDateFormat f) noexcept {
    switch (f) {
        case RenameDateFormat::YearMonthDayCompact: return "YYYYMMDD";
        case RenameDateFormat::ShortYearMonthDay: return "YYMMDD";
        case RenameDateFormat::YearMonthDayUnderscore: return "YYYY_MM_DD";
        case RenameDateFormat::YearMonthDayDash:
        default: return "YYYY-MM-DD";
    }
}

std::string_view TimeFormatText(RenameTimeFormat f) noexcept {
    return f == RenameTimeFormat::HourMinuteSecondCompact ? "HHmmss" : "HH-mm-ss";
}

std::string_view SourceText(RenameTimeSource s) noexcept {
    return s == RenameTimeSource::ModifiedOnly ? "modified" : "exif";
}

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// Parameter values may not contain the template syntax characters.
std::string ParamSafe(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c != '{' && c != '}' && c != ',' && c != '=') {
            out.push_back(c);
        }
    }
    return out;
}

void AppendLiteral(std::string& out, std::string_view text) {
    for (const char c : text) {
        if (c == '{' || c == '}') {
            out.push_back(c);
        }
        out.push_back(c);
    }
}

template <typename T>
bool ParseInt(std::string_view s, T& out) {
    s = Trim(s);
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
    }
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && ptr == s.data() + s.size() && !s.empty();
}

bool ParseDateFormat(std::string_view s, RenameDateFormat& out) {
    for (const auto f : {RenameDateFormat::YearMonthDayDash, RenameDateFormat::YearMonthDayCompact,
                         RenameDateFormat::ShortYearMonthDay, RenameDateFormat::YearMonthDayUnderscore}) {
        if (DateFormatText(f) == s) {
            out = f;
            return true;
        }
    }
    return false;
}

bool ParseTimeFormat(std::string_view s, RenameTimeFormat& out) {
    for (const auto f : {RenameTimeFormat::HourMinuteSecondDash, RenameTimeFormat::HourMinuteSecondCompact}) {
        if (TimeFormatText(f) == s) {
            out = f;
            return true;
        }
    }
    return false;
}

bool ParseSource(std::string_view s, RenameTimeSource& out) {
    if (s == "exif") {
        out = RenameTimeSource::ExifOrModified;
        return true;
    }
    if (s == "modified") {
        out = RenameTimeSource::ModifiedOnly;
        return true;
    }
    return false;
}

std::vector<std::string_view> SplitParams(std::string_view s) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t comma = s.find(',', start);
        parts.push_back(Trim(s.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start)));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return parts;
}

// Parses "name" or "name:params" into a token. False on unknown names / bad params.
bool ParseCapsule(std::string_view body, RenameToken& token) {
    const std::size_t colon = body.find(':');
    const std::string_view name = Trim(body.substr(0, colon));
    const std::string_view params = colon == std::string_view::npos ? std::string_view{} : body.substr(colon + 1);
    const bool hasParams = colon != std::string_view::npos;

    if (name == "name" || name == "folder" || name == "format") {
        if (hasParams && !Trim(params).empty()) {
            return false;
        }
        token = RenameToken::Of(name == "name"     ? RenameTokenKind::OriginalName
                                : name == "folder" ? RenameTokenKind::Folder
                                                   : RenameTokenKind::Format);
        return true;
    }
    RenameToken t;
    if (name == "seq") {
        t = RenameToken::Of(RenameTokenKind::Sequence);
    } else if (name == "date") {
        t = RenameToken::Of(RenameTokenKind::Date);
    } else if (name == "time") {
        t = RenameToken::Of(RenameTokenKind::Time);
    } else if (name == "camera") {
        t = RenameToken::Of(RenameTokenKind::Camera);
    } else if (name == "res") {
        t = RenameToken::Of(RenameTokenKind::Resolution);
    } else {
        return false;
    }
    if (hasParams) {
        for (const std::string_view part : SplitParams(params)) {
            if (part.empty()) {
                continue;
            }
            const std::size_t eq = part.find('=');
            const std::string_view key = eq == std::string_view::npos ? std::string_view{} : Trim(part.substr(0, eq));
            const std::string_view value = eq == std::string_view::npos ? part : Trim(part.substr(eq + 1));
            switch (t.kind) {
                case RenameTokenKind::Sequence: {
                    if (key.empty() || key == "digits") {
                        if (!ParseInt(value, t.digits) || t.digits < 1 || t.digits > 6) return false;
                    } else if (key == "start") {
                        if (!ParseInt(value, t.start)) return false;
                    } else if (key == "step") {
                        if (!ParseInt(value, t.step)) return false;
                    } else {
                        return false;
                    }
                    break;
                }
                case RenameTokenKind::Date:
                case RenameTokenKind::Time: {
                    if (key == "source" || (key.empty() && (value == "exif" || value == "modified"))) {
                        if (!ParseSource(value, t.source)) return false;
                    } else if (key.empty() || key == "format") {
                        const bool ok = t.kind == RenameTokenKind::Date ? ParseDateFormat(value, t.dateFormat)
                                                                         : ParseTimeFormat(value, t.timeFormat);
                        if (!ok) return false;
                    } else {
                        return false;
                    }
                    break;
                }
                case RenameTokenKind::Camera: {
                    if (!key.empty() && key != "fallback") return false;
                    t.text = std::string(value);
                    break;
                }
                case RenameTokenKind::Resolution: {
                    if (!key.empty() && key != "sep") return false;
                    if (value != "x" && value != "\xC3\x97" && value != "_") return false;  // x, ×, _
                    t.separator = std::string(value);
                    break;
                }
                default: return false;
            }
        }
    }
    token = std::move(t);
    return true;
}

std::string Pad2(int v) {
    std::string s = std::to_string(v);
    return s.size() < 2 ? "0" + s : s;
}

std::string FormatDate(const CivilTime& t, RenameDateFormat f) {
    std::string year = std::to_string(t.year);
    while (year.size() < 4) year.insert(year.begin(), '0');
    switch (f) {
        case RenameDateFormat::YearMonthDayCompact: return year + Pad2(t.month) + Pad2(t.day);
        case RenameDateFormat::ShortYearMonthDay: return year.substr(year.size() - 2) + Pad2(t.month) + Pad2(t.day);
        case RenameDateFormat::YearMonthDayUnderscore: return year + "_" + Pad2(t.month) + "_" + Pad2(t.day);
        case RenameDateFormat::YearMonthDayDash:
        default: return year + "-" + Pad2(t.month) + "-" + Pad2(t.day);
    }
}

std::string FormatTime(const CivilTime& t, RenameTimeFormat f) {
    if (f == RenameTimeFormat::HourMinuteSecondCompact) {
        return Pad2(t.hour) + Pad2(t.minute) + Pad2(t.second);
    }
    return Pad2(t.hour) + "-" + Pad2(t.minute) + "-" + Pad2(t.second);
}

std::string FormatSequence(const RenameToken& t, std::size_t index) {
    // Two's complement wrap instead of signed overflow on absurd start / step values.
    const auto value = static_cast<std::int64_t>(static_cast<std::uint64_t>(t.start) +
                                                 static_cast<std::uint64_t>(index) * static_cast<std::uint64_t>(t.step));
    const bool negative = value < 0;
    const std::uint64_t magnitude =
        negative ? std::uint64_t{0} - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value);
    std::string digits = std::to_string(magnitude);
    while (digits.size() < static_cast<std::size_t>(std::clamp(t.digits, 1, 6))) {
        digits.insert(digits.begin(), '0');
    }
    return negative ? "-" + digits : digits;
}

std::string_view StemOf(std::string_view name) noexcept {
    const std::size_t dot = name.find_last_of('.');
    return (dot == std::string_view::npos || dot == 0) ? name : name.substr(0, dot);
}

// ".JPG" including the dot, original case; empty when none.
std::string_view ExtensionWithDot(std::string_view name) noexcept {
    const std::size_t dot = name.find_last_of('.');
    return (dot == std::string_view::npos || dot == 0) ? std::string_view{} : name.substr(dot);
}

std::string_view DirectoryOf(std::string_view path) noexcept {
    return path.substr(0, path.size() - FileNamePart(path).size());  // keeps the trailing separator
}

std::string FolderName(std::string_view path) {
    std::string_view dir = DirectoryOf(path);
    while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.remove_suffix(1);
    std::string_view name = FileNamePart(dir);
    if (!name.empty() && name.back() == ':') {
        name.remove_suffix(1);  // "D:" drive root -> "D"
    }
    return std::string(name);
}

std::string Fold(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size());
    std::size_t pos = 0;
    while (pos < utf8.size()) {
        char32_t cp = DecodeUtf8(utf8, pos);
        if (cp == U'\\') cp = U'/';
        cp = SimpleCaseFold(cp);
        // Re-encode as UTF-8 so the folded string stays a std::string key.
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::size_t Utf16Length(std::string_view utf8) noexcept {
    std::size_t n = 0;
    std::size_t pos = 0;
    while (pos < utf8.size()) {
        n += DecodeUtf8(utf8, pos) >= 0x10000 ? 2 : 1;
    }
    return n;
}

bool IsReservedDeviceName(std::string_view part) {
    std::string upper;
    for (const char c : part) {
        upper.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
    }
    static constexpr std::string_view kNames[] = {"CON", "PRN", "AUX", "NUL"};
    for (const std::string_view n : kNames) {
        if (upper == n) return true;
    }
    if (!upper.starts_with("COM") && !upper.starts_with("LPT")) {
        return false;
    }
    const auto digit = std::string_view(upper).substr(3);
    return (digit.size() == 1 && digit[0] >= '1' && digit[0] <= '9') ||
           digit == "\xC2\xB9" || digit == "\xC2\xB2" || digit == "\xC2\xB3";
}

std::string HexTag(std::uint64_t v) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i) {
        s[static_cast<std::size_t>(i)] = kDigits[v & 0xF];
        v >>= 4;
    }
    return s;
}

}  // namespace

RenameToken RenameToken::Literal(std::string text) {
    RenameToken t;
    t.kind = RenameTokenKind::Literal;
    t.text = std::move(text);
    return t;
}

RenameToken RenameToken::Of(RenameTokenKind kind) {
    RenameToken t;
    t.kind = kind;
    return t;
}

std::string SerializeRenameTemplate(const std::vector<RenameToken>& tokens) {
    std::string out;
    for (const RenameToken& t : tokens) {
        switch (t.kind) {
            case RenameTokenKind::Literal: AppendLiteral(out, t.text); break;
            case RenameTokenKind::OriginalName: out += "{name}"; break;
            case RenameTokenKind::Folder: out += "{folder}"; break;
            case RenameTokenKind::Format: out += "{format}"; break;
            case RenameTokenKind::Sequence:
                out += "{seq:digits=" + std::to_string(std::clamp(t.digits, 1, 6)) + ",start=" +
                       std::to_string(t.start) + ",step=" + std::to_string(t.step) + "}";
                break;
            case RenameTokenKind::Date:
                out += "{date:";
                out += DateFormatText(t.dateFormat);
                out += ",";
                out += SourceText(t.source);
                out += "}";
                break;
            case RenameTokenKind::Time:
                out += "{time:";
                out += TimeFormatText(t.timeFormat);
                out += ",";
                out += SourceText(t.source);
                out += "}";
                break;
            case RenameTokenKind::Camera: {
                const std::string fallback = ParamSafe(t.text);
                out += fallback.empty() ? "{camera}" : "{camera:fallback=" + fallback + "}";
                break;
            }
            case RenameTokenKind::Resolution: {
                const bool known = t.separator == "x" || t.separator == "\xC3\x97" || t.separator == "_";
                out += "{res:sep=" + (known ? t.separator : std::string("x")) + "}";
                break;
            }
        }
    }
    return out;
}

RenameTemplateParse ParseRenameTemplate(std::string_view text) {
    RenameTemplateParse result;
    std::string literal;
    auto flush = [&] {
        if (!literal.empty()) {
            result.tokens.push_back(RenameToken::Literal(std::move(literal)));
            literal.clear();
        }
    };
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '{') {
            if (i + 1 < text.size() && text[i + 1] == '{') {
                literal.push_back('{');
                i += 2;
                continue;
            }
            const std::size_t close = text.find('}', i + 1);
            const std::size_t nestedOpen = text.find('{', i + 1);
            if (close == std::string_view::npos || (nestedOpen != std::string_view::npos && nestedOpen < close)) {
                result.errorOffset = i;
                return result;
            }
            RenameToken token;
            if (!ParseCapsule(text.substr(i + 1, close - i - 1), token)) {
                result.errorOffset = i;
                return result;
            }
            flush();
            result.tokens.push_back(std::move(token));
            i = close + 1;
        } else if (c == '}') {
            if (i + 1 < text.size() && text[i + 1] == '}') {
                literal.push_back('}');
                i += 2;
                continue;
            }
            result.errorOffset = i;
            return result;
        } else {
            literal.push_back(c);
            ++i;
        }
    }
    flush();
    result.ok = true;
    return result;
}

std::string SanitizeFileStem(std::string_view stem) {
    std::string out;
    out.reserve(stem.size());
    for (const char c : stem) {
        const auto u = static_cast<unsigned char>(c);
        const bool illegal = u < 0x20 || u == 0x7F || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' ||
                             c == '\\' || c == '|' || c == '?' || c == '*';
        out.push_back(illegal ? '_' : c);
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) {
        out.pop_back();
    }
    std::size_t lead = 0;
    while (lead < out.size() && out[lead] == ' ') {
        ++lead;
    }
    out.erase(0, lead);
    // "CON", "nul.backup", "COM1 " ... : the part before the first dot must not
    // be a device name (Windows ignores what follows).
    const std::size_t dot = out.find('.');
    std::string_view head = std::string_view(out).substr(0, dot);
    while (!head.empty() && head.back() == ' ') {
        head.remove_suffix(1);
    }
    if (!head.empty() && IsReservedDeviceName(head)) {
        out.insert(head.size(), "_");
    }
    return out;
}

bool CivilTime::Valid() const noexcept {
    return year >= 1 && year <= 9999 && month >= 1 && month <= 12 && day >= 1 && day <= 31 && hour >= 0 &&
           hour <= 23 && minute >= 0 && minute <= 59 && second >= 0 && second <= 60;
}

std::optional<CivilTime> ParseExifDateTime(std::string_view text) {
    text = Trim(text);
    // YYYY:MM:DD HH:MM:SS (19 chars); the time part may be missing.
    if (text.size() < 10) {
        return std::nullopt;
    }
    auto num = [&](std::size_t pos, std::size_t len, std::int32_t& out) {
        return pos + len <= text.size() && ParseInt(text.substr(pos, len), out);
    };
    auto sep = [&](std::size_t pos, std::string_view allowed) {
        return pos < text.size() && allowed.find(text[pos]) != std::string_view::npos;
    };
    CivilTime t;
    if (!num(0, 4, t.year) || !sep(4, ":-/") || !num(5, 2, t.month) || !sep(7, ":-/") || !num(8, 2, t.day)) {
        return std::nullopt;
    }
    if (text.size() >= 19) {
        if (!sep(10, " T") || !num(11, 2, t.hour) || !sep(13, ":") || !num(14, 2, t.minute) || !sep(16, ":") ||
            !num(17, 2, t.second)) {
            return std::nullopt;
        }
    }
    if (!t.Valid()) {
        return std::nullopt;  // also rejects the "0000:00:00 00:00:00" placeholder
    }
    return t;
}

CivilTime CivilFromSeconds(std::int64_t s) noexcept {
    // Howard Hinnant's civil_from_days.
    std::int64_t days = s / 86400;
    std::int64_t rem = s % 86400;
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t y = yoe + era * 400;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) {
        ++y;
    }
    CivilTime t;
    t.year = static_cast<std::int32_t>(y);
    t.month = static_cast<std::int32_t>(m);
    t.day = static_cast<std::int32_t>(d);
    t.hour = static_cast<std::int32_t>(rem / 3600);
    t.minute = static_cast<std::int32_t>(rem % 3600 / 60);
    t.second = static_cast<std::int32_t>(rem % 60);
    return t;
}

std::string RenderRenameStem(const std::vector<RenameToken>& tokens, const RenameItem& item, std::size_t index) {
    std::string stem;
    for (const RenameToken& t : tokens) {
        switch (t.kind) {
            case RenameTokenKind::Literal: stem += t.text; break;
            case RenameTokenKind::OriginalName: stem += StemOf(FileNamePart(item.path)); break;
            case RenameTokenKind::Sequence: stem += FormatSequence(t, index); break;
            case RenameTokenKind::Date:
            case RenameTokenKind::Time: {
                const std::optional<CivilTime>& when =
                    (t.source == RenameTimeSource::ExifOrModified && item.captureTime) ? item.captureTime
                                                                                       : item.modifiedTime;
                if (when && when->Valid()) {
                    stem += t.kind == RenameTokenKind::Date ? FormatDate(*when, t.dateFormat)
                                                            : FormatTime(*when, t.timeFormat);
                }
                break;
            }
            case RenameTokenKind::Camera: {
                const std::string_view camera = Trim(item.camera);
                stem += camera.empty() ? std::string_view(t.text) : camera;
                break;
            }
            case RenameTokenKind::Resolution:
                if (item.width > 0 && item.height > 0) {
                    stem += std::to_string(item.width) + t.separator + std::to_string(item.height);
                }
                break;
            case RenameTokenKind::Folder: stem += FolderName(item.path); break;
            case RenameTokenKind::Format: stem += FormatBadgeFromPath(item.path); break;
        }
    }
    return SanitizeFileStem(stem);
}

RenamePlan PlanBatchRename(const std::vector<RenameItem>& items, const std::vector<RenameToken>& tokens,
                           const std::vector<std::string>& existingPaths, std::uint64_t tmpTag) {
    RenamePlan plan;
    plan.records.resize(items.size());

    struct Target {
        std::string primary;    // full new path
        std::string companion;  // full new path of the companion (pair only)
    };
    std::vector<Target> targets(items.size());

    for (std::size_t i = 0; i < items.size(); ++i) {
        const RenameItem& item = items[i];
        RenameRecord& r = plan.records[i];
        const std::string_view oldName = FileNamePart(item.path);
        r.oldName = std::string(oldName);
        const std::string stem = RenderRenameStem(tokens, item, i);
        r.newName = stem + std::string(ExtensionWithDot(oldName));
        const bool pair = !item.companionPath.empty();
        if (pair) {
            const std::string_view companionOld = FileNamePart(item.companionPath);
            r.companionOldName = std::string(companionOld);
            r.companionNewName = stem + std::string(ExtensionWithDot(companionOld));
        }
        targets[i].primary = std::string(DirectoryOf(item.path)) + r.newName;
        if (pair) {
            targets[i].companion = std::string(DirectoryOf(item.companionPath)) + r.companionNewName;
        }
        if (stem.empty() || Utf16Length(r.newName) > kMaxNameUtf16 ||
            (pair && Utf16Length(r.companionNewName) > kMaxNameUtf16)) {
            r.status = RenameStatus::InvalidName;
        } else if (r.newName == r.oldName && (!pair || r.companionNewName == r.companionOldName)) {
            r.status = RenameStatus::Unchanged;
        } else {
            r.status = RenameStatus::Ok;
        }
    }

    // Duplicates inside the batch: every file that would end up (or stay, for
    // Unchanged / invalid items) at the same folded path.
    std::unordered_map<std::string, std::vector<std::size_t>> byTarget;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const bool moves = plan.records[i].status == RenameStatus::Ok;
        byTarget[Fold(moves ? targets[i].primary : items[i].path)].push_back(i);
        if (!items[i].companionPath.empty()) {
            byTarget[Fold(moves ? targets[i].companion : items[i].companionPath)].push_back(i);
        }
    }
    for (const auto& [key, owners] : byTarget) {
        if (owners.size() < 2) {
            continue;
        }
        for (const std::size_t i : owners) {
            if (plan.records[i].status == RenameStatus::Ok) {
                plan.records[i].status = RenameStatus::DuplicateInBatch;
            }
        }
    }

    // Names taken on disk by files that stay where they are. Sources of items
    // that move are vacated; an item that cannot move frees nothing, which may
    // in turn block another item: iterate to a fixed point.
    std::unordered_set<std::string> existing;
    existing.reserve(existingPaths.size());
    for (const std::string& p : existingPaths) {
        existing.insert(Fold(p));
    }
    for (bool changed = true; changed;) {
        changed = false;
        std::unordered_set<std::string> vacated;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (plan.records[i].status == RenameStatus::Ok) {
                vacated.insert(Fold(items[i].path));
                if (!items[i].companionPath.empty()) {
                    vacated.insert(Fold(items[i].companionPath));
                }
            }
        }
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (plan.records[i].status != RenameStatus::Ok) {
                continue;
            }
            auto taken = [&](const std::string& path) {
                const std::string folded = Fold(path);
                return existing.contains(folded) && !vacated.contains(folded);
            };
            if (taken(targets[i].primary) || (!targets[i].companion.empty() && taken(targets[i].companion))) {
                plan.records[i].status = RenameStatus::ExistsOnDisk;
                changed = true;
            }
        }
    }

    for (const RenameRecord& r : plan.records) {
        if (r.status == RenameStatus::Ok) {
            ++plan.okCount;
        } else if (r.status != RenameStatus::Unchanged) {
            ++plan.conflictCount;
        }
    }
    if (plan.conflictCount != 0 || plan.okCount == 0) {
        return plan;
    }

    std::size_t counter = 0;
    const std::string tag = HexTag(tmpTag);
    auto tmpFor = [&](std::string_view source) {
        std::string tmp;
        do {
            tmp = std::string(DirectoryOf(source)) + ".yaiv-rename-" + tag + "-" + std::to_string(counter++) + ".tmp";
        } while (existing.contains(Fold(tmp)));
        return tmp;
    };
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (plan.records[i].status != RenameStatus::Ok) {
            continue;
        }
        std::string tmp = tmpFor(items[i].path);
        plan.phase1.push_back({items[i].path, tmp});
        plan.phase2.push_back({std::move(tmp), targets[i].primary});
        if (!items[i].companionPath.empty()) {
            std::string tmpCompanion = tmpFor(items[i].companionPath);
            plan.phase1.push_back({items[i].companionPath, tmpCompanion});
            plan.phase2.push_back({std::move(tmpCompanion), targets[i].companion});
        }
    }
    return plan;
}

RenameExecution ExecuteRenamePlan(const RenamePlan& plan, const RenameMoveFn& move) {
    RenameExecution result;
    if (!plan.Executable() || !move || plan.phase1.size() != plan.phase2.size()) {
        return result;
    }

    // Reserve recovery storage before changing the filesystem.
    std::vector<RenameRecovery> paths;
    paths.reserve(plan.phase1.size());
    std::size_t longestPath = 0;
    for (std::size_t i = 0; i < plan.phase1.size(); ++i) {
        const auto& first = plan.phase1[i];
        const auto& second = plan.phase2[i];
        if (first.to != second.from) {
            return result;
        }
        paths.push_back({{}, first.from});
        paths.back().currentPath.reserve(std::max(first.to.size(), second.to.size()));
        longestPath = std::max({longestPath, first.from.size(), first.to.size(), second.to.size()});
    }
    result.failedFrom.reserve(longestPath);
    result.failedTo.reserve(longestPath);

    auto rollback = [&](std::size_t staged, std::size_t finalized) {
        while (finalized > 0) {
            const auto& step = plan.phase2[--finalized];
            if (!move(step.to, step.from)) {
                paths[finalized].currentPath = step.to;
            }
        }
        while (staged > 0) {
            const auto& step = plan.phase1[--staged];
            if (paths[staged].currentPath.empty() && !move(step.to, step.from)) {
                paths[staged].currentPath = step.to;
            }
        }
        std::erase_if(paths, [](const RenameRecovery& entry) { return entry.currentPath.empty(); });
        result.rolledBack = paths.empty();
        result.unrecovered = std::move(paths);
    };
    for (std::size_t i = 0; i < plan.phase1.size(); ++i) {
        if (!move(plan.phase1[i].from, plan.phase1[i].to)) {
            result.failedStep = i;
            result.failedFrom = plan.phase1[i].from;
            result.failedTo = plan.phase1[i].to;
            rollback(i, 0);
            return result;
        }
    }
    for (std::size_t i = 0; i < plan.phase2.size(); ++i) {
        if (!move(plan.phase2[i].from, plan.phase2[i].to)) {
            result.failedStep = plan.phase1.size() + i;
            result.failedFrom = plan.phase2[i].from;
            result.failedTo = plan.phase2[i].to;
            rollback(plan.phase1.size(), i);
            return result;
        }
    }
    result.ok = true;
    result.completed = plan.phase2.size();
    return result;
}

bool PortableMoveNoReplace(const std::string& from, const std::string& to) {
    std::error_code ec;
    const fs::path target = PathFromUtf8(to);
    if (fs::exists(fs::symlink_status(target, ec))) {
        return false;
    }
    fs::rename(PathFromUtf8(from), target, ec);
    return !ec;
}

}  // namespace yaiv::core
