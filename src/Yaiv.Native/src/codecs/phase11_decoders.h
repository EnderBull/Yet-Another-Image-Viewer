// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <iosfwd>
#include "yaiv/core/image_decoder.h"

namespace yaiv::core { class IByteSource; }

namespace yaiv::native::codecs {

core::DecodeResult DecodeRadianceStream(std::istream& file, const core::DecodeRequest& request);

class RadianceDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "Radiance"; }
    std::vector<std::string> Extensions() const override { return {"hdr"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view path, const core::DecodeRequest& request) override;
};

core::DecodeResult DecodeExrStream(std::istream& file, const core::DecodeRequest& request);

class ExrDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "OpenEXR"; }
    std::vector<std::string> Extensions() const override { return {"exr"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view path, const core::DecodeRequest& request) override;
};

core::DecodeResult DecodeJpeg2000Stream(std::istream& file, const core::DecodeRequest& request);

class Jpeg2000Decoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "OpenJPEG"; }
    std::vector<std::string> Extensions() const override { return {"jp2", "j2k", "j2c", "jpc"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view path, const core::DecodeRequest& request) override;
};

class XisfDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "XISF"; }
    std::vector<std::string> Extensions() const override { return {"xisf"}; }
    int Priority() const noexcept override { return 20; }
    core::DecodeResult Decode(std::string_view path, const core::DecodeRequest& request) override;
};

core::DecodeResult DecodeXisfThumbnail(core::IByteSource& source, const core::DecodeRequest& request);

}  // namespace yaiv::native::codecs
