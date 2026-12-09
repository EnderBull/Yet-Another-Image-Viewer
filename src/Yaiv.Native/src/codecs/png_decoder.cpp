// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/png_decoder.h"

#if defined(YAIV_HAVE_LIBPNG)

#include <png.h>
#include <zlib.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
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
    core::AnimationFrame output;
    PngBytes png;
    bool usesIdat = false;
    bool hasPixels = false;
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
    frame.output.left = static_cast<int>(x);
    frame.output.top = static_cast<int>(y);
    const unsigned numerator = png_get_uint_16(control.data() + 20);
    const unsigned denominator = png_get_uint_16(control.data() + 22);
    const unsigned divisor = denominator == 0 ? 100u : denominator;
    frame.output.delayMs = (numerator * 1000u + divisor / 2u) / divisor;
    constexpr std::array disposal{core::DisposalMethod::None, core::DisposalMethod::RestoreBackground,
                                  core::DisposalMethod::RestorePrevious};
    frame.output.disposal = disposal[control[24]];
    frame.output.blend = control[25] == 0 ? core::BlendMode::Replace : core::BlendMode::AlphaOver;
    return true;
}

}  // namespace

DecodeResult PngDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status, "PNG: cannot read file");
    }
    const auto header = core::ParsePngHeader(file.bytes.data(), file.bytes.size());
    if (!header) {
        return Fail(DecodeStatus::Unsupported, "not a PNG stream");
    }
    DecodeResult result = DecodePng(file.bytes, request);
    if (result.status == DecodeStatus::Ok && header->animationFrames > 0) {
        result.image.formatName = "APNG";
        result.image.frameCount = header->animationFrames;
        result.image.flags |= core::kImageFlagAnimated;
    }
    return result;
}

core::AnimationDecodeResult PngDecoder::DecodeAnimation(std::string_view utf8Path,
                                                       const core::AnimationRequest& request) {
    if (request.cancel.IsCancelled()) {
        return {DecodeStatus::Cancelled, {}, {}};
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return {file.status, {}, "PNG: cannot read file"};
    }
    const auto header = core::ParsePngHeader(file.bytes.data(), file.bytes.size());
    if (!header || header->animationFrames < 2) {
        return {DecodeStatus::Unsupported, {}, {}};
    }
    const bool hdr = header->cicp && core::IsHdrCicp(*header->cicp);
    const auto format = hdr ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied;
    const auto bpp = core::BytesPerPixel(format);
    if (header->width == 0 || header->height == 0 ||
        header->width > PNG_UINT_31_MAX || header->height > PNG_UINT_31_MAX) {
        return {DecodeStatus::Corrupt, {}, "APNG: invalid canvas size"};
    }
    if (header->width > request.maxRawBytes / bpp / header->height) {
        return {DecodeStatus::AnimationTooLarge, {}, "APNG: canvas exceeds the memory limit"};
    }

    const ByteSpan bytes(file.bytes);
    constexpr std::size_t signatureSize = 8;
    constexpr std::size_t headerEnd = signatureSize + 12 + 13;
    if (bytes.size() < headerEnd) {
        return {DecodeStatus::Corrupt, {}, "APNG: incomplete header"};
    }
    std::array<std::uint8_t, 13> ihdr{};
    std::memcpy(ihdr.data(), bytes.data() + signatureSize + 8, ihdr.size());
    PngBytes globalChunks;
    bool seenControl = false;
    bool seenIdat = false;
    std::uint64_t sequence = 0;
    std::uint64_t remaining = request.maxRawBytes;
    core::AnimationData animation;
    animation.canvasWidth = header->width;
    animation.canvasHeight = header->height;
    animation.formatName = "APNG";
    animation.hdr = hdr;
    ApngFrame frame;
    core::DecodeRequest frameRequest;
    frameRequest.allowHdrPromotion = hdr;
    frameRequest.cancel = request.cancel;

    auto finishFrame = [&]() -> DecodeStatus {
        if (frame.png.empty()) {
            return DecodeStatus::Ok;
        }
        if (!frame.hasPixels || animation.frames.size() >= header->animationFrames) {
            return DecodeStatus::Corrupt;
        }
        AppendChunk(frame.png, "IEND", {});
        DecodeResult decoded = DecodePng(frame.png, frameRequest);
        if (decoded.status != DecodeStatus::Ok) {
            return decoded.status;
        }
        if (decoded.image.frame.Format() != format) {
            return DecodeStatus::Corrupt;
        }
        animation.contentPeakNits = std::max(animation.contentPeakNits, decoded.image.contentPeakNits);
        frame.output.pixels = std::move(decoded.image.frame);
        animation.frames.push_back(std::move(frame.output));
        return DecodeStatus::Ok;
    };

    // libpng decodes each frame as a standalone PNG built with the original
    // palette/colour chunks and the frame's dimensions and compressed data.
    for (std::size_t pos = headerEnd; bytes.size() - pos >= 12;) {
        if (request.cancel.IsCancelled()) {
            return {DecodeStatus::Cancelled, {}, {}};
        }
        const std::uint32_t length = png_get_uint_32(bytes.data() + pos);
        if (length > bytes.size() - pos - 12) {
            break;
        }
        const auto* typeData = bytes.data() + pos + 4;
        const std::string_view type(reinterpret_cast<const char*>(typeData), 4);
        const ByteSpan body = bytes.subspan(pos + 8, length);
        const ByteSpan chunk = bytes.subspan(pos, static_cast<std::size_t>(length) + 12);
        pos += chunk.size();

        if (type == "acTL" || type == "fcTL" || type == "fdAT") {
            if (crc32_z(0, typeData, body.size() + 4) != png_get_uint_32(body.data() + body.size())) {
                break;
            }
            if (type != "acTL" && (body.size() < 4 || png_get_uint_32(body.data()) != sequence++)) {
                break;
            }
        }
        if (type == "acTL") {
            if (seenControl || seenIdat || body.size() != 8 || png_get_uint_32(body.data()) != header->animationFrames) {
                break;
            }
            seenControl = true;
            animation.totalPlays = png_get_uint_32(body.data() + 4);
        } else if (type == "fcTL" || type == "IEND") {
            const DecodeStatus status = finishFrame();
            if (status != DecodeStatus::Ok) {
                return {status, {}, "APNG: cannot decode frame"};
            }
            if (type == "IEND") {
                if (seenIdat && body.empty() && animation.frames.size() == header->animationFrames) {
                    return {DecodeStatus::Ok, std::move(animation), {}};
                }
                break;
            }
            frame = {};
            if (!seenControl || !ReadFrameControl(body, *header, frame)) {
                break;
            }
            frame.usesIdat = !seenIdat;
            if (frame.usesIdat && (frame.width != header->width || frame.height != header->height)) {
                break;
            }
            if (frame.width > remaining / bpp / frame.height) {
                return {DecodeStatus::AnimationTooLarge, {}, "APNG: animation exceeds the frame memory limit"};
            }
            remaining -= static_cast<std::uint64_t>(bpp) * frame.width * frame.height;
            frame.png.assign(bytes.begin(), bytes.begin() + signatureSize);
            png_save_uint_32(ihdr.data(), frame.width);
            png_save_uint_32(ihdr.data() + 4, frame.height);
            AppendChunk(frame.png, "IHDR", ihdr);
            frame.png.insert(frame.png.end(), globalChunks.begin(), globalChunks.end());
        } else if (type == "IDAT") {
            seenIdat = true;
            if (frame.usesIdat) {
                frame.png.insert(frame.png.end(), chunk.begin(), chunk.end());
                frame.hasPixels = true;
            } else if (!frame.png.empty()) {
                break;
            }
        } else if (type == "fdAT") {
            if (!seenIdat || frame.png.empty() || frame.usesIdat) {
                break;
            }
            AppendChunk(frame.png, "IDAT", body.subspan(4));
            frame.hasPixels = true;
        } else if (!seenIdat) {
            if (!frame.png.empty()) {
                // Shared palette and colour information can follow the first fcTL.
                frame.png.insert(frame.png.end(), chunk.begin(), chunk.end());
            }
            globalChunks.insert(globalChunks.end(), chunk.begin(), chunk.end());
        }
    }
    return {DecodeStatus::Corrupt, {}, "APNG: invalid frame sequence"};
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBPNG
