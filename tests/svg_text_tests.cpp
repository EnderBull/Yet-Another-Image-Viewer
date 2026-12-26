// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <fstream>
#include <memory>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv_native.h"

namespace {
// Check the actual pixels. A successful decode with missing text is the regression.
void CheckText(yaiv_image* image) {
    std::unique_ptr<yaiv_image, decltype(&yaiv_image_release)> hold(image, yaiv_image_release);
    REQUIRE(image);
    yaiv_image_info info{};
    REQUIRE(yaiv_image_get_info(image, &info) == YAIV_OK);
    REQUIRE(info.pixel_format == YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    auto* pixels = yaiv_image_get_pixels(image);
    REQUIRE(pixels);
    int red = 0, blue = 0;
    int left = static_cast<int>(info.width), right = 0;
    for (unsigned y = 0; y < info.height; ++y) {
        for (unsigned x = 0; x < info.width; ++x) {
            auto* p = pixels + y * info.stride + x * 4;
            if (p[3] < 64) continue;
            if (p[2] > p[0]) ++red;
            if (p[0] > p[2]) ++blue;
            left = std::min(left, static_cast<int>(x));
            right = std::max(right, static_cast<int>(x));
        }
    }
    CHECK(red > 8);
    CHECK(blue > 8);
    CHECK(std::abs((left + right) * .5 - info.width * .5) < info.width * .06);
}
} // namespace

TEST_CASE("SVG: inherited styles, fallback font, centered spans, zoom and gallery") {
    yaiv::test::ScopedTempDir temp("svg-text");
    const auto path = temp.Path() / "text.svg";
    std::ofstream(path) << R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="240" height="80">
      <style>.label {font-family:"Missing Font",Arial; font-size:36px; text-anchor:middle; fill:#f00}</style>
      <g class="label" transform="translate(10 0)">
        <text x="110" y="55">88<tspan style="fill:#00f">88</tspan></text>
      </g></svg>)svg";
    const auto file = yaiv::core::PathToUtf8(path);
    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_file(file.c_str(), nullptr, &image) == YAIV_OK);
    CheckText(image);
    yaiv_decode_options opts{};
    opts.struct_size = sizeof(opts);
    opts.pixel_format = YAIV_PIXEL_BGRA8_PREMULTIPLIED;
    opts.vector_scale = 3;
    opts.region_x = 60;
    opts.region_y = 10;
    opts.region_width = 120;
    opts.region_height = 60;
    REQUIRE(yaiv_decode_file(file.c_str(), &opts, &image) == YAIV_OK);
    CheckText(image);
    REQUIRE(yaiv_decode_thumbnail(file.c_str(), 120, 0, nullptr, &image) == YAIV_OK);
    CheckText(image);
}

#ifdef YAIV_HAVE_SVG_EFFECTS
TEST_CASE("SVG: a transparent repeated pattern must not obscure the document") {
    yaiv::test::ScopedTempDir temp("svg-effects");
    const auto path = temp.Path() / "effects.svg";
    std::ofstream(path) << R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <pattern id="paper" width="10" height="10" patternUnits="userSpaceOnUse">
          <circle cx="5" cy="5" r="2" fill="red"/>
        </pattern>
        <mask id="m"><rect width="100" height="100" fill="white"/>
          <circle cx="50" cy="50" r="15" fill="black"/></mask>
        <filter id="b"><feGaussianBlur stdDeviation="3"/></filter>
      </defs>
      <rect width="100" height="100" fill="blue" mask="url(#m)"/>
      <rect x="130" y="20" width="40" height="60" fill="blue" filter="url(#b)"/>
      <rect width="200" height="100" fill="url(#paper)"/>
    </svg>)svg";
    const auto file = yaiv::core::PathToUtf8(path);
    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_file(file.c_str(), nullptr, &image) == YAIV_OK);
    std::unique_ptr<yaiv_image, decltype(&yaiv_image_release)> hold(image, yaiv_image_release);
    yaiv_image_info info{};
    REQUIRE(yaiv_image_get_info(image, &info) == YAIV_OK);
    REQUIRE(info.width == 200 && info.height == 100);
    auto* pixels = yaiv_image_get_pixels(image);
    REQUIRE(pixels);
    const auto pixel = [&](unsigned x, unsigned y) { return pixels + y * info.stride + x * 4; };
    CHECK(pixel(20, 20)[0] == 255);
    CHECK(pixel(25, 25)[2] == 255);
    CHECK(pixel(50, 50)[3] == 0);
    CHECK(pixel(55, 55)[2] == 255);
    CHECK(pixel(130, 50)[3] > 0 && pixel(130, 50)[3] < 255);
}
#endif

YAIV_TEST_MAIN()
