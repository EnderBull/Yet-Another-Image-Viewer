// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/stream_thumbnail_provider.h"

#include "codecs/fits_decoder.h"
#include "codecs/jpeg_decoder.h"
#include "codecs/phase11_decoders.h"
#include "yaiv/core/raw_preview_extractor.h"

namespace yaiv::native::shell {
namespace {

constexpr std::uint64_t kMaxInputBytes = 2ull << 30;

core::DecodeResult DecodeFits(core::IByteSource& input, const core::DecodeRequest& request, std::string_view) {
    return codecs::DecodeFitsThumbnail(input, request);
}

core::DecodeResult DecodeXisf(core::IByteSource& input, const core::DecodeRequest& request, std::string_view) {
    return codecs::DecodeXisfThumbnail(input, request);
}

core::DecodeResult DecodeRaw(core::IByteSource& input, const core::DecodeRequest& request, std::string_view extension) {
    const auto preview = core::ExtractRawPreview(input, extension, request.maxWidth, request.maxHeight);
    if (preview.status == core::RawPreviewStatus::OutOfMemory) {
        return {core::DecodeStatus::OutOfMemory, {}, {}};
    }
    if (preview.status != core::RawPreviewStatus::Ok ||
        static_cast<std::uint64_t>(preview.width) * preview.height > 100000000ull) {
        return {core::DecodeStatus::Unsupported, {}, {}};
    }
    return codecs::DecodeJpegMemory(reinterpret_cast<const std::uint8_t*>(preview.jpeg.data()),
                                    preview.jpeg.size(), request, preview.orientation);
}

// Keep these class IDs in sync with installer/yaiv.iss.
constexpr ThumbnailFormat kFormats[] = {
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x11}}, DecodeFits, kMaxInputBytes},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x12}}, DecodeXisf, kMaxInputBytes},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x13}}, DecodeRaw, kMaxInputBytes, true, false, "arw"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x14}}, DecodeRaw, kMaxInputBytes, true, false, "nef"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x15}}, DecodeRaw, kMaxInputBytes, true, false, "pef"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x16}}, DecodeRaw, kMaxInputBytes, true, false, "rw2"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x17}}, DecodeRaw, kMaxInputBytes, true, false, "cr3"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x18}}, DecodeRaw, kMaxInputBytes, true, false, "3fr"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x19}}, DecodeRaw, kMaxInputBytes, true, false, "raf"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x1a}}, DecodeRaw, kMaxInputBytes, true, false, "rwl"},
};

}  // namespace

std::span<const ThumbnailFormat> ThumbnailFormats() noexcept { return kFormats; }

}  // namespace yaiv::native::shell
