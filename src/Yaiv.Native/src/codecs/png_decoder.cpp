// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/png_decoder.h"

#if defined(YAIV_HAVE_LIBPNG)

#include <png.h>
#include <zlib.h>
#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
#include <libdeflate.h>
#endif
#if defined(_M_X64)
#include <emmintrin.h>
#endif

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <future>
#include <map>
#include <new>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "animation_source.h"
#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/image_probe.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

// Everything touched between setjmp and longjmp is plain data (no destructors).
struct PngJob {
    png_structp png = nullptr;
    png_infop info = nullptr;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::size_t pos = 0;
    png_uint_32 width = 0;
    png_uint_32 height = 0;
    int bitDepth = 0;
    int colorType = 0;
    int channels = 0;
    std::size_t rowBytes = 0;
    bool hasCicp = false;
    png_byte cicp[4] = {0, 0, 0, 0};
    png_bytep icc = nullptr;
    png_uint_32 iccLength = 0;
    bool linearGamma = false;
    char error[160] = {0};
};

void ReadFn(png_structp png, png_bytep out, size_t n) {
    auto* job = static_cast<PngJob*>(png_get_io_ptr(png));
    if (n > job->size - job->pos) {
        png_error(png, "unexpected end of PNG data");
    }
    std::memcpy(out, job->data + job->pos, n);
    job->pos += n;
}

void ErrorFn(png_structp png, png_const_charp message) {
    auto* job = static_cast<PngJob*>(png_get_error_ptr(png));
    if (job != nullptr && message != nullptr) {
        std::size_t n = 0;
        while (n + 1 < sizeof(job->error) && message[n] != '\0') {
            job->error[n] = message[n];
            ++n;
        }
        job->error[n] = '\0';
    }
    png_longjmp(png, 1);
}

void WarnFn(png_structp, png_const_charp) {}

#if defined(_MSC_VER)
// The two setjmp frames below hold no C++ objects with destructors (PngJob is
// plain data owned by the caller), so longjmp never skips a destructor.
#pragma warning(push)
#pragma warning(disable : 4611)
#endif

// setjmp frame #1: header, colour metadata, transformations.
int ReadHeader(PngJob* job) {
    if (setjmp(png_jmpbuf(job->png))) {
        return 0;
    }
    png_set_read_fn(job->png, job, ReadFn);
    png_read_info(job->png, job->info);
    png_get_IHDR(job->png, job->info, &job->width, &job->height, &job->bitDepth, &job->colorType, nullptr, nullptr,
                 nullptr);
#if defined(PNG_cICP_SUPPORTED)
    png_byte cp = 0, tc = 0, mc = 0, fr = 0;
    if (png_get_cICP(job->png, job->info, &cp, &tc, &mc, &fr) != 0) {
        job->hasCicp = true;
        job->cicp[0] = cp;
        job->cicp[1] = tc;
        job->cicp[2] = mc;
        job->cicp[3] = fr;
    }
#endif
    png_charp name = nullptr;
    int compression = 0;
    if (png_get_iCCP(job->png, job->info, &name, &compression, &job->icc, &job->iccLength) == 0) {
        job->icc = nullptr;
        job->iccLength = 0;
    }
    double gamma = 0.0;
    if (png_get_valid(job->png, job->info, PNG_INFO_sRGB) == 0 && png_get_gAMA(job->png, job->info, &gamma) != 0) {
        job->linearGamma = std::fabs(gamma - 1.0) < 0.01;
    }
    png_set_expand(job->png);  // palette -> RGB, grey < 8 bit -> 8 bit, tRNS -> alpha
    if constexpr (std::endian::native == std::endian::little) {
        if (job->bitDepth == 16) {
            png_set_swap(job->png);  // PNG samples are big-endian
        }
    }
    png_set_interlace_handling(job->png);
    png_read_update_info(job->png, job->info);
    job->channels = png_get_channels(job->png, job->info);
    job->bitDepth = png_get_bit_depth(job->png, job->info);
    job->colorType = png_get_color_type(job->png, job->info);
    job->rowBytes = png_get_rowbytes(job->png, job->info);
    return 1;
}

// setjmp frame #2: pixel data (rows point into caller-owned memory).
int ReadImage(PngJob* job, png_bytepp rows) {
    if (setjmp(png_jmpbuf(job->png))) {
        return 0;
    }
    png_read_image(job->png, rows);
    return 1;
}

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

class PngGuard {
public:
    explicit PngGuard(PngJob& job) : job_(job) {}
    ~PngGuard() {
        if (job_.png != nullptr) {
            png_destroy_read_struct(&job_.png, job_.info != nullptr ? &job_.info : nullptr, nullptr);
        }
    }
    PngGuard(const PngGuard&) = delete;
    PngGuard& operator=(const PngGuard&) = delete;

private:
    PngJob& job_;
};

DecodeResult DecodePng(std::span<const std::uint8_t> bytes, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    PngJob job;
    job.data = bytes.data();
    job.size = bytes.size();
    PngGuard guard(job);
    job.png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &job, ErrorFn, WarnFn);
    if (job.png == nullptr) {
        return Fail(DecodeStatus::OutOfMemory, "libpng: cannot create read struct");
    }
    job.info = png_create_info_struct(job.png);
    if (job.info == nullptr) {
        return Fail(DecodeStatus::OutOfMemory, "libpng: cannot create info struct");
    }
    if (ReadHeader(&job) == 0 || job.width == 0 || job.height == 0 || (job.bitDepth != 8 && job.bitDepth != 16) ||
        job.channels < 1 || job.channels > 4) {
        return Fail(DecodeStatus::Unsupported, std::string("libpng: ") + job.error);
    }
    std::vector<std::uint8_t> pixels;
    std::vector<png_bytep> rows;
    try {
        pixels.resize(job.rowBytes * job.height);
        rows.resize(job.height);
    } catch (const std::bad_alloc&) {
        return Fail(DecodeStatus::OutOfMemory, "PNG: out of memory");
    }
    for (png_uint_32 y = 0; y < job.height; ++y) {
        rows[y] = pixels.data() + static_cast<std::size_t>(y) * job.rowBytes;
    }
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    if (ReadImage(&job, rows.data()) == 0) {
        return Fail(DecodeStatus::Unsupported, std::string("libpng: ") + job.error);
    }

    color::ConvertRequest cr;
    cr.view.data = pixels.data();
    cr.view.width = job.width;
    cr.view.height = job.height;
    cr.view.stride = job.rowBytes;
    cr.view.type = job.bitDepth == 16 ? core::SampleType::U16 : core::SampleType::U8;
    cr.view.model = job.channels <= 2 ? core::ColorModel::Gray : core::ColorModel::Rgb;
    cr.view.hasAlpha = job.channels == 2 || job.channels == 4;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.fallback.hdrPeakSamples = request.hdrPeakSamples;
    cr.cancel = request.cancel;
    if (job.hasCicp) {
        // cICP overrides iCCP / gAMA (PNG third edition).
        const core::CicpInfo cicp{job.cicp[0], job.cicp[1], job.cicp[2], job.cicp[3]};
        cr.fallback.transfer = core::TransferFromCicp(cicp.transferCharacteristics);
        cr.fallback.primaries = core::PrimariesFromCicp(cicp.colourPrimaries);
        if (core::IsHdrCicp(cicp)) {
            cr.forceScRgb = true;
            cr.hdr = true;
        }
    } else {
        if (job.icc != nullptr && job.iccLength > 0) {
            cr.icc = std::span<const std::uint8_t>(job.icc, job.iccLength);
        }
        if (job.linearGamma) {
            cr.fallback.transfer = core::TransferFunction::Linear;
        }
    }
    core::DecodedImage image;
    image.formatName = "PNG";
    const DecodeStatus s = color::ConvertToImage(image, cr);
    if (s != DecodeStatus::Ok) {
        return Fail(s, "PNG colour conversion failed");
    }
    if (FinishFrame(image, 1, job.width, job.height, request) != DecodeStatus::Ok || !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "PNG: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

using PngBytes = std::vector<std::uint8_t>;
using ByteSpan = std::span<const std::uint8_t>;

void AppendChunk(PngBytes& png, std::string_view type, ByteSpan body) {
    const std::size_t start = png.size();
    png.resize(start + 4);
    png_save_uint_32(png.data() + start, static_cast<png_uint_32>(body.size()));
    png.insert(png.end(), type.begin(), type.end());
    if (!body.empty()) {
        png.insert(png.end(), body.begin(), body.end());
    }
    const auto checksum = crc32_z(0, png.data() + start + 4, type.size() + body.size());
    const std::size_t end = png.size();
    png.resize(end + 4);
    png_save_uint_32(png.data() + end, static_cast<png_uint_32>(checksum));
}

struct ApngFrame {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    core::AnimationFrame control;
    std::vector<ByteSpan> chunks;
    std::size_t restart = 0;
    bool usesIdat = false;
};

bool ReadFrameControl(ByteSpan control, const core::PngInfo& header, ApngFrame& frame) {
    if (control.size() != 26) {
        return false;
    }
    frame.width = png_get_uint_32(control.data() + 4);
    frame.height = png_get_uint_32(control.data() + 8);
    const auto x = png_get_uint_32(control.data() + 12);
    const auto y = png_get_uint_32(control.data() + 16);
    if (frame.width == 0 || frame.height == 0 || frame.width > header.width || frame.height > header.height ||
        x > header.width - frame.width || y > header.height - frame.height || control[24] > 2 || control[25] > 1) {
        return false;
    }
    frame.control.left = static_cast<int>(x);
    frame.control.top = static_cast<int>(y);
    const unsigned numerator = png_get_uint_16(control.data() + 20);
    const unsigned denominator = png_get_uint_16(control.data() + 22);
    const unsigned divisor = denominator == 0 ? 100u : denominator;
    frame.control.delayMs = (numerator * 1000u + divisor / 2u) / divisor;
    constexpr std::array disposal{core::DisposalMethod::None, core::DisposalMethod::RestoreBackground,
                                  core::DisposalMethod::RestorePrevious};
    frame.control.disposal = disposal[control[24]];
    frame.control.blend = control[25] == 0 ? core::BlendMode::Replace : core::BlendMode::AlphaOver;
    return true;
}

#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
int Paeth(int left, int up, int diagonal) noexcept {
    const int a = std::abs(up - diagonal);
    const int b = std::abs(left - diagonal);
    const int c = std::abs(left + up - 2 * diagonal);
    return a <= b && a <= c ? left : b <= c ? up : diagonal;
}

bool Unfilter(std::uint8_t* row, const std::uint8_t* previous, std::size_t size, unsigned pixelBytes) noexcept {
    const auto filter = *row++;
    if (filter == 0 || (filter == 2 && !previous)) {
        return true;
    }
    if (filter == 2) {
        for (std::size_t i = 0; i < size; ++i) {
            row[i] += previous[i];
        }
        return true;
    }
    if (filter == 1 || (filter == 4 && !previous)) {
#if defined(_M_X64)
        if (pixelBytes == 8) {
            auto carry = _mm_setzero_si128();
            std::size_t i = 0;
            for (; i + 16 <= size; i += 16) {
                auto values = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + i));
                values = _mm_add_epi8(values, _mm_slli_si128(values, 8));
                values = _mm_add_epi8(values, carry);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(row + i), values);
                carry = _mm_unpackhi_epi64(values, values);
            }
            for (i = std::max<std::size_t>(pixelBytes, i); i < size; ++i) {
                row[i] += row[i - pixelBytes];
            }
            return true;
        }
#endif
        for (std::size_t i = pixelBytes; i < size; ++i) {
            row[i] += row[i - pixelBytes];
        }
        return true;
    }
    if (filter > 4) {
        return false;
    }
    for (std::size_t i = 0; i < size; ++i) {
        const int left = i < pixelBytes ? 0 : row[i - pixelBytes];
        const int up = previous ? previous[i] : 0;
        const int diagonal = previous && i >= pixelBytes ? previous[i - pixelBytes] : 0;
        row[i] += static_cast<std::uint8_t>(filter == 3 ? (left + up) / 2 : Paeth(left, up, diagonal));
    }
    return true;
}

#endif

class ApngSource final : public AnimationSource {
public:
    explicit ApngSource(std::string_view path) : file_(path) {}

#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
    ~ApngSource() override { ReleaseReadAhead(); }

    void ReleaseReadAhead() override {
        if (pending_.valid()) {
            pending_.wait();
            pending_ = {};
        }
        nextScratch_.Reset();
    }
#endif

    DecodeStatus Open(core::CancellationToken cancel) {
        if (file_.Status() != DecodeStatus::Ok) {
            return file_.Status();
        }
        const ByteSpan bytes = file_.Bytes();
        const auto header = core::ParsePngHeader(bytes.data(), bytes.size());
        if (!header || header->animationFrames < 2) {
            return DecodeStatus::Unsupported;
        }
        hdr = header->cicp && core::IsHdrCicp(*header->cicp);
        width = header->width;
        height = header->height;
        formatName = "APNG";
        if (width == 0 || height == 0 || width > PNG_UINT_31_MAX || height > PNG_UINT_31_MAX ||
            bytes.size() < kHeaderEnd) {
            return DecodeStatus::Corrupt;
        }

        std::memcpy(ihdr_.data(), bytes.data() + kSignature + 8, ihdr_.size());
#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
        fastPq_ = hdr && header->cicp && header->cicp->transferCharacteristics == 16 &&
                  header->bitDepth == 16 && (header->colorType == 2 || header->colorType == 6) &&
                  ihdr_[10] == 0 && ihdr_[11] == 0 && ihdr_[12] == 0 && ValidCrc(bytes.subspan(kSignature, 25));
        primaries_ = header->cicp ? core::PrimariesFromCicp(header->cicp->colourPrimaries) : core::ColorPrimaries::Bt709;
#endif
        bool seenControl = false;
        bool seenIdat = false;
        std::uint64_t sequence = 0;
        std::size_t restart = 0;
        for (std::size_t pos = kHeaderEnd; bytes.size() - pos >= 12;) {
            if (cancel.IsCancelled()) {
                return DecodeStatus::Cancelled;
            }
            const std::uint32_t length = png_get_uint_32(bytes.data() + pos);
            if (length > bytes.size() - pos - 12) {
                break;
            }
            const ByteSpan chunk = bytes.subspan(pos, static_cast<std::size_t>(length) + 12);
            const std::string_view type(reinterpret_cast<const char*>(chunk.data() + 4), 4);
            const ByteSpan body = chunk.subspan(8, length);
            pos += chunk.size();

            if ((type == "acTL" || type == "fcTL") && !ValidCrc(chunk)) {
                break;
            }
            if ((type == "fcTL" || type == "fdAT") &&
                (body.size() < 4 || png_get_uint_32(body.data()) != sequence++)) {
                break;
            }
            if (type == "acTL") {
                if (seenControl || seenIdat || body.size() != 8 ||
                    png_get_uint_32(body.data()) != header->animationFrames) {
                    break;
                }
                seenControl = true;
                totalPlays = png_get_uint_32(body.data() + 4);
            } else if (type == "fcTL") {
                if (!seenControl || frames_.size() >= header->animationFrames ||
                    (!frames_.empty() && frames_.back().chunks.empty())) {
                    break;
                }
                ApngFrame frame;
                if (!ReadFrameControl(body, *header, frame)) {
                    break;
                }
                frame.usesIdat = !seenIdat;
                const bool full = frame.width == width && frame.height == height;
                if (frame.usesIdat && !full) {
                    break;
                }
                if (full && frame.control.blend == core::BlendMode::Replace &&
                    frame.control.disposal != core::DisposalMethod::RestorePrevious) {
                    restart = frames_.size();
                }
                frame.restart = restart;
                delays.push_back(frame.control.delayMs);
                frames_.push_back(std::move(frame));
            } else if (type == "IDAT") {
                seenIdat = true;
                if (!frames_.empty()) {
                    if (!frames_.back().usesIdat) {
                        break;
                    }
                    frames_.back().chunks.push_back(chunk);
                }
            } else if (type == "fdAT") {
                if (!seenIdat || frames_.empty() || frames_.back().usesIdat) {
                    break;
                }
                frames_.back().chunks.push_back(chunk);
            } else if (type == "IEND") {
                if (seenIdat && body.empty() && frames_.size() == header->animationFrames &&
                    !frames_.back().chunks.empty()) {
                    return DecodeStatus::Ok;
                }
                break;
            } else if (!seenIdat) {
#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
                if (type == "tRNS" || (type == "cICP" && !ValidCrc(chunk)) ||
                    (type != "PLTE" && type[0] >= 'A' && type[0] <= 'Z')) {
                    fastPq_ = false;
                }
#endif
                globals_.insert(globals_.end(), chunk.begin(), chunk.end());
            }
        }
        return DecodeStatus::Corrupt;
    }

    std::size_t RestartAt(std::size_t index) const noexcept override { return frames_[index].restart; }

#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
    std::vector<std::size_t> ReplaySlots(core::CancellationToken cancel) const override {
        if (!fastPq_ || file_.Bytes().size() > 128u * 1024 * 1024) {
            return {};
        }
        const auto less = [](ByteSpan a, ByteSpan b) {
            return a.size() != b.size() ? a.size() < b.size() : std::memcmp(a.data(), b.data(), a.size()) < 0;
        };
        std::map<ByteSpan, std::size_t, decltype(less)> unique;
        std::vector<std::size_t> slots;
        for (const auto& entry : frames_) {
            if (cancel.IsCancelled() || entry.width != width || entry.height != height ||
                entry.control.blend != core::BlendMode::Replace ||
                entry.control.disposal == core::DisposalMethod::RestorePrevious || entry.chunks.size() != 1) {
                return {};
            }
            // IHDR and color metadata are shared. Check each chunk's CRC
            // separately, then compare the complete zlib streams (no sequence ID).
            const auto chunk = entry.chunks.front();
            const auto prefix = entry.usesIdat ? 8u : 12u;
            if (chunk.size() <= prefix + 4 || !ValidCrc(chunk)) {
                return {};
            }
            const auto payload = chunk.subspan(prefix, chunk.size() - prefix - 4);
            slots.push_back(unique.try_emplace(payload, unique.size()).first->second);
        }
        return slots;
    }
#endif

    DecodeStatus Read(std::size_t index, core::CancellationToken cancel,
                      core::AnimationFrame& frame, float& peak, bool prefetch = false) override {
        if (cancel.IsCancelled()) {
            return DecodeStatus::Cancelled;
        }
        const auto& entry = frames_[index];
        DecodeResult decoded;
#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
        if (fastPq_) {
            decoded = DecodePq(index, cancel, std::move(frame.pixels), prefetch);
        } else
#endif
        {
            decoded = DecodeFramePng(entry, cancel);
        }
        if (decoded.status != DecodeStatus::Ok) {
            return decoded.status == DecodeStatus::Unsupported ? DecodeStatus::Corrupt : decoded.status;
        }
        const auto format = hdr ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied;
        if (decoded.image.frame.Format() != format) {
            return DecodeStatus::Corrupt;
        }
        peak = decoded.image.contentPeakNits;
        frame.left = entry.control.left;
        frame.top = entry.control.top;
        frame.delayMs = entry.control.delayMs;
        frame.disposal = entry.control.disposal;
        frame.blend = entry.control.blend;
        frame.pixels = std::move(decoded.image.frame);
        return DecodeStatus::Ok;
    }

    std::uint64_t FrameBytes(std::size_t index) const noexcept {
        return std::uint64_t(frames_[index].width) * frames_[index].height * (hdr ? 8u : 4u);
    }

private:
    DecodeResult DecodeFramePng(const ApngFrame& entry, core::CancellationToken cancel) const {
        const auto bytes = file_.Bytes();
        PngBytes png(bytes.begin(), bytes.begin() + kSignature);
        auto ihdr = ihdr_;
        png_save_uint_32(ihdr.data(), entry.width);
        png_save_uint_32(ihdr.data() + 4, entry.height);
        AppendChunk(png, "IHDR", ihdr);
        png.insert(png.end(), globals_.begin(), globals_.end());
        for (const ByteSpan chunk : entry.chunks) {
            if (entry.usesIdat) {
                png.insert(png.end(), chunk.begin(), chunk.end());
            } else {
                if (!ValidCrc(chunk)) {
                    return Fail(DecodeStatus::Corrupt, "APNG: frame checksum mismatch");
                }
                AppendChunk(png, "IDAT", chunk.subspan(12, chunk.size() - 16));
            }
        }
        AppendChunk(png, "IEND", {});
        core::DecodeRequest request;
        request.cancel = cancel;
        request.allowHdrPromotion = hdr;
        request.hdrPeakSamples = 65536;
        return DecodePng(png, request);
    }

#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
    DecodeStatus InflatePq(const ApngFrame& entry, core::PageAlignedBuffer& scratch) {
        compressed_.clear();
        ByteSpan source;
        for (ByteSpan chunk : entry.chunks) {
            if (!ValidCrc(chunk)) {
                return DecodeStatus::Corrupt;
            }
            const auto prefix = entry.usesIdat ? 8u : 12u;
            source = chunk.subspan(prefix, chunk.size() - prefix - 4);
            if (entry.chunks.size() > 1) {
                compressed_.insert(compressed_.end(), source.begin(), source.end());
            }
        }
        if (entry.chunks.size() > 1) {
            source = compressed_;
        }
        if (!deflate_) {
            deflate_.reset(libdeflate_alloc_decompressor());
        }
        const bool alpha = ihdr_[9] == 6;
        const unsigned pixelBytes = alpha ? 8u : 6u;
        const auto rowBytes = static_cast<std::size_t>(entry.width) * pixelBytes;
        const auto stride = rowBytes + 1;
        const auto size = stride * entry.height;
        if (scratch.Size() < size) {
            scratch = core::PageAlignedBuffer::Allocate(size);
        }
        if (!scratch.Valid() || !deflate_) {
            return DecodeStatus::OutOfMemory;
        }
        auto* pixels = reinterpret_cast<std::uint8_t*>(scratch.Data());
        if (libdeflate_zlib_decompress(deflate_.get(), source.data(), source.size(), pixels, size, nullptr) !=
            LIBDEFLATE_SUCCESS) {
            return DecodeStatus::Corrupt;
        }
        for (std::uint32_t y = 0; y < entry.height; ++y) {
            auto* row = pixels + static_cast<std::size_t>(y) * stride;
            if (!Unfilter(row, y == 0 ? nullptr : row - stride + 1, rowBytes, pixelBytes)) {
                return DecodeStatus::Corrupt;
            }
        }
        return DecodeStatus::Ok;
    }

    DecodeResult DecodePq(std::size_t index, core::CancellationToken cancel,
                          core::FrameBuffer destination, bool prefetch) {
        const auto& entry = frames_[index];
        // Only one inflate may use compressed_ and deflate_ at a time. The
        // foreground packer reads a separate buffer and never touches either.
        bool ready = false;
        if (pending_.valid()) {
            const auto status = pending_.get();
            if (nextIndex_ == index && status != DecodeStatus::OutOfMemory) {
                if (status != DecodeStatus::Ok) {
                    return Fail(status, "APNG: invalid compressed frame");
                }
                std::swap(scratch_, nextScratch_);
                ready = true;
            }
        }
        if (!ready) {
            nextScratch_.Reset();
            const auto status = InflatePq(entry, scratch_);
            if (status != DecodeStatus::Ok) {
                return Fail(status, "APNG: cannot decompress frame");
            }
        }
        if (cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        const auto next = (index + 1) % frames_.size();
        if (prefetch && static_cast<std::uint64_t>(entry.width) * entry.height >= 1'000'000 &&
            entry.width == frames_[next].width && entry.height == frames_[next].height &&
            core::ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency()) >= 8) {
            try {
                nextIndex_ = next;
                pending_ = std::async(std::launch::async, [this, next] {
                    try {
                        return InflatePq(frames_[next], nextScratch_);
                    } catch (const std::bad_alloc&) {
                        return DecodeStatus::OutOfMemory;  // Retry on demand with one buffer.
                    }
                });
            } catch (const std::system_error&) {
                // No worker available. Continue synchronously on the next read.
            } catch (const std::bad_alloc&) {
            }
        }
        if (!pending_.valid()) {
            nextScratch_.Reset();
        }
        // Unfilter in PNG byte order. The HDR packer swaps samples as it consumes
        // them, avoiding a second read/write pass over the entire 16-bit image.
        const bool alpha = ihdr_[9] == 6;
        core::PixelView view;
        view.data = scratch_.Data() + 1;
        view.width = entry.width;
        view.height = entry.height;
        view.stride = static_cast<std::size_t>(entry.width) * (alpha ? 8u : 6u) + 1;
        view.type = core::SampleType::U16;
        view.model = core::ColorModel::Rgb;
        view.hasAlpha = alpha;
        core::PackOptions options;
        options.transfer = core::TransferFunction::Pq;
        options.primaries = primaries_;
        options.hdrPeakSamples = 65536;
        DecodeResult result;
        result.status = PackInto(result.image, view, options, true, true, std::move(destination), std::endian::big);
        return result;
    }
#endif

    static bool ValidCrc(ByteSpan chunk) noexcept {
        return crc32_z(0, chunk.data() + 4, chunk.size() - 8) ==
               png_get_uint_32(chunk.data() + chunk.size() - 4);
    }

    static constexpr std::size_t kSignature = 8;
    static constexpr std::size_t kHeaderEnd = kSignature + 12 + 13;
    AnimationFile file_;
    std::array<std::uint8_t, 13> ihdr_{};
    PngBytes globals_;
    std::vector<ApngFrame> frames_;
#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
    bool fastPq_ = false;
    core::ColorPrimaries primaries_ = core::ColorPrimaries::Bt709;
    std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)> deflate_{
        nullptr, libdeflate_free_decompressor};
    core::PageAlignedBuffer scratch_;
    PngBytes compressed_;
    core::PageAlignedBuffer nextScratch_;
    std::size_t nextIndex_ = 0;
    std::future<DecodeStatus> pending_;
#endif
};

}  // namespace

DecodeResult PngDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    AnimationFile file(utf8Path);
    if (file.Status() != DecodeStatus::Ok) {
        return Fail(file.Status(), "PNG: cannot read file");
    }
    const auto bytes = file.Bytes();
    const auto header = core::ParsePngHeader(bytes.data(), bytes.size());
    if (!header) {
        return Fail(DecodeStatus::Unsupported, "not a PNG stream");
    }
    DecodeResult result = DecodePng(bytes, request);
    if (result.status == DecodeStatus::Ok && header->animationFrames > 0) {
        result.image.formatName = "APNG";
        result.image.frameCount = header->animationFrames;
        result.image.flags |= core::kImageFlagAnimated;
    }
    return result;
}

core::AnimationDecodeResult PngDecoder::DecodeAnimation(std::string_view utf8Path,
                                                       const core::AnimationRequest& request) {
    ApngSource source(utf8Path);
    const auto status = source.Open(request.cancel);
    if (status != DecodeStatus::Ok) {
        return {status, {}, "APNG: cannot read animation"};
    }
    if (source.width > request.maxRawBytes / (source.hdr ? 8u : 4u) / source.height) {
        return {DecodeStatus::AnimationTooLarge, {}, "APNG: canvas exceeds the memory limit"};
    }
    core::AnimationData animation;
    animation.canvasWidth = source.width;
    animation.canvasHeight = source.height;
    animation.totalPlays = source.totalPlays;
    animation.formatName = source.formatName;
    animation.hdr = source.hdr;
    std::uint64_t remaining = request.maxRawBytes;
    for (std::size_t index = 0; index < source.delays.size(); ++index) {
        const auto bytes = source.FrameBytes(index);
        if (bytes > remaining) {
            return {DecodeStatus::AnimationTooLarge, {}, "APNG: animation exceeds the frame memory limit"};
        }
        remaining -= bytes;
        core::AnimationFrame frame;
        float peak = 0.0f;
        const auto frameStatus = source.Read(index, request.cancel, frame, peak);
        if (frameStatus != DecodeStatus::Ok) {
            return {frameStatus, {}, "APNG: cannot decode frame"};
        }
        animation.contentPeakNits = std::max(animation.contentPeakNits, peak);
        animation.frames.push_back(std::move(frame));
    }
    return {DecodeStatus::Ok, std::move(animation), {}};
}

}  // namespace yaiv::native::codecs

namespace yaiv::native {

AnimationSourceResult OpenPngAnimation(std::string_view path, core::CancellationToken cancel) {
    auto source = std::make_unique<codecs::ApngSource>(path);
    const auto status = source->Open(cancel);
    return {status, status == core::DecodeStatus::Ok ? std::move(source) : nullptr};
}

}  // namespace yaiv::native

#endif  // YAIV_HAVE_LIBPNG
