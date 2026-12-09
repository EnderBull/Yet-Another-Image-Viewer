// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/heif_decoder.h"

#if defined(YAIV_HAVE_LIBHEIF)

#include <libheif/heif.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <mutex>
#include <new>
#include <span>
#include <vector>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/image_probe.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

void EnsureHeifInit() {
    // Reference counted inside libheif; kept for the life of the process
    // (heif_deinit must not run from static destructors).
    static std::once_flag once;
    std::call_once(once, [] { heif_init(nullptr); });
}

struct HeifResources {
    heif_context* ctx = nullptr;
    heif_image_handle* handle = nullptr;
    heif_image* image = nullptr;
    heif_decoding_options* options = nullptr;
    heif_color_profile_nclx* nclx = nullptr;

    HeifResources() = default;
    HeifResources(const HeifResources&) = delete;
    HeifResources& operator=(const HeifResources&) = delete;
    ~HeifResources() {
        if (nclx != nullptr) heif_nclx_color_profile_free(nclx);
        if (image != nullptr) heif_image_release(image);
        if (handle != nullptr) heif_image_handle_release(handle);
        if (options != nullptr) heif_decoding_options_free(options);
        if (ctx != nullptr) heif_context_free(ctx);
    }
};

}  // namespace

DecodeResult HeifDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                    "HEIF: cannot read file");
    }
    const core::ImageContainer container = core::SniffImageContainer(file.bytes.data(), file.bytes.size());
    if (container != core::ImageContainer::Heif && container != core::ImageContainer::Avif) {
        return Fail(DecodeStatus::Unsupported, "not a HEIF file");
    }
    EnsureHeifInit();
    HeifResources res;
    res.ctx = heif_context_alloc();
    if (res.ctx == nullptr) {
        return Fail(DecodeStatus::OutOfMemory, "libheif: cannot allocate context");
    }
    heif_context_set_max_decoding_threads(res.ctx, static_cast<int>(core::ScopedDecodeThreadLimit::Cap(2)));
    heif_error err = heif_context_read_from_memory_without_copy(res.ctx, file.bytes.data(), file.bytes.size(), nullptr);
    if (err.code == heif_error_Ok) {
        err = heif_context_get_primary_image_handle(res.ctx, &res.handle);
    }
    if (err.code != heif_error_Ok || res.handle == nullptr) {
        return Fail(DecodeStatus::Unsupported, std::string("libheif: ") + (err.message != nullptr ? err.message : ""));
    }
    const bool hasAlpha = heif_image_handle_has_alpha_channel(res.handle) != 0;
    const bool premultiplied = hasAlpha && heif_image_handle_is_premultiplied_alpha(res.handle) != 0;
    const int lumaBits = heif_image_handle_get_luma_bits_per_pixel(res.handle);
    const bool highBitDepth = lumaBits > 8;

    res.options = heif_decoding_options_alloc();
    if (res.options == nullptr) {
        return Fail(DecodeStatus::OutOfMemory, "libheif: cannot allocate options");
    }
    res.options->ignore_transformations = 0;  // apply irot / imir / clap
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    err = heif_decode_image(res.handle, &res.image, heif_colorspace_RGB,
                            highBitDepth ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RGBA,
                            res.options);
    if (err.code != heif_error_Ok || res.image == nullptr) {
        return Fail(DecodeStatus::Unsupported, std::string("libheif: ") + (err.message != nullptr ? err.message : ""));
    }
    const int w = heif_image_get_width(res.image, heif_channel_interleaved);
    const int h = heif_image_get_height(res.image, heif_channel_interleaved);
    std::size_t stride = 0;
    const std::uint8_t* plane = heif_image_get_plane_readonly2(res.image, heif_channel_interleaved, &stride);
    if (plane == nullptr || w <= 0 || h <= 0) {
        return Fail(DecodeStatus::Unsupported, "libheif: no interleaved plane");
    }

    // High bit depth: little-endian samples at their native range -> full 16-bit.
    std::vector<std::uint16_t> wide;
    const auto uw = static_cast<std::uint32_t>(w);
    const auto uh = static_cast<std::uint32_t>(h);
    if (highBitDepth) {
        const int bits = heif_image_get_bits_per_pixel_range(res.image, heif_channel_interleaved);
        const std::uint32_t maxValue = bits > 0 && bits < 16 ? (1u << bits) - 1u : 65535u;
        try {
            wide.resize(static_cast<std::size_t>(uw) * uh * 4);
        } catch (const std::bad_alloc&) {
            return Fail(DecodeStatus::OutOfMemory, "HEIF: out of memory");
        }
        for (std::uint32_t y = 0; y < uh; ++y) {
            const std::uint8_t* row = plane + static_cast<std::size_t>(y) * stride;
            std::uint16_t* dst = wide.data() + static_cast<std::size_t>(y) * uw * 4;
            for (std::uint32_t i = 0; i < uw * 4; ++i) {
                const std::uint32_t v = static_cast<std::uint32_t>(row[2 * i]) | (static_cast<std::uint32_t>(row[2 * i + 1]) << 8);
                dst[i] = static_cast<std::uint16_t>(std::min<std::uint32_t>(65535u, (v * 65535u + maxValue / 2) / maxValue));
            }
        }
    }

    color::ConvertRequest cr;
    cr.view.data = highBitDepth ? static_cast<const void*>(wide.data()) : static_cast<const void*>(plane);
    cr.view.width = uw;
    cr.view.height = uh;
    cr.view.stride = highBitDepth ? static_cast<std::size_t>(uw) * 8 : stride;
    cr.view.type = highBitDepth ? core::SampleType::U16 : core::SampleType::U8;
    cr.view.model = core::ColorModel::Rgb;
    // Interleaved RGBA / RRGGBBAA always carries 4 samples (opaque alpha without an
    // alpha channel); HasAlpha is derived from the actual alpha values.
    cr.view.hasAlpha = true;
    cr.view.alphaPremultiplied = hasAlpha && premultiplied;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.cancel = request.cancel;

    std::vector<std::uint8_t> icc;
    if (heif_image_handle_get_nclx_color_profile(res.handle, &res.nclx).code == heif_error_Ok && res.nclx != nullptr) {
        const core::TransferFunction tf = core::TransferFromCicp(static_cast<std::uint8_t>(res.nclx->transfer_characteristics));
        const core::ColorPrimaries cp = core::PrimariesFromCicp(static_cast<std::uint8_t>(res.nclx->color_primaries));
        cr.fallback.transfer = tf == core::TransferFunction::Unknown ? core::TransferFunction::Srgb : tf;
        cr.fallback.primaries = cp == core::ColorPrimaries::Unknown ? core::ColorPrimaries::Bt709 : cp;
        if (IsHdrTransfer(tf)) {
            cr.forceScRgb = true;
            cr.hdr = true;
        }
    }
    const std::size_t iccSize = heif_image_handle_get_raw_color_profile_size(res.handle);
    if (!cr.hdr && iccSize > 0 && iccSize < (64u << 20)) {
        icc.resize(iccSize);
        if (heif_image_handle_get_raw_color_profile(res.handle, icc.data()).code == heif_error_Ok) {
            cr.icc = icc;
        }
    }
    core::DecodedImage image;
    image.formatName = "HEIF";
    const DecodeStatus s = color::ConvertToImage(image, cr);
    if (s != DecodeStatus::Ok) {
        return Fail(s, "HEIF colour conversion failed");
    }
    if (highBitDepth) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (FinishFrame(image, 1, uw, uh, request) != DecodeStatus::Ok || !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "HEIF: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBHEIF
