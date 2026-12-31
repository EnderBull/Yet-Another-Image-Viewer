// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/avif_decoder.h"

#if defined(YAIV_HAVE_LIBAVIF)

#include <avif/avif.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <system_error>
#include <thread>

#include "animation_source.h"
#include "codecs/avif_pq_yuv.h"
#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/image_probe.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

using AvifDecoderPtr = std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)>;

struct AvifPixels {
    avifRGBImage rgb{};
    ~AvifPixels() { avifRGBImageFreePixels(&rgb); }
};

avifResult Parse(avifDecoder& decoder, std::span<const std::uint8_t> bytes, unsigned threads = 2) {
    decoder.maxThreads = static_cast<int>(core::ScopedDecodeThreadLimit::Cap(threads));
    decoder.strictFlags = AVIF_STRICT_DISABLED;
    const avifResult result = avifDecoderSetIOMemory(&decoder, bytes.data(), bytes.size());
    return result == AVIF_RESULT_OK ? avifDecoderParse(&decoder) : result;
}

// The next decoder call invalidates its YUV planes. Snapshot them before
// starting that call, and always join it before accessing the decoder again.
struct AvifSequence {
    AvifDecoderPtr decoder{nullptr, avifDecoderDestroy};
    core::PageAlignedBuffer planes;
    // Destroying the future joins any last read before releasing the decoder.
    std::future<avifResult> pending;
    std::uint32_t index = 0;

    avifResult Read(std::uint32_t target) {
        if (pending.valid()) {
            const auto status = pending.get();
            if (index == target) {
                return status;
            }
            // A seek superseded the read. Only publish the requested index.
        }
        return avifDecoderNthImage(decoder.get(), target);
    }

#if defined(_M_X64)
    // Keep just the 10/12-bit 4:2:0 planes (3 bytes/pixel) while the decoder
    // works on the next frame. The caller only needs scalar metadata and YUV.
    bool Snapshot420(avifImage& copy) {
        const std::size_t w = copy.width;
        const std::size_t h = copy.height;
        const std::size_t size = 2 * (w * h + 2 * ((w + 1) / 2) * ((h + 1) / 2));
        if (planes.Size() < size) {
            planes = core::PageAlignedBuffer::Allocate(size);
            if (!planes.Valid()) {
                return false;
            }
        }
        const auto original = copy;
        auto* dest = reinterpret_cast<std::uint8_t*>(planes.Data());
        for (unsigned i = 0; i < 3; ++i) {
            const auto stride = 2 * (i == 0 ? w : (w + 1) / 2);
            const auto rows = i == 0 ? h : (h + 1) / 2;
            copy.yuvPlanes[i] = dest;
            copy.yuvRowBytes[i] = static_cast<std::uint32_t>(stride);
            dest += rows * stride;
        }
        constexpr unsigned bands = 4;
        RunAvifBands(bands, [&](unsigned band) {
            for (unsigned i = 0; i < 3; ++i) {
                const auto rows = i == 0 ? h : (h + 1) / 2;
                const auto stride = copy.yuvRowBytes[i];
                const auto end = rows * (band + 1) / bands;
                for (auto y = rows * band / bands; y < end; ++y) {
                    std::memcpy(copy.yuvPlanes[i] + y * stride,
                                original.yuvPlanes[i] + y * original.yuvRowBytes[i], stride);
                }
            }
        });
        return true;
    }
#endif

    void StartNext() {
        index = static_cast<std::uint32_t>((decoder->imageIndex + 1) % decoder->imageCount);
        try {
            pending = std::async(std::launch::async, [d = decoder.get(), next = index] {
                return avifDecoderNthImage(d, next);
            });
        } catch (const std::system_error&) {
            // No worker available. Read synchronously on the next request.
        } catch (const std::bad_alloc&) {
        }
    }
};

DecodeResult DecodeFrame(const avifImage* img, const core::DecodeRequest& request, AvifPixels& pixels,
                         core::FrameBuffer destination = {}, AvifSequence* ahead = nullptr, bool reuseBlocks = false) {
    const bool animation = request.hdrPeakSamples != 0;
    const auto tf = core::TransferFromCicp(static_cast<std::uint8_t>(img->transferCharacteristics));
    bool inPlace = false;
#if defined(_M_X64)
    inPlace = animation && tf == core::TransferFunction::Pq && CanConvertPq420Rgb(*img);
#endif
    avifRGBImage local{};
    avifRGBImage& rgb = inPlace ? local : pixels.rgb;
    const auto depth = img->depth > 8 ? 16u : 8u;
    if (!rgb.pixels || rgb.width != img->width || rgb.height != img->height || rgb.depth != depth) {
        avifRGBImageFreePixels(&rgb);
        avifRGBImageSetDefaults(&rgb, img);
        rgb.format = AVIF_RGB_FORMAT_RGBA;
        rgb.depth = depth;
        rgb.alphaPremultiplied = AVIF_FALSE;
        if (inPlace) {
            // Encoded RGBA16 and linear RGBA16F have identical layout. Each
            // input pixel is read completely before its output is stored.
            constexpr auto format = core::PixelFormat::Rgba16FloatPremultiplied;
            if (!destination.Valid() || destination.Format() != format ||
                destination.Width() != rgb.width || destination.Height() != rgb.height) {
                destination = core::FrameBuffer::Allocate(rgb.width, rgb.height, format);
            }
            if (!destination.Valid()) {
                return Fail(DecodeStatus::OutOfMemory, "AVIF: cannot allocate frame");
            }
            rgb.pixels = reinterpret_cast<std::uint8_t*>(destination.Data());
            rgb.rowBytes = destination.Stride();
        } else if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK) {
            return Fail(DecodeStatus::OutOfMemory, "libavif: cannot allocate RGB pixels");
        }
    }
    const auto threads = std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 6u);
    rgb.maxThreads = static_cast<int>(core::ScopedDecodeThreadLimit::Cap(animation ? threads : 2u));
    if (!inPlace && avifImageYUVToRGB(img, &rgb) != AVIF_RESULT_OK) {
        return Fail(DecodeStatus::Unsupported, "libavif: YUV to RGB conversion failed");
    }

    color::ConvertRequest cr;
    cr.view.data = rgb.pixels;
    cr.view.width = rgb.width;
    cr.view.height = rgb.height;
    cr.view.stride = rgb.rowBytes;
    cr.view.type = rgb.depth > 8 ? core::SampleType::U16 : core::SampleType::U8;
    cr.view.model = core::ColorModel::Rgb;
    // AVIF_RGB_FORMAT_RGBA always carries 4 samples (opaque alpha when the image
    // has no alpha plane); HasAlpha is derived from the actual alpha values.
    cr.view.hasAlpha = true;
    cr.view.alphaPremultiplied = false;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.fallback.hdrPeakSamples = request.hdrPeakSamples;
    cr.cancel = request.cancel;
    const core::ColorPrimaries cp = core::PrimariesFromCicp(static_cast<std::uint8_t>(img->colorPrimaries));
    cr.fallback.transfer = tf == core::TransferFunction::Unknown ? core::TransferFunction::Srgb : tf;
    cr.fallback.primaries = cp == core::ColorPrimaries::Unknown ? core::ColorPrimaries::Bt709 : cp;
    if (IsHdrTransfer(tf)) {
        cr.forceScRgb = true;
        cr.hdr = true;  // CICP HDR wins over any ICC
    } else if (img->icc.size > 0 && img->icc.data != nullptr) {
        cr.icc = std::span<const std::uint8_t>(img->icc.data, img->icc.size);
    }
    const int rotation = (img->transformFlags & AVIF_TRANSFORM_IROT) != 0 ? img->irot.angle : 0;
    const int mirror = (img->transformFlags & AVIF_TRANSFORM_IMIR) != 0 ? img->imir.axis : -1;
    const int orientation = OrientationFromIrotImir(rotation, mirror);
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    core::DecodedImage image;
    image.formatName = "AVIF";
#if defined(_M_X64)
    if (inPlace) {
        avifImage copy = *img;
        if (ahead && static_cast<std::uint64_t>(rgb.width) * rgb.height >= 1'000'000 &&
            core::ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency()) >= 8 &&
            ahead->Snapshot420(copy)) {
            // No further reads from img, including ICC or transform metadata.
            ahead->StartNext();
        }
        const Pq420Rgb reader(copy);
        const auto row = reuseBlocks ? Pq420Rgb::ExportRow : Pq420Rgb::LinearRow;
        if (core::PackOpaquePqFrame(destination, cr.fallback, &reader, row, image.contentPeakNits)) {
            image.frame = std::move(destination);
            image.flags = core::kImageFlagHdr;
        } else {
            reader.Convert(rgb, static_cast<unsigned>(std::clamp(rgb.maxThreads, 1, 6)));
        }
    }
#endif
    if (!image.frame.Valid()) {
        const DecodeStatus s = cr.hdr && destination.Valid()
            ? PackInto(image, cr.view, cr.fallback, true, true, std::move(destination))
            : color::ConvertToImage(image, cr);
        if (s != DecodeStatus::Ok) {
            return Fail(s, "AVIF colour conversion failed");
        }
    }
    if (depth > 8) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (FinishFrame(image, orientation, rgb.width, rgb.height, request) != DecodeStatus::Ok ||
        !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "AVIF: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

#if !defined(YAIV_SHELL_AVIF_WEBP)
class AvifSource final : public AnimationSource {
public:
    explicit AvifSource(std::string_view path) : file_(path) {}

    bool IsKeyframe(std::size_t index) const noexcept override {
        return avifDecoderIsKeyframe(sequence_.decoder.get(), static_cast<uint32_t>(index)) != AVIF_FALSE;
    }

    void ReleaseReadAhead() override {
        sequence_.planes.Reset();
    }

#if defined(_M_X64)
    std::uint64_t LoopPlaneBudget() const noexcept override {
        const auto& image = *sequence_.decoder->image;
        if (!CanConvertPq420Rgb(image) || image.transferCharacteristics != AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084 ||
            image.width != width || image.height != height || image.gainMap ||
            (image.transformFlags & ~AVIF_TRANSFORM_PASP) != 0 || width * std::uint64_t(height) < 1'000'000) {
            return 0;
        }
        return PlaneSize() * delays.size();
    }

    void SetLoopPlanes(bool enabled) override {
        if (!enabled) {
            // Retire potentially large buffers outside the snapshot lock.
            decltype(saved_) retired;
            { std::lock_guard lock(snapshotMutex_); retired.swap(saved_); }
            savedBytes_ = 0;
            failedPlane_ = SIZE_MAX;
            return;
        }
        try {
            auto cache = std::make_shared<SavedPlanes>(delays.size());
            std::lock_guard lock(snapshotMutex_);
            saved_ = std::move(cache);
        } catch (const std::bad_alloc&) {
            return;
        }
        nextPlane_ = 0;
        if (!sequence_.pending.valid() && sequence_.decoder->imageIndex == 0) {
            SavePlane(0);
        }
    }

    std::uint64_t LoopPlaneBytes() const noexcept override { return savedBytes_; }

    void CapturePlanes(AnimationExport& out) const override {
        std::lock_guard lock(snapshotMutex_);
        out.planes = saved_;
    }

    bool ReadAheadPlane() override {
        if (!saved_ || nextPlane_ >= saved_->count || saved_->frames[nextPlane_].ready) {
            return false;
        }
        const auto index = static_cast<std::uint32_t>(nextPlane_);
        // A speculative read must not conceal a corrupt sample or stop
        // playback before the affected frame is actually requested.
        if (sequence_.Read(index) != AVIF_RESULT_OK) {
            failedPlane_ = index;
            nextPlane_ = saved_->count;
            return false;
        }
        if (!SavePlane(index, true)) {
            nextPlane_ = saved_->count;
            return false;
        }
        return true;
    }
#endif

    DecodeStatus Open(core::CancellationToken cancel) {
        if (cancel.IsCancelled()) {
            return DecodeStatus::Cancelled;
        }
        if (file_.Status() != DecodeStatus::Ok) {
            return file_.Status();
        }
        auto& decoder = sequence_.decoder;
        decoder.reset(avifDecoderCreate());
        if (!decoder) {
            return DecodeStatus::OutOfMemory;
        }
        const auto threads = std::clamp(std::thread::hardware_concurrency() / 3u, 2u, 6u);
        if (Parse(*decoder, file_.Bytes(), threads) != AVIF_RESULT_OK) {
            return DecodeStatus::Corrupt;
        }
        if (decoder->imageCount < 2) {
            return DecodeStatus::Unsupported;
        }

        const auto& info = *decoder->image;
        const bool swapped = (info.transformFlags & AVIF_TRANSFORM_IROT) != 0 && info.irot.angle % 2 != 0;
        width = swapped ? info.height : info.width;
        height = swapped ? info.width : info.height;
        if (width == 0 || height == 0) {
            return DecodeStatus::Corrupt;
        }
        hdr = IsHdrTransfer(core::TransferFromCicp(static_cast<std::uint8_t>(info.transferCharacteristics)));
        hasAlpha = decoder->alphaPresent != AVIF_FALSE;
        formatName = "AVIF";
        totalPlays = decoder->repetitionCount < 0 ? 0u : static_cast<std::uint32_t>(decoder->repetitionCount) + 1u;
        delays.reserve(decoder->imageCount);
        for (int i = 0; i < decoder->imageCount; ++i) {
            if (cancel.IsCancelled()) {
                return DecodeStatus::Cancelled;
            }
            avifImageTiming timing{};
            if (avifDecoderNthImageTiming(decoder.get(), i, &timing) != AVIF_RESULT_OK) {
                return DecodeStatus::Corrupt;
            }
            const double seconds = timing.duration;
            delays.push_back(std::isfinite(seconds) && seconds > 0
                                 ? static_cast<std::uint32_t>(std::round(std::min(
                                       seconds * 1000.0, static_cast<double>(std::numeric_limits<std::uint32_t>::max()))))
                                 : 0u);
        }
        return DecodeStatus::Ok;
    }

    DecodeStatus Read(std::size_t index, core::CancellationToken cancel,
                      core::AnimationFrame& frame, float& peak, bool prefetch = false) override {
        if (cancel.IsCancelled()) {
            return DecodeStatus::Cancelled;
        }
        const avifImage* img = nullptr;
        bool readAhead = prefetch;
        bool reuseBlocks = offline;
#if defined(_M_X64)
        // A copy sharing this cache can contend with playback. Use the same
        // exact block reuse for display while that short-lived reader exists.
        // The reference count is only a performance hint, never a write guard.
        reuseBlocks |= saved_.use_count() > 1;
        if (saved_ && index == failedPlane_) {
            return DecodeStatus::Corrupt;
        }
        // The decoder publishes a plane only after it owns every byte. An
        // exporter can use frames that finished since Ctrl+C without waiting
        // for them, and without touching mutable decoder state.
        const auto* cache = snapshot ? dynamic_cast<const SavedPlanes*>(snapshot->planes.get()) : saved_.get();
        if (cache && index < cache->count && cache->frames[index].ready.load(std::memory_order_acquire)) {
            const auto& plane = cache->frames[index].image;
            if (plane.width == width && plane.height == height) img = &plane;
        }
        if (img) {
            readAhead = false;
        }
#endif
        if (!img) {
            if (sequence_.Read(static_cast<std::uint32_t>(index)) != AVIF_RESULT_OK) {
                return DecodeStatus::Corrupt;
            }
            img = sequence_.decoder->image;
#if defined(_M_X64)
            if (saved_ && SavePlane(index, prefetch)) {
                img = &saved_->frames[index].image;
                readAhead = false;
            }
#endif
        }
        if (cancel.IsCancelled()) {
            return DecodeStatus::Cancelled;
        }
        if (!prefetch) {
            sequence_.planes.Reset();
        }
        const bool frameHdr = IsHdrTransfer(core::TransferFromCicp(static_cast<std::uint8_t>(img->transferCharacteristics)));
        if (index == 0) {
            hdr = frameHdr;
        } else if (hdr != frameHdr) {
            return DecodeStatus::Unsupported;
        }
        core::DecodeRequest request;
        request.cancel = cancel;
        request.allowHdrPromotion = hdr;
        request.hdrPeakSamples = 65536;
#if defined(_M_X64)
        // Only the offline GIF reader consumes SDR pixels here. Playback
        // and all other AVIF users keep their original full FP16 frames.
        if (offline && !dense_ && hdr && width >= 512 && width % core::kSparsePqBlock == 0 &&
            uint64_t(width) * height >= 1'000'000 && img->width == width && img->height == height &&
            CanConvertPq420Rgb(*img) && img->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084 &&
            !img->gainMap && !(img->transformFlags & ~AVIF_TRANSFORM_PASP)) {
            core::PackOptions options;
            options.transfer = core::TransferFunction::Pq;
            options.hdrPeakSamples = request.hdrPeakSamples;
            const auto cp = core::PrimariesFromCicp(static_cast<uint8_t>(img->colorPrimaries));
            options.primaries = cp == core::ColorPrimaries::Unknown ? core::ColorPrimaries::Bt709 : cp;
            auto& dst = frame.pixels;
            constexpr auto bgra = core::PixelFormat::Bgra8Premultiplied;
            if (!dst.Valid() || dst.Format() != bgra || dst.Width() != width || dst.Height() != height)
                dst = core::FrameBuffer::Allocate(width, height, bgra);
            const Pq420Rgb reader(*img);
            if (core::PackSparsePqToBgra8(dst, options, &reader, Pq420Rgb::SparseRow, compact_)) {
                frame.delayMs = delays[index];
                frame.blend = core::BlendMode::Replace;
                frame.disposal = core::DisposalMethod::None;
                return DecodeStatus::Ok;
            }
            compact_ = {};
            dst = {};
            dense_ = true;
        }
#endif
        DecodeResult decoded = DecodeFrame(img, request, pixels_, std::move(frame.pixels),
                                           readAhead ? &sequence_ : nullptr, reuseBlocks);
        if (decoded.status != DecodeStatus::Ok) {
            return decoded.status;
        }
        const auto& pixels = decoded.image.frame;
        const auto format = hdr ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied;
        if (pixels.Width() != width || pixels.Height() != height || pixels.Format() != format) {
            return DecodeStatus::Corrupt;
        }
        peak = decoded.image.contentPeakNits;
        frame = {std::move(decoded.image.frame), 0, 0, delays[index], core::DisposalMethod::None, core::BlendMode::Replace};
        return DecodeStatus::Ok;
    }

private:
#if defined(_M_X64)
    struct SavedPlane {
        core::PageAlignedBuffer pixels;
        avifImage image{};
        std::atomic_bool ready{false};
    };
    struct SavedPlanes final : ExportPlanes {
        explicit SavedPlanes(size_t size) : count(size), frames(std::make_unique<SavedPlane[]>(size)) {}
        const size_t count;
        std::unique_ptr<SavedPlane[]> frames;
    };

    std::uint64_t PlaneSize() const noexcept {
        return 2ull * (std::uint64_t(width) * height + 2ull * ((width + 1) / 2) * ((height + 1) / 2));
    }

    bool SavePlane(std::size_t index, bool prefetch = false) {
        if (!LoopPlaneBudget()) {
            return false;
        }
        const auto& src = *sequence_.decoder->image;
        auto& slot = saved_->frames[index];
        if (slot.ready) return true;
        // Build a non-owning view over our own planes. Never keep decoder
        // pointers to ancillary data after starting the following AV1 read.
        auto& view = slot.image;
        view.width = width;
        view.height = height;
        view.depth = src.depth;
        view.yuvFormat = src.yuvFormat;
        view.yuvRange = src.yuvRange;
        view.colorPrimaries = src.colorPrimaries;
        view.transferCharacteristics = src.transferCharacteristics;
        view.matrixCoefficients = src.matrixCoefficients;
        for (unsigned c = 0; c < 3; ++c) {
            view.yuvPlanes[c] = src.yuvPlanes[c];
            view.yuvRowBytes[c] = src.yuvRowBytes[c];
        }
        if (!sequence_.Snapshot420(view)) {
            return false;
        }
        slot.pixels = std::move(sequence_.planes);
        savedBytes_ += slot.pixels.Size();
        slot.ready.store(true, std::memory_order_release);
        ++saved_->ready;
        nextPlane_ = index + 1;
        if (prefetch && nextPlane_ < saved_->count && !saved_->frames[nextPlane_].ready) {
            sequence_.StartNext();
        }
        return true;
    }

    mutable std::mutex snapshotMutex_;
    core::SparsePqScratch compact_;
    bool dense_ = false;
    std::shared_ptr<SavedPlanes> saved_;
    size_t failedPlane_ = SIZE_MAX;
    std::uint64_t savedBytes_ = 0;
    std::size_t nextPlane_ = 0;
#endif
    AnimationFile file_;
    AvifSequence sequence_;
    AvifPixels pixels_;
};

#endif

}  // namespace

#if !defined(YAIV_SHELL_AVIF_WEBP)
DecodeResult AvifDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    AnimationFile file(utf8Path);
    if (file.Status() != DecodeStatus::Ok) {
        return Fail(file.Status(), "AVIF: cannot read file");
    }
    const auto bytes = file.Bytes();
    if (core::SniffImageContainer(bytes.data(), bytes.size()) != core::ImageContainer::Avif) {
        return Fail(DecodeStatus::Unsupported, "not an AVIF file");
    }
    AvifDecoderPtr decoder(avifDecoderCreate(), avifDecoderDestroy);
    if (!decoder) {
        return Fail(DecodeStatus::OutOfMemory, "libavif: cannot create decoder");
    }
    avifResult status = Parse(*decoder, bytes);
    if (status == AVIF_RESULT_OK && !request.cancel.IsCancelled()) {
        status = avifDecoderNextImage(decoder.get());
    }
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    if (status != AVIF_RESULT_OK || decoder->image == nullptr) {
        return Fail(DecodeStatus::Unsupported, std::string("libavif: ") + avifResultToString(status));
    }
    AvifPixels pixels;
    DecodeResult result = DecodeFrame(decoder->image, request, pixels);
    if (result.status == DecodeStatus::Ok && decoder->imageCount > 1) {
        result.image.frameCount = static_cast<std::uint32_t>(decoder->imageCount);
        result.image.flags |= core::kImageFlagAnimated;
    }
    return result;
}
#else

core::DecodeResult DecodeAvifThumbnail(std::span<const std::uint8_t> bytes, const core::DecodeRequest& request) {
    if (core::SniffImageContainer(bytes.data(), bytes.size()) != core::ImageContainer::Avif) {
        return {};
    }
    AvifDecoderPtr decoder(avifDecoderCreate(), avifDecoderDestroy);
    if (!decoder) {
        return Fail(DecodeStatus::OutOfMemory, "libavif: cannot create decoder");
    }
    decoder->imageSizeLimit = 100000000;
    decoder->imageContentToDecode |= AVIF_IMAGE_CONTENT_GAIN_MAP;
    if (Parse(*decoder, bytes) != AVIF_RESULT_OK || !decoder->image) {
        return {};
    }
    const auto* source = decoder->image;
    if (source->transferCharacteristics != AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084 || decoder->alphaPresent ||
        source->gainMap || (source->transformFlags & AVIF_TRANSFORM_CLAP) != 0 ||
        ((source->transformFlags & AVIF_TRANSFORM_PASP) != 0 && source->pasp.hSpacing != source->pasp.vSpacing)) {
        return {};  // Leave SDR, alpha, gain maps and clean apertures to Windows.
    }
    if (avifDecoderNextImage(decoder.get()) != AVIF_RESULT_OK || !decoder->image) {
        return {};
    }
    source = decoder->image;
    if (source->transferCharacteristics != AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084 || source->alphaPlane ||
        source->gainMap) {
        return {};
    }

    const core::ScopedDecodeThreadLimit limit(2);
#if defined(_M_X64)
    if ((source->transformFlags & ~AVIF_TRANSFORM_PASP) == 0 && CanConvertPq420Rgb(*source)) {
        const auto [w, h] = core::FitWithin(source->width, source->height, request.maxWidth, request.maxHeight);
        if (w != source->width || h != source->height) {
            const Pq420Rgb reader(*source);
            const auto prim = core::PrimariesFromCicp(static_cast<std::uint8_t>(source->colorPrimaries));
            auto packed = core::PackOpaquePqThumbnail(source->width, source->height, w, h, prim, &reader,
                [](const void* context, std::uint32_t y, std::uint16_t* pixels) noexcept {
                    static_cast<const Pq420Rgb*>(context)->ConvertRow(y, pixels);
                });
            if (packed.frame.Valid()) {
                core::DecodedImage image;
                image.frame = std::move(packed.frame);
                image.flags = core::kImageFlagHdr | core::kImageFlagHighBitDepth;
                image.contentPeakNits = packed.contentPeakNits;
                image.formatName = "AVIF";
                if (FinishFrame(image, 1, source->width, source->height, request) == DecodeStatus::Ok &&
                    ApplyFormatPolicy(image, request)) {
                    return {DecodeStatus::Ok, std::move(image), {}};
                }
            }
        }
    }
#endif
    // The full-frame PQ conversion is the fallback for other HDR layouts.
    auto full = request;
    full.hdrPeakSamples = std::numeric_limits<std::uint32_t>::max();
    AvifPixels pixels;
    return DecodeFrame(source, full, pixels);
}
#endif

#if !defined(YAIV_SHELL_AVIF_WEBP)
core::AnimationDecodeResult AvifDecoder::DecodeAnimation(std::string_view utf8Path,
                                                        const core::AnimationRequest& request) {
    AvifSource source(utf8Path);
    const auto status = source.Open(request.cancel);
    if (status != DecodeStatus::Ok) {
        return {status, {}, "AVIF: cannot read animation"};
    }
    core::AnimationData animation;
    animation.canvasWidth = source.width;
    animation.canvasHeight = source.height;
    animation.totalPlays = source.totalPlays;
    animation.formatName = source.formatName;
    animation.hasAlpha = source.hasAlpha;
    std::uint64_t remaining = request.maxRawBytes;
    for (std::size_t index = 0; index < source.delays.size(); ++index) {
        const auto bytes = std::uint64_t(source.width) * source.height * (source.hdr ? 8u : 4u);
        if (bytes > remaining) {
            return {DecodeStatus::AnimationTooLarge, {}, "AVIF: animation exceeds the frame memory limit"};
        }
        core::AnimationFrame frame;
        float peak = 0.0f;
        const auto frameStatus = source.Read(index, request.cancel, frame, peak);
        if (frameStatus != DecodeStatus::Ok) {
            return {frameStatus, {}, "AVIF: cannot decode frame"};
        }
        if (frame.pixels.SizeBytes() > remaining) {
            return {DecodeStatus::AnimationTooLarge, {}, "AVIF: animation exceeds the frame memory limit"};
        }
        remaining -= frame.pixels.SizeBytes();
        animation.hdr = source.hdr;
        animation.contentPeakNits = std::max(animation.contentPeakNits, peak);
        animation.frames.push_back(std::move(frame));
    }
    return {DecodeStatus::Ok, std::move(animation), {}};
}

#endif

}  // namespace yaiv::native::codecs

#if !defined(YAIV_SHELL_AVIF_WEBP)
namespace yaiv::native {

AnimationSourceResult OpenAvifAnimation(std::string_view path, core::CancellationToken cancel) {
    auto source = std::make_unique<codecs::AvifSource>(path);
    const auto status = source->Open(cancel);
    return {status, status == core::DecodeStatus::Ok ? std::move(source) : nullptr};
}

}  // namespace yaiv::native
#endif

#endif  // YAIV_HAVE_LIBAVIF
