// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "yaiv/core/image_decoder.h"

namespace yaiv::native::codecs {

class ExtendedDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "Netpbm/QOI/PCX/CUR"; }
    std::vector<std::string> Extensions() const override { return {"pbm","pgm","ppm","pnm","qoi","pcx","cur"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view path, const core::DecodeRequest& request) override;
};

class TextureDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "DirectXTex"; }
    std::vector<std::string> Extensions() const override { return {"dds","tga","targa"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view path, const core::DecodeRequest& request) override;
};

}  // namespace yaiv::native::codecs
