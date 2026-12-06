// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/webp_container.h"

#include <algorithm>
#include <cstring>

namespace yaiv::core {

namespace {

std::uint32_t Le24(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16);
}

std::uint32_t Le32(const std::uint8_t* p) noexcept {
    return Le24(p) | (static_cast<std::uint32_t>(p[3]) << 24);
}

bool Is(const std::uint8_t* p, const char (&fourcc)[5]) noexcept {
    return std::memcmp(p, fourcc, 4) == 0;
}

void PutLe24(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
}

void PutLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    PutLe24(out, v);
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
}

void PutChunk(std::vector<std::uint8_t>& out, const std::uint8_t* fourcc, const std::uint8_t* payload,
              std::uint32_t size) {
    out.insert(out.end(), fourcc, fourcc + 4);
    PutLe32(out, size);
    out.insert(out.end(), payload, payload + size);
    if ((size & 1u) != 0) {
        out.push_back(0);
    }
}

struct Chunk {
    const std::uint8_t* fourcc;
    const std::uint8_t* payload;
    std::uint32_t size;
};

// Iterates RIFF sub-chunks in [begin, begin + size). Stops at malformed data.
template <typename Fn>
bool ForEachChunk(const std::uint8_t* begin, std::size_t size, Fn&& fn) {
    std::size_t pos = 0;
    while (pos + 8 <= size) {
        const std::uint32_t chunkSize = Le32(begin + pos + 4);
        if (chunkSize > size - pos - 8) {
            return false;
        }
        if (!fn(Chunk{begin + pos, begin + pos + 8, chunkSize})) {
            return true;
        }
        pos += 8 + static_cast<std::size_t>(chunkSize) + (chunkSize & 1u);
    }
    return true;
}

}  // namespace

std::optional<WebPContainerInfo> ParseWebPContainer(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 12 || !Is(data, "RIFF") || !Is(data + 8, "WEBP")) {
        return std::nullopt;
    }
    const std::uint32_t riffSize = Le32(data + 4);
    // Tolerate a RIFF size larger than the file (truncated downloads): use what is there.
    const std::size_t end = std::min<std::size_t>(size, static_cast<std::size_t>(riffSize) + 8u);
    if (end < 12) {
        return std::nullopt;
    }

    WebPContainerInfo info;
    bool haveVp8x = false;
    bool malformed = false;
    const bool walked = ForEachChunk(data + 12, end - 12, [&](const Chunk& c) {
        if (Is(c.fourcc, "VP8X")) {
            if (c.size < 10) {
                malformed = true;
                return false;
            }
            haveVp8x = true;
            const std::uint8_t flags = c.payload[0];
            info.animated = (flags & 0x02) != 0;
            info.hasAlpha = (flags & 0x10) != 0;
            info.canvasWidth = Le24(c.payload + 4) + 1;
            info.canvasHeight = Le24(c.payload + 7) + 1;
        } else if (Is(c.fourcc, "ANIM")) {
            if (c.size < 6) {
                malformed = true;
                return false;
            }
            info.backgroundBgra = Le32(c.payload);
            info.loopCount = static_cast<std::uint32_t>(c.payload[4] | (c.payload[5] << 8));
        } else if (Is(c.fourcc, "ANMF")) {
            if (c.size < 16) {
                malformed = true;
                return false;
            }
            WebPFrameInfo f;
            f.x = Le24(c.payload) * 2;
            f.y = Le24(c.payload + 3) * 2;
            f.width = Le24(c.payload + 6) + 1;
            f.height = Le24(c.payload + 9) + 1;
            f.durationMs = Le24(c.payload + 12);
            const std::uint8_t bits = c.payload[15];
            f.blend = (bits & 0x02) == 0;
            f.disposeToBackground = (bits & 0x01) != 0;
            f.dataOffset = static_cast<std::size_t>(c.payload + 16 - data);
            f.dataSize = c.size - 16;
            info.frames.push_back(f);
        } else if (!haveVp8x && (Is(c.fourcc, "VP8 ") || Is(c.fourcc, "VP8L"))) {
            // Simple (lossy / lossless) still file: dimensions are in the bitstream.
            if (Is(c.fourcc, "VP8L") && c.size >= 5 && c.payload[0] == 0x2F) {
                const std::uint32_t bits = Le32(c.payload + 1);
                info.canvasWidth = (bits & 0x3FFF) + 1;
                info.canvasHeight = ((bits >> 14) & 0x3FFF) + 1;
                info.hasAlpha = ((bits >> 28) & 1u) != 0;
            } else if (Is(c.fourcc, "VP8 ") && c.size >= 10) {
                info.canvasWidth = static_cast<std::uint32_t>(c.payload[6] | (c.payload[7] << 8)) & 0x3FFF;
                info.canvasHeight = static_cast<std::uint32_t>(c.payload[8] | (c.payload[9] << 8)) & 0x3FFF;
            }
            return false;
        }
        return true;
    });
    if (!walked || malformed) {
        return std::nullopt;
    }
    if (info.animated) {
        if (info.frames.empty() || info.canvasWidth == 0 || info.canvasHeight == 0) {
            return std::nullopt;
        }
        for (const WebPFrameInfo& f : info.frames) {
            if (f.x >= info.canvasWidth || f.y >= info.canvasHeight) {
                return std::nullopt;  // frame entirely outside the canvas (spec: must fit)
            }
        }
    }
    return info;
}

std::vector<std::uint8_t> BuildStillWebP(const std::uint8_t* fileData, std::size_t fileSize, const WebPFrameInfo& frame) {
    std::vector<std::uint8_t> out;
    if (fileData == nullptr || frame.dataOffset > fileSize || frame.dataSize > fileSize - frame.dataOffset) {
        return out;
    }
    const Chunk* alpha = nullptr;
    const Chunk* bitstream = nullptr;
    Chunk alphaChunk{};
    Chunk bitstreamChunk{};
    ForEachChunk(fileData + frame.dataOffset, frame.dataSize, [&](const Chunk& c) {
        if (Is(c.fourcc, "ALPH") && alpha == nullptr) {
            alphaChunk = c;
            alpha = &alphaChunk;
        } else if ((Is(c.fourcc, "VP8 ") || Is(c.fourcc, "VP8L")) && bitstream == nullptr) {
            bitstreamChunk = c;
            bitstream = &bitstreamChunk;
            return false;
        }
        return true;
    });
    if (bitstream == nullptr) {
        return out;
    }
    const bool lossless = Is(bitstream->fourcc, "VP8L");
    out.reserve(32 + (alpha ? alpha->size + 9u : 0u) + bitstream->size + 9u);
    out.insert(out.end(), {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'});
    if (alpha != nullptr && !lossless) {
        // Extended format is required to carry the separate alpha plane.
        static constexpr std::uint8_t kVp8x[4] = {'V', 'P', '8', 'X'};
        std::uint8_t payload[10] = {0x10, 0, 0, 0};
        const std::uint32_t w = frame.width - 1;
        const std::uint32_t h = frame.height - 1;
        payload[4] = static_cast<std::uint8_t>(w & 0xFF);
        payload[5] = static_cast<std::uint8_t>((w >> 8) & 0xFF);
        payload[6] = static_cast<std::uint8_t>((w >> 16) & 0xFF);
        payload[7] = static_cast<std::uint8_t>(h & 0xFF);
        payload[8] = static_cast<std::uint8_t>((h >> 8) & 0xFF);
        payload[9] = static_cast<std::uint8_t>((h >> 16) & 0xFF);
        PutChunk(out, kVp8x, payload, sizeof(payload));
        PutChunk(out, alpha->fourcc, alpha->payload, alpha->size);
    }
    PutChunk(out, bitstream->fourcc, bitstream->payload, bitstream->size);
    const auto riffSize = static_cast<std::uint32_t>(out.size() - 8);
    out[4] = static_cast<std::uint8_t>(riffSize & 0xFF);
    out[5] = static_cast<std::uint8_t>((riffSize >> 8) & 0xFF);
    out[6] = static_cast<std::uint8_t>((riffSize >> 16) & 0xFF);
    out[7] = static_cast<std::uint8_t>((riffSize >> 24) & 0xFF);
    return out;
}

}  // namespace yaiv::core
