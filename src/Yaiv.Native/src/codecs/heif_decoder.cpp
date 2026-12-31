// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/heif_decoder.h"

#if defined(YAIV_HAVE_LIBHEIF)

#include <libheif/heif.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/heif_gainmap.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/memory_budget.h"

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

// Gain-map and wide-gamut display pixels cannot recover the exact SDR base.
// Keep the already upright RGBA plane (or the normalised 16-bit samples)
// without keeping the file, decoder context or a second rendered frame.
void RetainSdrBase(core::DecodedImage& image, HeifResources& res, color::ConvertRequest cr,
                   std::vector<std::uint16_t>& wide, std::vector<std::uint8_t>& icc) {
    constexpr std::size_t limit = 128 * core::kMiB;
    if (!cr.view.Valid() || cr.view.stride > limit / cr.view.height) return;
    const std::size_t bytes = (wide.empty() ? cr.view.stride * cr.view.height
                                            : wide.capacity() * sizeof(std::uint16_t)) +
                              (cr.icc.empty() ? 0 : icc.capacity());
    const auto memory = core::QuerySystemMemory();
    if (bytes > limit || !memory || memory->availablePhysical < 2 * core::kGiB + 4 * bytes) return;

    struct Base {
        std::unique_ptr<heif_image, decltype(&heif_image_release)> plane{nullptr, heif_image_release};
        std::vector<std::uint16_t> samples;
        std::vector<std::uint8_t> profile;
    };
    try {
        auto base = std::make_shared<Base>();
        if (wide.empty()) base->plane.reset(std::exchange(res.image, nullptr));
        else base->samples = std::move(wide);
        if (!cr.icc.empty()) base->profile = std::move(icc);
        cr.icc = {};
        cr.cancel = {};  // The original decoder's cancellation flag expires with its job.
        cr.allowWideGamut = false;
        // The plane's address survives ownership transfer. The vector's data
        // belongs to base as well. Only read these buffers in the callback.
        image.sdrBase = [base = std::move(base), cr](core::CancellationToken cancel) {
            auto copy = cr;
            copy.icc = base->profile;
            if (!base->samples.empty()) copy.view.data = base->samples.data();
            copy.cancel = cancel;
            core::DecodedImage sdr;
            if (cancel.IsCancelled() || color::ConvertToImage(sdr, copy) != DecodeStatus::Ok)
                return core::FrameBuffer{};
            return std::move(sdr.frame);
        };
        image.sdrBaseBytes = bytes;
    } catch (const std::bad_alloc&) {
        // Optional: failure to retain must not invalidate the displayed image.
    }
}

// HDR gain map (iPhone HDR HEIC): the primary item is an SDR base image, the
// auxiliary hdrgainmap item holds the gain map and the ISO 21496-1 metadata
// describes how to rebuild the HDR rendition. Decodes the gain map through
// libheif and composes base + gain map into RGBA16F linear scRGB with the
// shared core::ComposeGainmapHdr(). Returns false (use the SDR base) when the
// auxiliary picture cannot be decoded or the composition fails.
bool ComposeHeifGainmapHdr(heif_context* ctx, const heif_image_handle* primary, const core::HeifGainmapInfo& info,
                           const color::ConvertRequest& base,
                           const core::DecodeRequest& request, core::DecodedImage& out) {
    if (info.gainmapItemId == 0 || info.metadata.multiChannel || request.cancel.IsCancelled()) {
        return false;
    }
    heif_image_handle* aux = nullptr;
    if (heif_image_handle_get_auxiliary_image_handle(primary, info.gainmapItemId, &aux).code != heif_error_Ok ||
        aux == nullptr) {
        // The gain map item is normally an auxiliary image of the primary; some
        // ISO 21496-1 writers only reference it from the tmap item's dimg list.
        aux = nullptr;
        if (ctx == nullptr ||
            heif_context_get_image_handle(ctx, static_cast<heif_item_id>(info.gainmapItemId), &aux).code !=
                heif_error_Ok ||
            aux == nullptr) {
            return false;
        }
    }
    struct HandleGuard {
        heif_image_handle* h;
        ~HandleGuard() { if (h != nullptr) heif_image_handle_release(h); }
    } auxGuard{aux};

    heif_image* gmImage = nullptr;
    const heif_error decodeErr =
        heif_decode_image(aux, &gmImage, heif_colorspace_monochrome, heif_chroma_monochrome, nullptr);
    if (decodeErr.code != heif_error_Ok || gmImage == nullptr) {
        if (gmImage != nullptr) heif_image_release(gmImage);
        return false;
    }
    struct ImageGuard {
        heif_image* i;
        ~ImageGuard() { if (i != nullptr) heif_image_release(i); }
    } gmGuard{gmImage};
    if (request.cancel.IsCancelled()) {
        return false;
    }

    std::size_t gmStride = 0;
    const std::uint8_t* gmPlane = heif_image_get_plane_readonly2(gmImage, heif_channel_Y, &gmStride);
    const int gw = heif_image_get_width(gmImage, heif_channel_Y);
    const int gh = heif_image_get_height(gmImage, heif_channel_Y);
    const int gmBits = heif_image_get_bits_per_pixel_range(gmImage, heif_channel_Y);
    if (gmPlane == nullptr || gw <= 0 || gh <= 0) {
        return false;
    }
    core::GainmapImage gm;
    gm.width = static_cast<std::uint32_t>(gw);
    gm.height = static_cast<std::uint32_t>(gh);
    if (gmBits < 1 || gmBits > 16) return false;
    gm.bytesPerPixel = gmBits <= 8 ? 1 : 2;
    gm.sampleBits = gmBits <= 8 ? 8u : static_cast<unsigned>(gmBits);
    gm.data = gmPlane;
    gm.stride = gmStride;
    core::PixelView linearView;
    core::PackOptions linearOptions;
    std::vector<float> storage;
    color::DescribeLinearBase(base.view, base.icc, linearView, linearOptions, storage);
    if (base.icc.empty()) linearOptions = base.fallback;
    core::GainmapComposeOptions options;
    options.cancel = request.cancel;
    options.maxWorkers = core::ScopedDecodeThreadLimit::Cap(4);
    core::PackResult packed = core::ComposeGainmapHdr(linearView, linearOptions, gm, info.metadata, options);
    if (!packed.frame.Valid() || request.cancel.IsCancelled()) {
        return false;
    }
    out.frame = std::move(packed.frame);
    out.flags |= core::kImageFlagHdr;
    if (packed.hasTransparency) {
        out.flags |= core::kImageFlagHasAlpha;
    }
    out.contentPeakNits = packed.contentPeakNits;
    return true;
}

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
    // Gain-map HDR (iPhone HDR HEIC): the primary item is the SDR base; compose
    // it with the auxiliary gain map when the container carries ISO 21496-1
    // metadata or an Apple HDRGainMap XMP. A primary that is already PQ / HLG
    // keeps the regular colour conversion below.
    bool composedGainmap = false;
    if (!cr.hdr && request.allowHdrPromotion) {
        if (const std::optional<core::HeifGainmapInfo> gainmap =
                core::FindHeifGainmap(file.bytes.data(), file.bytes.size())) {
            composedGainmap = ComposeHeifGainmapHdr(res.ctx, res.handle, *gainmap, cr, request, image);
        }
    }
    if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
    if (!composedGainmap) {
        const DecodeStatus s = color::ConvertToImage(image, cr);
        if (s != DecodeStatus::Ok) {
            return Fail(s, "HEIF colour conversion failed");
        }
    }
    if (highBitDepth) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (FinishFrame(image, 1, uw, uh, request) != DecodeStatus::Ok || !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "HEIF: out of memory");
    }
    if (request.quality == core::QualityTier::Full && request.allowHdrPromotion &&
        image.frame.Format() == core::PixelFormat::Rgba16FloatPremultiplied &&
        image.frame.Width() == uw && image.frame.Height() == uh) {
        // A PQ/HLG primary uses the very same half-float tone map on SDR decode.
        if (cr.hdr) image.directHdrSdr = true;
        else RetainSdrBase(image, res, cr, wide, icc);
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBHEIF
