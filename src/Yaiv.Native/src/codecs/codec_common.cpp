// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/codec_common.h"

#include <filesystem>
#include <new>
#include <system_error>
#include <utility>

#include "yaiv/core/color_transfer.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/pixel_convert.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {

using core::DecodeResult;
using core::DecodeStatus;

DecodeResult Fail(DecodeStatus status, std::string message) {
    DecodeResult r;
    r.status = status;
    r.message = std::move(message);
    return r;
}

FileBytes ReadAll(std::string_view utf8Path, std::uint64_t maxBytes) {
    FileBytes out;
    std::error_code ec;
    const std::filesystem::path path = core::PathFromUtf8(utf8Path);
    if (!std::filesystem::exists(path, ec) || ec) {
        out.status = DecodeStatus::NotFound;
        return out;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        out.status = DecodeStatus::Failed;
        return out;
    }
    if (size > maxBytes) {
        out.status = DecodeStatus::OutOfMemory;
        return out;
    }
    try {
        std::optional<std::vector<std::uint8_t>> bytes = core::ReadFileBytes(utf8Path, maxBytes);
        if (!bytes) {
            out.status = DecodeStatus::Failed;
            return out;
        }
        out.bytes = std::move(*bytes);
    } catch (const std::bad_alloc&) {
        out.status = DecodeStatus::OutOfMemory;
        return out;
    }
    out.status = DecodeStatus::Ok;
    return out;
}

std::string UpperExtension(std::string_view utf8Path) {
    std::string ext = core::ExtractExtension(utf8Path);
    for (char& c : ext) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return ext;
}

DecodeStatus FinishFrame(core::DecodedImage& image, int orientation, std::uint32_t storedWidth,
                         std::uint32_t storedHeight, const core::DecodeRequest& request) {
    const int o = request.applyExifOrientation && orientation >= 1 && orientation <= 8 ? orientation : 1;
    if (o != 1) {
        core::FrameBuffer upright = core::ApplyExifOrientation(image.frame, o);
        if (!upright.Valid()) {
            return DecodeStatus::OutOfMemory;
        }
        image.frame = std::move(upright);
    }
    const bool swap = core::OrientationSwapsAxes(o);
    image.sourceWidth = swap ? storedHeight : storedWidth;
    image.sourceHeight = swap ? storedWidth : storedHeight;
    image.exifOrientation = o;
    if (!core::DownscaleToFit(image.frame, request.maxWidth, request.maxHeight)) {
        return DecodeStatus::OutOfMemory;
    }
    if (image.frame.Width() < image.sourceWidth || image.frame.Height() < image.sourceHeight) {
        image.flags |= core::kImageFlagDownscaled;
    }
    return DecodeStatus::Ok;
}

bool ApplyFormatPolicy(core::DecodedImage& image, const core::DecodeRequest& request) {
    const core::PixelFormat format = image.frame.Format();
    if (format == core::PixelFormat::Rgba16FloatPremultiplied &&
        request.format == core::PixelFormat::Bgra8Premultiplied && !request.allowHdrPromotion) {
        core::ToBgra8Options options;
        options.hdrContent = (image.flags & core::kImageFlagHdr) != 0;
        options.contentPeakNits = image.contentPeakNits;
        core::FrameBuffer sdr = core::ConvertToBgra8(image.frame, options);
        if (!sdr.Valid()) {
            return false;
        }
        image.frame = std::move(sdr);
        image.flags &= ~static_cast<std::uint32_t>(core::kImageFlagHdr);
        image.contentPeakNits = 0.0f;
        return true;
    }
    if (format == core::PixelFormat::Bgra8Premultiplied && request.format == core::PixelFormat::Rgba16FloatPremultiplied) {
        core::FrameBuffer half = core::FrameBuffer::Allocate(image.frame.Width(), image.frame.Height(),
                                                             core::PixelFormat::Rgba16FloatPremultiplied);
        if (!half.Valid()) {
            return false;
        }
        float lut[256];
        for (int i = 0; i < 256; ++i) {
            lut[i] = core::SrgbToLinear(static_cast<float>(i) / 255.0f);
        }
        for (std::uint32_t y = 0; y < half.Height(); ++y) {
            const auto* src = reinterpret_cast<const std::uint8_t*>(image.frame.Row(y));
            auto* dst = reinterpret_cast<std::uint16_t*>(half.Row(y));
            for (std::uint32_t x = 0; x < half.Width(); ++x, src += 4, dst += 4) {
                const float a = static_cast<float>(src[3]) / 255.0f;
                const float inv = src[3] != 0 ? 255.0f / static_cast<float>(src[3]) : 0.0f;
                for (int c = 0; c < 3; ++c) {
                    // Un-premultiply the encoded value, linearise, premultiply again.
                    const float encoded = static_cast<float>(src[2 - c]) * inv;
                    const auto idx = static_cast<int>(encoded + 0.5f);
                    dst[c] = core::FloatToHalf(lut[idx > 255 ? 255 : idx] * a);
                }
                dst[3] = core::FloatToHalf(a);
            }
        }
        image.frame = std::move(half);
    }
    return true;
}

DecodeStatus PackInto(core::DecodedImage& image, const core::PixelView& view, const core::PackOptions& options,
                      bool wantScRgb, bool hdr, core::FrameBuffer destination, std::endian order) {
    core::PackResult packed = wantScRgb ? core::PackToScRgb(view, options, std::move(destination), order)
                                      : core::PackToBgra8(view, options);
    if (!packed.frame.Valid()) {
        return view.Valid() ? DecodeStatus::OutOfMemory : DecodeStatus::Corrupt;
    }
    image.frame = std::move(packed.frame);
    if (packed.hasTransparency) {
        image.flags |= core::kImageFlagHasAlpha;
    }
    if (view.type != core::SampleType::U8) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (wantScRgb && hdr) {
        image.flags |= core::kImageFlagHdr;
        image.contentPeakNits = packed.contentPeakNits;
    }
    return DecodeStatus::Ok;
}

int OrientationFromIrotImir(int quarterTurnsCcw, int mirrorAxis) noexcept {
    // Rows: rotation 0..3 (anticlockwise); columns: no mirror, axis 0, axis 1.
    static constexpr int kTable[4][3] = {{1, 4, 2}, {8, 5, 7}, {3, 2, 4}, {6, 7, 5}};
    const int r = ((quarterTurnsCcw % 4) + 4) % 4;
    const int m = mirrorAxis == 0 ? 1 : mirrorAxis == 1 ? 2 : 0;
    return kTable[r][m];
}

bool IsHdrTransfer(core::TransferFunction transfer) noexcept {
    return transfer == core::TransferFunction::Pq || transfer == core::TransferFunction::Hlg;
}

}  // namespace yaiv::native::codecs
