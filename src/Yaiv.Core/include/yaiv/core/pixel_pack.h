// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 3B: shared pixel packing for every codec of Yaiv.Native.
//
// Codecs (libjpeg-turbo, libpng, libtiff, libwebp, libjxl, libavif, libheif,
// cfitsio, LibRaw, the PSD/PSB reader) hand their interleaved samples to one
// of two packers:
//   PackToBgra8  : SDR fast path -> BGRA8 premultiplied, sRGB encoded
//                  (zero extra work for the common 8-bit sRGB RGBA case).
//   PackToScRgb  : HDR / wide-gamut path -> RGBA16F premultiplied linear scRGB
//                  (1.0 == 80 nits SDR white; PQ absolute, HLG via the BT.2100
//                  reference OOTF, other primaries converted to BT.709 keeping
//                  negative / > 1 coordinates).
// ICC managed sources are converted by Yaiv.Native (lcms2) first and arrive
// here as sRGB RGBA8 or linear BT.709 float RGBA. Without an ICC profile CMYK
// uses a safe naive conversion (R = (1-C)(1-K), ...).
//
// Also: area-average downscaling of decoded frames (preview tier) and the
// fit-in-box size computation every decoder shares.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "yaiv/core/color_transfer.h"
#include "yaiv/core/frame_buffer.h"

namespace yaiv::core {

enum class SampleType : std::uint8_t {
    U8 = 0,
    U16 = 1,  // native byte order
    F32 = 2,  // native IEEE float
};

enum class ColorModel : std::uint8_t {
    Gray = 0,  // 1 colour channel
    Rgb = 1,   // 3
    Cmyk = 2,  // 4
};

std::uint32_t ColorChannels(ColorModel model) noexcept;
std::size_t SampleBytes(SampleType type) noexcept;

// Read-only view of interleaved pixels: colour channels then (optional) alpha.
struct PixelView {
    const void* data = nullptr;
    std::size_t stride = 0;  // bytes per row (>= width * channels * sample bytes)
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    SampleType type = SampleType::U8;
    ColorModel model = ColorModel::Rgb;
    bool hasAlpha = false;
    bool alphaPremultiplied = false;  // colour already multiplied by alpha
    bool cmykInverted = false;        // CMYK stored as 255 - ink (Adobe JPEG APP14, ...)

    std::uint32_t Channels() const noexcept { return ColorChannels(model) + (hasAlpha ? 1u : 0u); }
    std::size_t MinStride() const noexcept;
    // Non-null data, non-zero size, stride large enough, no size overflow.
    bool Valid() const noexcept;
};

struct PackOptions {
    // Encoding of U8 / U16 samples. F32 samples are linear unless
    // floatIsEncoded is set (then they use `transfer` too).
    TransferFunction transfer = TransferFunction::Srgb;
    ColorPrimaries primaries = ColorPrimaries::Bt709;
    bool floatIsEncoded = false;
    // F32 only: samples are multiplied by floatScale before use (e.g. 1/65535
    // for float data stored in integer ranges). 0 = 1.
    float floatScale = 1.0f;
    std::uint32_t hdrPeakSamples = 0;
};

struct PackResult {
    FrameBuffer frame;
    bool hasTransparency = false;  // some alpha < 1
    float contentPeakNits = 0.0f;  // PackToScRgb: robust peak (MeasureContentPeakNits)
};

// SDR rendition: BGRA8 premultiplied, sRGB encoded. HDR transfers (PQ / HLG)
// and float values > 1 are clipped (callers wanting HDR use PackToScRgb).
// Empty frame on invalid input / allocation failure.
PackResult PackToBgra8(const PixelView& view, const PackOptions& options = {});

// Linear scRGB RGBA16F premultiplied. Empty frame on invalid input / OOM.
// All pixels are overwritten. In-place conversion is supported only for U16
// RGBA with identical start, stride and dimensions. Other input must not alias.
// For U16 sources (notably PNG scanlines), read the given byte order directly.
PackResult PackToScRgb(const PixelView& view, const PackOptions& options = {}, FrameBuffer destination = {},
                       std::endian order = std::endian::native);

// Decodes rows of a PixelView into linear BT.709 scRGB floats (R, G, B, A per
// pixel, straight alpha; SDR transfers: 1.0 == SDR white, PQ: nits / 80, HLG:
// BT.2100 OOTF at 1000 nits / 80). CMYK uses the naive conversion. The view's
// pixels must outlive the reader. Thread-compatible (const after construction).
class LinearRowReader {
public:
    LinearRowReader(const PixelView& view, const PackOptions& options);
    // `rgba` receives view.width * 4 floats. y must be < view.height.
    void ReadRow(std::uint32_t y, float* rgba) const noexcept;
    // One pixel at `px` (start of its first sample).
    void ReadPixel(const std::uint8_t* px, float rgba[4]) const noexcept;

private:
    float Sample(const std::uint8_t* p, float unpremul) const noexcept;
    float Linear(const std::uint8_t* p) const noexcept;

    PixelView view_;
    PackOptions options_;
    TransferFunction transfer_;
    std::vector<float> lut_;
    const Matrix3* matrix_ = nullptr;
    bool convertPrimaries_ = false;
};

// True when the transfer / primaries need the half-float path to stay faithful.
bool NeedsScRgb(TransferFunction transfer, ColorPrimaries primaries) noexcept;

// ---- sizes & resampling -----------------------------------------------------------

// Largest size with the same aspect ratio that fits (maxWidth, maxHeight);
// 0 in a dimension = unbounded. Never upscales, never returns 0.
std::pair<std::uint32_t, std::uint32_t> FitWithin(std::uint32_t width, std::uint32_t height, std::uint32_t maxWidth,
                                                  std::uint32_t maxHeight) noexcept;

// Area-average (box) downscale of a BGRA8 or RGBA16F frame to exactly
// (width, height) <= the source size. Premultiplied data is averaged as is
// (correct for premultiplied alpha). Empty frame on invalid arguments / OOM.
FrameBuffer ResampleArea(const FrameBuffer& source, std::uint32_t width, std::uint32_t height);

#if defined(_M_X64)
// Produces original-resolution opaque PQ RGBA16 rows on demand. The callback
// can run concurrently for separate rows and always sets alpha to 65535.
using OpaquePqRowReader = void (*)(const void* source, std::uint32_t y, std::uint16_t* rgba) noexcept;
PackResult PackOpaquePqThumbnail(std::uint32_t sourceWidth, std::uint32_t sourceHeight,
                                std::uint32_t width, std::uint32_t height, ColorPrimaries primaries,
                                const void* source, OpaquePqRowReader readRow);

// An opaque PQ decoder can write linear RGBA16F directly using the same
// 16-bit PQ table and primary matrix as PackToScRgb.
using LinearPqRowWriter = void (*)(const void* source, std::uint32_t y, std::uint16_t* rgba,
                                   const float* pq, const Matrix3& matrix) noexcept;
bool PackOpaquePqFrame(FrameBuffer& frame, const PackOptions& options, const void* source,
                       LinearPqRowWriter write, float& peak);

// Offline only. The decoder marks unchanged blocks and leaves
// their previous row pixels intact. Edge pixels always travel separately.
inline constexpr std::uint32_t kSparsePqBlock = 32;
using SparsePqRowWriter = void (*)(const void*, std::uint32_t, std::uint16_t*, const float*,
                                  const Matrix3&, std::uint8_t*) noexcept;
struct SparsePqScratch {
    FrameBuffer linear, sdr;
    std::vector<std::uint16_t> row;
    std::vector<std::uint8_t> same;
};
bool PackSparsePqToBgra8(FrameBuffer& frame, const PackOptions& options, const void* source,
                         SparsePqRowWriter write, SparsePqScratch& scratch);
#endif

// Downscales `frame` in place to fit the box when it is larger. Returns false
// only on allocation failure (frame left untouched).
bool DownscaleToFit(FrameBuffer& frame, std::uint32_t maxWidth, std::uint32_t maxHeight);

}  // namespace yaiv::core
