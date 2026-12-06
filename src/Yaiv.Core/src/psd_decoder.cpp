// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/psd_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

#include "yaiv/core/jpeg_metadata.h"

namespace yaiv::core {

namespace {

constexpr std::uint32_t kMaxPsdEdge = 30000;
constexpr std::uint32_t kMaxPsbEdge = 300000;

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> d) noexcept : d_(d) {}
    std::uint64_t Pos() const noexcept { return pos_; }
    std::uint64_t Size() const noexcept { return d_.size(); }
    std::uint64_t Remaining() const noexcept { return d_.size() - pos_; }
    bool Seek(std::uint64_t p) noexcept {
        if (p > d_.size()) return false;
        pos_ = p;
        return true;
    }
    bool Skip(std::uint64_t n) noexcept {
        if (n > Remaining()) return false;
        pos_ += n;
        return true;
    }
    bool U8(std::uint8_t& v) noexcept {
        if (Remaining() < 1) return false;
        v = d_[pos_++];
        return true;
    }
    bool U16(std::uint16_t& v) noexcept {
        if (Remaining() < 2) return false;
        v = static_cast<std::uint16_t>((d_[pos_] << 8) | d_[pos_ + 1]);
        pos_ += 2;
        return true;
    }
    bool S16(std::int16_t& v) noexcept {
        std::uint16_t u = 0;
        if (!U16(u)) return false;
        v = static_cast<std::int16_t>(u);
        return true;
    }
    bool U32(std::uint32_t& v) noexcept {
        if (Remaining() < 4) return false;
        v = (static_cast<std::uint32_t>(d_[pos_]) << 24) | (static_cast<std::uint32_t>(d_[pos_ + 1]) << 16) |
            (static_cast<std::uint32_t>(d_[pos_ + 2]) << 8) | static_cast<std::uint32_t>(d_[pos_ + 3]);
        pos_ += 4;
        return true;
    }
    bool U64(std::uint64_t& v) noexcept {
        std::uint32_t hi = 0, lo = 0;
        if (!U32(hi) || !U32(lo)) return false;
        v = (static_cast<std::uint64_t>(hi) << 32) | lo;
        return true;
    }
    // Section length: 32-bit (PSD) or 64-bit (PSB, `wide`).
    bool Length(bool wide, std::uint64_t& v) noexcept {
        if (wide) return U64(v);
        std::uint32_t l = 0;
        if (!U32(l)) return false;
        v = l;
        return true;
    }
    const std::uint8_t* Ptr() const noexcept { return d_.data() + pos_; }
    const std::uint8_t* At(std::uint64_t p) const noexcept { return d_.data() + p; }

private:
    std::span<const std::uint8_t> d_;
    std::uint64_t pos_ = 0;
};

std::uint32_t ColorChannelsOf(PsdColorMode mode) noexcept {
    switch (mode) {
        case PsdColorMode::Rgb:
        case PsdColorMode::Lab: return 3;
        case PsdColorMode::Cmyk: return 4;
        case PsdColorMode::Bitmap:
        case PsdColorMode::Grayscale:
        case PsdColorMode::Indexed:
        case PsdColorMode::Duotone: return 1;
        case PsdColorMode::Multichannel:
        default: return 0;
    }
}

bool KnownMode(std::uint16_t m) noexcept {
    return m == 0 || m == 1 || m == 2 || m == 3 || m == 4 || m == 7 || m == 8 || m == 9;
}

// PSB additional-layer-information keys whose length field is 64-bit.
bool WideKey(const std::uint8_t* k) noexcept {
    static const char* const keys[] = {"LMsk", "Lr16", "Lr32", "Layr", "Mt16", "Mt32", "Mtrn",
                                       "Alph", "FMsk", "lnk2", "FEid", "FXid", "PxSD"};
    for (const char* key : keys) {
        if (std::memcmp(k, key, 4) == 0) {
            return true;
        }
    }
    return false;
}

// Layer count of a layer-info block (with or without its own length prefix).
std::optional<std::int16_t> LayerCountOf(const std::uint8_t* p, std::uint64_t len, bool wide) noexcept {
    auto s16 = [](const std::uint8_t* q) { return static_cast<std::int16_t>(static_cast<std::uint16_t>((q[0] << 8) | q[1])); };
    const std::uint64_t prefix = wide ? 8 : 4;
    if (len >= prefix + 2) {
        std::uint64_t inner = 0;
        for (std::uint64_t i = 0; i < prefix; ++i) {
            inner = (inner << 8) | p[i];
        }
        if (inner + prefix <= len && inner + prefix + 4 >= len && inner >= 2) {
            return s16(p + prefix);
        }
    }
    if (len >= 2) {
        return s16(p);
    }
    return std::nullopt;
}

PsdStatus ParseSections(std::span<const std::uint8_t> data, PsdInfo& info, std::uint64_t& imageData,
                        std::string& message) {
    Reader r(data);
    if (data.size() < 26 || std::memcmp(data.data(), "8BPS", 4) != 0) {
        return PsdStatus::NotPsd;
    }
    r.Skip(4);
    std::uint16_t version = 0, channels = 0, depth = 0, mode = 0;
    std::uint32_t height = 0, width = 0;
    r.U16(version);
    if (version != 1 && version != 2) {
        return PsdStatus::NotPsd;
    }
    r.Skip(6);
    r.U16(channels);
    r.U32(height);
    r.U32(width);
    r.U16(depth);
    r.U16(mode);
    const std::uint32_t maxEdge = version == 1 ? kMaxPsdEdge : kMaxPsbEdge;
    if (channels < 1 || channels > 56 || width == 0 || height == 0 || width > maxEdge || height > maxEdge ||
        (depth != 1 && depth != 8 && depth != 16 && depth != 32) || !KnownMode(mode)) {
        message = "PSD: invalid header";
        return PsdStatus::Corrupt;
    }
    info.version = version;
    info.channels = channels;
    info.width = width;
    info.height = height;
    info.depth = depth;
    info.colorMode = static_cast<PsdColorMode>(mode);
    const bool wide = version == 2;

    // Section 2: colour mode data.
    std::uint32_t colorLen = 0;
    if (!r.U32(colorLen) || colorLen > r.Remaining()) {
        message = "PSD: truncated colour mode data";
        return PsdStatus::Corrupt;
    }
    if (info.colorMode == PsdColorMode::Indexed && colorLen >= 768) {
        info.palette.assign(r.Ptr(), r.Ptr() + 768);
    }
    r.Skip(colorLen);

    // Section 3: image resources.
    std::uint32_t resLen = 0;
    if (!r.U32(resLen) || resLen > r.Remaining()) {
        message = "PSD: truncated image resources";
        return PsdStatus::Corrupt;
    }
    const std::uint64_t resEnd = r.Pos() + resLen;
    for (int guard = 0; guard < 65536 && r.Pos() + 12 <= resEnd; ++guard) {
        const std::uint8_t* sig = r.Ptr();
        if (std::memcmp(sig, "8BIM", 4) != 0 && std::memcmp(sig, "MeSa", 4) != 0 && std::memcmp(sig, "AgHg", 4) != 0 &&
            std::memcmp(sig, "PHUT", 4) != 0 && std::memcmp(sig, "DCSR", 4) != 0) {
            break;  // unknown block: ignore the rest of the resources
        }
        r.Skip(4);
        std::uint16_t id = 0;
        std::uint8_t nameLen = 0;
        r.U16(id);
        r.U8(nameLen);
        // Pascal name, padded so that (length byte + name) is even.
        const std::uint64_t namePad = (static_cast<std::uint64_t>(nameLen) + 1) % 2 == 0 ? nameLen : nameLen + 1u;
        std::uint32_t size = 0;
        if (namePad > resEnd - r.Pos() || !r.Skip(namePad) || !r.U32(size) || size > resEnd - r.Pos()) {
            break;
        }
        const std::uint8_t* body = r.Ptr();
        if (id == 0x040F && size > 0 && info.icc.empty()) {
            info.icc.assign(body, body + size);
        } else if (id == 0x0422 && size >= 8 && info.orientation == 0) {
            info.orientation = ParseTiffOrientation(body, size);
        } else if (id == 0x0417 && size >= 2) {
            info.transparentIndex = (body[0] << 8) | body[1];
        } else if (id == 0x0421 && size >= 5) {
            info.hasRealMergedData = body[4] != 0;
        }
        const std::uint64_t padded = static_cast<std::uint64_t>(size) + (size & 1u);
        if (!r.Skip(std::min<std::uint64_t>(padded, resEnd - r.Pos()))) {
            break;
        }
    }
    r.Seek(resEnd);

    // Section 4: layer and mask information (only the layer count sign matters).
    std::uint64_t layerMaskLen = 0;
    if (!r.Length(wide, layerMaskLen) || layerMaskLen > r.Remaining()) {
        message = "PSD: truncated layer and mask information";
        return PsdStatus::Corrupt;
    }
    const std::uint64_t layerMaskEnd = r.Pos() + layerMaskLen;
    std::uint64_t layerInfoLen = 0;
    if (layerMaskLen >= (wide ? 8u : 4u) && r.Length(wide, layerInfoLen) && layerInfoLen <= layerMaskEnd - r.Pos()) {
        const std::uint64_t layerInfoEnd = r.Pos() + layerInfoLen;
        std::optional<std::int16_t> count;
        if (layerInfoLen >= 2) {
            count = LayerCountOf(r.Ptr(), 2, false);
        }
        r.Seek(layerInfoEnd);
        // Global layer mask info.
        std::uint32_t globalMaskLen = 0;
        if (r.Pos() + 4 <= layerMaskEnd && r.U32(globalMaskLen) && globalMaskLen <= layerMaskEnd - r.Pos()) {
            r.Skip(globalMaskLen);
            // Additional layer information: 16 / 32-bit documents keep their layers in Lr16 / Lr32.
            for (int guard = 0; guard < 4096 && !count && r.Pos() + 12 <= layerMaskEnd; ++guard) {
                const std::uint8_t* sig = r.Ptr();
                if (std::memcmp(sig, "8BIM", 4) != 0 && std::memcmp(sig, "8B64", 4) != 0) {
                    break;
                }
                const std::uint8_t* key = sig + 4;
                r.Skip(8);
                std::uint64_t blockLen = 0;
                if (!r.Length(wide && WideKey(key), blockLen) || blockLen > layerMaskEnd - r.Pos()) {
                    break;
                }
                if (std::memcmp(key, "Lr16", 4) == 0 || std::memcmp(key, "Lr32", 4) == 0 ||
                    std::memcmp(key, "Layr", 4) == 0) {
                    count = LayerCountOf(r.Ptr(), blockLen, wide);
                }
                r.Skip(blockLen);
            }
        }
        if (count && *count < 0) {
            info.mergedTransparency = true;
        }
    }
    r.Seek(layerMaskEnd);
    imageData = r.Pos();
    if (r.Remaining() < 2) {
        message = "PSD: missing image data";
        return PsdStatus::Corrupt;
    }
    std::uint16_t compression = 0;
    r.U16(compression);
    info.compression = compression;
    return PsdStatus::Ok;
}

bool MulOk(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
        return false;
    }
    out = a * b;
    return true;
}

float LabFinv(float t) noexcept {
    constexpr float d = 6.0f / 29.0f;
    return t > d ? t * t * t : 3.0f * d * d * (t - 4.0f / 29.0f);
}

PsdImage Fail(PsdImage img, PsdStatus status, std::string message) {
    img.status = status;
    img.message = std::move(message);
    img.pixels.clear();
    img.pixels.shrink_to_fit();
    return img;
}

}  // namespace

PixelView PsdImage::View() const noexcept {
    PixelView v;
    v.data = pixels.empty() ? nullptr : pixels.data();
    v.stride = stride;
    v.width = width;
    v.height = height;
    v.type = type;
    v.model = model;
    v.hasAlpha = hasAlpha;
    v.cmykInverted = cmykInverted;
    return v;
}

std::size_t UnpackBits(std::span<const std::uint8_t> src, std::span<std::uint8_t> dst) noexcept {
    std::size_t in = 0;
    std::size_t out = 0;
    while (in < src.size() && out < dst.size()) {
        const auto n = static_cast<std::int8_t>(src[in++]);
        if (n >= 0) {
            const std::size_t count = static_cast<std::size_t>(n) + 1;
            const std::size_t take = std::min({count, src.size() - in, dst.size() - out});
            std::memcpy(dst.data() + out, src.data() + in, take);
            in += count;  // may pass the end: loop stops
            out += take;
        } else if (n != -128) {
            if (in >= src.size()) {
                break;
            }
            const std::size_t count = static_cast<std::size_t>(1 - static_cast<int>(n));
            const std::size_t take = std::min(count, dst.size() - out);
            std::memset(dst.data() + out, src[in++], take);
            out += take;
        }
    }
    return out;
}

std::optional<PsdInfo> ParsePsdInfo(std::span<const std::uint8_t> data) {
    PsdInfo info;
    std::uint64_t imageData = 0;
    std::string message;
    if (ParseSections(data, info, imageData, message) != PsdStatus::Ok) {
        return std::nullopt;
    }
    return info;
}

PsdImage DecodePsd(std::span<const std::uint8_t> data, const PsdDecodeOptions& options) {
    PsdImage img;
    std::uint64_t imageData = 0;
    const PsdStatus parsed = ParseSections(data, img.info, imageData, img.message);
    if (parsed != PsdStatus::Ok) {
        img.status = parsed;
        return img;
    }
    const PsdInfo& info = img.info;
    if (info.compression != 0 && info.compression != 1) {
        return Fail(std::move(img), PsdStatus::Unsupported, "PSD: ZIP-compressed composite image is not supported");
    }
    const std::uint32_t colorChannels = ColorChannelsOf(info.colorMode);
    if (colorChannels == 0) {
        return Fail(std::move(img), PsdStatus::Unsupported, "PSD: multichannel documents are not supported");
    }
    if (info.channels < colorChannels) {
        return Fail(std::move(img), PsdStatus::Corrupt, "PSD: fewer channels than the colour mode needs");
    }
    if ((info.colorMode == PsdColorMode::Bitmap) != (info.depth == 1) ||
        (info.colorMode == PsdColorMode::Indexed && info.depth != 8)) {
        return Fail(std::move(img), PsdStatus::Corrupt, "PSD: invalid depth for the colour mode");
    }
    if (info.colorMode == PsdColorMode::Indexed && info.palette.size() < 768) {
        return Fail(std::move(img), PsdStatus::Corrupt, "PSD: indexed document without palette");
    }
    const bool alpha = info.mergedTransparency && info.channels > colorChannels;
    const std::uint32_t readChannels = colorChannels + (alpha ? 1u : 0u);
    const std::uint32_t k = std::clamp<std::uint32_t>(options.decimation, 1u, 64u);
    const std::uint32_t outW = (info.width + k - 1) / k;
    const std::uint32_t outH = (info.height + k - 1) / k;
    const std::uint32_t sampleBytes = info.depth == 16 ? 2u : info.depth == 32 ? 4u : 1u;
    const std::uint64_t rowBytes =
        info.depth == 1 ? (static_cast<std::uint64_t>(info.width) + 7) / 8
                        : static_cast<std::uint64_t>(info.width) * sampleBytes;

    // Native (pre-conversion) interleaved buffer.
    std::uint64_t pixelBytes = 0;
    std::uint64_t nativeBytes = 0;
    const std::uint64_t nativeStride = static_cast<std::uint64_t>(outW) * readChannels * sampleBytes;
    if (!MulOk(nativeStride, outH, nativeBytes) || !MulOk(static_cast<std::uint64_t>(outW) * outH, 16, pixelBytes) ||
        nativeBytes > options.maxOutputBytes ||
        (info.colorMode == PsdColorMode::Lab && pixelBytes > options.maxOutputBytes) ||
        nativeBytes > std::numeric_limits<std::size_t>::max()) {
        return Fail(std::move(img), PsdStatus::TooLarge, "PSD: document too large to decode");
    }

    Reader r(data);
    r.Seek(imageData + 2);
    // Row sources: per channel, per row (offset, length).
    std::vector<std::uint64_t> rowOffset;
    std::vector<std::uint32_t> rowLength;
    try {
        const std::uint64_t rows = static_cast<std::uint64_t>(readChannels) * info.height;
        rowOffset.resize(static_cast<std::size_t>(rows));
        rowLength.resize(static_cast<std::size_t>(rows));
        img.pixels.resize(static_cast<std::size_t>(nativeBytes));
    } catch (const std::bad_alloc&) {
        return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
    }

    if (info.compression == 0) {
        std::uint64_t planeBytes = 0;
        std::uint64_t allBytes = 0;
        if (!MulOk(rowBytes, info.height, planeBytes) || !MulOk(planeBytes, readChannels, allBytes) ||
            allBytes > r.Remaining()) {
            return Fail(std::move(img), PsdStatus::Corrupt, "PSD: truncated raw image data");
        }
        for (std::uint32_t c = 0; c < readChannels; ++c) {
            for (std::uint32_t y = 0; y < info.height; ++y) {
                const std::size_t i = static_cast<std::size_t>(c) * info.height + y;
                rowOffset[i] = r.Pos() + c * planeBytes + y * rowBytes;
                rowLength[i] = static_cast<std::uint32_t>(std::min<std::uint64_t>(rowBytes, 0xFFFFFFFFu));
            }
        }
    } else {
        const bool wide = info.version == 2;
        const std::uint64_t countBytes = wide ? 4 : 2;
        std::uint64_t tableEntries = 0;
        std::uint64_t tableBytes = 0;
        if (!MulOk(info.channels, info.height, tableEntries) || !MulOk(tableEntries, countBytes, tableBytes) ||
            tableBytes > r.Remaining()) {
            return Fail(std::move(img), PsdStatus::Corrupt, "PSD: truncated RLE byte counts");
        }
        const std::uint64_t tableStart = r.Pos();
        std::uint64_t cursor = tableStart + tableBytes;
        const std::uint64_t worst = rowBytes + (rowBytes + 127) / 128 + 16;  // PackBits worst case + slack
        for (std::uint64_t i = 0; i < tableEntries; ++i) {
            const std::uint8_t* p = r.At(tableStart + i * countBytes);
            const std::uint64_t len = wide ? ((static_cast<std::uint64_t>(p[0]) << 24) | (static_cast<std::uint64_t>(p[1]) << 16) |
                                              (static_cast<std::uint64_t>(p[2]) << 8) | p[3])
                                           : ((static_cast<std::uint64_t>(p[0]) << 8) | p[1]);
            if (len > data.size() - cursor || len > std::max<std::uint64_t>(worst, 2 * rowBytes + 64)) {
                return Fail(std::move(img), PsdStatus::Corrupt, "PSD: RLE row exceeds the file / row size");
            }
            // Rows of channels we do not read are validated too (they must fit in the file).
            if (i < rowOffset.size()) {
                rowOffset[static_cast<std::size_t>(i)] = cursor;
                rowLength[static_cast<std::size_t>(i)] = static_cast<std::uint32_t>(len);
            }
            cursor += len;
        }
    }

    std::vector<std::uint8_t> row(static_cast<std::size_t>(rowBytes));
    const std::size_t pxBytes = static_cast<std::size_t>(readChannels) * sampleBytes;
    for (std::uint32_t c = 0; c < readChannels; ++c) {
        for (std::uint32_t y = 0; y < info.height; ++y) {
            if ((y & 63u) == 0 && options.cancel.IsCancelled()) {
                return Fail(std::move(img), PsdStatus::Cancelled, "cancelled");
            }
            if (y % k != 0) {
                continue;  // RLE rows are independent: skipped rows cost nothing
            }
            const std::size_t i = static_cast<std::size_t>(c) * info.height + y;
            const std::uint8_t* src = r.At(rowOffset[i]);
            if (info.compression == 0) {
                std::memcpy(row.data(), src, row.size());
            } else {
                const std::size_t got = UnpackBits({src, rowLength[i]}, row);
                if (got < row.size()) {
                    std::memset(row.data() + got, 0, row.size() - got);  // tolerate short rows
                }
            }
            std::uint8_t* dst = img.pixels.data() + static_cast<std::size_t>(y / k) * nativeStride + c * sampleBytes;
            for (std::uint32_t x = 0; x < outW; ++x, dst += pxBytes) {
                const std::size_t sx = static_cast<std::size_t>(x) * k;
                switch (info.depth) {
                    case 1: dst[0] = ((row[sx >> 3] >> (7 - (sx & 7))) & 1u) != 0 ? 0 : 255; break;
                    case 8: dst[0] = row[sx]; break;
                    case 16: {
                        const auto v = static_cast<std::uint16_t>((row[2 * sx] << 8) | row[2 * sx + 1]);
                        std::memcpy(dst, &v, 2);
                        break;
                    }
                    case 32:
                    default: {
                        const std::uint32_t bits = (static_cast<std::uint32_t>(row[4 * sx]) << 24) |
                                                   (static_cast<std::uint32_t>(row[4 * sx + 1]) << 16) |
                                                   (static_cast<std::uint32_t>(row[4 * sx + 2]) << 8) |
                                                   static_cast<std::uint32_t>(row[4 * sx + 3]);
                        float f;
                        std::memcpy(&f, &bits, 4);
                        if (!std::isfinite(f)) {
                            f = 0.0f;
                        }
                        std::memcpy(dst, &f, 4);
                        break;
                    }
                }
            }
        }
    }

    img.width = outW;
    img.height = outH;
    img.hasAlpha = alpha;
    img.type = info.depth == 16 ? SampleType::U16 : info.depth == 32 ? SampleType::F32 : SampleType::U8;
    img.transfer = info.depth == 32 ? TransferFunction::Linear : TransferFunction::Srgb;
    img.stride = static_cast<std::size_t>(nativeStride);

    switch (info.colorMode) {
        case PsdColorMode::Rgb: img.model = ColorModel::Rgb; break;
        case PsdColorMode::Cmyk:
            img.model = ColorModel::Cmyk;
            img.cmykInverted = true;  // Photoshop stores 255 - ink
            break;
        case PsdColorMode::Indexed: {
            // Expand palette indices (and the transparent index) to RGB(A) 8-bit.
            const bool trns = info.transparentIndex >= 0 && info.transparentIndex < 256;
            const std::uint32_t outCh = 3u + (trns || alpha ? 1u : 0u);
            std::vector<std::uint8_t> rgb;
            try {
                rgb.resize(static_cast<std::size_t>(outW) * outH * outCh);
            } catch (const std::bad_alloc&) {
                return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
            }
            for (std::size_t p = 0, n = static_cast<std::size_t>(outW) * outH; p < n; ++p) {
                const std::uint8_t idx = img.pixels[p * readChannels];
                std::uint8_t* o = &rgb[p * outCh];
                o[0] = info.palette[idx];
                o[1] = info.palette[256u + idx];
                o[2] = info.palette[512u + idx];
                if (outCh == 4) {
                    std::uint8_t a = alpha ? img.pixels[p * readChannels + 1] : 255;
                    if (trns && idx == info.transparentIndex) {
                        a = 0;
                    }
                    o[3] = a;
                }
            }
            img.pixels.swap(rgb);
            img.model = ColorModel::Rgb;
            img.hasAlpha = outCh == 4;
            img.stride = static_cast<std::size_t>(outW) * outCh;
            break;
        }
        case PsdColorMode::Lab: {
            // CIE L*a*b* (D50) -> linear sRGB (D65, Bradford) floats.
            const std::uint32_t outCh = 3u + (alpha ? 1u : 0u);
            std::vector<std::uint8_t> out;
            try {
                out.resize(static_cast<std::size_t>(outW) * outH * outCh * 4);
            } catch (const std::bad_alloc&) {
                return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
            }
            const auto sample = [&](const std::uint8_t* p) -> float {  // normalised 0..1
                if (img.type == SampleType::U8) return static_cast<float>(*p) / 255.0f;
                if (img.type == SampleType::U16) {
                    std::uint16_t v;
                    std::memcpy(&v, p, 2);
                    return static_cast<float>(v) / 65535.0f;
                }
                float f;
                std::memcpy(&f, p, 4);
                return f;
            };
            for (std::size_t p = 0, n = static_cast<std::size_t>(outW) * outH; p < n; ++p) {
                const std::uint8_t* s = img.pixels.data() + p * pxBytes;
                const float L = sample(s) * 100.0f;
                const float a = sample(s + sampleBytes) * 255.0f - 128.0f;
                const float b = sample(s + 2 * sampleBytes) * 255.0f - 128.0f;
                const float fy = (L + 16.0f) / 116.0f;
                const float X = 0.9642f * LabFinv(fy + a / 500.0f);
                const float Y = LabFinv(fy);
                const float Z = 0.8249f * LabFinv(fy - b / 200.0f);
                float o[4];
                o[0] = 3.1338561f * X - 1.6168667f * Y - 0.4906146f * Z;
                o[1] = -0.9787684f * X + 1.9161415f * Y + 0.0334540f * Z;
                o[2] = 0.0719453f * X - 0.2289914f * Y + 1.4052427f * Z;
                o[3] = alpha ? sample(s + 3 * sampleBytes) : 1.0f;
                std::memcpy(&out[p * outCh * 4], o, outCh * 4);
            }
            img.pixels.swap(out);
            img.model = ColorModel::Rgb;
            img.type = SampleType::F32;
            img.transfer = TransferFunction::Linear;
            img.stride = static_cast<std::size_t>(outW) * outCh * 4;
            break;
        }
        case PsdColorMode::Bitmap:
        case PsdColorMode::Grayscale:
        case PsdColorMode::Duotone:
        default: img.model = ColorModel::Gray; break;
    }
    img.status = PsdStatus::Ok;
    if (!info.hasRealMergedData) {
        img.message = "PSD: saved without \"Maximize compatibility\" (composite may be blank)";
    }
    return img;
}

}  // namespace yaiv::core
