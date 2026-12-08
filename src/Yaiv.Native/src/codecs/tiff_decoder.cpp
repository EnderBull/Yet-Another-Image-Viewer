// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/tiff_decoder.h"

#if defined(YAIV_HAVE_LIBTIFF)

#include <tiffio.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <span>
#include <system_error>
#include <vector>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

constexpr tmsize_t kMaxSingleAlloc = static_cast<tmsize_t>(2) << 30;  // 2 GiB per libtiff allocation
constexpr std::uint64_t kMaxPixelBytes = 8ull << 30;

// Read-only stream behind TIFFClientOpenExt (UTF-16 path on Windows).
struct TiffStream {
    std::ifstream file;
    std::uint64_t size = 0;
};

TiffStream* StreamOf(thandle_t h) noexcept {
    return reinterpret_cast<TiffStream*>(h);
}

tmsize_t ReadProc(thandle_t h, void* buffer, tmsize_t size) {
    TiffStream* s = StreamOf(h);
    if (size <= 0) {
        return 0;
    }
    s->file.read(static_cast<char*>(buffer), static_cast<std::streamsize>(size));
    const std::streamsize got = s->file.gcount();
    if (!s->file) {
        s->file.clear();
    }
    return static_cast<tmsize_t>(got);
}

tmsize_t WriteProc(thandle_t, void*, tmsize_t) {
    return 0;  // read-only
}

toff_t SeekProc(thandle_t h, toff_t offset, int whence) {
    TiffStream* s = StreamOf(h);
    s->file.clear();
    std::uint64_t target = offset;
    if (whence == SEEK_CUR) {
        const std::streamoff cur = s->file.tellg();
        if (cur < 0) {
            return static_cast<toff_t>(-1);
        }
        target = static_cast<std::uint64_t>(cur) + offset;
    } else if (whence == SEEK_END) {
        target = s->size + offset;
    }
    if (target > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
        return static_cast<toff_t>(-1);
    }
    s->file.seekg(static_cast<std::streamoff>(target), std::ios::beg);
    if (!s->file) {
        s->file.clear();
        return static_cast<toff_t>(-1);
    }
    return target;
}

int CloseProc(thandle_t) {
    return 0;
}

toff_t SizeProc(thandle_t h) {
    return StreamOf(h)->size;
}

int MapProc(thandle_t, void**, toff_t*) {
    return 0;  // no memory mapping
}

void UnmapProc(thandle_t, void*, toff_t) {}

int SilentHandler(TIFF*, void* userData, const char*, const char* fmt, va_list ap) {
    auto* message = static_cast<std::string*>(userData);
    if (message != nullptr && message->empty() && fmt != nullptr) {
        char buf[256];
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        *message = buf;
    }
    return 1;  // handled: libtiff prints nothing
}

class TiffHandle {
public:
    TiffHandle() = default;
    ~TiffHandle() {
        if (tif_ != nullptr) TIFFClose(tif_);
        if (options_ != nullptr) TIFFOpenOptionsFree(options_);
    }
    TiffHandle(const TiffHandle&) = delete;
    TiffHandle& operator=(const TiffHandle&) = delete;

    bool Open(TiffStream& stream, std::string& message) {
        options_ = TIFFOpenOptionsAlloc();
        if (options_ == nullptr) {
            return false;
        }
        TIFFOpenOptionsSetMaxSingleMemAlloc(options_, kMaxSingleAlloc);
        TIFFOpenOptionsSetErrorHandlerExtR(options_, SilentHandler, &message);
        TIFFOpenOptionsSetWarningHandlerExtR(options_, SilentHandler, nullptr);
        tif_ = TIFFClientOpenExt("yaiv", "r", reinterpret_cast<thandle_t>(&stream), ReadProc, WriteProc, SeekProc,
                                 CloseProc, SizeProc, MapProc, UnmapProc, options_);
        return tif_ != nullptr;
    }
    TIFF* Get() const noexcept { return tif_; }

private:
    TIFF* tif_ = nullptr;
    TIFFOpenOptions* options_ = nullptr;
};

// Only tags replaced by the encoder may be discarded. Read the raw IFD so
// unknown/private tags and metadata ignored by libtiff also protect the file.
bool HasOnlyReproducibleTags(TiffStream& stream, TIFF* tif) {
    if (TIFFIsBigTIFF(tif) != 0) {
        return false;
    }
    const bool bigEndian = TIFFIsBigEndian(tif) != 0;
    const auto readTag = [bigEndian](const unsigned char* p) {
        return bigEndian ? (p[0] << 8) | p[1] : (p[1] << 8) | p[0];
    };
    if (SeekProc(&stream, TIFFCurrentDirOffset(tif), SEEK_SET) == static_cast<toff_t>(-1)) {
        return false;
    }
    unsigned char count[2]{};
    if (ReadProc(&stream, count, sizeof(count)) != sizeof(count)) {
        return false;
    }
    const int entries = readTag(count);
    for (int i = 0; i < entries; ++i) {
        unsigned char entry[12]{};
        if (ReadProc(&stream, entry, sizeof(entry)) != sizeof(entry)) {
            return false;
        }
        switch (readTag(entry)) {
            case TIFFTAG_IMAGEWIDTH:
            case TIFFTAG_IMAGELENGTH:
            case TIFFTAG_BITSPERSAMPLE:
            case TIFFTAG_COMPRESSION:
            case TIFFTAG_PHOTOMETRIC:
            case TIFFTAG_FILLORDER:
            case TIFFTAG_STRIPOFFSETS:
            case TIFFTAG_ORIENTATION:
            case TIFFTAG_SAMPLESPERPIXEL:
            case TIFFTAG_ROWSPERSTRIP:
            case TIFFTAG_STRIPBYTECOUNTS:
            case TIFFTAG_PLANARCONFIG:
            case TIFFTAG_PREDICTOR:
            case TIFFTAG_TILEWIDTH:
            case TIFFTAG_TILELENGTH:
            case TIFFTAG_TILEOFFSETS:
            case TIFFTAG_TILEBYTECOUNTS:
            case TIFFTAG_EXTRASAMPLES:
            case TIFFTAG_SAMPLEFORMAT:
                break;
            case TIFFTAG_SOFTWARE: {
                char* software = nullptr;
                if (TIFFGetField(tif, TIFFTAG_SOFTWARE, &software) != 1 || software == nullptr ||
                    std::string_view(software) != "Yet Another Image Viewer") {
                    return false;
                }
                break;
            }
            default:
                return false;
        }
    }
    return true;
}

struct Layout {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint16_t spp = 1;
    std::uint16_t bits = 1;
    std::uint16_t sampleFormat = SAMPLEFORMAT_UINT;
    std::uint16_t photometric = PHOTOMETRIC_MINISBLACK;
    std::uint16_t planar = PLANARCONFIG_CONTIG;
    std::uint16_t orientation = ORIENTATION_TOPLEFT;
    std::uint16_t compression = COMPRESSION_NONE;
    std::uint16_t inkset = INKSET_CMYK;
    bool alpha = false;
    bool associatedAlpha = false;
};

// Reads strips or tiles into an interleaved buffer of all `spp` samples.
DecodeStatus ReadPixels(TIFF* tif, const Layout& l, std::vector<std::uint8_t>& out, const core::CancellationToken& cancel) {
    const std::size_t bps = l.bits / 8u;
    const std::size_t pixelBytes = bps * l.spp;
    const bool contig = l.planar == PLANARCONFIG_CONTIG || l.spp == 1;
    const std::size_t planes = contig ? 1 : l.spp;
    const std::size_t unitBytes = contig ? pixelBytes : bps;  // bytes of one sample unit in a strip / tile row
    const std::size_t outRow = static_cast<std::size_t>(l.width) * pixelBytes;
    std::vector<std::uint8_t> buf;
    auto place = [&](const std::uint8_t* src, std::uint32_t x0, std::uint32_t y, std::uint32_t count, std::size_t plane) {
        std::uint8_t* dst = out.data() + static_cast<std::size_t>(y) * outRow + static_cast<std::size_t>(x0) * pixelBytes;
        if (contig) {
            std::memcpy(dst, src, static_cast<std::size_t>(count) * pixelBytes);
        } else {
            for (std::uint32_t i = 0; i < count; ++i) {
                std::memcpy(dst + i * pixelBytes + plane * bps, src + i * bps, bps);
            }
        }
    };
    if (TIFFIsTiled(tif)) {
        std::uint32_t tw = 0, th = 0;
        TIFFGetField(tif, TIFFTAG_TILEWIDTH, &tw);
        TIFFGetField(tif, TIFFTAG_TILELENGTH, &th);
        const tmsize_t tileSize = TIFFTileSize(tif);
        if (tw == 0 || th == 0 || tileSize <= 0) {
            return DecodeStatus::Unsupported;
        }
        const std::size_t tileRow = static_cast<std::size_t>(tw) * unitBytes;
        if (static_cast<std::uint64_t>(tileRow) * th > static_cast<std::uint64_t>(tileSize)) {
            return DecodeStatus::Unsupported;
        }
        buf.resize(static_cast<std::size_t>(tileSize));
        for (std::size_t plane = 0; plane < planes; ++plane) {
            for (std::uint32_t ty = 0; ty < l.height; ty += th) {
                if (cancel.IsCancelled()) {
                    return DecodeStatus::Cancelled;
                }
                for (std::uint32_t tx = 0; tx < l.width; tx += tw) {
                    const std::uint32_t tile = TIFFComputeTile(tif, tx, ty, 0, static_cast<std::uint16_t>(plane));
                    if (TIFFReadEncodedTile(tif, tile, buf.data(), tileSize) < 0) {
                        return DecodeStatus::Unsupported;
                    }
                    const std::uint32_t cols = std::min(tw, l.width - tx);
                    const std::uint32_t rows = std::min(th, l.height - ty);
                    for (std::uint32_t r = 0; r < rows; ++r) {
                        place(buf.data() + static_cast<std::size_t>(r) * tileRow, tx, ty + r, cols, plane);
                    }
                }
            }
        }
        return DecodeStatus::Ok;
    }
    std::uint32_t rps = 0;
    TIFFGetFieldDefaulted(tif, TIFFTAG_ROWSPERSTRIP, &rps);
    rps = std::clamp<std::uint32_t>(rps, 1u, l.height);
    const tmsize_t stripSize = TIFFStripSize(tif);
    const std::size_t stripRow = static_cast<std::size_t>(l.width) * unitBytes;
    if (stripSize <= 0) {
        return DecodeStatus::Unsupported;
    }
    buf.resize(std::max<std::size_t>(static_cast<std::size_t>(stripSize), stripRow * rps));
    for (std::size_t plane = 0; plane < planes; ++plane) {
        for (std::uint32_t y = 0; y < l.height; y += rps) {
            if (cancel.IsCancelled()) {
                return DecodeStatus::Cancelled;
            }
            const std::uint32_t strip = TIFFComputeStrip(tif, y, static_cast<std::uint16_t>(plane));
            const tmsize_t got = TIFFReadEncodedStrip(tif, strip, buf.data(), static_cast<tmsize_t>(buf.size()));
            if (got < 0) {
                return DecodeStatus::Unsupported;
            }
            const std::uint32_t rows = std::min(rps, l.height - y);
            const auto complete = static_cast<std::uint32_t>(std::min<std::uint64_t>(rows, static_cast<std::uint64_t>(got) / stripRow));
            for (std::uint32_t r = 0; r < complete; ++r) {
                place(buf.data() + static_cast<std::size_t>(r) * stripRow, 0, y + r, l.width, plane);
            }
        }
    }
    return DecodeStatus::Ok;
}

bool ReadLayout(TIFF* tif, Layout& l) {
    if (TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &l.width) == 0 || TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &l.height) == 0 ||
        l.width == 0 || l.height == 0) {
        return false;
    }
    TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &l.spp);
    TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &l.bits);
    TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLEFORMAT, &l.sampleFormat);
    TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &l.planar);
    TIFFGetFieldDefaulted(tif, TIFFTAG_ORIENTATION, &l.orientation);
    TIFFGetFieldDefaulted(tif, TIFFTAG_COMPRESSION, &l.compression);
    TIFFGetFieldDefaulted(tif, TIFFTAG_INKSET, &l.inkset);
    if (TIFFGetField(tif, TIFFTAG_PHOTOMETRIC, &l.photometric) == 0) {
        l.photometric = l.spp >= 3 ? PHOTOMETRIC_RGB : PHOTOMETRIC_MINISBLACK;
    }
    std::uint16_t extraCount = 0;
    std::uint16_t* extraTypes = nullptr;
    if (TIFFGetFieldDefaulted(tif, TIFFTAG_EXTRASAMPLES, &extraCount, &extraTypes) != 0 && extraCount > 0 &&
        extraTypes != nullptr) {
        l.alpha = extraTypes[0] == EXTRASAMPLE_ASSOCALPHA || extraTypes[0] == EXTRASAMPLE_UNASSALPHA;
        l.associatedAlpha = extraTypes[0] == EXTRASAMPLE_ASSOCALPHA;
    }
    return true;
}

}  // namespace

bool CanOverwriteTiff(std::string_view utf8Path) {
    TiffStream stream;
    std::error_code ec;
    const auto path = core::PathFromUtf8(utf8Path);
    stream.size = std::filesystem::file_size(path, ec);
    if (ec) {
        return false;
    }
    stream.file.open(path, std::ios::binary);
    std::string message;
    TiffHandle tiff;
    if (!stream.file || !tiff.Open(stream, message)) {
        return false;
    }
    TIFF* tif = tiff.Get();
    // Checking the next-IFD link also protects truncated or corrupt later pages.
    if (TIFFLastDirectory(tif) == 0) {
        return false;
    }
    Layout layout;
    return ReadLayout(tif, layout) && layout.bits <= 8 && layout.sampleFormat == SAMPLEFORMAT_UINT &&
           HasOnlyReproducibleTags(stream, tif);
}

DecodeResult TiffDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    TiffStream stream;
    std::error_code ec;
    const std::filesystem::path path = core::PathFromUtf8(utf8Path);
    stream.size = std::filesystem::file_size(path, ec);
    if (ec) {
        return Fail(std::filesystem::exists(path, ec) ? DecodeStatus::Unsupported : DecodeStatus::NotFound,
                    "TIFF: cannot stat file");
    }
    stream.file.open(path, std::ios::binary);
    if (!stream.file) {
        return Fail(DecodeStatus::Unsupported, "TIFF: cannot open file");
    }
    std::uint8_t head[core::kSniffBytes] = {};
    stream.file.read(reinterpret_cast<char*>(head), sizeof(head));
    if (core::SniffImageContainer(head, static_cast<std::size_t>(stream.file.gcount())) != core::ImageContainer::Tiff) {
        return Fail(DecodeStatus::Unsupported, "not a TIFF file");
    }
    stream.file.clear();
    stream.file.seekg(0);

    std::string message;
    TiffHandle tiff;
    if (!tiff.Open(stream, message)) {
        return Fail(DecodeStatus::Unsupported, "libtiff: " + message);
    }
    TIFF* tif = tiff.Get();
    // A leading thumbnail or transparency mask is an auxiliary image. For
    // ordinary multi-page files, the first full image remains the default.
    auto auxiliary = [&] {
        std::uint32_t subfileType = 0;
        TIFFGetFieldDefaulted(tif, TIFFTAG_SUBFILETYPE, &subfileType);
        return (subfileType & (FILETYPE_REDUCEDIMAGE | FILETYPE_MASK)) != 0;
    };
    if (auxiliary()) {
        bool selected = false;
        while (!TIFFLastDirectory(tif)) {
            if (request.cancel.IsCancelled()) {
                return Fail(DecodeStatus::Cancelled, "cancelled");
            }
            if (TIFFReadDirectory(tif) == 0) {
                break;
            }
            if (!auxiliary()) {
                selected = true;
                break;
            }
        }
        if (!selected && TIFFSetDirectory(tif, 0) == 0) {
            return Fail(DecodeStatus::Unsupported, "libtiff: cannot select an image directory");
        }
    }
    Layout l;
    if (!ReadLayout(tif, l)) {
        return Fail(DecodeStatus::Unsupported, "libtiff: missing image size");
    }
    if (l.photometric == PHOTOMETRIC_YCBCR && l.compression == COMPRESSION_JPEG) {
        TIFFSetField(tif, TIFFTAG_JPEGCOLORMODE, JPEGCOLORMODE_RGB);  // libjpeg does the colour conversion
        l.photometric = PHOTOMETRIC_RGB;
    }
    std::uint32_t iccSize = 0;
    void* iccData = nullptr;
    std::span<const std::uint8_t> icc;
    if (TIFFGetField(tif, TIFFTAG_ICCPROFILE, &iccSize, &iccData) != 0 && iccData != nullptr && iccSize > 0) {
        icc = std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(iccData), iccSize);
    }

    core::ColorModel model = core::ColorModel::Gray;
    std::uint32_t colorChannels = 1;
    bool manual = true;
    switch (l.photometric) {
        case PHOTOMETRIC_MINISBLACK:
        case PHOTOMETRIC_MINISWHITE: break;
        case PHOTOMETRIC_RGB:
            model = core::ColorModel::Rgb;
            colorChannels = 3;
            break;
        case PHOTOMETRIC_SEPARATED:
            model = core::ColorModel::Cmyk;
            colorChannels = 4;
            manual = l.inkset == INKSET_CMYK;
            break;
        default: manual = false; break;
    }
    const bool intSamples = l.sampleFormat == SAMPLEFORMAT_UINT && (l.bits == 8 || l.bits == 16);
    const bool floatSamples = l.sampleFormat == SAMPLEFORMAT_IEEEFP && l.bits == 32;
    manual = manual && (intSamples || floatSamples) && l.spp >= colorChannels && !(floatSamples && model == core::ColorModel::Cmyk);
    const bool alpha = l.alpha && l.spp >= colorChannels + 1;

    core::DecodedImage image;
    image.formatName = "TIFF";
    color::ConvertRequest cr;
    cr.icc = icc;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.cancel = request.cancel;
    std::vector<std::uint8_t> pixels;
    std::vector<std::uint32_t> raster;
    int orientation = l.orientation;
    if (manual) {
        const std::size_t bps = l.bits / 8u;
        const std::uint64_t bytes = static_cast<std::uint64_t>(l.width) * l.height * l.spp * bps;
        if (bytes / l.width / l.height / l.spp != bps || bytes > kMaxPixelBytes) {
            return Fail(DecodeStatus::OutOfMemory, "TIFF: image too large");
        }
        try {
            pixels.assign(static_cast<std::size_t>(bytes), 0);
        } catch (const std::bad_alloc&) {
            return Fail(DecodeStatus::OutOfMemory, "TIFF: out of memory");
        }
        const DecodeStatus rs = ReadPixels(tif, l, pixels, request.cancel);
        if (rs != DecodeStatus::Ok) {
            return Fail(rs, "libtiff: " + (message.empty() ? std::string("cannot read pixels") : message));
        }
        // Keep colour + alpha only (drop further extra samples in place).
        const std::uint32_t keep = colorChannels + (alpha ? 1u : 0u);
        const std::size_t px = static_cast<std::size_t>(l.width) * l.height;
        if (keep < l.spp) {
            for (std::size_t i = 0; i < px; ++i) {
                std::memmove(pixels.data() + i * keep * bps, pixels.data() + i * l.spp * bps, keep * bps);
            }
            pixels.resize(px * keep * bps);
        }
        if (l.photometric == PHOTOMETRIC_MINISWHITE) {
            for (std::size_t i = 0; i < px; ++i) {
                std::uint8_t* p = pixels.data() + i * keep * bps;
                if (l.bits == 8) {
                    p[0] = static_cast<std::uint8_t>(255 - p[0]);
                } else if (l.bits == 16) {
                    std::uint16_t v;
                    std::memcpy(&v, p, 2);
                    v = static_cast<std::uint16_t>(65535 - v);
                    std::memcpy(p, &v, 2);
                } else {
                    float f;
                    std::memcpy(&f, p, 4);
                    f = 1.0f - f;
                    std::memcpy(p, &f, 4);
                }
            }
        }
        cr.view.data = pixels.data();
        cr.view.width = l.width;
        cr.view.height = l.height;
        cr.view.stride = static_cast<std::size_t>(l.width) * keep * bps;
        cr.view.type = l.bits == 8 ? core::SampleType::U8 : l.bits == 16 ? core::SampleType::U16 : core::SampleType::F32;
        cr.view.model = model;
        cr.view.hasAlpha = alpha;
        cr.view.alphaPremultiplied = alpha && l.associatedAlpha;
        if (floatSamples) {
            cr.fallback.transfer = core::TransferFunction::Linear;  // float TIFF = scene / display linear
            cr.forceScRgb = true;
            cr.hdr = true;
        }
    } else {
        // Generic path (palette, 1-bit, subsampled YCbCr, LogLuv, ...): 8-bit RGBA.
        if (orientation >= 5 && orientation <= 8) {
            return Fail(DecodeStatus::Unsupported, "libtiff: transposed orientation needs WIC");
        }
        const std::uint64_t px = static_cast<std::uint64_t>(l.width) * l.height;
        if (px > kMaxPixelBytes / 4) {
            return Fail(DecodeStatus::OutOfMemory, "TIFF: image too large");
        }
        try {
            raster.resize(static_cast<std::size_t>(px));
        } catch (const std::bad_alloc&) {
            return Fail(DecodeStatus::OutOfMemory, "TIFF: out of memory");
        }
        if (TIFFReadRGBAImageOriented(tif, l.width, l.height, raster.data(), ORIENTATION_TOPLEFT, 0) == 0) {
            return Fail(DecodeStatus::Unsupported, "libtiff: " + message);
        }
        orientation = 1;  // TIFFRGBAImage already honoured the flips
        // Packed ABGR words: R, G, B, A bytes on little-endian hosts.
        for (std::uint32_t& w : raster) {
            const std::uint8_t b[4] = {static_cast<std::uint8_t>(TIFFGetR(w)), static_cast<std::uint8_t>(TIFFGetG(w)),
                                       static_cast<std::uint8_t>(TIFFGetB(w)), static_cast<std::uint8_t>(TIFFGetA(w))};
            std::memcpy(&w, b, 4);
        }
        cr.view.data = raster.data();
        cr.view.width = l.width;
        cr.view.height = l.height;
        cr.view.stride = static_cast<std::size_t>(l.width) * 4;
        cr.view.type = core::SampleType::U8;
        cr.view.model = core::ColorModel::Rgb;
        cr.view.hasAlpha = true;
        cr.view.alphaPremultiplied = true;  // TIFFRGBAImage premultiplies
        if (model != core::ColorModel::Rgb) {
            cr.icc = {};  // the profile describes the source space, not the RGBA rendition
        }
    }
    const DecodeStatus s = color::ConvertToImage(image, cr);
    if (s != DecodeStatus::Ok) {
        return Fail(s, "TIFF colour conversion failed");
    }
    pixels = {};
    raster = {};
    if (FinishFrame(image, orientation, l.width, l.height, request) != DecodeStatus::Ok ||
        !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "TIFF: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBTIFF
