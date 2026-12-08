// SPDX-License-Identifier: GPL-3.0-or-later
#include "edit/edit_encoders.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

#include "yaiv/core/bmp_encoder.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/exif_preserve.h"
#include "yaiv/core/gainmap_encode.h"

#if defined(YAIV_HAVE_TURBOJPEG)
#include <turbojpeg.h>
#endif
#if defined(YAIV_HAVE_LIBPNG)
#include <png.h>

#include <bit>
#endif
#if defined(YAIV_HAVE_LIBWEBP)
#include <webp/encode.h>
#if defined(YAIV_HAVE_LIBWEBPMUX)
#include <webp/mux.h>
#endif
#endif
#if defined(YAIV_HAVE_LIBTIFF)
#include <tiffio.h>

#include <cstdio>
#endif
#if defined(YAIV_HAVE_LIBJXL)
#include <jxl/cms.h>
#include <jxl/encode.h>
#endif

namespace yaiv::native::edit {

namespace {

using core::ExportFormat;
using core::FloatImage;
using Bytes = std::vector<std::uint8_t>;

constexpr float kHdrWhite = core::kHdrReferenceWhiteNits / core::kScRgbWhiteNits;

EncodeOutcome Fail(EncodeStatus status, std::string message) {
    EncodeOutcome o;
    o.status = status;
    o.message = std::move(message);
    return o;
}

EncodeOutcome Done(Bytes bytes) {
    EncodeOutcome o;
    o.status = bytes.empty() ? EncodeStatus::Failed : EncodeStatus::Ok;
    o.bytes = std::move(bytes);
    if (o.bytes.empty()) {
        o.message = "encoder produced no data";
    }
    return o;
}

// ---- JPEG (libjpeg-turbo TurboJPEG 3 API) --------------------------------------------------------

#if defined(YAIV_HAVE_TURBOJPEG)

class Tj {
public:
    explicit Tj(int init) noexcept : h_(tj3Init(init)) {}
    ~Tj() {
        if (h_ != nullptr) {
            tj3Destroy(h_);
        }
    }
    Tj(const Tj&) = delete;
    Tj& operator=(const Tj&) = delete;
    tjhandle Get() const noexcept { return h_; }

private:
    tjhandle h_;
};

// channels: 3 (RGB) or 1 (grey).
bool CompressJpeg(const std::uint8_t* pixels, std::uint32_t w, std::uint32_t h, int channels, int quality, Bytes& out) {
    Tj tj(TJINIT_COMPRESS);
    if (tj.Get() == nullptr) {
        return false;
    }
    const int subsamp = channels == 1 ? TJSAMP_GRAY : (quality >= 90 ? TJSAMP_444 : TJSAMP_420);
    if (tj3Set(tj.Get(), TJPARAM_QUALITY, std::clamp(quality, 1, 100)) != 0 ||
        tj3Set(tj.Get(), TJPARAM_SUBSAMP, subsamp) != 0 || tj3Set(tj.Get(), TJPARAM_OPTIMIZE, 1) != 0) {
        return false;
    }
    unsigned char* buf = nullptr;
    size_t size = 0;
    const int rc = tj3Compress8(tj.Get(), pixels, static_cast<int>(w), static_cast<int>(w) * channels,
                                static_cast<int>(h), channels == 1 ? TJPF_GRAY : TJPF_RGB, &buf, &size);
    bool ok = rc == 0 && buf != nullptr && size > 0;
    if (ok) {
        try {
            out.assign(buf, buf + size);
        } catch (const std::bad_alloc&) {
            ok = false;
        }
    }
    tj3Free(buf);
    return ok;
}

bool DecompressRgb(const Bytes& jpeg, std::uint32_t w, std::uint32_t h, Bytes& out) {
    Tj tj(TJINIT_DECOMPRESS);
    if (tj.Get() == nullptr || tj3DecompressHeader(tj.Get(), jpeg.data(), jpeg.size()) != 0 ||
        tj3Get(tj.Get(), TJPARAM_JPEGWIDTH) != static_cast<int>(w) ||
        tj3Get(tj.Get(), TJPARAM_JPEGHEIGHT) != static_cast<int>(h)) {
        return false;
    }
    try {
        out.resize(static_cast<std::size_t>(w) * h * 3u);
    } catch (const std::bad_alloc&) {
        return false;
    }
    return tj3Decompress8(tj.Get(), jpeg.data(), jpeg.size(), out.data(), static_cast<int>(w) * 3, TJPF_RGB) == 0;
}

EncodeOutcome EncodeSdrJpeg(const FloatImage& sdr, const ExportJob& job) {
    const Bytes rgb = core::PackSrgb8(sdr, false);
    Bytes jpeg;
    if (rgb.empty() || !CompressJpeg(rgb.data(), sdr.width, sdr.height, 3, job.quality, jpeg)) {
        return Fail(EncodeStatus::Failed, "JPEG compression failed");
    }
    if (!job.exif.empty()) {
        Bytes withExif = core::InsertJpegSegments(jpeg, {core::JpegSegment{0xE1, core::ExifSegmentBody(job.exif)}});
        if (!withExif.empty()) {
            jpeg = std::move(withExif);
        }
    }
    return Done(std::move(jpeg));
}

EncodeOutcome EncodeUltraHdr(const FloatImage& hdr, const ExportJob& job) {
    FloatImage sdr = hdr;
    core::ToneMapToSdr(sdr, true, core::MeasurePeakNits(hdr));
    const Bytes rgb = core::PackSrgb8(sdr, false);
    sdr = {};
    Bytes primary;
    if (rgb.empty() || !CompressJpeg(rgb.data(), hdr.width, hdr.height, 3, job.quality, primary)) {
        return Fail(EncodeStatus::Failed, "JPEG compression failed (Ultra HDR base)");
    }
    // Gain map against what decoders will actually see.
    Bytes decoded;
    const Bytes& base = DecompressRgb(primary, hdr.width, hdr.height, decoded) ? decoded : rgb;
    core::GainmapEncodeOptions options;
    options.downscale = std::clamp<std::uint32_t>(job.gainmapDownscale, 1, 8);
    options.sdrWhiteScRgb = kHdrWhite;
    const core::GainmapEncodeResult gm =
        core::ComputeGainmap(hdr, base.data(), static_cast<std::size_t>(hdr.width) * 3u, 3, options);
    if (!gm.ok) {
        return Fail(EncodeStatus::OutOfMemory, "gain map computation failed");
    }
    Bytes gainJpeg;
    if (!CompressJpeg(gm.pixels.data(), gm.width, gm.height, 1, std::max(job.quality, 85), gainJpeg)) {
        return Fail(EncodeStatus::Failed, "JPEG compression failed (gain map)");
    }
    return Done(core::AssembleUltraHdrJpeg(primary, gainJpeg, gm.metadata, job.exif));
}

#endif  // YAIV_HAVE_TURBOJPEG

// ---- PNG (libpng) -----------------------------------------------------------------------------

#if defined(YAIV_HAVE_LIBPNG)

// Plain data only: setjmp / longjmp must never skip a destructor.
struct PngWriteJob {
    png_structp png = nullptr;
    png_infop info = nullptr;
    Bytes* out = nullptr;
    const std::uint8_t* pixels = nullptr;
    std::size_t rowBytes = 0;
    png_uint_32 width = 0;
    png_uint_32 height = 0;
    int bitDepth = 8;
    int colorType = PNG_COLOR_TYPE_RGB;
    bool hdr = false;
    const std::uint8_t* exif = nullptr;
    png_uint_32 exifSize = 0;
    char error[160] = {0};
};

void PngWriteFn(png_structp png, png_bytep data, size_t n) {
    auto* job = static_cast<PngWriteJob*>(png_get_io_ptr(png));
    bool ok = true;
    try {
        job->out->insert(job->out->end(), data, data + n);
    } catch (...) {
        ok = false;
    }
    if (!ok) {
        png_error(png, "out of memory");
    }
}

void PngFlushFn(png_structp) {}

void PngErrorFn(png_structp png, png_const_charp message) {
    auto* job = static_cast<PngWriteJob*>(png_get_error_ptr(png));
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

void PngWarnFn(png_structp, png_const_charp) {}

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4611)  // no C++ object with a destructor lives in this setjmp frame
#endif

int WritePng(PngWriteJob* job) {
    if (setjmp(png_jmpbuf(job->png))) {
        return 0;
    }
    png_set_write_fn(job->png, job, PngWriteFn, PngFlushFn);
    png_set_IHDR(job->png, job->info, job->width, job->height, job->bitDepth, job->colorType, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(job->png, 6);
    if (job->hdr) {
#if defined(PNG_cICP_SUPPORTED)
        png_set_cICP(job->png, job->info, 9, 16, 0, 1);  // BT.2020 primaries, PQ, RGB, full range
#endif
    } else {
        png_set_sRGB_gAMA_and_cHRM(job->png, job->info, PNG_sRGB_INTENT_PERCEPTUAL);
    }
#if defined(PNG_eXIf_SUPPORTED)
    if (job->exif != nullptr && job->exifSize > 0) {
        png_set_eXIf_1(job->png, job->info, job->exifSize, const_cast<png_bytep>(job->exif));
    }
#endif
    png_write_info(job->png, job->info);
#if !defined(PNG_cICP_SUPPORTED)
    if (job->hdr) {
        static const png_byte cicp[4] = {9, 16, 0, 1};
        png_write_chunk(job->png, reinterpret_cast<png_const_bytep>("cICP"), cicp, 4);
    }
#endif
#if !defined(PNG_eXIf_SUPPORTED)
    if (job->exif != nullptr && job->exifSize > 0) {
        png_write_chunk(job->png, reinterpret_cast<png_const_bytep>("eXIf"), job->exif, job->exifSize);
    }
#endif
    if (job->bitDepth == 16 && std::endian::native == std::endian::little) {
        png_set_swap(job->png);  // PNG samples are big-endian
    }
    for (png_uint_32 y = 0; y < job->height; ++y) {
        png_write_row(job->png, job->pixels + static_cast<std::size_t>(y) * job->rowBytes);
    }
    png_write_end(job->png, job->info);
    return 1;
}

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

EncodeOutcome EncodePngPixels(const void* pixels, std::uint32_t w, std::uint32_t h, int bitDepth, bool alpha,
                              bool hdr, const ExportJob& job) {
    Bytes out;
    PngWriteJob pj;
    pj.out = &out;
    pj.pixels = static_cast<const std::uint8_t*>(pixels);
    pj.width = w;
    pj.height = h;
    pj.bitDepth = bitDepth;
    pj.colorType = alpha ? PNG_COLOR_TYPE_RGB_ALPHA : PNG_COLOR_TYPE_RGB;
    pj.rowBytes = static_cast<std::size_t>(w) * (alpha ? 4u : 3u) * static_cast<std::size_t>(bitDepth / 8);
    pj.hdr = hdr;
    if (!job.exif.empty() && job.exif.size() < (1u << 30)) {
        pj.exif = job.exif.data();
        pj.exifSize = static_cast<png_uint_32>(job.exif.size());
    }
    pj.png = png_create_write_struct(PNG_LIBPNG_VER_STRING, &pj, PngErrorFn, PngWarnFn);
    if (pj.png == nullptr) {
        return Fail(EncodeStatus::OutOfMemory, "png_create_write_struct failed");
    }
    pj.info = png_create_info_struct(pj.png);
    if (pj.info == nullptr) {
        png_destroy_write_struct(&pj.png, nullptr);
        return Fail(EncodeStatus::OutOfMemory, "png_create_info_struct failed");
    }
    const int ok = WritePng(&pj);
    png_destroy_write_struct(&pj.png, &pj.info);
    if (ok == 0) {
        return Fail(EncodeStatus::Failed, std::string("PNG: ") + pj.error);
    }
    return Done(std::move(out));
}

#endif  // YAIV_HAVE_LIBPNG

// ---- WebP (libwebp + libwebpmux) ------------------------------------------------------------------

#if defined(YAIV_HAVE_LIBWEBP)

EncodeOutcome EncodeWebp(const FloatImage& sdr, bool alpha, const ExportJob& job) {
    const Bytes px = core::PackSrgb8(sdr, alpha);
    if (px.empty() || sdr.width > WEBP_MAX_DIMENSION || sdr.height > WEBP_MAX_DIMENSION) {
        return Fail(EncodeStatus::Unsupported, "picture too large for WebP (16383 px)");
    }
    const int w = static_cast<int>(sdr.width);
    const int h = static_cast<int>(sdr.height);
    const int stride = w * (alpha ? 4 : 3);
    std::uint8_t* encoded = nullptr;
    std::size_t size = 0;
    if (job.quality >= 100) {
        size = alpha ? WebPEncodeLosslessRGBA(px.data(), w, h, stride, &encoded)
                     : WebPEncodeLosslessRGB(px.data(), w, h, stride, &encoded);
    } else {
        const auto q = static_cast<float>(std::clamp(job.quality, 1, 100));
        size = alpha ? WebPEncodeRGBA(px.data(), w, h, stride, q, &encoded)
                     : WebPEncodeRGB(px.data(), w, h, stride, q, &encoded);
    }
    if (size == 0 || encoded == nullptr) {
        WebPFree(encoded);
        return Fail(EncodeStatus::Failed, "WebP encoding failed");
    }
    Bytes out;
    bool muxed = false;
#if defined(YAIV_HAVE_LIBWEBPMUX)
    if (!job.exif.empty()) {
        const WebPData image{encoded, size};
        WebPMux* mux = WebPMuxCreate(&image, 1);
        if (mux != nullptr) {
            const WebPData exif{job.exif.data(), job.exif.size()};
            WebPData assembled;
            WebPDataInit(&assembled);
            if (WebPMuxSetChunk(mux, "EXIF", &exif, 1) == WEBP_MUX_OK &&
                WebPMuxAssemble(mux, &assembled) == WEBP_MUX_OK) {
                try {
                    out.assign(assembled.bytes, assembled.bytes + assembled.size);
                    muxed = true;
                } catch (const std::bad_alloc&) {
                }
            }
            WebPDataClear(&assembled);
            WebPMuxDelete(mux);
        }
    }
#endif
    if (!muxed) {
        try {
            out.assign(encoded, encoded + size);
        } catch (const std::bad_alloc&) {
            WebPFree(encoded);
            return Fail(EncodeStatus::OutOfMemory, "out of memory");
        }
    }
    WebPFree(encoded);
    return Done(std::move(out));
}

#endif  // YAIV_HAVE_LIBWEBP

// ---- TIFF (libtiff, in memory) ------------------------------------------------------------------

#if defined(YAIV_HAVE_LIBTIFF)

struct MemTiff {
    Bytes data;
    toff_t pos = 0;
};

tmsize_t TiffRead(thandle_t h, void* buf, tmsize_t n) {
    auto* m = static_cast<MemTiff*>(h);
    if (n <= 0 || m->pos >= m->data.size()) {
        return 0;
    }
    const auto count = std::min<std::size_t>(static_cast<std::size_t>(n), m->data.size() - m->pos);
    std::memcpy(buf, m->data.data() + m->pos, count);
    m->pos += count;
    return static_cast<tmsize_t>(count);
}

tmsize_t TiffWrite(thandle_t h, void* buf, tmsize_t n) {
    auto* m = static_cast<MemTiff*>(h);
    if (n <= 0) {
        return 0;
    }
    try {
        const std::size_t end = static_cast<std::size_t>(m->pos) + static_cast<std::size_t>(n);
        if (end > m->data.size()) {
            m->data.resize(end);
        }
    } catch (...) {
        return -1;
    }
    std::memcpy(m->data.data() + m->pos, buf, static_cast<std::size_t>(n));
    m->pos += static_cast<toff_t>(n);
    return n;
}

toff_t TiffSeek(thandle_t h, toff_t off, int whence) {
    auto* m = static_cast<MemTiff*>(h);
    switch (whence) {
        case SEEK_SET: m->pos = off; break;
        case SEEK_CUR: m->pos += off; break;
        case SEEK_END: m->pos = m->data.size() + off; break;
        default: return static_cast<toff_t>(-1);
    }
    return m->pos;
}

int TiffClose(thandle_t) { return 0; }
toff_t TiffSize(thandle_t h) { return static_cast<MemTiff*>(h)->data.size(); }
int TiffMap(thandle_t, void**, toff_t*) { return 0; }
void TiffUnmap(thandle_t, void*, toff_t) {}

EncodeOutcome EncodeTiff(const FloatImage& sdr, bool alpha, const Bytes& exif) {
    Bytes px = core::PackSrgb8(sdr, alpha);
    if (px.empty()) {
        return Fail(EncodeStatus::OutOfMemory, "out of memory");
    }
    MemTiff mem;
    const char* mode = !exif.empty() && exif.front() == 'M' ? "wb" : "wl";
    TIFF* tif = TIFFClientOpen("yaiv-export.tif", mode, &mem, TiffRead, TiffWrite, TiffSeek, TiffClose, TiffSize,
                               TiffMap, TiffUnmap);
    if (tif == nullptr) {
        return Fail(EncodeStatus::Failed, "TIFFClientOpen failed");
    }
    const std::uint16_t spp = alpha ? 4 : 3;
    bool ok = TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, static_cast<std::uint32_t>(sdr.width)) == 1 &&
              TIFFSetField(tif, TIFFTAG_IMAGELENGTH, static_cast<std::uint32_t>(sdr.height)) == 1 &&
              TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8) == 1 && TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, spp) == 1 &&
              TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB) == 1 &&
              TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG) == 1 &&
              TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT) == 1 &&
              TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE) == 1 &&
              TIFFSetField(tif, TIFFTAG_PREDICTOR, PREDICTOR_HORIZONTAL) == 1 &&
              TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tif, 0)) == 1 &&
              TIFFSetField(tif, TIFFTAG_SOFTWARE, "Yet Another Image Viewer") == 1;
    if (ok && alpha) {
        const std::uint16_t extra = EXTRASAMPLE_UNASSALPHA;
        ok = TIFFSetField(tif, TIFFTAG_EXTRASAMPLES, 1, &extra) == 1;
    }
    const std::size_t rowBytes = static_cast<std::size_t>(sdr.width) * spp;
    for (std::uint32_t y = 0; ok && y < sdr.height; ++y) {
        ok = TIFFWriteScanline(tif, px.data() + static_cast<std::size_t>(y) * rowBytes, y, 0) == 1;
    }
    ok = ok && TIFFWriteDirectory(tif) == 1;
    TIFFClose(tif);
    if (!ok || !core::AttachExifToTiff(mem.data, exif)) {
        return Fail(EncodeStatus::Failed, "TIFF encoding failed");
    }
    return Done(std::move(mem.data));
}

#endif  // YAIV_HAVE_LIBTIFF

// ---- JPEG XL (libjxl) -----------------------------------------------------------------------------

#if defined(YAIV_HAVE_LIBJXL)

class JxlEnc {
public:
    JxlEnc() noexcept : e_(JxlEncoderCreate(nullptr)) {}
    ~JxlEnc() {
        if (e_ != nullptr) {
            JxlEncoderDestroy(e_);
        }
    }
    JxlEnc(const JxlEnc&) = delete;
    JxlEnc& operator=(const JxlEnc&) = delete;
    JxlEncoder* Get() const noexcept { return e_; }

private:
    JxlEncoder* e_;
};

EncodeOutcome EncodeJxl(const void* pixels, std::size_t bytes, std::uint32_t w, std::uint32_t h, bool alpha, bool hdr,
                        const ExportJob& job) {
    JxlEnc enc;
    if (enc.Get() == nullptr) {
        return Fail(EncodeStatus::OutOfMemory, "JxlEncoderCreate failed");
    }
    JxlEncoderSetCms(enc.Get(), *JxlGetDefaultCms());
    const bool lossless = job.quality >= 100;
    if (!job.exif.empty() && JxlEncoderUseBoxes(enc.Get()) != JXL_ENC_SUCCESS) {
        return Fail(EncodeStatus::Failed, "JxlEncoderUseBoxes failed");
    }
    JxlBasicInfo info;
    JxlEncoderInitBasicInfo(&info);
    info.xsize = w;
    info.ysize = h;
    info.bits_per_sample = hdr ? 16 : 8;
    info.exponent_bits_per_sample = 0;
    info.num_color_channels = 3;
    info.num_extra_channels = alpha ? 1 : 0;
    info.alpha_bits = alpha ? info.bits_per_sample : 0;
    info.alpha_exponent_bits = 0;
    info.uses_original_profile = lossless ? JXL_TRUE : JXL_FALSE;
    if (hdr) {
        info.intensity_target = core::kPqPeakNits;
    }
    if (JxlEncoderSetBasicInfo(enc.Get(), &info) != JXL_ENC_SUCCESS) {
        return Fail(EncodeStatus::Failed, "JxlEncoderSetBasicInfo failed");
    }
    JxlColorEncoding color{};
    if (hdr) {
        color.color_space = JXL_COLOR_SPACE_RGB;
        color.white_point = JXL_WHITE_POINT_D65;
        color.primaries = JXL_PRIMARIES_2100;
        color.transfer_function = JXL_TRANSFER_FUNCTION_PQ;
        color.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
    } else {
        JxlColorEncodingSetToSRGB(&color, JXL_FALSE);
    }
    if (JxlEncoderSetColorEncoding(enc.Get(), &color) != JXL_ENC_SUCCESS) {
        return Fail(EncodeStatus::Failed, "JxlEncoderSetColorEncoding failed");
    }
    if (!job.exif.empty()) {
        // Exif box: 4-byte offset to the TIFF header, then the TIFF block.
        Bytes box(4, 0);
        box.insert(box.end(), job.exif.begin(), job.exif.end());
        JxlEncoderAddBox(enc.Get(), "Exif", box.data(), box.size(), JXL_FALSE);
    }
    JxlEncoderFrameSettings* fs = JxlEncoderFrameSettingsCreate(enc.Get(), nullptr);
    if (fs == nullptr) {
        return Fail(EncodeStatus::OutOfMemory, "JxlEncoderFrameSettingsCreate failed");
    }
    if (lossless) {
        JxlEncoderSetFrameLossless(fs, JXL_TRUE);
    } else {
        JxlEncoderSetFrameDistance(fs, JxlEncoderDistanceFromQuality(static_cast<float>(std::clamp(job.quality, 1, 99))));
    }
    JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, 7);
    const JxlPixelFormat format{alpha ? 4u : 3u, hdr ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
    if (JxlEncoderAddImageFrame(fs, &format, pixels, bytes) != JXL_ENC_SUCCESS) {
        return Fail(EncodeStatus::Failed, "JxlEncoderAddImageFrame failed");
    }
    JxlEncoderCloseInput(enc.Get());
    Bytes out;
    try {
        out.resize(1u << 16);
        std::uint8_t* next = out.data();
        std::size_t avail = out.size();
        JxlEncoderStatus st = JXL_ENC_NEED_MORE_OUTPUT;
        while ((st = JxlEncoderProcessOutput(enc.Get(), &next, &avail)) == JXL_ENC_NEED_MORE_OUTPUT) {
            const auto used = static_cast<std::size_t>(next - out.data());
            out.resize(out.size() * 2);
            next = out.data() + used;
            avail = out.size() - used;
        }
        if (st != JXL_ENC_SUCCESS) {
            return Fail(EncodeStatus::Failed, "JPEG XL encoding failed");
        }
        out.resize(static_cast<std::size_t>(next - out.data()));
    } catch (const std::bad_alloc&) {
        return Fail(EncodeStatus::OutOfMemory, "out of memory");
    }
    return Done(std::move(out));
}

#endif  // YAIV_HAVE_LIBJXL

}  // namespace

bool ExportFormatAvailable(ExportFormat format, bool hdr) noexcept {
    switch (format) {
        case ExportFormat::Jpeg:
#if defined(YAIV_HAVE_TURBOJPEG)
            return true;
#else
            return false;
#endif
        case ExportFormat::Png:
#if defined(YAIV_HAVE_LIBPNG)
            return true;
#else
            return false;
#endif
        case ExportFormat::Webp:
#if defined(YAIV_HAVE_LIBWEBP)
            return !hdr;
#else
            return false;
#endif
        case ExportFormat::Tiff:
#if defined(YAIV_HAVE_LIBTIFF)
            return !hdr;
#else
            return false;
#endif
        case ExportFormat::Bmp:
            return !hdr;
        case ExportFormat::Jxl:
#if defined(YAIV_HAVE_LIBJXL)
            return true;
#else
            return false;
#endif
        case ExportFormat::Avif:
            return false;  // the vcpkg libavif build has no AV1 encoder
    }
    return false;
}

EncodeOutcome EncodeExport(const ExportJob& job) {
    if (job.image == nullptr || !job.image->Valid()) {
        return Fail(EncodeStatus::Failed, "no picture");
    }
    const bool hdr = job.hdr && job.hdrContent;
    if (!ExportFormatAvailable(job.format, hdr)) {
        return Fail(EncodeStatus::Unsupported, "format not available in this build");
    }
    try {
        const FloatImage& src = *job.image;
        const bool alpha = core::HasTransparency(src) && core::ExportFormatSupportsAlpha(job.format, hdr);
        if (hdr) {
            FloatImage img = src;
            if (!alpha) {
                core::FlattenAlpha(img, kHdrWhite, kHdrWhite, kHdrWhite);
            }
#if defined(YAIV_HAVE_TURBOJPEG)
            if (job.format == ExportFormat::Jpeg) {
                return EncodeUltraHdr(img, job);
            }
#endif
#if defined(YAIV_HAVE_LIBPNG)
            if (job.format == ExportFormat::Png) {
                const std::vector<std::uint16_t> pq = core::PackPq16Bt2020(img, alpha);
                return EncodePngPixels(pq.data(), img.width, img.height, 16, alpha, true, job);
            }
#endif
#if defined(YAIV_HAVE_LIBJXL)
            if (job.format == ExportFormat::Jxl) {
                const std::vector<std::uint16_t> pq = core::PackPq16Bt2020(img, alpha);
                return EncodeJxl(pq.data(), pq.size() * sizeof(std::uint16_t), img.width, img.height, alpha, true, job);
            }
#endif
            (void)img;
            return Fail(EncodeStatus::Unsupported, "format has no HDR mode");
        }
        FloatImage sdr = src;
        core::ToneMapToSdr(sdr, job.hdrContent, job.hdrContent ? core::MeasurePeakNits(src) : 0.0f);
        if (!alpha) {
            core::FlattenAlpha(sdr, 1.0f, 1.0f, 1.0f);
        }
        switch (job.format) {
#if defined(YAIV_HAVE_TURBOJPEG)
            case ExportFormat::Jpeg:
                return EncodeSdrJpeg(sdr, job);
#endif
#if defined(YAIV_HAVE_LIBPNG)
            case ExportFormat::Png: {
                const Bytes px = core::PackSrgb8(sdr, alpha);
                return EncodePngPixels(px.data(), sdr.width, sdr.height, 8, alpha, false, job);
            }
#endif
#if defined(YAIV_HAVE_LIBWEBP)
            case ExportFormat::Webp:
                return EncodeWebp(sdr, alpha, job);
#endif
#if defined(YAIV_HAVE_LIBTIFF)
            case ExportFormat::Tiff:
                return EncodeTiff(sdr, alpha, job.exif);
#endif
#if defined(YAIV_HAVE_LIBJXL)
            case ExportFormat::Jxl: {
                const Bytes px = core::PackSrgb8(sdr, alpha);
                return EncodeJxl(px.data(), px.size(), sdr.width, sdr.height, alpha, false, job);
            }
#endif
            case ExportFormat::Bmp: {
                const Bytes px = core::PackSrgb8(sdr, alpha);
                const std::uint32_t ch = alpha ? 4u : 3u;
                return Done(core::EncodeBmp(px.data(), sdr.width, sdr.height, static_cast<std::size_t>(sdr.width) * ch,
                                            ch, alpha));
            }
            default:
                return Fail(EncodeStatus::Unsupported, "format not available in this build");
        }
    } catch (const std::bad_alloc&) {
        return Fail(EncodeStatus::OutOfMemory, "out of memory");
    }
}

}  // namespace yaiv::native::edit
