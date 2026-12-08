// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/image_probe.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "yaiv/core/utf8.h"

namespace yaiv::core {

namespace {

constexpr std::uint8_t kPngSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

std::uint32_t ReadBe32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

bool IsType(const std::uint8_t* p, const char (&type)[5]) noexcept {
    return std::memcmp(p, type, 4) == 0;
}

std::uint32_t PngChannels(std::uint8_t colorType) noexcept {
    switch (colorType) {
        case 0: return 1;  // grey
        case 2: return 3;  // RGB
        case 3: return 1;  // palette index
        case 4: return 2;  // grey + alpha
        case 6: return 4;  // RGBA
        default: return 0;
    }
}

bool ParseIhdr(const std::uint8_t* data, std::uint32_t length, PngInfo& info) noexcept {
    if (length < 13) {
        return false;
    }
    info.width = ReadBe32(data);
    info.height = ReadBe32(data + 4);
    info.bitDepth = data[8];
    info.colorType = data[9];
    return info.width != 0 && info.height != 0;
}

void ParseCicp(const std::uint8_t* data, std::uint32_t length, PngInfo& info) noexcept {
    if (length >= 4) {
        info.cicp = CicpInfo{data[0], data[1], data[2], data[3]};
    }
}

}  // namespace

std::optional<std::vector<std::uint8_t>> ReadFileBytes(std::string_view utf8Path, std::uint64_t maxBytes) {
    std::error_code ec;
    const std::filesystem::path path = PathFromUtf8(utf8Path);
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size > maxBytes) {
        return std::nullopt;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (size != 0) {
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
        if (file.gcount() != static_cast<std::streamsize>(size)) {
            return std::nullopt;
        }
    }
    return bytes;
}

// ---- container sniffing ------------------------------------------------------------

namespace {

bool BrandIs(const std::uint8_t* p, const char* brand) noexcept {
    return std::memcmp(p, brand, 4) == 0;
}

ImageContainer ClassifyIsoBmffBrand(const std::uint8_t* brand) noexcept {
    if (BrandIs(brand, "avif") || BrandIs(brand, "avis")) {
        return ImageContainer::Avif;
    }
    if (BrandIs(brand, "heic") || BrandIs(brand, "heix") || BrandIs(brand, "hevc") || BrandIs(brand, "hevx") ||
        BrandIs(brand, "heim") || BrandIs(brand, "heis") || BrandIs(brand, "hevm") || BrandIs(brand, "hevs") ||
        BrandIs(brand, "mif1") || BrandIs(brand, "msf1") || BrandIs(brand, "mif2") || BrandIs(brand, "jpeg")) {
        return ImageContainer::Heif;
    }
    if (BrandIs(brand, "jxl ")) {
        return ImageContainer::JpegXl;
    }
    return ImageContainer::Unknown;
}

}  // namespace

ImageContainer SniffImageContainer(const std::uint8_t* d, std::size_t size) noexcept {
    if (d == nullptr || size < 2) {
        return ImageContainer::Unknown;
    }
    if (d[0] == 0xFF && d[1] == 0x0A) {
        return ImageContainer::JpegXl;  // naked JPEG XL codestream
    }
    if (size >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) {
        return ImageContainer::Jpeg;
    }
    if (size >= 8 && std::memcmp(d, kPngSignature, 8) == 0) {
        return ImageContainer::Png;
    }
    if (size >= 6 && (std::memcmp(d, "GIF87a", 6) == 0 || std::memcmp(d, "GIF89a", 6) == 0)) {
        return ImageContainer::Gif;
    }
    if (size >= 6 && std::memcmp(d, "8BPS", 4) == 0) {
        const unsigned version = (static_cast<unsigned>(d[4]) << 8) | d[5];
        return version == 1 ? ImageContainer::Psd : version == 2 ? ImageContainer::Psb : ImageContainer::Unknown;
    }
    if (size >= 9 && std::memcmp(d, "SIMPLE  =", 9) == 0) {
        return ImageContainer::Fits;
    }
    if (size >= 12 && std::memcmp(d, "RIFF", 4) == 0 && std::memcmp(d + 8, "WEBP", 4) == 0) {
        return ImageContainer::WebP;
    }
    if (size >= 4 && d[0] == 'I' && d[1] == 'I' && d[2] == 0xBC) {
        return ImageContainer::JpegXr;
    }
    if (size >= 4 && ((d[0] == 'I' && d[1] == 'I' && (d[2] == 42 || d[2] == 43) && d[3] == 0) ||
                      (d[0] == 'M' && d[1] == 'M' && d[2] == 0 && (d[3] == 42 || d[3] == 43)))) {
        return ImageContainer::Tiff;
    }
    if (size >= 12 && std::memcmp(d, "\0\0\0\x0CJXL \r\n\x87\n", 12) == 0) {
        return ImageContainer::JpegXl;  // ISO BMFF signature box
    }
    if (size >= 16 && std::memcmp(d + 4, "ftyp", 4) == 0) {
        // Major brand + compatible brands: AVIF wins over the generic HEIF
        // structural brands (mif1 / msf1) that AVIF files list as well.
        const std::uint32_t boxSize = ReadBe32(d);
        const std::size_t end = std::min<std::size_t>(size, boxSize >= 16 ? boxSize : 16);
        ImageContainer found = ClassifyIsoBmffBrand(d + 8);
        for (std::size_t p = 16; p + 4 <= end && found != ImageContainer::Avif; p += 4) {
            const ImageContainer c = ClassifyIsoBmffBrand(d + p);
            if (c == ImageContainer::Avif || found == ImageContainer::Unknown) {
                found = c == ImageContainer::Unknown ? found : c;
            }
        }
        return found;
    }
    if (size >= 2 && d[0] == 'B' && d[1] == 'M') {
        return ImageContainer::Bmp;
    }
    if (size >= 4 && d[0] == 0 && d[1] == 0 && (d[2] == 1 || d[2] == 2) && d[3] == 0) {
        return ImageContainer::Ico;
    }
    return ImageContainer::Unknown;
}

ImageContainer ProbeImageContainer(std::string_view utf8Path) {
    std::ifstream file(PathFromUtf8(utf8Path), std::ios::binary);
    if (!file) {
        return ImageContainer::Unknown;
    }
    std::uint8_t head[kSniffBytes] = {};
    file.read(reinterpret_cast<char*>(head), sizeof(head));
    const std::streamsize got = file.gcount();
    return got > 0 ? SniffImageContainer(head, static_cast<std::size_t>(got)) : ImageContainer::Unknown;
}

const char* ImageContainerName(ImageContainer c) noexcept {
    switch (c) {
        case ImageContainer::Jpeg: return "JPEG";
        case ImageContainer::Png: return "PNG";
        case ImageContainer::Gif: return "GIF";
        case ImageContainer::Bmp: return "BMP";
        case ImageContainer::Tiff: return "TIFF";
        case ImageContainer::WebP: return "WebP";
        case ImageContainer::JpegXl: return "JPEG XL";
        case ImageContainer::Avif: return "AVIF";
        case ImageContainer::Heif: return "HEIF";
        case ImageContainer::Fits: return "FITS";
        case ImageContainer::Psd: return "PSD";
        case ImageContainer::Psb: return "PSB";
        case ImageContainer::Ico: return "ICO";
        case ImageContainer::JpegXr: return "JPEG XR";
        case ImageContainer::Unknown:
        default: return "";
    }
}

// ---- PNG ------------------------------------------------------------------------

std::optional<PngInfo> ParsePngHeader(const std::uint8_t* data, std::size_t size) noexcept {
    if (data == nullptr || size < 8 + 8 + 13 || std::memcmp(data, kPngSignature, 8) != 0) {
        return std::nullopt;
    }
    PngInfo info;
    std::size_t pos = 8;
    bool haveHeader = false;
    for (int chunk = 0; chunk < 4096 && pos + 8 <= size; ++chunk) {
        const std::uint32_t length = ReadBe32(data + pos);
        const std::uint8_t* type = data + pos + 4;
        const std::size_t body = pos + 8;
        if (length > size - body) {  // truncated chunk
            break;
        }
        if (chunk == 0) {
            if (!IsType(type, "IHDR") || !ParseIhdr(data + body, length, info)) {
                return std::nullopt;
            }
            haveHeader = true;
        } else if (IsType(type, "cICP")) {
            ParseCicp(data + body, length, info);
        } else if (IsType(type, "acTL") && length == 8) {
            info.animationFrames = ReadBe32(data + body);
        } else if (IsType(type, "IDAT") || IsType(type, "IEND")) {
            break;
        }
        if (size - body - length < 4) {
            break;  // no room for the CRC: stop, keep what we have
        }
        pos = body + length + 4;
    }
    if (!haveHeader) {
        return std::nullopt;
    }
    return info;
}

std::optional<PngInfo> ProbePngFile(std::string_view utf8Path) {
    std::ifstream file(PathFromUtf8(utf8Path), std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    std::uint8_t head[8 + 8 + 13];
    file.read(reinterpret_cast<char*>(head), sizeof(head));
    if (file.gcount() != static_cast<std::streamsize>(sizeof(head))) {
        return std::nullopt;
    }
    std::optional<PngInfo> info = ParsePngHeader(head, sizeof(head));
    if (!info) {
        return std::nullopt;
    }
    // Walk the remaining chunk headers (seek over bodies) up to the first IDAT.
    std::uint64_t pos = 8 + 8 + 13 + 4;  // after IHDR's CRC
    for (int chunk = 0; chunk < 4096; ++chunk) {
        std::uint8_t header[8];
        file.clear();
        file.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
        file.read(reinterpret_cast<char*>(header), sizeof(header));
        if (file.gcount() != static_cast<std::streamsize>(sizeof(header))) {
            break;
        }
        const std::uint32_t length = ReadBe32(header);
        if (IsType(header + 4, "IDAT") || IsType(header + 4, "IEND")) {
            break;
        }
        if (IsType(header + 4, "cICP") && length >= 4) {
            std::uint8_t body[4];
            file.read(reinterpret_cast<char*>(body), sizeof(body));
            if (file.gcount() == static_cast<std::streamsize>(sizeof(body))) {
                ParseCicp(body, 4, *info);
            }
        } else if (IsType(header + 4, "acTL") && length == 8) {
            std::uint8_t body[8];
            file.read(reinterpret_cast<char*>(body), sizeof(body));
            if (file.gcount() == static_cast<std::streamsize>(sizeof(body))) {
                info->animationFrames = ReadBe32(body);
            }
        }
        pos += 8ull + length + 4ull;
    }
    return info;
}

TransferFunction TransferFromCicp(std::uint8_t tc) noexcept {
    switch (tc) {
        case 1:   // BT.709
        case 6:   // BT.601
        case 13:  // sRGB
        case 14:  // BT.2020 10-bit
        case 15:  // BT.2020 12-bit
            return TransferFunction::Srgb;
        case 8: return TransferFunction::Linear;
        case 16: return TransferFunction::Pq;
        case 18: return TransferFunction::Hlg;
        default: return TransferFunction::Unknown;
    }
}

ColorPrimaries PrimariesFromCicp(std::uint8_t cp) noexcept {
    switch (cp) {
        case 1: return ColorPrimaries::Bt709;
        case 9: return ColorPrimaries::Bt2020;
        case 12: return ColorPrimaries::DisplayP3;
        default: return ColorPrimaries::Unknown;
    }
}

bool IsHdrCicp(const CicpInfo& cicp) noexcept {
    const TransferFunction tf = TransferFromCicp(cicp.transferCharacteristics);
    return tf == TransferFunction::Pq || tf == TransferFunction::Hlg;
}

// ---- ICO -------------------------------------------------------------------------------

std::vector<SubImageInfo> ParseIcoDirectory(const std::uint8_t* data, std::size_t size) {
    std::vector<SubImageInfo> result;
    if (data == nullptr || size < 6) {
        return result;
    }
    const std::uint16_t reserved = ReadLe16(data);
    const std::uint16_t type = ReadLe16(data + 2);
    const std::uint16_t count = ReadLe16(data + 4);
    if (reserved != 0 || (type != 1 && type != 2) || count == 0 || 6u + 16u * count > size) {
        return result;
    }
    result.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* e = data + 6 + 16 * i;
        SubImageInfo info;
        info.index = i;
        info.width = e[0] == 0 ? 256u : e[0];
        info.height = e[1] == 0 ? 256u : e[1];
        const std::uint8_t colorCount = e[2];
        // For cursors (type 2) planes / bitCount hold the hotspot instead.
        info.bitsPerPixel = type == 1 ? ReadLe16(e + 6) : 0u;
        const std::uint32_t bytes = ReadLe32(e + 8);
        const std::uint32_t offset = ReadLe32(e + 12);
        if (offset < size && bytes >= 8 && bytes <= size - offset) {
            const std::uint8_t* image = data + offset;
            if (bytes >= 8 + 8 + 13 && std::memcmp(image, kPngSignature, 8) == 0) {
                if (std::optional<PngInfo> png = ParsePngHeader(image, bytes)) {
                    info.png = true;
                    info.width = png->width;
                    info.height = png->height;
                    const std::uint32_t channels = PngChannels(png->colorType);
                    info.bitsPerPixel = png->colorType == 3 ? png->bitDepth : channels * png->bitDepth;
                }
            } else if (bytes >= 16 && ReadLe32(image) >= 16) {
                // BITMAPINFOHEADER: biHeight covers XOR + AND masks (2x).
                const auto bmpW = static_cast<std::int32_t>(ReadLe32(image + 4));
                const auto bmpH = static_cast<std::int32_t>(ReadLe32(image + 8));
                const std::uint16_t bitCount = ReadLe16(image + 14);
                if (bmpW > 0 && bmpH > 0) {
                    info.width = static_cast<std::uint32_t>(bmpW);
                    info.height = static_cast<std::uint32_t>(bmpH) / 2u;
                    if (info.height == 0) {
                        info.height = static_cast<std::uint32_t>(bmpH);
                    }
                }
                if (bitCount != 0) {
                    info.bitsPerPixel = bitCount;
                }
            }
        }
        if (info.bitsPerPixel == 0 && colorCount != 0) {
            std::uint32_t bits = 1;
            while ((1u << bits) < colorCount && bits < 8) {
                ++bits;
            }
            info.bitsPerPixel = bits;
        }
        result.push_back(info);
    }
    return result;
}

std::vector<SubImageInfo> ProbeIcoFile(std::string_view utf8Path) {
    // Icons are small; anything above 64 MiB is not worth probing.
    std::optional<std::vector<std::uint8_t>> bytes = ReadFileBytes(utf8Path, 64ull << 20);
    if (!bytes) {
        return {};
    }
    return ParseIcoDirectory(bytes->data(), bytes->size());
}

std::size_t PickLargestSubImage(const std::vector<SubImageInfo>& images) noexcept {
    std::size_t best = 0;
    for (std::size_t i = 1; i < images.size(); ++i) {
        const std::uint64_t area = static_cast<std::uint64_t>(images[i].width) * images[i].height;
        const std::uint64_t bestArea = static_cast<std::uint64_t>(images[best].width) * images[best].height;
        if (area > bestArea || (area == bestArea && images[i].bitsPerPixel > images[best].bitsPerPixel)) {
            best = i;
        }
    }
    return best;
}

}  // namespace yaiv::core
