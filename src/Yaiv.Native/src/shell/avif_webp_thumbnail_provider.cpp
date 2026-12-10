// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/stream_thumbnail_provider.h"

#include "codecs/avif_decoder.h"
#include "codecs/webp_decoder.h"

namespace yaiv::native::shell {
namespace {

constexpr std::uint64_t kMaxInputBytes = 64ull << 20;

template <core::DecodeResult (*Decode)(std::span<const std::uint8_t>, const core::DecodeRequest&)>
core::DecodeResult ReadThumbnail(core::IByteSource& input, const core::DecodeRequest& request, std::string_view) {
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(input.Size()));
    if (!input.Read(0, bytes.data(), bytes.size())) {
        return {};
    }
    return Decode(bytes, request);
}

// Keep these class IDs in sync with installer/yaiv.iss.
constexpr ThumbnailFormat kFormats[] = {
    {{0xc8ddce8a, 0x0667, 0x4802, {0x9a, 0x15, 0x7f, 0x6b, 0x43, 0x17, 0x9a, 0x01}},
     ReadThumbnail<codecs::DecodeAvifThumbnail>, kMaxInputBytes, true},
    {{0xc8ddce8a, 0x0667, 0x4802, {0x9a, 0x15, 0x7f, 0x6b, 0x43, 0x17, 0x9a, 0x02}},
     ReadThumbnail<codecs::DecodeWebpThumbnail>, kMaxInputBytes, true, true},
};

}  // namespace

std::span<const ThumbnailFormat> ThumbnailFormats() noexcept { return kFormats; }

}  // namespace yaiv::native::shell
