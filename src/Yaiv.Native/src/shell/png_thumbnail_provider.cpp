// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/stream_thumbnail_provider.h"
#include "shell/thumbnail_area.h"

#include <intrin.h>
#include <png.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace yaiv::native::shell {
namespace {

struct PngLayout {
    ThumbnailSize size;
    bool gray;
};

std::uint32_t ReadBigEndian(const std::uint8_t* bytes) noexcept {
    return (static_cast<std::uint32_t>(bytes[0]) << 24) | (static_cast<std::uint32_t>(bytes[1]) << 16) |
           (static_cast<std::uint32_t>(bytes[2]) << 8) | bytes[3];
}

PngLayout ReadLayout(core::IByteSource& input, const core::DecodeRequest& request) {
    std::uint8_t header[33]{};
    if (!input.Read(0, header, sizeof(header)) || png_sig_cmp(header, 0, 8) ||
        ReadBigEndian(header + 8) != 13 || std::memcmp(header + 12, "IHDR", 4) != 0) return {};
    const ThumbnailSize size{ReadBigEndian(header + 16), ReadBigEndian(header + 20)};
    const bool gray = header[25] == PNG_COLOR_TYPE_GRAY && header[24] == 16;
    const bool largeRgb = header[25] == PNG_COLOR_TYPE_RGB && header[24] == 8 && size.Pixels() >= 20000000;
    if (!size.Valid() || size.Edge() < 2048 || size.Edge() <= request.maxWidth * 2 ||
        header[28] != PNG_INTERLACE_NONE || (!gray && !largeRgb)) return {};

    // Look through chunk headers as EXIF can also appear after the image.
    for (std::uint64_t offset = sizeof(header); offset + 12 <= input.Size();) {
        std::uint8_t chunk[8]{};
        if (!input.Read(offset, chunk, sizeof(chunk))) return {};
        const auto length = ReadBigEndian(chunk);
        if (length > input.Size() - offset - 12) return {};
        const std::string_view type(reinterpret_cast<const char*>(chunk + 4), 4);
        if (type == "tRNS" || type == "acTL" || type == "cICP" || type == "iCCP" || type == "eXIf" ||
            type == "cHRM" || type == "mDCv" || type == "cLLi") return {};
        if (type == "IEND") return length == 0 ? PngLayout{size, gray} : PngLayout{};
        offset += length + 12ull;
    }
    return {};
}

struct PngRead {
    core::IByteSource& input;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    std::uint64_t position = 0;
    std::vector<std::uint16_t> row;

    explicit PngRead(core::IByteSource& source) : input(source) {}
    ~PngRead() { if (png) png_destroy_read_struct(&png, &info, nullptr); }
};

void ReadPngBytes(png_structp png, png_bytep data, png_size_t length) {
    auto& reader = *static_cast<PngRead*>(png_get_io_ptr(png));
    if (!reader.input.Read(reader.position, data, length)) png_error(png, "Cannot read PNG");
    reader.position += length;
}

// libpng can jump back on a read error. Keep buffers and ownership with the
// caller, so no C++ objects with nontrivial destructors are skipped here.
#pragma warning(push)
#pragma warning(disable : 4611)
bool ReadPngRows(PngRead& reader, const PngLayout& layout, ThumbnailArea& area) {
    const auto png = reader.png;
    const auto info = reader.info;
    if (setjmp(png_jmpbuf(png))) return false;
    png_set_user_limits(png, 40000, 40000);
    png_set_chunk_malloc_max(png, 4u << 20);
    png_set_read_fn(png, &reader, ReadPngBytes);
    png_read_info(png, info);
    if (png_get_image_width(png, info) != layout.size.width || png_get_image_height(png, info) != layout.size.height ||
        png_get_color_type(png, info) != (layout.gray ? PNG_COLOR_TYPE_GRAY : PNG_COLOR_TYPE_RGB) ||
        png_get_bit_depth(png, info) != (layout.gray ? 16 : 8) || png_get_valid(png, info, PNG_INFO_tRNS) ||
        png_get_interlace_type(png, info) != PNG_INTERLACE_NONE) return false;
    png_fixed_point gamma = 0;
    if (png_get_gAMA_fixed(png, info, &gamma) && (gamma < 45000 || gamma > 46000)) return false;
    if (layout.gray) png_set_swap(png);
    png_read_update_info(png, info);
    const auto rowBytes = png_get_rowbytes(png, info);
    if (rowBytes != static_cast<std::size_t>(layout.size.width) * (layout.gray ? 2u : 3u)) return false;
    reader.row.resize((rowBytes + 1) / 2);
    auto* row8 = reinterpret_cast<std::uint8_t*>(reader.row.data());
    for (std::uint32_t y = 0; y < layout.size.height; ++y) {
        png_read_row(png, row8, nullptr);
        if (layout.gray) area.AddRow<std::uint16_t, 1>(reader.row.data(), y, 0, layout.size.width);
        else area.AddRow<std::uint8_t, 3>(row8, y, 0, layout.size.width);
    }
    png_read_end(png, nullptr);
    return true;
}

#pragma warning(pop)

core::DecodeResult DecodePngThumbnail(core::IByteSource& input, const core::DecodeRequest& request, std::string_view) {
    static const bool supportsSse41 = [] {
        int registers[4]{};
        __cpuid(registers, 1);
        constexpr int features = (1 << 9) | (1 << 19);  // SSSE3 and SSE4.1
        return (registers[2] & features) == features;
    }();
    if (!supportsSse41) return {};
    const auto layout = ReadLayout(input, request);
    if (!layout.size.Valid()) return {};
    PngRead reader(input);
    if (!reader.png || !reader.info) return {};
    ThumbnailArea area(layout.size, layout.size.Fit(request));
    if (!ReadPngRows(reader, layout, area)) return {};
    return MakeThumbnail(area.FinishBgra8(layout.gray));
}

constexpr ThumbnailFormat kFormats[] = {
    // Keep this class ID in sync with installer/yaiv.iss.
    {{0x117f847c, 0x3d88, 0x4610, {0xb3, 0xe8, 0xed, 0xa8, 0x31, 0x92, 0xbd, 0x01}},
     DecodePngThumbnail, 256ull << 20, true, true},
};

}  // namespace

std::span<const ThumbnailFormat> ThumbnailFormats() noexcept { return kFormats; }

}  // namespace yaiv::native::shell
