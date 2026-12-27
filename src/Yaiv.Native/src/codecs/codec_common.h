// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: helpers shared by the vcpkg codec decoders (src/codecs/*).
// Platform neutral: compiles with any C++20 compiler (no Win32, no codec headers).
//
// Conventions every codec follows (same as the WIC decoder):
//   - files are read through core::ReadFileBytes / std::filesystem (UTF-8 path
//     converted to UTF-16 on Windows), never handed to a library's fopen();
//   - failures that WIC might still handle return DecodeStatus::Unsupported so
//     the registry falls back to the next decoder (WIC); NotFound, Cancelled
//     and OutOfMemory are final;
//   - HDR / wide-gamut sources come back as RGBA16F scRGB unless
//     request.allowHdrPromotion is false and BGRA8 was requested (then tone
//     mapped / clipped to BGRA8);
//   - the EXIF / container orientation is applied, then the frame is
//     downscaled into the request box (Preview tier).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/pixel_pack.h"

namespace yaiv::native::codecs {

// Largest file read into memory by the codec decoders (PSB / TIFF / FITS can be huge).
inline constexpr std::uint64_t kMaxCodecFileBytes = 8ull << 30;

core::DecodeResult Fail(core::DecodeStatus status, std::string message);

struct FileBytes {
    core::DecodeStatus status = core::DecodeStatus::Failed;
    std::vector<std::uint8_t> bytes;
};

// Whole file in memory. NotFound when missing, OutOfMemory when too large to
// allocate, Failed on I/O errors.
FileBytes ReadAll(std::string_view utf8Path, std::uint64_t maxBytes = kMaxCodecFileBytes);

// Upper-case extension, e.g. "TIFF" for ".tiff" (format name fallback).
std::string UpperExtension(std::string_view utf8Path);

// Applies `orientation` (1..8, 0/1 = none) when the request asks for it, then
// downscales into the request box. `storedWidth/Height` is the full image size
// before orientation (the decoded frame may already be smaller). Fills
// sourceWidth / sourceHeight / exifOrientation and the Downscaled flag.
// Returns Ok, or OutOfMemory.
core::DecodeStatus FinishFrame(core::DecodedImage& image, int orientation, std::uint32_t storedWidth,
                               std::uint32_t storedHeight, const core::DecodeRequest& request);

// Final pixel format policy:
//   HDR frame + BGRA8 requested + promotion disabled -> tone mapped BGRA8 (HDR flag cleared);
//   BGRA8 frame + RGBA16F requested                  -> linear half floats.
// Returns false on allocation failure.
bool ApplyFormatPolicy(core::DecodedImage& image, const core::DecodeRequest& request);

// Packs a pixel view with the right packer: half floats when `wantScRgb`.
// Sets HasAlpha / Hdr / HighBitDepth flags and contentPeakNits (HDR only).
core::DecodeStatus PackInto(core::DecodedImage& image, const core::PixelView& view, const core::PackOptions& options,
                            bool wantScRgb, bool hdr, core::FrameBuffer destination = {},
                            std::endian order = std::endian::native);

// EXIF orientation (1..8) equivalent to a HEIF / AVIF 'irot' rotation of
// `quarterTurnsCcw` (0..3, anticlockwise) followed by an 'imir' mirror
// (`mirrorAxis` 0 = top/bottom exchanged, 1 = left/right, -1 = none).
int OrientationFromIrotImir(int quarterTurnsCcw, int mirrorAxis) noexcept;

// True when the transfer (PQ / HLG) makes the source HDR.
bool IsHdrTransfer(core::TransferFunction transfer) noexcept;

}  // namespace yaiv::native::codecs
