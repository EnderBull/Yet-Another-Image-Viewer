// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/svg_style_inliner.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace yaiv::core {

namespace {

bool IsSpace(char ch) noexcept {
    return std::isspace(static_cast<unsigned char>(ch)) != 0;
}

char ToLowerAscii(char ch) noexcept {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
}

std::string ToLowerString(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(ToLowerAscii(ch));
    }
    return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) {
            return false;
        }
    }
    return true;
}

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && IsSpace(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && IsSpace(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

bool StartsWithIgnoreCase(std::string_view s, std::size_t pos, std::string_view prefix) noexcept {
    if (pos + prefix.size() > s.size()) {
        return false;
    }
    return EqualsIgnoreCase(s.substr(pos, prefix.size()), prefix);
}

bool IsIdentChar(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return std::isalnum(u) != 0 || ch == '-' || ch == '_' || ch == ':';
}

// Presentation attributes consumed by Direct2D and the DirectWrite text pass.
bool IsSupportedSvgPresentationProperty(std::string_view propLower) noexcept {
    static constexpr std::string_view kAllowed[] = {
        "fill",          "fill-opacity",   "fill-rule",         "stroke",          "stroke-width",
        "stroke-opacity","stroke-linecap", "stroke-linejoin",   "stroke-miterlimit","stroke-dasharray",
        "stroke-dashoffset", "opacity",    "display",           "visibility",      "stop-color",
        "stop-opacity",  "clip-path",      "clip-rule",      "color",             "overflow",
        "font-family",   "font-size",      "font-weight",       "font-style",      "text-anchor",
        "letter-spacing", "dominant-baseline", "alignment-baseline",
    };
    for (std::string_view allowed : kAllowed) {
        if (propLower == allowed) {
            return true;
        }
    }
    return false;
}

struct Declaration {
    std::string name;   // lower-case CSS property name
    std::string value;  // trimmed value (without !important)
    bool important = false;
};

struct Selector {
    std::string tag;                  // optional lower-case tag name (empty = any)
    std::string id;                   // optional id (case-sensitive)
    std::vector<std::string> classes; // optional class names (all must match)
    int specificity = 0;              // id*100 + classes*10 + tag*1
};

struct CssRule {
    Selector selector;
    std::vector<Declaration> declarations;
    std::size_t order = 0;
};

std::string StripCssComments(std::string_view css) {
    std::string out;
    out.reserve(css.size());
    std::size_t i = 0;
    while (i < css.size()) {
        if (i + 1 < css.size() && css[i] == '/' && css[i + 1] == '*') {
            const std::size_t end = css.find("*/", i + 2);
            if (end == std::string_view::npos) {
                break;
            }
            i = end + 2;
            out.push_back(' ');
        } else {
            out.push_back(css[i]);
            ++i;
        }
    }
    return out;
}

// Expand common SVG export styles such as font: italic bold 18px/1.2 Arial.
// Keep longhand cascade order intact. System font keywords are not supported.
void ExpandFont(std::string_view value, bool important, std::vector<Declaration>& out) {
    auto next = [&]() {
        const auto word = value.substr(0, value.find_first_of(" \t\r\n/"));
        value = Trim(value.substr(word.size()));
        return word;
    };
    std::string style = "normal", weight = "normal";
    while (!value.empty()) {
        const auto word = next();
        if (word == "normal") continue;
        if (word == "italic" || word == "oblique") style = word;
        else if (word == "bold" || word == "bolder" ||
                 (word.size() == 3 && word.find_first_not_of("0123456789") == word.npos)) weight = word;
        else {
            if (!(word.ends_with("px") || word.ends_with("pt") || word.ends_with("em") || word.ends_with('%'))) return;
            if (value.starts_with('/')) {
                value = Trim(value.substr(1));
                next();
            }
            if (value.empty()) return;
            out.push_back({"font-style", style, important});
            out.push_back({"font-weight", weight, important});
            out.push_back({"font-size", std::string(word), important});
            out.push_back({"font-family", std::string(value), important});
            return;
        }
    }
}

std::vector<Declaration> ParseDeclarations(std::string_view body) {
    std::vector<Declaration> result;
    std::size_t pos = 0;
    while (pos < body.size()) {
        // Find ';' outside quotes/parens.
        std::size_t semi = pos;
        char quote = 0;
        int parenDepth = 0;
        while (semi < body.size()) {
            const char ch = body[semi];
            if (quote != 0) {
                if (ch == '\\' && semi + 1 < body.size()) {
                    semi += 2;
                    continue;
                }
                if (ch == quote) {
                    quote = 0;
                }
            } else {
                if (ch == '"' || ch == '\'') {
                    quote = ch;
                } else if (ch == '(') {
                    ++parenDepth;
                } else if (ch == ')' && parenDepth > 0) {
                    --parenDepth;
                } else if (ch == ';' && parenDepth == 0) {
                    break;
                }
            }
            ++semi;
        }
        const std::string_view item = Trim(body.substr(pos, semi - pos));
        pos = (semi < body.size()) ? semi + 1 : body.size();
        if (item.empty()) {
            continue;
        }
        const std::size_t colon = item.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        const std::string prop = ToLowerString(Trim(item.substr(0, colon)));
        if (prop != "font" && !IsSupportedSvgPresentationProperty(prop)) {
            continue;
        }
        std::string_view val = Trim(item.substr(colon + 1));
        if (val.empty()) {
            continue;
        }
        bool important = false;
        const std::size_t bang = val.rfind('!');
        if (bang != std::string_view::npos) {
            const std::string_view suffix = Trim(val.substr(bang + 1));
            if (EqualsIgnoreCase(suffix, "important")) {
                important = true;
                val = Trim(val.substr(0, bang));
            }
        }
        if (val.empty()) {
            continue;
        }
        if (prop == "font") ExpandFont(val, important, result);
        else result.push_back(Declaration{prop, std::string(val), important});
    }
    return result;
}

bool ParseSimpleSelector(std::string_view raw, Selector& out) {
    std::string_view s = Trim(raw);
    if (s.empty()) {
        return false;
    }
    // Reject combinators / pseudo-classes / attribute selectors we cannot
    // evaluate locally; only accept simple selectors (tag, .cls, #id, combos).
    for (char ch : s) {
        if (IsSpace(ch) || ch == '>' || ch == '+' || ch == '~' || ch == '[' || ch == ':' || ch == '*') {
            return false;
        }
    }
    std::size_t i = 0;
    if (s[i] != '.' && s[i] != '#') {
        const std::size_t start = i;
        while (i < s.size() && s[i] != '.' && s[i] != '#') {
            if (!IsIdentChar(s[i])) {
                return false;
            }
            ++i;
        }
        out.tag = ToLowerString(s.substr(start, i - start));
        out.specificity += 1;
    }
    while (i < s.size()) {
        const char kind = s[i++];
        const std::size_t start = i;
        while (i < s.size() && s[i] != '.' && s[i] != '#') {
            if (!IsIdentChar(s[i])) {
                return false;
            }
            ++i;
        }
        if (i == start) {
            return false;
        }
        const std::string token(s.substr(start, i - start));
        if (kind == '.') {
            out.classes.push_back(token);
            out.specificity += 10;
        } else if (kind == '#') {
            if (!out.id.empty()) {
                return false;
            }
            out.id = token;
            out.specificity += 100;
        } else {
            return false;
        }
    }
    return !out.tag.empty() || !out.id.empty() || !out.classes.empty();
}

void ParseCssBlock(std::string_view rawCss, std::vector<CssRule>& rules) {
    const std::string css = StripCssComments(rawCss);
    std::size_t pos = 0;
    while (pos < css.size()) {
        while (pos < css.size() && IsSpace(css[pos])) {
            ++pos;
        }
        if (pos >= css.size()) {
            break;
        }
        // Skip @-rules (@charset, @import, @media, @keyframes, ...).
        if (css[pos] == '@') {
            std::size_t p = pos + 1;
            int depth = 0;
            while (p < css.size()) {
                if (css[p] == '{') {
                    ++depth;
                } else if (css[p] == '}') {
                    if (depth > 0) {
                        --depth;
                        if (depth == 0) {
                            ++p;
                            break;
                        }
                    }
                } else if (css[p] == ';' && depth == 0) {
                    ++p;
                    break;
                }
                ++p;
            }
            pos = p;
            continue;
        }
        const std::size_t openBrace = css.find('{', pos);
        if (openBrace == std::string::npos) {
            break;
        }
        // Find matching '}' respecting quotes.
        std::size_t closeBrace = openBrace + 1;
        char quote = 0;
        while (closeBrace < css.size()) {
            const char ch = css[closeBrace];
            if (quote != 0) {
                if (ch == '\\' && closeBrace + 1 < css.size()) {
                    closeBrace += 2;
                    continue;
                }
                if (ch == quote) {
                    quote = 0;
                }
            } else {
                if (ch == '"' || ch == '\'') {
                    quote = ch;
                } else if (ch == '}') {
                    break;
                }
            }
            ++closeBrace;
        }
        if (closeBrace >= css.size()) {
            break;
        }
        const std::string_view selectorList = std::string_view(css).substr(pos, openBrace - pos);
        const std::string_view declBody = std::string_view(css).substr(openBrace + 1, closeBrace - openBrace - 1);
        pos = closeBrace + 1;

        const std::vector<Declaration> decls = ParseDeclarations(declBody);
        if (decls.empty()) {
            continue;
        }
        std::size_t selStart = 0;
        while (selStart <= selectorList.size()) {
            std::size_t comma = selectorList.find(',', selStart);
            if (comma == std::string_view::npos) {
                comma = selectorList.size();
            }
            Selector sel;
            if (ParseSimpleSelector(selectorList.substr(selStart, comma - selStart), sel)) {
                CssRule rule;
                rule.selector = std::move(sel);
                rule.declarations = decls;
                rule.order = rules.size();
                rules.push_back(std::move(rule));
            }
            selStart = comma + 1;
        }
    }
}

std::string UnwrapCdata(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t cdata = text.find("<![CDATA[", pos);
        if (cdata == std::string_view::npos) {
            out.append(text.substr(pos));
            break;
        }
        out.append(text.substr(pos, cdata - pos));
        const std::size_t end = text.find("]]>", cdata + 9);
        if (end == std::string_view::npos) {
            out.append(text.substr(cdata + 9));
            break;
        }
        out.append(text.substr(cdata + 9, end - (cdata + 9)));
        pos = end + 3;
    }
    return out;
}

// Finds the end '>' of an XML tag starting at '<' (respecting quoted values).
// Returns std::string_view::npos if unterminated.
std::size_t FindTagEnd(std::string_view xml, std::size_t openAngle) noexcept {
    std::size_t i = openAngle + 1;
    char quote = 0;
    while (i < xml.size()) {
        const char ch = xml[i];
        if (quote != 0) {
            if (ch == quote) {
                quote = 0;
            }
        } else {
            if (ch == '"' || ch == '\'') {
                quote = ch;
            } else if (ch == '>') {
                return i;
            }
        }
        ++i;
    }
    return std::string_view::npos;
}

// Pass 1: extract all <style>...</style> blocks outside comments / CDATA.
void CollectStyleRules(std::string_view xml, std::vector<CssRule>& rules, bool& sawInlineStyle) {
    std::size_t pos = 0;
    while (pos < xml.size()) {
        const std::size_t lt = xml.find('<', pos);
        if (lt == std::string_view::npos) {
            break;
        }
        if (StartsWithIgnoreCase(xml, lt, "<!--")) {
            const std::size_t end = xml.find("-->", lt + 4);
            pos = (end == std::string_view::npos) ? xml.size() : end + 3;
            continue;
        }
        if (StartsWithIgnoreCase(xml, lt, "<![CDATA[")) {
            const std::size_t end = xml.find("]]>", lt + 9);
            pos = (end == std::string_view::npos) ? xml.size() : end + 3;
            continue;
        }
        if (lt + 1 < xml.size() && (xml[lt + 1] == '?' || xml[lt + 1] == '!' || xml[lt + 1] == '/')) {
            const std::size_t end = FindTagEnd(xml, lt);
            pos = (end == std::string_view::npos) ? xml.size() : end + 1;
            continue;
        }
        const std::size_t tagEnd = FindTagEnd(xml, lt);
        if (tagEnd == std::string_view::npos) {
            break;
        }
        // Extract tag name.
        std::size_t nameEnd = lt + 1;
        while (nameEnd < tagEnd && !IsSpace(xml[nameEnd]) && xml[nameEnd] != '/') {
            ++nameEnd;
        }
        const std::string_view tagName = xml.substr(lt + 1, nameEnd - (lt + 1));
        if (EqualsIgnoreCase(tagName, "style")) {
            const bool selfClosing = tagEnd > lt + 1 && xml[tagEnd - 1] == '/';
            if (selfClosing) {
                pos = tagEnd + 1;
                continue;
            }
            // Find matching </style>.
            std::size_t search = tagEnd + 1;
            std::size_t closeStart = std::string_view::npos;
            std::size_t closeEnd = xml.size();
            while (search < xml.size()) {
                const std::size_t nextLt = xml.find('<', search);
                if (nextLt == std::string_view::npos) {
                    break;
                }
                if (StartsWithIgnoreCase(xml, nextLt, "<![CDATA[")) {
                    const std::size_t cdEnd = xml.find("]]>", nextLt + 9);
                    search = (cdEnd == std::string_view::npos) ? xml.size() : cdEnd + 3;
                    continue;
                }
                if (StartsWithIgnoreCase(xml, nextLt, "</style")) {
                    const std::size_t after = nextLt + 7;
                    if (after < xml.size() && (IsSpace(xml[after]) || xml[after] == '>')) {
                        closeStart = nextLt;
                        const std::size_t gt = xml.find('>', after);
                        closeEnd = (gt == std::string_view::npos) ? xml.size() : gt + 1;
                        break;
                    }
                }
                search = nextLt + 1;
            }
            if (closeStart != std::string_view::npos) {
                const std::string_view content = xml.substr(tagEnd + 1, closeStart - (tagEnd + 1));
                ParseCssBlock(UnwrapCdata(content), rules);
                pos = closeEnd;
                continue;
            }
            pos = xml.size();
            continue;
        }
        if (!sawInlineStyle) {
            const std::string_view inside = xml.substr(nameEnd, tagEnd - nameEnd);
            // Quick case-insensitive scan for style= inside this opening tag.
            for (std::size_t i = 0; i + 6 <= inside.size(); ++i) {
                if (StartsWithIgnoreCase(inside, i, "style")) {
                    const bool leftOk = (i == 0 || IsSpace(inside[i - 1]));
                    std::size_t j = i + 5;
                    while (j < inside.size() && IsSpace(inside[j])) {
                        ++j;
                    }
                    if (leftOk && j < inside.size() && inside[j] == '=') {
                        sawInlineStyle = true;
                        break;
                    }
                }
            }
        }
        pos = tagEnd + 1;
    }
}

struct XmlAttr {
    std::string name;
    std::string value;
    char quote = '"';
    std::size_t valueStart = 0;  // relative to tag start (index of opening quote)
    std::size_t valueEnd = 0;    // relative to tag start (index after closing quote)
};

std::vector<XmlAttr> ParseTagAttributes(std::string_view tag, std::size_t afterName) {
    std::vector<XmlAttr> attrs;
    std::size_t i = afterName;
    const std::size_t limit = tag.size() > 0 && tag.back() == '>' ? tag.size() - 1 : tag.size();
    while (i < limit) {
        while (i < limit && (IsSpace(tag[i]) || tag[i] == '/')) {
            ++i;
        }
        if (i >= limit) {
            break;
        }
        const std::size_t nameStart = i;
        while (i < limit && !IsSpace(tag[i]) && tag[i] != '=' && tag[i] != '/') {
            ++i;
        }
        const std::string_view name = tag.substr(nameStart, i - nameStart);
        while (i < limit && IsSpace(tag[i])) {
            ++i;
        }
        if (i >= limit || tag[i] != '=') {
            continue;
        }
        ++i;  // skip '='
        while (i < limit && IsSpace(tag[i])) {
            ++i;
        }
        if (i >= limit) {
            break;
        }
        XmlAttr attr;
        attr.name = std::string(name);
        if (tag[i] == '"' || tag[i] == '\'') {
            attr.quote = tag[i];
            attr.valueStart = i;
            const std::size_t close = tag.find(attr.quote, i + 1);
            if (close == std::string_view::npos || close >= limit) {
                break;
            }
            attr.value = std::string(tag.substr(i + 1, close - (i + 1)));
            attr.valueEnd = close + 1;
            i = close + 1;
        } else {
            attr.valueStart = i;
            const std::size_t valStart = i;
            while (i < limit && !IsSpace(tag[i]) && tag[i] != '/') {
                ++i;
            }
            attr.value = std::string(tag.substr(valStart, i - valStart));
            attr.valueEnd = i;
        }
        attrs.push_back(std::move(attr));
    }
    return attrs;
}

std::vector<std::string> SplitWhitespace(std::string_view s) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && IsSpace(s[i])) {
            ++i;
        }
        const std::size_t start = i;
        while (i < s.size() && !IsSpace(s[i])) {
            ++i;
        }
        if (i > start) {
            tokens.emplace_back(s.substr(start, i - start));
        }
    }
    return tokens;
}

bool MatchesSelector(const Selector& sel, std::string_view tagLower, std::string_view id,
                     const std::vector<std::string>& classes) noexcept {
    if (!sel.tag.empty() && sel.tag != tagLower) {
        return false;
    }
    if (!sel.id.empty() && sel.id != id) {
        return false;
    }
    for (const std::string& req : sel.classes) {
        bool found = false;
        for (const std::string& present : classes) {
            if (present == req) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

std::string EscapeXmlAttr(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (char ch : value) {
        switch (ch) {
            case '&': out.append("&amp;"); break;
            case '"': out.append("&quot;"); break;
            case '<': out.append("&lt;"); break;
            case '>': out.append("&gt;"); break;
            default: out.push_back(ch); break;
        }
    }
    return out;
}

struct WinningProp {
    std::string value;
    int priority = -1;  // (important ? 1000000 : 0) + specificity*10000 + order, inline = 500000 / 1500000
    std::size_t order = 0;
};

}  // namespace

std::optional<std::string> InlineSvgCssStyles(std::string_view svgXml) {
    if (svgXml.empty()) {
        return std::nullopt;
    }

    std::vector<CssRule> rules;
    bool sawInlineStyle = false;
    CollectStyleRules(svgXml, rules, sawInlineStyle);
    if (rules.empty() && !sawInlineStyle) {
        return std::nullopt;
    }

    std::string out;
    out.reserve(svgXml.size() + svgXml.size() / 8);

    std::size_t pos = 0;
    bool changed = false;

    while (pos < svgXml.size()) {
        const std::size_t lt = svgXml.find('<', pos);
        if (lt == std::string_view::npos) {
            out.append(svgXml.substr(pos));
            break;
        }
        out.append(svgXml.substr(pos, lt - pos));

        if (StartsWithIgnoreCase(svgXml, lt, "<!--")) {
            const std::size_t end = svgXml.find("-->", lt + 4);
            const std::size_t next = (end == std::string_view::npos) ? svgXml.size() : end + 3;
            out.append(svgXml.substr(lt, next - lt));
            pos = next;
            continue;
        }
        if (StartsWithIgnoreCase(svgXml, lt, "<![CDATA[")) {
            const std::size_t end = svgXml.find("]]>", lt + 9);
            const std::size_t next = (end == std::string_view::npos) ? svgXml.size() : end + 3;
            out.append(svgXml.substr(lt, next - lt));
            pos = next;
            continue;
        }
        if (lt + 1 < svgXml.size() && (svgXml[lt + 1] == '?' || svgXml[lt + 1] == '!' || svgXml[lt + 1] == '/')) {
            const std::size_t end = FindTagEnd(svgXml, lt);
            const std::size_t next = (end == std::string_view::npos) ? svgXml.size() : end + 1;
            out.append(svgXml.substr(lt, next - lt));
            pos = next;
            continue;
        }

        const std::size_t tagEnd = FindTagEnd(svgXml, lt);
        if (tagEnd == std::string_view::npos) {
            out.append(svgXml.substr(lt));
            break;
        }

        const std::string_view tag = svgXml.substr(lt, tagEnd - lt + 1);
        std::size_t nameEnd = 1;
        while (nameEnd < tag.size() - 1 && !IsSpace(tag[nameEnd]) && tag[nameEnd] != '/') {
            ++nameEnd;
        }
        const std::string tagLower = ToLowerString(tag.substr(1, nameEnd - 1));

        // Copy <style>...</style> blocks verbatim (do not rewrite inside them).
        if (tagLower == "style") {
            const bool selfClosing = tag.size() >= 2 && tag[tag.size() - 2] == '/';
            if (selfClosing) {
                out.append(tag);
                pos = tagEnd + 1;
                continue;
            }
            std::size_t search = tagEnd + 1;
            std::size_t closeEnd = svgXml.size();
            while (search < svgXml.size()) {
                const std::size_t nextLt = svgXml.find('<', search);
                if (nextLt == std::string_view::npos) {
                    break;
                }
                if (StartsWithIgnoreCase(svgXml, nextLt, "<![CDATA[")) {
                    const std::size_t cdEnd = svgXml.find("]]>", nextLt + 9);
                    search = (cdEnd == std::string_view::npos) ? svgXml.size() : cdEnd + 3;
                    continue;
                }
                if (StartsWithIgnoreCase(svgXml, nextLt, "</style")) {
                    const std::size_t after = nextLt + 7;
                    if (after < svgXml.size() && (IsSpace(svgXml[after]) || svgXml[after] == '>')) {
                        const std::size_t gt = svgXml.find('>', after);
                        closeEnd = (gt == std::string_view::npos) ? svgXml.size() : gt + 1;
                        break;
                    }
                }
                search = nextLt + 1;
            }
            out.append(svgXml.substr(lt, closeEnd - lt));
            pos = closeEnd;
            continue;
        }

        // Skip non-rendered metadata / container-only tags.
        if (tagLower == "defs" || tagLower == "metadata" || tagLower == "title" || tagLower == "desc") {
            out.append(tag);
            pos = tagEnd + 1;
            continue;
        }

        const std::vector<XmlAttr> attrs = ParseTagAttributes(tag, nameEnd);
        std::string_view idAttr;
        std::string_view classAttr;
        std::string_view styleAttr;
        for (const XmlAttr& a : attrs) {
            if (a.name == "id") {
                idAttr = a.value;
            } else if (a.name == "class") {
                classAttr = a.value;
            } else if (EqualsIgnoreCase(a.name, "style")) {
                styleAttr = a.value;
            }
        }

        const std::vector<std::string> classes = SplitWhitespace(classAttr);

        std::unordered_map<std::string, WinningProp> resolved;
        std::vector<std::string> propOrder;
        const auto applyDecl = [&](const Declaration& d, int basePriority, std::size_t order) {
            const int prio = (d.important ? 1000000 : 0) + basePriority;
            auto it = resolved.find(d.name);
            if (it == resolved.end()) {
                propOrder.push_back(d.name);
                resolved.emplace(d.name, WinningProp{d.value, prio, order});
            } else if (prio > it->second.priority || (prio == it->second.priority && order >= it->second.order)) {
                it->second.value = d.value;
                it->second.priority = prio;
                it->second.order = order;
            }
        };

        for (const CssRule& rule : rules) {
            if (MatchesSelector(rule.selector, tagLower, idAttr, classes)) {
                for (const Declaration& d : rule.declarations) {
                    applyDecl(d, rule.selector.specificity, rule.order);
                }
            }
        }
        if (!styleAttr.empty()) {
            const std::vector<Declaration> inlineDecls = ParseDeclarations(styleAttr);
            for (std::size_t idx = 0; idx < inlineDecls.size(); ++idx) {
                applyDecl(inlineDecls[idx], 500000, rules.size() + idx);
            }
        }

        if (resolved.empty()) {
            out.append(tag);
            pos = tagEnd + 1;
            continue;
        }

        changed = true;

        // Rewrite existing attributes whose names are overridden by CSS, and
        // append newly-supplied presentation attributes before '>' or '/>'.
        std::unordered_map<std::string, bool> updatedExisting;
        std::size_t cursor = 0;
        const bool selfClosing = tag.size() >= 2 && tag[tag.size() - 2] == '/';
        const std::size_t closePos = selfClosing ? tag.size() - 2 : tag.size() - 1;

        for (const XmlAttr& a : attrs) {
            const std::string attrLower = ToLowerString(a.name);
            auto it = resolved.find(attrLower);
            if (it != resolved.end()) {
                out.append(tag.substr(cursor, a.valueStart - cursor));
                out.push_back('"');
                out.append(EscapeXmlAttr(it->second.value));
                out.push_back('"');
                cursor = a.valueEnd;
                updatedExisting[attrLower] = true;
            }
        }
        out.append(tag.substr(cursor, closePos - cursor));

        for (const std::string& propName : propOrder) {
            if (updatedExisting.find(propName) != updatedExisting.end()) {
                continue;
            }
            const auto& win = resolved[propName];
            out.push_back(' ');
            out.append(propName);
            out.append("=\"");
            out.append(EscapeXmlAttr(win.value));
            out.push_back('"');
        }
        out.append(tag.substr(closePos));
        pos = tagEnd + 1;
    }

    if (!changed) {
        return std::nullopt;
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> InlineSvgCssStylesBytes(const std::vector<std::uint8_t>& svgBytes) {
    if (svgBytes.empty()) {
        return std::nullopt;
    }
    std::string_view text(reinterpret_cast<const char*>(svgBytes.data()), svgBytes.size());
    std::size_t bomLen = 0;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        bomLen = 3;
        text.remove_prefix(3);
    }
    std::optional<std::string> rewritten = InlineSvgCssStyles(text);
    if (!rewritten) {
        return std::nullopt;
    }
    // Sized once and filled in place (same bytes as before; avoids a GCC 14
    // -Wfree-nonheap-object false positive on reserve + push_back + insert).
    static constexpr std::uint8_t kBom[3] = {0xEF, 0xBB, 0xBF};
    std::vector<std::uint8_t> out(bomLen + rewritten->size());
    std::copy(kBom, kBom + bomLen, out.begin());
    std::copy(rewritten->begin(), rewritten->end(), out.begin() + static_cast<std::ptrdiff_t>(bomLen));
    return out;
}

}  // namespace yaiv::core
