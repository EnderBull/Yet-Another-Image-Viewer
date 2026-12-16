// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/fits_decoder.h"

#if defined(YAIV_HAVE_CFITSIO)

#include <fitsio.h>
#if defined(YAIV_SHELL_ASTRO)
extern "C" {
#include <fitsio2.h>
}
#include <atomic>
#include "yaiv/core/raw_preview_extractor.h"
#endif

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "codecs/astro_pixels.h"
#include "codecs/gzip_reader.h"
#include "codecs/codec_common.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/fits_stretch.h"
#include "yaiv/core/histogram.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

constexpr std::uint64_t kMaxFitsSamples = 1ull << 31;  // 8 GiB of floats

std::mutex& CfitsioMutex() {
    static std::mutex m;
    return m;
}

struct FitsKeywords {
    std::string bayer;
    std::string rowOrder;
    long xOffset = 0;
    long yOffset = 0;
    int bitpix = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

std::string ReadString(fitsfile* f, const char* key) {
    char value[FLEN_VALUE] = {0};
    int status = 0;
    if (ffgkys(f, key, value, nullptr, &status) != 0) {
        return {};
    }
    return value;
}

long ReadLong(fitsfile* f, const char* key) {
    long value = 0;
    int status = 0;
    return ffgkyj(f, key, &value, nullptr, &status) == 0 ? value : 0;
}

bool HasDefaultScaling(fitsfile* f, const char* key, double expected) {
    double value = expected;
    int status = 0;
    ffgkyd(f, key, &value, nullptr, &status);
    return status == KEY_NO_EXIST || (status == 0 && value == expected);
}

float ReadBigEndianFloat(const std::uint8_t* data) {
    std::uint32_t word;
    std::memcpy(&word, data, sizeof(word));
    static_assert(std::endian::native == std::endian::little);
#if defined(_MSC_VER)
    word = _byteswap_ulong(word);
#else
    word = __builtin_bswap32(word);
#endif
    return std::bit_cast<float>(word);
}

struct FitsHandle {
    fitsfile* file = nullptr;
    ~FitsHandle() {
        if (file) {
            int status = 0;
            ffclos(file, &status);
        }
    }
};

// Reads the first usable image HDU. Runs under the CFITSIO lock if needed.
DecodeStatus ReadFits(fitsfile* f, std::uint64_t fileSize, core::FitsPlanes& planes, FitsKeywords& keys,
                      const core::DecodeRequest& request, core::FitsRenderOptions& options, std::string& message,
                      bool shellThumbnail) {
    int status = 0;
    int hdus = 0;
    ffthdu(f, &hdus, &status);
    long naxes[3] = {0, 0, 0};
    constexpr int kMaxAxes = 16;
    int naxis = 0;
    bool found = false;
    for (int i = 1; i <= hdus && status == 0 && !found; ++i) {
        int type = 0;
        if (ffmahd(f, i, &type, &status) != 0) {
            break;
        }
        if (type != IMAGE_HDU) {
            continue;
        }
        long dims[kMaxAxes] = {};
        int bitpix = 0;
        int n = 0;
        if (ffgipr(f, kMaxAxes, &bitpix, &n, dims, &status) != 0) {
            break;
        }
        if (n >= 2 && n <= kMaxAxes && std::all_of(dims, dims + n, [](long d) { return d > 0; })) {
            found = true;
            naxis = n;
            naxes[0] = dims[0];
            naxes[1] = dims[1];
            naxes[2] = n >= 3 ? dims[2] : 1;
            keys.bitpix = bitpix;
        }
    }
    if (!found) {
        message = "FITS: no 2D image HDU";
        return DecodeStatus::Unsupported;
    }
    // `long` is 32-bit on Windows and 64-bit on LP64 systems: compare as 64-bit unsigned.
    if (static_cast<unsigned long long>(naxes[0]) > 0xFFFFFFFFull ||
        static_cast<unsigned long long>(naxes[1]) > 0xFFFFFFFFull) {
        message = "FITS: image too large";
        return DecodeStatus::OutOfMemory;
    }
    keys.width = planes.width = static_cast<std::uint32_t>(naxes[0]);
    keys.height = planes.height = static_cast<std::uint32_t>(naxes[1]);
    planes.channels = naxis >= 3 && naxes[2] >= 3 ? 3u : 1u;
    const std::uint64_t pixels = static_cast<std::uint64_t>(planes.width) * planes.height;
    const auto maxSamples = shellThumbnail ? (128ull << 20) : kMaxFitsSamples;
    if (pixels > maxSamples / planes.channels) {
        message = "FITS: image too large";
        return DecodeStatus::OutOfMemory;
    }
    const std::uint64_t samples = pixels * planes.channels;
    keys.bayer = ReadString(f, "BAYERPAT");
    keys.rowOrder = ReadString(f, "ROWORDER");
    keys.xOffset = ReadLong(f, "XBAYROFF");
    keys.yOffset = ReadLong(f, "YBAYROFF");
    const auto factor = AstroPreviewFactor(planes.width, planes.height, request);
    const bool cfa = planes.channels == 1 && core::ParseBayerPattern(keys.bayer) != core::BayerPattern::None;
    // CFITSIO's subset reader accepts up to nine axes. Leave higher-dimensional
    // images and mosaics on the existing full-plane path.
    const auto step = shellThumbnail && !cfa && naxis <= 9 ? AstroThumbnailStep(planes.width, planes.height, request) : 1u;
    if (step > 1) {
        // One strided subset for all planes lets CFITSIO skip untouched tiles
        // in tiled images and decode each touched tile at most once.
        planes.width /= step;
        planes.height /= step;
        planes.data.resize(planes.PlaneSize() * planes.channels);
        std::vector<long> first(naxis, 1), last(naxis, 1), increment(naxis, 1);
        first[0] = first[1] = 1 + static_cast<long>(step / 2);
        last[0] = first[0] + static_cast<long>((planes.width - 1) * step);
        last[1] = first[1] + static_cast<long>((planes.height - 1) * step);
        increment[0] = increment[1] = static_cast<long>(step);
        if (naxis >= 3) {
            last[2] = planes.channels;
        }
        float nul = std::numeric_limits<float>::quiet_NaN();
        int anyNull = 0;
        if (ffgsv(f, TFLOAT, first.data(), last.data(), increment.data(), &nul, planes.data.data(),
                  &anyNull, &status) != 0) {
            message = "cfitsio: cannot read thumbnail pixels (status " + std::to_string(status) + ")";
            return DecodeStatus::Corrupt;
        }
        return DecodeStatus::Ok;
    }
    int blankStatus = 0;
    char blankCard[FLEN_CARD];
    if (keys.bitpix == 16) {
        ffgcrd(f, "BLANK", blankCard, &blankStatus);
    }
    const bool float32 = keys.bitpix == -32 && HasDefaultScaling(f, "BZERO", 0.0);
    const bool integer16 = keys.bitpix == 16 && blankStatus == KEY_NO_EXIST &&
        (HasDefaultScaling(f, "BZERO", 0.0) || HasDefaultScaling(f, "BZERO", 32768.0));
    if (factor > 1 && !cfa && (float32 || integer16) && !fits_is_compressed_image(f, &status) && status == 0 &&
        HasDefaultScaling(f, "BSCALE", 1.0)) {
        const std::size_t sampleBytes = float32 ? 4 : 2;
        LONGLONG dataStart = 0;
        ffghadll(f, nullptr, &dataStart, nullptr, &status);
        if (status == 0 && dataStart >= 0 && static_cast<std::uint64_t>(dataStart) <= fileSize &&
            samples <= (fileSize - static_cast<std::uint64_t>(dataStart)) / sampleBytes) {
            const float zero = integer16 && HasDefaultScaling(f, "BZERO", 32768.0) &&
                !HasDefaultScaling(f, "BZERO", 0.0) ? 32768.0f : 0.0f;
            const std::size_t capacity = std::max<std::size_t>(planes.width, (2u << 20) / sampleBytes);
            auto band = std::make_unique_for_overwrite<std::uint8_t[]>(capacity * sampleBytes);
            std::size_t first = 0;
            std::size_t last = 0;
            auto prepare = [&](std::size_t row, std::uint32_t width) {
                if (row + width > last) {
                    first = row;
                    last = std::min<std::size_t>(first + capacity, samples);
                    // The selected HDU is uncompressed and its byte range has
                    // been checked. Read raw bytes through the same file handle.
                    return ffgextn(f, static_cast<LONGLONG>(first * sampleBytes),
                                   static_cast<LONGLONG>((last - first) * sampleBytes), band.get(), &status) == 0;
                }
                return true;
            };
            const bool ok = float32 ?
                ReadAstroPixels(planes, factor, options, [&](std::size_t i) {
                    return ReadBigEndianFloat(band.get() + (i - first) * 4);
                }, prepare) :
                ReadAstroPixels(planes, factor, options, [&](std::size_t i) {
                    const auto* word = band.get() + (i - first) * 2;
                    const auto bits = static_cast<std::uint16_t>((word[0] << 8) | word[1]);
                    return static_cast<float>(std::bit_cast<std::int16_t>(bits)) + zero;
                }, prepare);
            return ok ? DecodeStatus::Ok :
                (request.cancel.IsCancelled() ? DecodeStatus::Cancelled : DecodeStatus::Corrupt);
        }
        status = 0;
    }
    std::vector<long> first(static_cast<std::size_t>(naxis), 1);
    planes.data.resize(static_cast<std::size_t>(samples));
    float nul = std::numeric_limits<float>::quiet_NaN();
    int anyNull = 0;
    if (ffgpxv(f, TFLOAT, first.data(), static_cast<LONGLONG>(samples), &nul, planes.data.data(), &anyNull, &status) != 0) {
        message = "cfitsio: cannot read pixels (status " + std::to_string(status) + ")";
        return DecodeStatus::Corrupt;
    }
    return DecodeStatus::Ok;
}

template <class OpenAndRead>
DecodeResult DecodeFits(const core::DecodeRequest& request, OpenAndRead read) {
    core::FitsPlanes planes;
    core::FitsRenderOptions o;
    o.cancel = request.cancel;
    FitsKeywords keys;
    std::string message;
    DecodeStatus rs;
    if (fits_is_reentrant() != 0) {
        rs = read(planes, keys, o, message);
    } else {
        std::lock_guard lock(CfitsioMutex());
        rs = read(planes, keys, o, message);
    }
    if (rs != DecodeStatus::Ok) {
        return Fail(rs, message);
    }
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    if (request.sourceLuminance) {
        const double white = keys.bitpix == 8 ? 255.0 : keys.bitpix == 16 ? 65535.0 :
                             keys.bitpix == 32 ? 4294967295.0 : 0.0;
        *request.sourceLuminance = core::MeasureAstronomicalLuminance(planes, request.cancel, white);
        return {request.cancel.IsCancelled() ? DecodeStatus::Cancelled : DecodeStatus::Ok, {}, {}};
    }
    const std::uint32_t width = keys.width;
    const std::uint32_t height = keys.height;
    o.linear = request.fitsLinear;
    o.bottomUp = core::FitsRowsBottomUp(keys.rowOrder);
    core::BayerPattern pattern = core::ParseBayerPattern(keys.bayer);
    if (pattern != core::BayerPattern::None) {
        // An explicit BOTTOM-UP row order describes the pattern for top-down
        // display; the stored first row is the displayed last row.
        const bool explicitBottomUp = !keys.rowOrder.empty() && o.bottomUp;
        const std::int64_t yShift = keys.yOffset + (explicitBottomUp ? static_cast<std::int64_t>(height) - 1 : 0);
        pattern = core::ShiftBayerPattern(pattern, keys.xOffset, yShift);
    }
    o.bayer = planes.channels == 1 ? pattern : core::BayerPattern::None;
    o.maxWidth = request.maxWidth;
    o.maxHeight = request.maxHeight;
    o.fastPreview = request.quality == core::QualityTier::Preview &&
        (!o.originalRange || o.bayer != core::BayerPattern::None);
    core::FitsRenderResult rendered = core::RenderFits(std::move(planes), o);
    switch (rendered.status) {
        case core::FitsRenderStatus::Ok: break;
        case core::FitsRenderStatus::Cancelled: return Fail(DecodeStatus::Cancelled, "cancelled");
        case core::FitsRenderStatus::OutOfMemory: return Fail(DecodeStatus::OutOfMemory, "FITS: out of memory");
        case core::FitsRenderStatus::Invalid:
        default: return Fail(DecodeStatus::Corrupt, "FITS: invalid image data");
    }
    core::DecodedImage image;
    image.frame = std::move(rendered.frame);
    image.sourceWidth = width;
    image.sourceHeight = height;
    image.formatName = "FITS";
    image.flags = core::kImageFlagFits;
    if (keys.bitpix != 8) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (image.frame.Width() < width || image.frame.Height() < height) {
        image.flags |= core::kImageFlagDownscaled;
    }
    if (!ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "FITS: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

#if defined(YAIV_SHELL_ASTRO)
struct FitsStream {
    core::IByteSource& source;
    std::uint64_t offset = 0;
};

// CFITSIO calls the driver synchronously on the opening thread. The reader
// outlives the FITS handle, and open names are unique across concurrent calls.
thread_local FitsStream* currentFitsStream = nullptr;
char fitsStreamPrefix[] = "yaivstream://";

int RegisterFitsStreamDriver() {
    const int status = fits_init_cfitsio();
    if (status != 0) {
        return status;
    }
    return fits_register_driver(fitsStreamPrefix, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        [](char*, int mode, int* handle) {
            if (mode != READONLY || !currentFitsStream) {
                return FILE_NOT_OPENED;
            }
            *handle = 0;
            return 0;
        }, nullptr, nullptr, [](int) { return 0; }, nullptr,
        [](int, LONGLONG* size) {
            *size = static_cast<LONGLONG>(currentFitsStream->source.Size());
            return 0;
        }, nullptr,
        [](int, LONGLONG offset) {
            if (offset < 0) {
                return READ_ERROR;
            }
            currentFitsStream->offset = static_cast<std::uint64_t>(offset);
            return 0;
        },
        [](int, void* buffer, long length) {
            auto& stream = *currentFitsStream;
            if (length < 0 || !stream.source.Read(stream.offset, buffer, static_cast<std::size_t>(length))) {
                return READ_ERROR;
            }
            stream.offset += length;
            return 0;
        }, nullptr);
}
#endif

}  // namespace

std::vector<std::string> FitsDecoder::Extensions() const {
    return core::ExtensionFilter::FitsDefaults().Extensions();
}

DecodeResult FitsDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
#if defined(YAIV_HAVE_GZIP)
    if (core::IsGzipFits(core::ExtractExtension(utf8Path))) {
        auto data = ReadGzip(utf8Path, 1ull << 30, request.cancel);
        if (data.status != DecodeStatus::Ok) return Fail(data.status, "cannot decompress FITS");
        if (core::SniffImageContainer(data.bytes.data(), data.bytes.size()) != core::ImageContainer::Fits)
            return Fail(DecodeStatus::Corrupt, "GZip payload is not FITS");
        return DecodeFits(request, [&](auto& planes, auto& keys, auto& options, auto& message) {
            void* memory = data.bytes.data();
            std::size_t size = data.bytes.size();
            FitsHandle handle;
            int status = 0;
            if (ffomem(&handle.file, "yaiv.fits", READONLY, &memory, &size, 0, nullptr, &status) != 0 || !handle.file)
                return DecodeStatus::Corrupt;
            return ReadFits(handle.file, data.bytes.size(), planes, keys, request, options, message, false);
        });
    }
#endif
    std::ifstream input(core::PathFromUtf8(utf8Path), std::ios::binary | std::ios::ate);
    if (!input) {
        return Fail(DecodeStatus::NotFound, "FITS: cannot open file");
    }
    const auto length = static_cast<std::streamoff>(input.tellg());
    if (length <= 0 || static_cast<std::uint64_t>(length) > kMaxCodecFileBytes) {
        return Fail(length <= 0 ? DecodeStatus::Corrupt : DecodeStatus::OutOfMemory, "FITS: invalid file size");
    }
    std::array<std::uint8_t, 80> card{};
    if (length < static_cast<std::streamoff>(card.size()) ||
        !input.seekg(0).read(reinterpret_cast<char*>(card.data()), card.size()) ||
        core::SniffImageContainer(card.data(), card.size()) != core::ImageContainer::Fits) {
        return Fail(DecodeStatus::Unsupported, "not a FITS file");
    }
    const std::string path(utf8Path);
    return DecodeFits(request, [&](auto& planes, auto& keys, auto& options, auto& message) {
        void* memory = nullptr;
        std::size_t memorySize = static_cast<std::size_t>(length);
        std::unique_ptr<std::uint8_t[]> memoryOwner;
        FitsHandle handle;
        int status = 0;
        if (ffdkopn(&handle.file, path.c_str(), READONLY, &status) != 0 || !handle.file) {
            input.clear();
            input.seekg(0);
            memoryOwner = std::make_unique_for_overwrite<std::uint8_t[]>(memorySize);
            memory = memoryOwner.get();
            for (std::size_t offset = 0; offset < memorySize;) {
                if (request.cancel.IsCancelled()) {
                    return DecodeStatus::Cancelled;
                }
                const auto n = std::min<std::size_t>(memorySize - offset, 16u << 20);
                if (!input.read(reinterpret_cast<char*>(memoryOwner.get() + offset), static_cast<std::streamsize>(n))) {
                    message = "FITS: cannot read file";
                    return DecodeStatus::Corrupt;
                }
                offset += n;
            }
            status = 0;
            if (ffomem(&handle.file, "yaiv.fits", READONLY, &memory, &memorySize, 0, nullptr, &status) != 0 || !handle.file) {
                message = "cfitsio: cannot open FITS data";
                return DecodeStatus::Unsupported;
            }
        }
        return ReadFits(handle.file, static_cast<std::uint64_t>(length), planes, keys, request, options, message, false);
    });
}

#if defined(YAIV_SHELL_ASTRO)
DecodeResult DecodeFitsThumbnail(core::IByteSource& source, const core::DecodeRequest& request) {
    std::array<std::uint8_t, 80> card{};
    if (!source.Read(0, card.data(), card.size()) ||
        core::SniffImageContainer(card.data(), card.size()) != core::ImageContainer::Fits) {
        return Fail(DecodeStatus::Unsupported, "not a FITS file");
    }
    return DecodeFits(request, [&](auto& planes, auto& keys, auto& options, auto& message) {
        static const int driverStatus = RegisterFitsStreamDriver();
        if (driverStatus != 0 || currentFitsStream) {
            return DecodeStatus::Unsupported;
        }
        static std::atomic_uint64_t nextName{0};
        const auto name = fitsStreamPrefix + std::to_string(nextName.fetch_add(1, std::memory_order_relaxed));
        FitsStream stream{source};
        struct Binding {
            explicit Binding(FitsStream& value) { currentFitsStream = &value; }
            ~Binding() { currentFitsStream = nullptr; }
        } binding{stream};
        FitsHandle handle;
        int status = 0;
        if (ffopen(&handle.file, name.c_str(), READONLY, &status) != 0 || !handle.file) {
            message = "cfitsio: cannot open FITS stream (status " + std::to_string(status) + ")";
            return DecodeStatus::Corrupt;
        }
        return ReadFits(handle.file, source.Size(), planes, keys, request, options, message, true);
    });
}
#endif

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_CFITSIO
