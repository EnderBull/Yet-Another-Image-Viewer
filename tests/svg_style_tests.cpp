// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3A.1: SVG CSS <style> / inline style="..." inlining for Direct2D.
#include <string>

#include "test_harness.h"
#include "yaiv/core/svg_style_inliner.h"

using namespace yaiv::core;

TEST_CASE("svg style inliner: fast path skips documents without CSS") {
    const std::string plain = R"(<svg viewBox="0 0 100 100"><circle cx="50" cy="50" r="40" fill="#ff0000"/></svg>)";
    CHECK(!InlineSvgCssStyles(plain).has_value());
    CHECK(!InlineSvgCssStyles("").has_value());
}

TEST_CASE("svg style inliner: Adobe Illustrator <defs><style> and grouped selectors") {
    const std::string ai = R"(<?xml version="1.0" encoding="UTF-8"?>
<svg id="Layer_1" xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1146 903">
  <defs>
    <style>
      .st0 {
        fill: #6a4b3d;
        stroke: #6a4b3d;
      }
      .st0, .st1 {
        stroke-miterlimit: 10.4;
        stroke-width: 0px;
      }
      .st4 { fill: #f7e6d4; }
    </style>
  </defs>
  <g>
    <path class="st4" d="M0,0 L10,10"/>
    <path class="st0" d="M1,1 L2,2"/>
    <path class="st1" d="M3,3 L4,4"/>
  </g>
</svg>)";
    const auto out = InlineSvgCssStyles(ai);
    REQUIRE(out.has_value());
    CHECK(out->find(R"(<path class="st4" d="M0,0 L10,10" fill="#f7e6d4"/>)") != std::string::npos);
    CHECK(out->find(R"(<path class="st0" d="M1,1 L2,2" fill="#6a4b3d" stroke="#6a4b3d" stroke-miterlimit="10.4" stroke-width="0px"/>)") !=
          std::string::npos);
    CHECK(out->find(R"(<path class="st1" d="M3,3 L4,4" stroke-miterlimit="10.4" stroke-width="0px"/>)") !=
          std::string::npos);
}

TEST_CASE("svg style inliner: CDATA stylesheet, comments, specificity and inline override") {
    const std::string svg = R"(<svg viewBox="0 0 10 10">
  <style type="text/css"><![CDATA[
    /* comment */
    path { fill: #111; opacity: 0.5; }
    .accent { fill: #222; }
    path.accent { fill: #333; }
    #hero { fill: #444; }
  ]]></style>
  <path d="M0,0"/>
  <path class="accent" fill="#000" d="M1,1"/>
  <path id="hero" class="accent" style="fill: #555; stroke-opacity: 0.8;" d="M2,2"/>
  <metadata><![CDATA[<path class="accent"/>]]></metadata>
</svg>)";
    const auto out = InlineSvgCssStyles(svg);
    REQUIRE(out.has_value());
    CHECK(out->find(R"(<path d="M0,0" fill="#111" opacity="0.5"/>)") != std::string::npos);
    // Existing fill attribute is replaced in-place (no duplicate fill attribute).
    CHECK(out->find(R"(<path class="accent" fill="#333" d="M1,1" opacity="0.5"/>)") != std::string::npos);
    // Inline style beats #id which beats path.class.
    CHECK(out->find(R"(id="hero" class="accent" style="fill: #555; stroke-opacity: 0.8;" d="M2,2" fill="#555" opacity="0.5" stroke-opacity="0.8"/>)") !=
          std::string::npos);
    // Metadata CDATA block is preserved verbatim.
    CHECK(out->find(R"(<metadata><![CDATA[<path class="accent"/>]]></metadata>)") != std::string::npos);
}

TEST_CASE("svg style inliner: !important, multi-class and malformed input safety") {
    const std::string svg = R"(<svg><style>.a{fill:#aaa !important;}.b{fill:#bbb;}.a.b{stroke:#ccc;}</style><rect class="a b"/></svg>)";
    const auto out = InlineSvgCssStyles(svg);
    REQUIRE(out.has_value());
    CHECK(out->find(R"(fill="#aaa")") != std::string::npos);
    CHECK(out->find(R"(stroke="#ccc")") != std::string::npos);

    // Truncated / broken XML and CSS must never crash or loop.
    (void)InlineSvgCssStyles("<svg><style>.a{fill:#fff");
    (void)InlineSvgCssStyles("<svg><style>.a{fill:#fff}</style><path class=\"a\" d=\"unterminated");
    (void)InlineSvgCssStyles("<svg><!-- unterminated comment <style>.a{fill:red}</style>");
}

TEST_CASE("svg text: font shorthand, class and inline style cascade") {
    const auto out = InlineSvgCssStyles(R"(<svg><style>.label{font:italic bold 24px/1.2 Arial;text-anchor:middle}</style>
      <text class="label" style="font-size:28px">123</text></svg>)");
    REQUIRE(out);
    CHECK(out->find("font-family=\"Arial\"") != std::string::npos);
    CHECK(out->find("font-size=\"28px\"") != std::string::npos);
    CHECK(out->find("font-weight=\"bold\"") != std::string::npos);
    CHECK(out->find("font-style=\"italic\"") != std::string::npos);
    CHECK(out->find("text-anchor=\"middle\"") != std::string::npos);
}

YAIV_TEST_MAIN()
