// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace yaiv::core {

// Expands CSS rules from <style> blocks and inline style="..." attributes into
// standard SVG presentation attributes (fill, stroke, opacity, ...).
//
// Windows Direct2D's ID2D1DeviceContext5::CreateSvgDocument ignores <style>
// stylesheets and class selectors, which makes Adobe Illustrator / Figma exports
// render as solid black outlines. Inlining matched CSS rules before handing the
// document to Direct2D restores full colour fidelity with zero external deps.
//
// Returns std::nullopt if the document has no <style> block and no inline
// style attribute (fast path: caller can use the original bytes untouched).
std::optional<std::string> InlineSvgCssStyles(std::string_view svgXml);

// Byte-buffer convenience overload for decoders.
std::optional<std::vector<std::uint8_t>> InlineSvgCssStylesBytes(const std::vector<std::uint8_t>& svgBytes);

}  // namespace yaiv::core
