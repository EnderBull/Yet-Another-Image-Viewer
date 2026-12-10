// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/psd_native_decoder.h"
#include "shell/stream_thumbnail_provider.h"
#include "yaiv/core/pixel_pack.h"

#include <cstring>
#include <utility>

namespace yaiv::native::shell {
namespace {

core::DecodeResult DecodePhotoshopThumbnail(core::IByteSource& input, const core::DecodeRequest& request, std::string_view kind) {
    std::uint8_t header[6]{};
    if (!input.Read(0, header, sizeof(header)) || std::memcmp(header, "8BPS", 4) != 0 ||
        header[4] != 0 || header[5] != (kind == "psb" ? 2 : 1)) return {};

    const core::ScopedDecodeThreadLimit threads(2);
    // Keep extra samples before the final area filter, especially at small
    // Explorer icon sizes where the composite path skips rows and columns.
    auto sampling = request;
    sampling.maxWidth *= 2;
    sampling.maxHeight *= 2;
    auto decoded = codecs::DecodePsdDocument(input, sampling);
    if (decoded.status != core::DecodeStatus::Ok) return decoded;

    auto& image = decoded.image;
    const bool preview = (image.flags & core::kImageFlagDocumentPreview) != 0;
    const auto [width, height] = core::FitWithin(preview ? image.frame.Width() : image.sourceWidth,
        preview ? image.frame.Height() : image.sourceHeight, request.maxWidth, request.maxHeight);
    if (image.frame.Width() != width || image.frame.Height() != height) {
        auto scaled = core::ResampleArea(image.frame, width, height);
        if (!scaled.Valid()) return {};
        image.frame = std::move(scaled);
    }
    return decoded;
}

constexpr ThumbnailFormat kFormats[] = {
    // Keep these class IDs in sync with installer/yaiv.iss.
    {{0xf0b8e0d3, 0x7202, 0x4d80, {0x9a, 0xff, 0x00, 0xa9, 0xc4, 0xc3, 0xeb, 0x01}},
     DecodePhotoshopThumbnail, 8ull << 30, true, true, "psd"},
    {{0xf0b8e0d3, 0x7202, 0x4d80, {0x9a, 0xff, 0x00, 0xa9, 0xc4, 0xc3, 0xeb, 0x02}},
     DecodePhotoshopThumbnail, 8ull << 30, true, true, "psb"},
};

}  // namespace

std::span<const ThumbnailFormat> ThumbnailFormats() noexcept { return kFormats; }

}  // namespace yaiv::native::shell
