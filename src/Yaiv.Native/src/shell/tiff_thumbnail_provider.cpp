// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/stream_thumbnail_provider.h"
#include "shell/thumbnail_area.h"

#include <lcms2.h>
#include <tiffio.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace yaiv::native::shell {
namespace {

// libtiff reads private variable-length tags at open time. Present a virtual
// first directory without Photoshop's layer payload, keeping all pixel offsets.
class TiffCompositeStream final : public core::IByteSource {
public:
    explicit TiffCompositeStream(core::IByteSource& input) : input_(input) {}

    std::uint64_t Size() const noexcept override { return input_.Size(); }

    bool Read(std::uint64_t offset, void* output, std::size_t bytes) override {
        if (offset > Size() || bytes > Size() - offset) return false;
        if (bytes == 0) return true;
        const auto tail = originalDirectory_ + directory_.size();
        if (offset >= tail || offset + bytes <= originalDirectory_) return input_.Read(offset, output, bytes);
        auto* dest = static_cast<std::uint8_t*>(output);
        const auto overlapFirst = std::max(offset, originalDirectory_);
        const auto overlapLast = std::min(offset + bytes, tail);
        const auto before = static_cast<std::size_t>(overlapFirst - offset);
        const auto replaced = static_cast<std::size_t>(overlapLast - overlapFirst);
        const auto after = bytes - before - replaced;
        if (before && !input_.Read(offset, dest, before)) return false;
        std::memcpy(dest + before, directory_.data() + (overlapFirst - originalDirectory_), replaced);
        return after == 0 || input_.Read(overlapLast, dest + before + replaced, after);
    }

    bool SkipPhotoshopLayers() {
        std::array<std::uint8_t, 16> header{};
        if (!input_.Read(0, header.data(), header.size())) return false;
        if (header[0] == 'I' && header[1] == 'I') littleEndian_ = true;
        else if (header[0] != 'M' || header[1] != 'M') return false;
        const auto version = Integer(header.data() + 2, 2);
        const bool big = version == 43;
        if (version != 42 && !big) return false;
        if (big && (Integer(header.data() + 4, 2) != 8 || Integer(header.data() + 6, 2) != 0)) return false;
        const std::size_t prefix = big ? 8 : 2;
        const std::size_t stride = big ? 20 : 12;
        const std::size_t offsetBytes = big ? 8 : 4;
        originalDirectory_ = Integer(header.data() + (big ? 8 : 4), offsetBytes);
        std::array<std::uint8_t, 8> sizeBytes{};
        if (originalDirectory_ < (big ? 16u : 8u) ||
            !input_.Read(originalDirectory_, sizeBytes.data(), prefix)) return false;
        const auto count = Integer(sizeBytes.data(), prefix);
        if (!count || count > 4096) return false;
        const auto length = prefix + static_cast<std::size_t>(count) * stride + offsetBytes;
        directory_.resize(length);
        if (!input_.Read(originalDirectory_, directory_.data(), length) ||
            Integer(directory_.data(), prefix) != count ||
            Integer(directory_.data() + length - offsetBytes, offsetBytes) != 0) return false;

        constexpr std::uint16_t imageSourceData = 37724;
        std::size_t layers = 0;
        std::uint64_t payload = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto entry = prefix + i * stride;
            if (Integer(directory_.data() + entry, 2) != imageSourceData) continue;
            if (layers) return false;
            const auto kind = Integer(directory_.data() + entry + 2, 2);
            if (kind != 7 && kind != 1) return false;
            payload = Integer(directory_.data() + entry + 4, offsetBytes);
            if (payload > offsetBytes) {
                const auto position = Integer(directory_.data() + entry + 4 + offsetBytes, offsetBytes);
                if (position < (big ? 16u : 8u) || position > Size() || payload > Size() - position ||
                    (position < originalDirectory_ + length && position + payload > originalDirectory_)) return false;
            }
            layers = entry;
        }
        if (!layers || count < 2) return false;
        directory_.erase(directory_.begin() + layers, directory_.begin() + layers + stride);
        WriteInteger(directory_.data(), prefix, count - 1);
        return true;
    }

private:
    std::uint64_t Integer(const std::uint8_t* bytes, std::size_t count) const noexcept {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < count; ++i) {
            value = (value << 8) | bytes[littleEndian_ ? count - 1 - i : i];
        }
        return value;
    }

    void WriteInteger(std::uint8_t* bytes, std::size_t count, std::uint64_t value) const noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            bytes[littleEndian_ ? i : count - 1 - i] = static_cast<std::uint8_t>(value & 255u);
            value >>= 8;
        }
    }

    core::IByteSource& input_;
    bool littleEndian_ = false;
    std::uint64_t originalDirectory_ = 0;
    std::vector<std::uint8_t> directory_;
};

struct TiffStream {
    core::IByteSource& input;
    std::uint64_t position = 0;
};

tmsize_t ReadTiff(thandle_t file, void* buffer, tmsize_t count) {
    auto& stream = *static_cast<TiffStream*>(file);
    if (count < 0) return -1;
    const auto bytes = std::min<std::uint64_t>(static_cast<std::uint64_t>(count), stream.input.Size() - stream.position);
    if (!stream.input.Read(stream.position, buffer, static_cast<std::size_t>(bytes))) return -1;
    stream.position += bytes;
    return static_cast<tmsize_t>(bytes);
}

toff_t SeekTiff(thandle_t file, toff_t offset, int origin) {
    auto& stream = *static_cast<TiffStream*>(file);
    const auto size = stream.input.Size();
    std::uint64_t position = offset;
    if (origin == SEEK_CUR || origin == SEEK_END) {
        const auto base = origin == SEEK_END ? size : stream.position;
        const auto delta = std::bit_cast<std::int64_t>(static_cast<std::uint64_t>(offset));
        if (delta < 0) {
            const auto distance = static_cast<std::uint64_t>(-(delta + 1)) + 1;
            if (distance > base) return static_cast<toff_t>(-1);
            position = base - distance;
        } else {
            if (static_cast<std::uint64_t>(delta) > size - base) return static_cast<toff_t>(-1);
            position = base + static_cast<std::uint64_t>(delta);
        }
    } else if (origin != SEEK_SET) {
        return static_cast<toff_t>(-1);
    }
    if (position > size) return static_cast<toff_t>(-1);
    stream.position = position;
    return position;
}

using Tiff = std::unique_ptr<TIFF, decltype(&TIFFClose)>;

Tiff OpenTiff(TiffStream& stream) {
    const std::unique_ptr<TIFFOpenOptions, decltype(&TIFFOpenOptionsFree)> options(TIFFOpenOptionsAlloc(), TIFFOpenOptionsFree);
    if (!options) return {nullptr, TIFFClose};
    TIFFOpenOptionsSetMaxSingleMemAlloc(options.get(), 64u << 20);
    TIFFOpenOptionsSetMaxCumulatedMemAlloc(options.get(), 128u << 20);
    const auto silent = [](TIFF*, void*, const char*, const char*, va_list) { return 1; };
    TIFFOpenOptionsSetErrorHandlerExtR(options.get(), silent, nullptr);
    TIFFOpenOptionsSetWarningHandlerExtR(options.get(), silent, nullptr);
    return {TIFFClientOpenExt("thumbnail", "r", &stream, ReadTiff,
                [](thandle_t, void*, tmsize_t) -> tmsize_t { return -1; },
                SeekTiff, [](thandle_t) { return 0; },
                [](thandle_t file) -> toff_t { return static_cast<TiffStream*>(file)->input.Size(); },
                nullptr, nullptr, options.get()), TIFFClose};
}

struct Layout {
    ThumbnailSize size{};
    std::uint16_t bits = 0;
    std::uint16_t channels = 0;
    std::uint16_t photometric = 0;
    std::uint32_t flags = 0;
    std::span<const std::uint8_t> profile;

    bool Read(TIFF* tiff) {
        std::uint16_t orientation = 0, planar = 0, format = 0;
        TIFFGetField(tiff, TIFFTAG_IMAGEWIDTH, &size.width);
        TIFFGetField(tiff, TIFFTAG_IMAGELENGTH, &size.height);
        TIFFGetFieldDefaulted(tiff, TIFFTAG_SUBFILETYPE, &flags);
        TIFFGetFieldDefaulted(tiff, TIFFTAG_ORIENTATION, &orientation);
        TIFFGetFieldDefaulted(tiff, TIFFTAG_PLANARCONFIG, &planar);
        TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLEFORMAT, &format);
        TIFFGetFieldDefaulted(tiff, TIFFTAG_BITSPERSAMPLE, &bits);
        TIFFGetFieldDefaulted(tiff, TIFFTAG_SAMPLESPERPIXEL, &channels);
        TIFFGetField(tiff, TIFFTAG_PHOTOMETRIC, &photometric);
        if (!size.Valid() || orientation != ORIENTATION_TOPLEFT || planar != PLANARCONFIG_CONTIG ||
            format != SAMPLEFORMAT_UINT || (bits != 8 && bits != 16) ||
            !((channels == 1 && photometric == PHOTOMETRIC_MINISBLACK) ||
              (channels == 3 && photometric == PHOTOMETRIC_RGB))) return false;

        std::uint32_t bytes = 0;
        const std::uint8_t* data = nullptr;
        if (TIFFGetField(tiff, TIFFTAG_ICCPROFILE, &bytes, &data)) {
            if (channels != 3 || !data || !bytes || bytes > (4u << 20)) return false;
            profile = {data, bytes};
        } else {
            const float* color = nullptr;
            if (TIFFGetField(tiff, TIFFTAG_PRIMARYCHROMATICITIES, &color) ||
                TIFFGetField(tiff, TIFFTAG_WHITEPOINT, &color)) return false;
        }
        return true;
    }
};

template <class Sample, unsigned Channels>
bool AddTiffRows(TIFF* tiff, ThumbnailSize size, ThumbnailArea& area) {
    if (TIFFIsTiled(tiff)) {
        std::uint32_t tileWidth = 0, tileHeight = 0;
        TIFFGetField(tiff, TIFFTAG_TILEWIDTH, &tileWidth);
        TIFFGetField(tiff, TIFFTAG_TILELENGTH, &tileHeight);
        const auto bytes = TIFFTileSize64(tiff);
        if (!tileWidth || !tileHeight || tileWidth > 40000 || tileHeight > 40000 || bytes > (32u << 20) ||
            bytes != static_cast<std::uint64_t>(tileWidth) * tileHeight * Channels * sizeof(Sample)) return false;
        std::vector<Sample> tile(static_cast<std::size_t>(bytes / sizeof(Sample)));
        for (std::uint32_t y = 0; y < size.height; y += tileHeight) {
            const auto rows = std::min(tileHeight, size.height - y);
            for (std::uint32_t x = 0; x < size.width; x += tileWidth) {
                const auto cols = std::min(tileWidth, size.width - x);
                if (TIFFReadTile(tiff, tile.data(), x, y, 0, 0) != static_cast<tmsize_t>(bytes)) return false;
                for (std::uint32_t row = 0; row < rows; ++row) {
                    area.AddRow<Sample, Channels>(tile.data() + static_cast<std::size_t>(row) * tileWidth * Channels,
                                                  y + row, x, cols);
                }
            }
        }
        return true;
    }

    const auto bytes = TIFFScanlineSize64(tiff);
    if (bytes != static_cast<std::uint64_t>(size.width) * Channels * sizeof(Sample)) return false;
    std::vector<Sample> row(static_cast<std::size_t>(bytes / sizeof(Sample)));
    for (std::uint32_t y = 0; y < size.height; ++y) {
        if (TIFFReadScanline(tiff, row.data(), y, 0) != 1) return false;
        area.AddRow<Sample, Channels>(row.data(), y, 0, size.width);
    }
    return true;
}

struct ProfileCloser {
    void operator()(cmsHPROFILE profile) const noexcept { cmsCloseProfile(profile); }
};
using Profile = std::unique_ptr<void, ProfileCloser>;

core::FrameBuffer FinishTiff(const ThumbnailArea& area, bool wide, cmsHPROFILE profile) {
    auto frame = area.FinishBgra8(wide);
    if (!profile || !frame.Valid()) return frame;
    const auto pixels = area.FinishRgb16(wide);
    if (pixels.empty()) return {};
    const Profile srgb(cmsCreate_sRGBProfile());
    if (!srgb) return {};
    const auto transform = cmsCreateTransform(profile, TYPE_RGB_16, srgb.get(), TYPE_BGRA_8, INTENT_PERCEPTUAL, 0);
    if (!transform) return {};
    cmsDoTransform(transform, pixels.data(), frame.Data(), static_cast<cmsUInt32Number>(pixels.size() / 3));
    cmsDeleteTransform(transform);
    return frame;
}

bool ChooseReducedTiff(TIFF* tiff, const Layout& main, const std::vector<std::uint8_t>& profile,
                       const core::DecodeRequest& request, Layout& selected) {
    const auto original = TIFFCurrentDirOffset(tiff);
    std::uint16_t count = 0;
    const std::uint64_t* directoryOffsets = nullptr;
    if (!TIFFGetField(tiff, TIFFTAG_SUBIFD, &count, &directoryOffsets) || !count || count > 16 || !directoryOffsets) {
        return true;
    }
    // Changing directories invalidates pointers into the original one.
    const std::vector<std::uint64_t> offsets(directoryOffsets, directoryOffsets + count);
    auto chosen = original;
    const auto target = main.size.Fit(request);
    for (const auto offset : offsets) {
        Layout reduced;
        if (offset == original || !TIFFSetSubDirectory(tiff, offset) || !reduced.Read(tiff) ||
            reduced.flags != FILETYPE_REDUCEDIMAGE || reduced.photometric != main.photometric ||
            reduced.size.width < target.width || reduced.size.height < target.height ||
            reduced.size.Edge() >= selected.size.Edge()) continue;
        const auto aspectError = std::abs(static_cast<std::int64_t>(reduced.size.width) * main.size.height -
                                          static_cast<std::int64_t>(reduced.size.height) * main.size.width);
        if (aspectError > main.size.Edge() ||
            (!reduced.profile.empty() && !std::ranges::equal(reduced.profile, profile))) continue;
        selected = reduced;
        chosen = offset;
    }
    selected.profile = {};
    return TIFFSetSubDirectory(tiff, chosen) != 0;
}

core::DecodeResult DecodeTiffThumbnail(core::IByteSource& input, const core::DecodeRequest& request, std::string_view) {
    TiffCompositeStream composite(input);
    TiffStream stream{composite.SkipPhotoshopLayers() ? static_cast<core::IByteSource&>(composite) : input};
    const auto holder = OpenTiff(stream);
    auto* tiff = holder.get();
    if (!tiff || !TIFFLastDirectory(tiff)) return {};
    std::uint32_t sourceDataBytes = 0;
    void* sourceData = nullptr;
    if (TIFFGetField(tiff, TIFFTAG_IMAGESOURCEDATA, &sourceDataBytes, &sourceData)) return {};

    Layout main;
    if (!main.Read(tiff) || main.flags != 0 || main.size.Edge() < 3072 ||
        main.size.Edge() <= request.maxWidth * 2) return {};
    const std::vector<std::uint8_t> icc(main.profile.begin(), main.profile.end());
    const Profile profile(icc.empty() ? nullptr : cmsOpenProfileFromMem(icc.data(), static_cast<cmsUInt32Number>(icc.size())));
    if (!icc.empty() && (!profile || cmsGetColorSpace(profile.get()) != cmsSigRgbData)) return {};

    auto selected = main;
    if (!ChooseReducedTiff(tiff, main, icc, request, selected)) return {};
    ThumbnailArea area(selected.size, main.size.Fit(request));
    const bool wide = selected.bits == 16;
    const bool gray = selected.channels == 1;
    const bool loaded = wide ?
        (gray ? AddTiffRows<std::uint16_t, 1>(tiff, selected.size, area) : AddTiffRows<std::uint16_t, 3>(tiff, selected.size, area)) :
        (gray ? AddTiffRows<std::uint8_t, 1>(tiff, selected.size, area) : AddTiffRows<std::uint8_t, 3>(tiff, selected.size, area));
    if (!loaded) return {};
    return MakeThumbnail(FinishTiff(area, wide, profile.get()));
}

constexpr ThumbnailFormat kFormats[] = {
    // Keep this class ID in sync with installer/yaiv.iss.
    {{0x117f847c, 0x3d88, 0x4610, {0xb3, 0xe8, 0xed, 0xa8, 0x31, 0x92, 0xbd, 0x02}},
     DecodeTiffThumbnail, 2ull << 30, true, true},
};

}  // namespace

std::span<const ThumbnailFormat> ThumbnailFormats() noexcept { return kFormats; }

}  // namespace yaiv::native::shell
