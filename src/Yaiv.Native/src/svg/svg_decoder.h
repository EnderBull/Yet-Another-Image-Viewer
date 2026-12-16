// SPDX-License-Identifier: GPL-3.0-or-later
// SVG rasteriser on Direct2D 1.3 (ID2D1DeviceContext5::CreateSvgDocument,
// Windows 10 1703+). Windows only.
//
// Source size = the SVG's intrinsic size (width / height attributes, else the
// viewBox, else 300 x 150). DecodeRequest::vectorScale and region* let the
// viewer re-rasterise the visible area at the current zoom, so edges stay
// sharp at any magnification. Output: BGRA8 premultiplied, YAIV_IMAGE_VECTOR.
// Note: Direct2D's SVG implementation has no <text>, filters or CSS
// stylesheets; such elements are skipped by the platform renderer.
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::svg {

core::DecodeResult RenderSvg(const std::vector<std::uint8_t>& data, const core::DecodeRequest& request);

class SvgDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "Direct2D SVG"; }
    std::vector<std::string> Extensions() const override;
    int Priority() const noexcept override { return 10; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override;
};

}  // namespace yaiv::native::svg
