// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "yaiv/core/image_decoder.h"

namespace yaiv::native::document {
core::DecodeResult Render(const std::vector<std::uint8_t>& bytes, std::string_view extension,
                          const core::DecodeRequest& request);
class Decoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "Vector documents"; }
    std::vector<std::string> Extensions() const override { return {"ai","pdf","eps","emf","wmf"}; }
    int Priority() const noexcept override { return 10; }
    core::DecodeResult Decode(std::string_view path, const core::DecodeRequest& request) override;
};
}
