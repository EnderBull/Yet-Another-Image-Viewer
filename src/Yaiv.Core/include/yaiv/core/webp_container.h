// SPDX-License-Identifier: GPL-3.0-or-later
// RIFF/WebP container parser for animated WebP (VP8X + ANIM + ANMF).
//
// The codec itself (VP8 / VP8L bitstreams) stays in the platform layer: every
// ANMF frame is re-wrapped as a standalone still WebP (BuildStillWebP) and
// handed to the system decoder (WIC on Windows), so animation support does not
// depend on the codec exposing frame metadata.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace yaiv::core {

struct WebPFrameInfo {
    std::uint32_t x = 0;  // canvas offset (always even in the bitstream)
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t durationMs = 0;
    bool blend = true;                 // false: overwrite ("do not blend")
    bool disposeToBackground = false;  // true: clear the frame rect after display
    std::size_t dataOffset = 0;        // ANMF frame data (ALPH / VP8 / VP8L sub-chunks)
    std::size_t dataSize = 0;
};

struct WebPContainerInfo {
    std::uint32_t canvasWidth = 0;
    std::uint32_t canvasHeight = 0;
    bool animated = false;
    bool hasAlpha = false;
    std::uint32_t loopCount = 0;          // as stored: 0 = infinite
    std::uint32_t backgroundBgra = 0;     // ANIM background colour (hint only)
    std::vector<WebPFrameInfo> frames;    // animated files only
};

// Returns nullopt when the bytes are not a RIFF/WEBP file or the animation
// structure is malformed. Still images return animated == false.
std::optional<WebPContainerInfo> ParseWebPContainer(const std::uint8_t* data, std::size_t size);

// Wraps one ANMF frame's sub-chunks into a standalone still WebP file.
// Returns an empty vector when the frame data has no VP8/VP8L bitstream.
std::vector<std::uint8_t> BuildStillWebP(const std::uint8_t* fileData, std::size_t fileSize,
                                         const WebPFrameInfo& frame);

}  // namespace yaiv::core
