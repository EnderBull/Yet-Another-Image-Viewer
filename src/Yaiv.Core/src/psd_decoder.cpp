// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/psd_decoder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <system_error>
#include <thread>

#if defined(YAIV_HAVE_PSD_ZLIB)
#include <zlib.h>
#endif

#if defined(_MSC_VER) && defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/jpeg_metadata.h"

namespace yaiv::core {

namespace {

// This frame owns no C++ objects. The caller owns the decompression scratch buffer.
template <typename Work>
bool ReadMappedBand(const Work& read) {
#if defined(_MSC_VER) && defined(_WIN32)
    __try {
        read();
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
#else
    read();
#endif
    return true;
}

constexpr std::uint32_t kMaxPsdEdge = 30000;
constexpr std::uint32_t kMaxPsbEdge = 300000;
constexpr std::uint64_t kMaxInMemoryResourceBytes = 4ull << 20;
constexpr std::uint64_t kSparseReadSpanThreshold = 16ull << 20;
constexpr std::size_t kReadChunkBytes = 16ull << 20;

std::uint16_t ReadBe16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint32_t ReadBe32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::uint64_t ReadBe64(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint64_t>(ReadBe32(p)) << 32) | ReadBe32(p + 4);
}

class StreamReader {
public:
    explicit StreamReader(IByteSource& src) noexcept : src_(src), size_(src.Size()) {}
    std::uint64_t Pos() const noexcept { return pos_; }
    std::uint64_t Size() const noexcept { return size_; }
    std::uint64_t Remaining() const noexcept { return size_ - pos_; }
    bool Seek(std::uint64_t p) noexcept {
        if (p > size_) return false;
        pos_ = p;
        return true;
    }
    bool Skip(std::uint64_t n) noexcept {
        if (n > Remaining()) return false;
        pos_ += n;
        return true;
    }
    bool ReadBytes(void* dst, std::size_t n) {
        if (n > Remaining()) return false;
        if (n == 0) return true;
        if (!src_.Read(pos_, dst, n)) return false;
        pos_ += n;
        return true;
    }
    bool U8(std::uint8_t& v) { return ReadBytes(&v, 1); }
    bool U16(std::uint16_t& v) {
        std::uint8_t b[2];
        if (!ReadBytes(b, 2)) return false;
        v = ReadBe16(b);
        return true;
    }
    bool U32(std::uint32_t& v) {
        std::uint8_t b[4];
        if (!ReadBytes(b, 4)) return false;
        v = ReadBe32(b);
        return true;
    }
    bool U64(std::uint64_t& v) {
        std::uint8_t b[8];
        if (!ReadBytes(b, 8)) return false;
        v = ReadBe64(b);
        return true;
    }
    // Section length: 32-bit (PSD) or 64-bit (PSB, `wide`).
    bool Length(bool wide, std::uint64_t& v) {
        if (wide) return U64(v);
        std::uint32_t l = 0;
        if (!U32(l)) return false;
        v = l;
        return true;
    }

private:
    IByteSource& src_;
    std::uint64_t size_ = 0;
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
// `head` holds the first `headLen` bytes of a block whose total size is `fullLen`.
std::optional<std::int16_t> LayerCountOf(const std::uint8_t* head, std::size_t headLen, std::uint64_t fullLen,
                                         bool wide) noexcept {
    auto s16 = [](const std::uint8_t* q) { return static_cast<std::int16_t>(ReadBe16(q)); };
    const std::uint64_t prefix = wide ? 8 : 4;
    if (fullLen >= prefix + 2 && headLen >= prefix + 2) {
        std::uint64_t inner = 0;
        for (std::uint64_t i = 0; i < prefix; ++i) {
            inner = (inner << 8) | head[i];
        }
        if (inner + prefix <= fullLen && inner + prefix + 4 >= fullLen && inner >= 2) {
            return s16(head + prefix);
        }
    }
    if (fullLen >= 2 && headLen >= 2) {
        return s16(head);
    }
    return std::nullopt;
}

bool IsKnownResourceSig(const std::uint8_t* sig) noexcept {
    return std::memcmp(sig, "8BIM", 4) == 0 || std::memcmp(sig, "MeSa", 4) == 0 || std::memcmp(sig, "AgHg", 4) == 0 ||
           std::memcmp(sig, "PHUT", 4) == 0 || std::memcmp(sig, "DCSR", 4) == 0;
}

constexpr std::uint16_t kRgbThumbnail = 1036;
constexpr std::uint16_t kBgrThumbnail = 1033;
constexpr std::uint32_t kThumbnailHeaderSize = 28;

bool IsThumbnail(std::uint16_t id) noexcept {
    return id == kRgbThumbnail || id == kBgrThumbnail;
}

void ApplyResource(std::uint16_t id, const std::uint8_t* body, std::uint32_t size,
                   std::uint64_t offset, PsdInfo& info) {
    if (IsThumbnail(id) && size > kThumbnailHeaderSize && ReadBe32(body) == 1) {
        const auto jpegBytes = ReadBe32(body + 20);
        if (jpegBytes > 0 && jpegBytes <= size - kThumbnailHeaderSize) {
            info.thumbnails[id == kRgbThumbnail ? 0 : 1] = {offset + kThumbnailHeaderSize, jpegBytes};
        }
    } else if (id == 0x040F && size > 0 && info.icc.empty()) {
        info.icc.assign(body, body + size);
    } else if (id == 0x0422 && size >= 8 && info.orientation == 0) {
        info.orientation = ParseTiffOrientation(body, size);
    } else if (id == 0x0417 && size >= 2) {
        info.transparentIndex = (body[0] << 8) | body[1];
    } else if (id == 0x0421 && size >= 5) {
        info.hasRealMergedData = body[4] != 0;
    }
}

void ParseResourcesBuffer(std::span<const std::uint8_t> buf, std::uint64_t offset, PsdInfo& info) {
    std::size_t pos = 0;
    const std::size_t end = buf.size();
    for (int guard = 0; guard < 65536 && pos + 12 <= end; ++guard) {
        if (!IsKnownResourceSig(buf.data() + pos)) {
            break;
        }
        pos += 4;
        const std::uint16_t id = ReadBe16(buf.data() + pos);
        pos += 2;
        const std::uint8_t nameLen = buf[pos++];
        const std::size_t namePad = (static_cast<std::size_t>(nameLen) + 1) % 2 == 0 ? nameLen : nameLen + 1u;
        if (namePad + 4 > end - pos) {
            break;
        }
        pos += namePad;
        const std::uint32_t size = ReadBe32(buf.data() + pos);
        pos += 4;
        if (size > end - pos) {
            break;
        }
        ApplyResource(id, buf.data() + pos, size, offset + pos, info);
        const std::size_t padded = static_cast<std::size_t>(size) + (size & 1u);
        pos += std::min(padded, end - pos);
    }
}

void ParseResourcesStream(StreamReader& r, std::uint64_t resEnd, PsdInfo& info) {
    std::vector<std::uint8_t> scratch;
    for (int guard = 0; guard < 65536 && r.Pos() + 12 <= resEnd; ++guard) {
        std::uint8_t hdr[7];
        if (!r.ReadBytes(hdr, sizeof(hdr)) || !IsKnownResourceSig(hdr)) {
            break;
        }
        const std::uint16_t id = ReadBe16(hdr + 4);
        const std::uint8_t nameLen = hdr[6];
        const std::uint64_t namePad = (static_cast<std::uint64_t>(nameLen) + 1) % 2 == 0 ? nameLen : nameLen + 1u;
        std::uint32_t size = 0;
        if (namePad > resEnd - r.Pos() || !r.Skip(namePad) || !r.U32(size) || size > resEnd - r.Pos()) {
            break;
        }
        const bool wanted = (id == 0x040F && size > 0 && info.icc.empty()) ||
                            (id == 0x0422 && size >= 8 && info.orientation == 0) ||
                            (id == 0x0417 && size >= 2) || (id == 0x0421 && size >= 5) ||
                            (IsThumbnail(id) && size > kThumbnailHeaderSize);
        const std::uint64_t padded = static_cast<std::uint64_t>(size) + (size & 1u);
        const std::uint64_t nextPos = r.Pos() + std::min<std::uint64_t>(padded, resEnd - r.Pos());
        const auto readSize = IsThumbnail(id) ? kThumbnailHeaderSize : size;
        if (wanted && readSize <= (16u << 20)) {
            const auto offset = r.Pos();
            scratch.resize(readSize);
            if (!r.ReadBytes(scratch.data(), readSize)) {
                break;
            }
            ApplyResource(id, scratch.data(), size, offset, info);
        }
        if (!r.Seek(nextPos)) {
            break;
        }
    }
}

PsdStatus ParseSections(IByteSource& src, PsdInfo& info, std::uint64_t& imageData, std::string& message) {
    StreamReader r(src);
    std::uint8_t hdr[26];
    if (r.Size() < sizeof(hdr) || !r.ReadBytes(hdr, sizeof(hdr)) || std::memcmp(hdr, "8BPS", 4) != 0) {
        return PsdStatus::NotPsd;
    }
    const std::uint16_t version = ReadBe16(hdr + 4);
    if (version != 1 && version != 2) {
        return PsdStatus::NotPsd;
    }
    const std::uint16_t channels = ReadBe16(hdr + 12);
    const std::uint32_t height = ReadBe32(hdr + 14);
    const std::uint32_t width = ReadBe32(hdr + 18);
    const std::uint16_t depth = ReadBe16(hdr + 22);
    const std::uint16_t mode = ReadBe16(hdr + 24);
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
    const std::uint64_t colorEnd = r.Pos() + colorLen;
    if (info.colorMode == PsdColorMode::Indexed && colorLen >= 768) {
        info.palette.resize(768);
        if (!r.ReadBytes(info.palette.data(), 768)) {
            message = "PSD: truncated colour mode data";
            return PsdStatus::Corrupt;
        }
    }
    r.Seek(colorEnd);

    // Section 3: image resources.
    std::uint32_t resLen = 0;
    if (!r.U32(resLen) || resLen > r.Remaining()) {
        message = "PSD: truncated image resources";
        return PsdStatus::Corrupt;
    }
    const std::uint64_t resEnd = r.Pos() + resLen;
    if (resLen > 0) {
        if (resLen <= kMaxInMemoryResourceBytes) {
            std::vector<std::uint8_t> resBuf(resLen);
            if (!r.ReadBytes(resBuf.data(), resLen)) {
                message = "PSD: truncated image resources";
                return PsdStatus::Corrupt;
            }
            ParseResourcesBuffer(resBuf, resEnd - resLen, info);
        } else {
            ParseResourcesStream(r, resEnd, info);
        }
    }
    r.Seek(resEnd);

    // Section 4: layer and mask information (skip layer payloads via seek; only
    // the signed layer count matters for composite transparency).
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
            std::uint8_t cnt[2];
            if (r.ReadBytes(cnt, 2)) {
                count = LayerCountOf(cnt, 2, 2, false);
            }
        }
        r.Seek(layerInfoEnd);
        // Global layer mask info.
        std::uint32_t globalMaskLen = 0;
        if (r.Pos() + 4 <= layerMaskEnd && r.U32(globalMaskLen) && globalMaskLen <= layerMaskEnd - r.Pos()) {
            r.Skip(globalMaskLen);
            // Additional layer information: 16 / 32-bit documents keep their layers in Lr16 / Lr32.
            for (int guard = 0; guard < 4096 && !count && r.Pos() + 12 <= layerMaskEnd; ++guard) {
                std::uint8_t tag[8];
                if (!r.ReadBytes(tag, sizeof(tag))) {
                    break;
                }
                if (std::memcmp(tag, "8BIM", 4) != 0 && std::memcmp(tag, "8B64", 4) != 0) {
                    break;
                }
                const std::uint8_t* key = tag + 4;
                std::uint64_t blockLen = 0;
                if (!r.Length(wide && WideKey(key), blockLen) || blockLen > layerMaskEnd - r.Pos()) {
                    break;
                }
                const std::uint64_t nextBlock = r.Pos() + blockLen;
                if (std::memcmp(key, "Lr16", 4) == 0 || std::memcmp(key, "Lr32", 4) == 0 ||
                    std::memcmp(key, "Layr", 4) == 0) {
                    const std::size_t headLen = static_cast<std::size_t>(std::min<std::uint64_t>(blockLen, 10u));
                    std::uint8_t head[10];
                    if (headLen >= 2 && r.ReadBytes(head, headLen)) {
                        count = LayerCountOf(head, headLen, blockLen, wide);
                    }
                }
                r.Seek(nextBlock);
            }
        }
        if (count && *count < 0) {
            info.mergedTransparency = true;
        }
    }
    r.Seek(layerMaskEnd);
    imageData = r.Pos();
    if (!info.hasRealMergedData || info.colorMode == PsdColorMode::Multichannel || r.Remaining() == 0) {
        message = "PSD: no displayable composite";
        return PsdStatus::NoComposite;
    }
    if (r.Remaining() < 2) {
        message = "PSD: missing image data";
        return PsdStatus::Corrupt;
    }
    std::uint16_t compression = 0;
    if (!r.U16(compression)) {
        message = "PSD: missing image data";
        return PsdStatus::Corrupt;
    }
    info.compression = compression;
    return PsdStatus::Ok;
}

void ScatterChannelRow(const std::uint8_t* row, std::uint8_t* dst, std::uint32_t outW, std::uint32_t k,
                       std::uint16_t depth, std::size_t pxBytes) noexcept {
    if (k == 1) {
        switch (depth) {
            case 8:
                for (std::uint32_t x = 0; x < outW; ++x, dst += pxBytes) {
                    dst[0] = row[x];
                }
                return;
            case 16:
                for (std::uint32_t x = 0; x < outW; ++x, dst += pxBytes) {
                    const std::uint16_t v = ReadBe16(row + static_cast<std::size_t>(x) * 2);
                    std::memcpy(dst, &v, 2);
                }
                return;
            case 1:
                for (std::uint32_t x = 0; x < outW; ++x, dst += pxBytes) {
                    dst[0] = ((row[x >> 3] >> (7 - (x & 7))) & 1u) != 0 ? 0 : 255;
                }
                return;
            case 32:
            default:
                for (std::uint32_t x = 0; x < outW; ++x, dst += pxBytes) {
                    const std::uint32_t bits = ReadBe32(row + static_cast<std::size_t>(x) * 4);
                    float f;
                    std::memcpy(&f, &bits, 4);
                    if (!std::isfinite(f)) {
                        f = 0.0f;
                    }
                    std::memcpy(dst, &f, 4);
                }
                return;
        }
    }
    for (std::uint32_t x = 0; x < outW; ++x, dst += pxBytes) {
        const std::size_t sx = static_cast<std::size_t>(x) * k;
        switch (depth) {
            case 1: dst[0] = ((row[sx >> 3] >> (7 - (sx & 7))) & 1u) != 0 ? 0 : 255; break;
            case 8: dst[0] = row[sx]; break;
            case 16: {
                const std::uint16_t v = ReadBe16(row + 2 * sx);
                std::memcpy(dst, &v, 2);
                break;
            }
            case 32:
            default: {
                const std::uint32_t bits = ReadBe32(row + 4 * sx);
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

bool ReadRangeChunked(IByteSource& src, std::uint64_t offset, std::uint8_t* dst, std::size_t n,
                      CancellationToken cancel, bool& cancelled) {
    std::size_t done = 0;
    while (done < n) {
        if (cancel.IsCancelled()) {
            cancelled = true;
            return false;
        }
        const std::size_t chunk = std::min(kReadChunkBytes, n - done);
        if (!src.Read(offset + done, dst + done, chunk)) {
            return false;
        }
        done += chunk;
    }
    return true;
}

bool MulOk(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
        return false;
    }
    out = a * b;
    return true;
}

#if defined(YAIV_HAVE_PSD_ZLIB)
class PsdZipStream {
public:
    PsdZipStream(IByteSource& source, std::uint64_t offset)
        : source_(source), offset_(offset), initStatus_(inflateInit(&stream_)) {}
    ~PsdZipStream() {
        if (initStatus_ == Z_OK) {
            inflateEnd(&stream_);
        }
    }
    PsdZipStream(const PsdZipStream&) = delete;
    PsdZipStream& operator=(const PsdZipStream&) = delete;

    int InitStatus() const noexcept { return initStatus_; }

    bool Read(std::span<std::uint8_t> output) {
        if (ended_ || output.size() > std::numeric_limits<uInt>::max()) {
            return false;
        }
        stream_.next_out = output.data();
        stream_.avail_out = static_cast<uInt>(output.size());
        while (stream_.avail_out != 0) {
            if (stream_.avail_in == 0 && offset_ < source_.Size()) {
                const auto count = static_cast<std::size_t>(
                    std::min<std::uint64_t>(input_.size(), source_.Size() - offset_));
                if (!source_.Read(offset_, input_.data(), count)) {
                    return false;
                }
                offset_ += count;
                stream_.next_in = input_.data();
                stream_.avail_in = static_cast<uInt>(count);
            }
            const int status = inflate(&stream_, Z_NO_FLUSH);
            if (status == Z_STREAM_END) {
                ended_ = true;
                break;
            }
            if (status != Z_OK) {
                return false;
            }
        }
        return stream_.avail_out == 0;
    }

    bool Finished() {
        std::uint8_t extra = 0;
        return ended_ || (!Read({&extra, 1}) && ended_);
    }

private:
    IByteSource& source_;
    std::uint64_t offset_;
    std::array<std::uint8_t, 64u << 10> input_{};
    z_stream stream_{};
    int initStatus_;
    bool ended_ = false;
};

void UndoZipPrediction(std::span<std::uint8_t> row, std::span<std::uint8_t> unshuffled, std::uint16_t depth) {
    if (depth == 16) {
        std::uint16_t value = 0;
        for (std::size_t x = 0; x < row.size(); x += 2) {
            value = static_cast<std::uint16_t>(value + ReadBe16(row.data() + x));
            row[x] = static_cast<std::uint8_t>(value >> 8u);
            row[x + 1] = static_cast<std::uint8_t>(value);
        }
        return;
    }
    for (std::size_t x = 1; x < row.size(); ++x) {
        row[x] = static_cast<std::uint8_t>(row[x] + row[x - 1]);
    }
    if (depth == 32) {
        const std::size_t width = row.size() / 4;
        for (std::size_t x = 0; x < width; ++x) {
            for (std::size_t byte = 0; byte < 4; ++byte) {
                unshuffled[4 * x + byte] = row[byte * width + x];
            }
        }
    }
}

PsdStatus ReadZipComposite(IByteSource& source, std::uint64_t offset, PsdImage& img, std::uint64_t rowBytes,
                           std::uint32_t channels, std::uint32_t decimation, CancellationToken cancel) {
    const PsdInfo& info = img.info;
    const bool predicted = info.compression == 3;
    if (predicted && info.depth == 1) {
        return PsdStatus::Unsupported;
    }
    // A ZIP stream must visit even downsampled-away rows and unused channels.
    constexpr std::uint64_t maxInflatedBytes = 16ull << 30;
    if (rowBytes > maxInflatedBytes / info.channels / info.height) {
        return PsdStatus::TooLarge;
    }
    const std::size_t bytesPerSample = info.depth == 32 ? 4u : info.depth == 16 ? 2u : 1u;
    const std::size_t bytesPerPixel = channels * bytesPerSample;
    PsdZipStream input(source, offset);
    if (input.InitStatus() != Z_OK) {
        return input.InitStatus() == Z_MEM_ERROR ? PsdStatus::OutOfMemory : PsdStatus::Corrupt;
    }
    try {
        std::vector<std::uint8_t> row(static_cast<std::size_t>(rowBytes));
        std::vector<std::uint8_t> unshuffled(predicted && info.depth == 32 ? row.size() : 0);
        for (std::uint32_t channel = 0; channel < info.channels; ++channel) {
            for (std::uint32_t y = 0; y < info.height; ++y) {
                if (cancel.IsCancelled()) {
                    return PsdStatus::Cancelled;
                }
                if (!input.Read(row)) {
                    return PsdStatus::Corrupt;
                }
                if (channel >= channels || y % decimation != 0) {
                    continue;
                }
                if (predicted) {
                    UndoZipPrediction(row, unshuffled, info.depth);
                }
                const auto* pixels = unshuffled.empty() ? row.data() : unshuffled.data();
                auto* dst = img.pixels.data() + (y / decimation) * img.stride + channel * bytesPerSample;
                ScatterChannelRow(pixels, dst, img.width, decimation, info.depth, bytesPerPixel);
            }
        }
        return input.Finished() ? PsdStatus::Ok : PsdStatus::Corrupt;
    } catch (const std::bad_alloc&) {
        return PsdStatus::OutOfMemory;
    }
}
#endif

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

std::optional<PsdInfo> ParsePsdInfo(IByteSource& source) {
    PsdInfo info;
    std::uint64_t imageData = 0;
    std::string message;
    const auto status = ParseSections(source, info, imageData, message);
    if (status != PsdStatus::Ok && status != PsdStatus::NoComposite) {
        return std::nullopt;
    }
    return info;
}

std::optional<PsdInfo> ParsePsdInfo(std::span<const std::uint8_t> data) {
    MemoryByteSource src(std::as_bytes(data));
    return ParsePsdInfo(src);
}

PsdImage DecodePsd(std::span<const std::uint8_t> data, const PsdDecodeOptions& options) {
    MemoryByteSource src(std::as_bytes(data));
    return DecodePsd(src, options);
}

PsdImage DecodePsd(IByteSource& source, const PsdDecodeOptions& options) {
    PsdImage img;
    std::uint64_t imageData = 0;
    const PsdStatus parsed = ParseSections(source, img.info, imageData, img.message);
    if (parsed != PsdStatus::Ok) {
        img.status = parsed;
        return img;
    }
    const PsdInfo& info = img.info;
    if (info.compression > 3) {
        return Fail(std::move(img), PsdStatus::Unsupported, "PSD: unknown composite compression");
    }
#if !defined(YAIV_HAVE_PSD_ZLIB)
    if (info.compression >= 2) {
        return Fail(std::move(img), PsdStatus::Unsupported, "PSD: ZIP support is unavailable in this build");
    }
#endif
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
    std::uint32_t reqK = options.decimation;
    if (reqK == 0) {
        reqK = 1;
        if (options.targetBoxWidth > 0 && options.targetBoxHeight > 0) {
            std::uint32_t boxW = options.targetBoxWidth;
            std::uint32_t boxH = options.targetBoxHeight;
            if (options.applyExifOrientation && OrientationSwapsAxes(info.orientation)) {
                std::swap(boxW, boxH);
            }
            // Aspect-fit box size so portrait / square documents decimate along
            // their constraining edge instead of decoding 2-4x extra pixels.
            const auto [fitW, fitH] = FitWithin(info.width, info.height, boxW, boxH);
            reqK = std::max(1u, std::min(info.width / std::max(1u, fitW), info.height / std::max(1u, fitH)));
        }
    }
    const std::uint32_t k = std::clamp<std::uint32_t>(reqK, 1u, 64u);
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

    const std::uint64_t fileSize = source.Size();
    const std::uint64_t dataStart = imageData + 2;
    const std::uint64_t remaining = fileSize > dataStart ? fileSize - dataStart : 0;
    const std::size_t pxBytes = static_cast<std::size_t>(readChannels) * sampleBytes;
    img.width = outW;
    img.height = outH;
    img.stride = static_cast<std::size_t>(nativeStride);
    try {
        img.pixels.resize(static_cast<std::size_t>(nativeBytes));
    } catch (const std::bad_alloc&) {
        return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
    }

#if defined(YAIV_HAVE_PSD_ZLIB)
    if (info.compression >= 2) {
        const PsdStatus status = ReadZipComposite(source, dataStart, img, rowBytes, readChannels, k, options.cancel);
        if (status != PsdStatus::Ok) {
            return Fail(std::move(img), status, "PSD: unable to read ZIP composite");
        }
    } else
#endif
    {
        // Row sources: per channel, per row (file offset, byte length).
        std::vector<std::uint64_t> rowOffset;
        std::vector<std::uint32_t> rowLength;
        try {
            const std::uint64_t rows = static_cast<std::uint64_t>(readChannels) * info.height;
            rowOffset.resize(static_cast<std::size_t>(rows));
            rowLength.resize(static_cast<std::size_t>(rows));
        } catch (const std::bad_alloc&) {
            return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
        }

        std::uint64_t minOff = fileSize;
        std::uint64_t maxEnd = 0;
        if (info.compression == 0) {
            std::uint64_t planeBytes = 0;
            std::uint64_t allBytes = 0;
            if (!MulOk(rowBytes, info.height, planeBytes) || !MulOk(planeBytes, readChannels, allBytes) ||
                allBytes > remaining) {
                return Fail(std::move(img), PsdStatus::Corrupt, "PSD: truncated raw image data");
            }
            minOff = dataStart;
            maxEnd = dataStart + allBytes;
            for (std::uint32_t c = 0; c < readChannels; ++c) {
                for (std::uint32_t y = 0; y < info.height; ++y) {
                    const std::size_t i = static_cast<std::size_t>(c) * info.height + y;
                    rowOffset[i] = dataStart + c * planeBytes + y * rowBytes;
                    rowLength[i] = static_cast<std::uint32_t>(std::min<std::uint64_t>(rowBytes, 0xFFFFFFFFu));
                }
            }
        } else {
            const bool wide = info.version == 2;
            const std::uint64_t countBytes = wide ? 4 : 2;
            std::uint64_t tableEntries = 0;
            std::uint64_t tableBytes = 0;
            if (!MulOk(info.channels, info.height, tableEntries) || !MulOk(tableEntries, countBytes, tableBytes) ||
                tableBytes > remaining || tableBytes > std::numeric_limits<std::size_t>::max()) {
                return Fail(std::move(img), PsdStatus::Corrupt, "PSD: truncated RLE byte counts");
            }
            std::vector<std::uint8_t> tableBuf;
            try {
                tableBuf.resize(static_cast<std::size_t>(tableBytes));
            } catch (const std::bad_alloc&) {
                return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
            }
            bool cancelled = false;
            if (!ReadRangeChunked(source, dataStart, tableBuf.data(), tableBuf.size(), options.cancel, cancelled)) {
                return Fail(std::move(img), cancelled ? PsdStatus::Cancelled : PsdStatus::Corrupt,
                            cancelled ? "cancelled" : "PSD: truncated RLE byte counts");
            }
            std::uint64_t cursor = dataStart + tableBytes;
            const std::uint64_t worst = rowBytes + (rowBytes + 127) / 128 + 16;  // PackBits worst case + slack
            for (std::uint64_t i = 0; i < tableEntries; ++i) {
                const std::uint8_t* p = tableBuf.data() + static_cast<std::size_t>(i * countBytes);
                const std::uint64_t len = wide ? ReadBe32(p) : ReadBe16(p);
                if (len > fileSize - cursor || len > std::max<std::uint64_t>(worst, 2 * rowBytes + 64)) {
                    return Fail(std::move(img), PsdStatus::Corrupt, "PSD: RLE row exceeds the file / row size");
                }
                // Rows of channels we do not read are validated too (they must fit in the file).
                if (i < rowOffset.size()) {
                    rowOffset[static_cast<std::size_t>(i)] = cursor;
                    rowLength[static_cast<std::size_t>(i)] = static_cast<std::uint32_t>(len);
                    if (len > 0) {
                        minOff = std::min(minOff, cursor);
                        maxEnd = std::max(maxEnd, cursor + len);
                    }
                }
                cursor += len;
            }
        }

        const std::uint64_t neededSpan = maxEnd > minOff ? maxEnd - minOff : 0;
        std::uint64_t sampledBytes = 0;
        for (std::uint32_t c = 0; c < readChannels; ++c) {
            for (std::uint32_t oy = 0; oy < outH; ++oy) {
                sampledBytes += rowLength[static_cast<std::size_t>(c) * info.height + static_cast<std::size_t>(oy) * k];
            }
        }

        const std::span<const std::uint8_t> mapped = source.MappedData();
        const bool hasMapped = !mapped.empty() && mapped.size() >= fileSize;
        const bool useSparseRead = !hasMapped && k >= 2 && neededSpan > kSparseReadSpanThreshold && sampledBytes * 2 < neededSpan;

        if (useSparseRead) {
            // Huge decimated preview without mmap: seek and read only the sampled
            // rows, channel by channel so disk offsets advance strictly forward.
            std::vector<std::uint8_t> row;
            std::vector<std::uint8_t> packed;
            try {
                row.resize(static_cast<std::size_t>(rowBytes));
            } catch (const std::bad_alloc&) {
                return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
            }
            for (std::uint32_t c = 0; c < readChannels; ++c) {
                for (std::uint32_t oy = 0; oy < outH; ++oy) {
                    if ((oy & 31u) == 0 && options.cancel.IsCancelled()) {
                        return Fail(std::move(img), PsdStatus::Cancelled, "cancelled");
                    }
                    const std::uint32_t y = oy * k;
                    const std::size_t i = static_cast<std::size_t>(c) * info.height + y;
                    const std::uint32_t len = rowLength[i];
                    if (info.compression == 0) {
                        if (!source.Read(rowOffset[i], row.data(), row.size())) {
                            return Fail(std::move(img), PsdStatus::Corrupt, "PSD: read error in raw composite");
                        }
                    } else {
                        if (packed.size() < len) {
                            try {
                                packed.resize(len);
                            } catch (const std::bad_alloc&) {
                                return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
                            }
                        }
                        if (len > 0 && !source.Read(rowOffset[i], packed.data(), len)) {
                            return Fail(std::move(img), PsdStatus::Corrupt, "PSD: read error in RLE composite");
                        }
                        const std::size_t got = UnpackBits({packed.data(), len}, row);
                        if (got < row.size()) {
                            std::memset(row.data() + got, 0, row.size() - got);
                        }
                    }
                    std::uint8_t* dst = img.pixels.data() + static_cast<std::size_t>(oy) * nativeStride + c * sampleBytes;
                    ScatterChannelRow(row.data(), dst, outW, k, info.depth, pxBytes);
                }
            }
        } else {
            // Either zero-copy direct read from OS memory-mapped file (touching only
            // the sampled rows in Section 5 — zero compData allocation, zero layer
            // pages faulted) or a single sequential chunked read of Section 5.
            std::vector<std::uint8_t> compData;
            const std::uint8_t* dataBase = nullptr;
            std::uint64_t dataBaseOffset = 0;
            if (hasMapped) {
                dataBase = mapped.data();
                dataBaseOffset = 0;
            } else if (neededSpan > 0) {
                if (neededSpan > std::numeric_limits<std::size_t>::max()) {
                    return Fail(std::move(img), PsdStatus::TooLarge, "PSD: composite image too large");
                }
                try {
                    compData.resize(static_cast<std::size_t>(neededSpan));
                } catch (const std::bad_alloc&) {
                    return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
                }
                bool cancelled = false;
                if (!ReadRangeChunked(source, minOff, compData.data(), compData.size(), options.cancel, cancelled)) {
                    return Fail(std::move(img), cancelled ? PsdStatus::Cancelled : PsdStatus::Corrupt,
                                cancelled ? "cancelled" : "PSD: truncated composite image data");
                }
                dataBase = compData.data();
                dataBaseOffset = minOff;
            }

            std::atomic<bool> cancelled{false};
            std::atomic<bool> oom{false};
            std::atomic<bool> ioFailed{false};
            const bool fastRawRgb16 = info.compression == 0 && readChannels == 3 && info.depth == 16;
            const bool fastRawRgb8 = info.compression == 0 && readChannels == 3 && info.depth == 8;
            auto decodeBand = [&](std::uint32_t oyBegin, std::uint32_t oyEnd) {
                try {
                    std::vector<std::uint8_t> row;
                    if (info.compression != 0) {
                        row.resize(static_cast<std::size_t>(rowBytes));
                    }
                    const auto read = [&] {
                        for (std::uint32_t oy = oyBegin; oy < oyEnd; ++oy) {
                            if ((oy & 63u) == 0 && options.cancel.IsCancelled()) {
                                cancelled.store(true, std::memory_order_relaxed);
                                return;
                            }
                            if ((oy & 63u) == 0 && ioFailed.load(std::memory_order_relaxed)) {
                                return;
                            }
                            const std::uint32_t y = oy * k;
                            std::uint8_t* rowDst = img.pixels.data() + static_cast<std::size_t>(oy) * nativeStride;
                            if (fastRawRgb16) {
                                const std::uint8_t* pR = dataBase + static_cast<std::size_t>(rowOffset[y] - dataBaseOffset);
                                const std::uint8_t* pG =
                                    dataBase + static_cast<std::size_t>(rowOffset[static_cast<std::size_t>(info.height) + y] - dataBaseOffset);
                                const std::uint8_t* pB =
                                    dataBase + static_cast<std::size_t>(rowOffset[static_cast<std::size_t>(info.height) * 2 + y] - dataBaseOffset);
                                auto* d16 = reinterpret_cast<std::uint16_t*>(rowDst);
                                const std::size_t step = static_cast<std::size_t>(k) * 2;
                                for (std::uint32_t x = 0; x < outW; ++x, pR += step, pG += step, pB += step, d16 += 3) {
                                    d16[0] = ReadBe16(pR);
                                    d16[1] = ReadBe16(pG);
                                    d16[2] = ReadBe16(pB);
                                }
                                continue;
                            }
                            if (fastRawRgb8) {
                                const std::uint8_t* pR = dataBase + static_cast<std::size_t>(rowOffset[y] - dataBaseOffset);
                                const std::uint8_t* pG =
                                    dataBase + static_cast<std::size_t>(rowOffset[static_cast<std::size_t>(info.height) + y] - dataBaseOffset);
                                const std::uint8_t* pB =
                                    dataBase + static_cast<std::size_t>(rowOffset[static_cast<std::size_t>(info.height) * 2 + y] - dataBaseOffset);
                                std::uint8_t* d8 = rowDst;
                                for (std::uint32_t x = 0; x < outW; ++x, pR += k, pG += k, pB += k, d8 += 3) {
                                    d8[0] = *pR;
                                    d8[1] = *pG;
                                    d8[2] = *pB;
                                }
                                continue;
                            }
                            for (std::uint32_t c = 0; c < readChannels; ++c) {
                                const std::size_t i = static_cast<std::size_t>(c) * info.height + y;
                                const std::uint32_t len = rowLength[i];
                                const std::uint8_t* src = len > 0 ? dataBase + static_cast<std::size_t>(rowOffset[i] - dataBaseOffset) : nullptr;
                                if (info.compression == 0) {
                                    ScatterChannelRow(src, rowDst + c * sampleBytes, outW, k, info.depth, pxBytes);
                                } else {
                                    const std::size_t got = len > 0 ? UnpackBits({src, len}, row) : 0u;
                                    if (got < row.size()) {
                                        std::memset(row.data() + got, 0, row.size() - got);  // tolerate short rows
                                    }
                                    ScatterChannelRow(row.data(), rowDst + c * sampleBytes, outW, k, info.depth, pxBytes);
                                }
                            }
                        }
                    };
                    if (hasMapped) {
                        if (!ReadMappedBand(read)) {
                            ioFailed.store(true, std::memory_order_relaxed);
                        }
                    } else {
                        read();
                    }
                } catch (const std::bad_alloc&) {
                    oom.store(true, std::memory_order_relaxed);
                }
            };

            const std::uint64_t totalOutPixels = static_cast<std::uint64_t>(outW) * outH;
            const unsigned hw = ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency());
            const unsigned threads = (totalOutPixels >= 500'000 && outH >= 64 && hw >= 2) ? std::min<unsigned>(8u, hw) : 1u;
            {
                const auto boundary = [&](unsigned i) {
                    return static_cast<std::uint32_t>(static_cast<std::uint64_t>(outH) * i / threads);
                };
                std::array<std::jthread, 7> workers;
                unsigned next = 1;
                try {
                    for (; next < threads; ++next) {
                        workers[next - 1] = std::jthread(decodeBand, boundary(next), boundary(next + 1));
                    }
                } catch (const std::system_error&) {
                    // Complete unstarted bands on this thread.
                } catch (const std::bad_alloc&) {
                }
                decodeBand(0, boundary(1));
                if (next < threads) {
                    decodeBand(boundary(next), outH);
                }
            }
            if (ioFailed.load(std::memory_order_relaxed)) {
                return Fail(std::move(img), PsdStatus::Corrupt, "PSD: I/O error reading mapped file");
            }
            if (oom.load(std::memory_order_relaxed)) {
                return Fail(std::move(img), PsdStatus::OutOfMemory, "PSD: out of memory");
            }
            if (cancelled.load(std::memory_order_relaxed)) {
                return Fail(std::move(img), PsdStatus::Cancelled, "cancelled");
            }
        }

    }
    img.hasAlpha = alpha;
    img.type = info.depth == 16 ? SampleType::U16 : info.depth == 32 ? SampleType::F32 : SampleType::U8;
    img.transfer = info.depth == 32 ? TransferFunction::Linear : TransferFunction::Srgb;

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
    return img;
}

}  // namespace yaiv::core
