// SPDX-License-Identifier: GPL-3.0-or-later
#include "svg/svg_decoder.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite_1.h>
#include <wrl.h>
#include <pugixml.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace yaiv::native::svg {
namespace {
using Microsoft::WRL::ComPtr;
using namespace std::string_view_literals;

// Limit the extra XML tree, shaping and generated path data independently.
// No scripting, external XML entities, downloads or document-supplied font files.
constexpr size_t kMaxXml = 16u << 20;
constexpr size_t kMaxPaths = 16u << 20;
constexpr size_t kMaxRuns = 4096;
constexpr size_t kMaxChars = 65536;

std::string_view Trim(std::string_view s) {
    constexpr auto spaces = " \t\r\n\"'"sv;
    const auto start = s.find_first_not_of(spaces);
    return start == s.npos ? ""sv : s.substr(start, s.find_last_not_of(spaces) - start + 1);
}

std::wstring Wide(std::string_view s) {
    if (s.empty()) return {};
    const auto count = static_cast<int>(s.size());
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), count, nullptr, 0);
    std::wstring result(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), count, result.data(), n);
    return result;
}

float Length(std::string_view raw, float em, float fallback = 0) {
    auto s = Trim(raw);
    if (s.starts_with('+')) s.remove_prefix(1);
    if (s.empty()) return fallback;
    float v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{}) return fallback;
    const auto suffix = s.substr(static_cast<size_t>(end - s.data()));
    if (suffix == "em") v *= em;
    else if (suffix == "%") v *= em / 100;
    else if (suffix == "pt") v *= 96.0f / 72;
    return std::isfinite(v) && std::abs(v) <= 1e6f ? v : fallback;
}

void Number(std::string& out, float v) {
    char buf[48];
    auto end = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, 3).ptr;
    while (end > buf && end[-1] == '0') --end;
    if (end > buf && end[-1] == '.') --end;
    out.append(buf, end);
}

// DirectWrite shapes each run (including system font fallback). Emit outlines
// in local SVG units. Direct2D still handles transforms, paint, zoom and crops.
class Outlines final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    Microsoft::WRL::ChainInterfaces<IDWriteTextRenderer, IDWritePixelSnapping>, IDWriteGeometrySink> {
public:
    std::string path;
    size_t remaining = kMaxPaths;
    bool failed = false;
    float ox{}, oy{};

    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* result) override {
        *result = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* result) override {
        *result = {1, 0, 0, 1, 0, 0};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* result) override {
        *result = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE,
            const DWRITE_GLYPH_RUN* run, const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
        ox = x;
        oy = y;
        return run->fontFace->GetGlyphRunOutline(run->fontEmSize, run->glyphIndices, run->glyphAdvances,
            run->glyphOffsets, run->glyphCount, run->isSideways, (run->bidiLevel & 1) != 0, this);
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }

    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) override {}
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) override {}
    void Point(char command, D2D1_POINT_2F p = {}) noexcept {
        if (failed || path.size() >= remaining) { failed = true; return; }
        try {
            path += command;
            if (command != 'Z') {
                Number(path, p.x + ox);
                path += ' ';
                Number(path, p.y + oy);
            }
        } catch (...) { failed = true; } // Never throw through a COM callback.
    }
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F p, D2D1_FIGURE_BEGIN) override { Point('M', p); }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* points, UINT32 count) override {
        for (UINT32 i = 0; i < count; ++i) Point('L', points[i]);
    }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* curves, UINT32 count) override {
        for (UINT32 i = 0; i < count; ++i) {
            Point('C', curves[i].point1);
            Point(' ', curves[i].point2);
            Point(' ', curves[i].point3);
        }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END end) override {
        if (end == D2D1_FIGURE_END_CLOSED) Point('Z');
    }
    HRESULT STDMETHODCALLTYPE Close() override { return failed ? E_FAIL : S_OK; }
};

struct Style {
    std::wstring family = L"Times New Roman";
    float size = 16, anchor = 0, spacing = 0;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
    DWRITE_FONT_STYLE slant = DWRITE_FONT_STYLE_NORMAL;
    std::string_view baseline;
    bool preserve = false;

    void Apply(pugi::xml_node node, IDWriteFontCollection* fonts) {
        auto attr = [&](const char* name) { return Trim(node.attribute(name).value()); };
        std::string_view families = node.attribute("font-family").value();
        while (!families.empty()) {
            auto comma = families.find(',');
            auto item = Trim(families.substr(0, comma));
            if (item == "sans-serif") item = "Arial";
            if (item == "serif") item = "Times New Roman";
            if (item == "monospace") item = "Consolas";
            if (!item.empty() && item.size() <= 256) {
                auto name = Wide(item);
                UINT32 index{};
                BOOL found{};
                if (SUCCEEDED(fonts->FindFamilyName(name.c_str(), &index, &found)) && found) {
                    family = std::move(name);
                    break;
                }
            }
            if (comma == families.npos) break;
            families.remove_prefix(comma + 1);
        }
        size = std::clamp(Length(attr("font-size"), size, size), 0.0f, 4096.0f);
        auto w = attr("font-weight");
        if (w == "bold" || w == "bolder") weight = DWRITE_FONT_WEIGHT_BOLD;
        else if (w == "normal") weight = DWRITE_FONT_WEIGHT_NORMAL;
        else if (!w.empty()) weight = static_cast<DWRITE_FONT_WEIGHT>(
            static_cast<int>(std::clamp(Length(w, size, static_cast<float>(weight)), 1.f, 999.f)));
        auto style = attr("font-style");
        if (style == "italic" || style == "oblique") slant = DWRITE_FONT_STYLE_ITALIC;
        else if (style == "normal") slant = DWRITE_FONT_STYLE_NORMAL;
        auto align = attr("text-anchor");
        if (!align.empty()) anchor = align == "middle" ? .5f : align == "end" ? 1.f : 0.f;
        auto ls = attr("letter-spacing");
        if (!ls.empty()) spacing = Length(ls, size);
        for (auto prop : {"dominant-baseline", "alignment-baseline"})
            if (!attr(prop).empty()) baseline = attr(prop);
        if (node.attribute("xml:space")) preserve = attr("xml:space") == "preserve";
    }
};

struct Document {
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteFontCollection> fonts;
    ComPtr<Outlines> sink;
    wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
    core::CancellationToken cancel;
    size_t runs{}, chars{};
    float width = 300, height = 150;

    bool Init(pugi::xml_node root) {
        GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH);
        width = Length(root.attribute("width").value(), width, width);
        height = Length(root.attribute("height").value(), height, height);
        std::string_view box = root.attribute("viewBox").value();
        for (int i = 0; i < 4 && !box.empty(); ++i) {
            auto pos = box.find_first_not_of(" \r\n\t,");
            if (pos == box.npos) break;
            box.remove_prefix(pos);
            float value{};
            auto [end, ec] = std::from_chars(box.data(), box.data() + box.size(), value);
            if (ec != std::errc{} || !std::isfinite(value)) break;
            if (i == 2 && value > 0) width = value;
            if (i == 3 && value > 0) height = value;
            box.remove_prefix(static_cast<size_t>(end - box.data()));
        }
        sink = Microsoft::WRL::Make<Outlines>();
        return sink && SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) &&
            SUCCEEDED(factory->GetSystemFontCollection(&fonts));
    }
};

// An absolute position starts a new text chunk. Anchor the entire chunk,
// not each coloured span, and keep its paths in the original paint order.
struct Text {
    Document& doc;
    struct Piece { pugi::xml_node path; float x, y; };
    std::vector<Piece> pieces;
    float x{}, y{}, origin{}, anchor{};
    bool started{}, space{};

    bool Finish() {
        const float shift = anchor * (x - origin);
        for (auto& piece : pieces) {
            std::string move = "translate(";
            Number(move, piece.x - shift);
            move += ' ';
            Number(move, piece.y);
            move += ')';
            if (!piece.path.append_attribute("transform").set_value(move.c_str())) return false;
        }
        pieces.clear();
        started = space = false;
        return true;
    }

    bool Run(pugi::xml_node node, const Style& style) {
        const std::string_view raw = node.value();
        if (++doc.runs > kMaxRuns || raw.size() > kMaxChars * 4 || doc.cancel.IsCancelled()) return false;
        std::string text;
        for (char ch : raw) {
            if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') {
                if (!style.preserve) { space = started; continue; }
                ch = ' ';
            }
            if (space) { text += ' '; space = false; }
            text += ch;
            started = true;
        }
        if (text.empty() || !style.size) return true;
        const auto s = Wide(text);
        doc.chars += s.size();
        if (doc.chars > kMaxChars) return false;
        ComPtr<IDWriteTextFormat> format;
        ComPtr<IDWriteTextLayout> layout;
        auto& factory = doc.factory;
        if (FAILED(factory->CreateTextFormat(style.family.c_str(), doc.fonts.Get(), style.weight, style.slant,
                DWRITE_FONT_STRETCH_NORMAL, style.size, doc.locale, &format)) ||
            FAILED(factory->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), format.Get(),
                1e7f, 1e6f, &layout)) ||
            FAILED(layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP))) return false;
        if (style.spacing != 0) {
            ComPtr<IDWriteTextLayout1> spaced;
            if (SUCCEEDED(layout.As(&spaced)))
                spaced->SetCharacterSpacing(0, style.spacing, 0, {0, static_cast<UINT32>(s.size())});
        }
        DWRITE_TEXT_METRICS metrics{};
        DWRITE_LINE_METRICS line{};
        UINT32 lines{};
        auto& sink = doc.sink;
        sink->path.clear();
        if (FAILED(layout->GetMetrics(&metrics)) ||
            FAILED(layout->GetLineMetrics(&line, 1, &lines)) ||
            FAILED(layout->Draw(nullptr, sink.Get(), 0, -line.baseline)) || sink->failed ||
            sink->path.size() > sink->remaining) return false;
        if (!sink->path.empty()) {
            sink->remaining -= sink->path.size();
            auto path = node.parent().insert_child_before("path", node);
            if (!path.append_attribute("d").set_value(sink->path.c_str())) return false;
            float baseline = y;
            if (style.baseline == "middle") baseline += style.size * .28f;
            else if (style.baseline == "central") baseline += line.baseline - line.height / 2;
            else if (style.baseline == "hanging" || style.baseline == "text-before-edge") baseline += style.size * .8f;
            else if (style.baseline == "text-after-edge") baseline += line.baseline - line.height;
            pieces.push_back({path, x, baseline});
        }
        x += metrics.widthIncludingTrailingWhitespace;
        return true;
    }

    bool Span(pugi::xml_node node, Style style, unsigned depth = 0) {
        if (depth > 64 || doc.cancel.IsCancelled() || ++doc.runs > kMaxRuns) return false;
        style.Apply(node, doc.fonts.Get());
        auto coord = [&](const char* name, float axis) {
            auto value = Trim(node.attribute(name).value());
            return Length(value, value.ends_with('%') ? axis : style.size);
        };
        if (!depth || node.attribute("x") || node.attribute("y")) {
            if (!Finish()) return false;
            if (node.attribute("x")) x = coord("x", doc.width);
            if (node.attribute("y")) y = coord("y", doc.height);
            anchor = style.anchor;
            origin = x;
        }
        x += coord("dx", doc.width);
        y += coord("dy", doc.height);
        if (!node.set_name("g")) return false;
        for (auto child = node.first_child(); child;) {
            auto next = child.next_sibling();
            if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
                if (!Run(child, style)) return false;
                node.remove_child(child);
            } else if (child.name() == "tspan"sv) {
                if (!Span(child, style, depth + 1)) return false;
            }
            child = next;
        }
        return true;
    }
};

struct Writer final : pugi::xml_writer {
    std::vector<std::uint8_t> data;
    void write(const void* ptr, size_t size) override {
        const auto* bytes = static_cast<const std::uint8_t*>(ptr);
        data.insert(data.end(), bytes, bytes + size);
    }
};

bool Visit(pugi::xml_node node, Document& doc, Style style, unsigned depth = 0) {
    if (depth > 96 || doc.cancel.IsCancelled()) return false;
    if (node.name() == "text"sv) {
        Text text{doc};
        return text.Span(node, style) && text.Finish();
    }
    if (!node.first_child()) return true;
    style.Apply(node, doc.fonts.Get());
    for (auto child : node.children()) {
        if (child.type() == pugi::node_element && !Visit(child, doc, style, depth + 1)) return false;
    }
    return true;
}
} // namespace

std::vector<std::uint8_t> OutlineSvgText(const std::vector<std::uint8_t>& xml, core::CancellationToken cancel) {
    if (xml.empty() || xml.size() > kMaxXml || cancel.IsCancelled()) return {};
    const std::string_view bytes(reinterpret_cast<const char*>(xml.data()), xml.size());
    if (bytes.find("<text") == bytes.npos && bytes.front() != '\xff' && bytes.front() != '\xfe') return {};
    pugi::xml_document tree;
    if (!tree.load_buffer(xml.data(), xml.size(), pugi::parse_default | pugi::parse_ws_pcdata)) return {};
    Document doc;
    doc.cancel = cancel;
    auto root = tree.document_element();
    if (!doc.Init(root) || !Visit(root, doc, {}) || !doc.chars || cancel.IsCancelled()) return {};
    Writer writer;
    tree.save(writer, "", pugi::format_raw | pugi::format_no_declaration, pugi::encoding_utf8);
    return std::move(writer.data);
}

} // namespace yaiv::native::svg
