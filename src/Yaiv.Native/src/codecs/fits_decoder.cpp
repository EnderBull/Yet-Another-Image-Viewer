// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/fits_decoder.h"

#if defined(YAIV_HAVE_CFITSIO)

#include <fitsio.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "codecs/codec_common.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/fits_stretch.h"
#include "yaiv/core/image_probe.h"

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

// Reads the first usable image HDU into planar floats. Runs under the cfitsio lock.
DecodeStatus ReadFits(std::vector<std::uint8_t>& bytes, core::FitsPlanes& planes, FitsKeywords& keys,
                      std::string& message) {
    fitsfile* f = nullptr;
    int status = 0;
    void* buffer = bytes.data();
    std::size_t bufferSize = bytes.size();
    if (ffomem(&f, "yaiv.fits", READONLY, &buffer, &bufferSize, 0, nullptr, &status) != 0 || f == nullptr) {
        message = "cfitsio: cannot open FITS data";
        return DecodeStatus::Unsupported;
    }
    struct Closer {
        fitsfile* f;
        ~Closer() {
            int s = 0;
            ffclos(f, &s);
        }
    } closer{f};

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
    planes.width = static_cast<std::uint32_t>(naxes[0]);
    planes.height = static_cast<std::uint32_t>(naxes[1]);
    planes.channels = naxis >= 3 && naxes[2] >= 3 ? 3u : 1u;
    const std::uint64_t pixels = static_cast<std::uint64_t>(planes.width) * planes.height;
    if (pixels > kMaxFitsSamples / planes.channels) {
        message = "FITS: image too large";
        return DecodeStatus::OutOfMemory;
    }
    const std::uint64_t samples = pixels * planes.channels;
    std::vector<long> first;
    try {
        first.assign(static_cast<std::size_t>(naxis), 1);
        planes.data.resize(static_cast<std::size_t>(samples));
    } catch (const std::bad_alloc&) {
        return DecodeStatus::OutOfMemory;
    }
    keys.bayer = ReadString(f, "BAYERPAT");
    keys.rowOrder = ReadString(f, "ROWORDER");
    keys.xOffset = ReadLong(f, "XBAYROFF");
    keys.yOffset = ReadLong(f, "YBAYROFF");
    float nul = std::numeric_limits<float>::quiet_NaN();
    int anyNull = 0;
    if (ffgpxv(f, TFLOAT, first.data(), static_cast<LONGLONG>(samples), &nul, planes.data.data(), &anyNull, &status) != 0) {
        message = "cfitsio: cannot read pixels (status " + std::to_string(status) + ")";
        return DecodeStatus::Corrupt;
    }
    return DecodeStatus::Ok;
}

}  // namespace

std::vector<std::string> FitsDecoder::Extensions() const {
    return core::ExtensionFilter::FitsDefaults().Extensions();
}

DecodeResult FitsDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status, "FITS: cannot read file");
    }
    if (core::SniffImageContainer(file.bytes.data(), file.bytes.size()) != core::ImageContainer::Fits) {
        return Fail(DecodeStatus::Unsupported, "not a FITS file");
    }
    core::FitsPlanes planes;
    FitsKeywords keys;
    std::string message;
    DecodeStatus rs;
    if (fits_is_reentrant() != 0) {
        rs = ReadFits(file.bytes, planes, keys, message);
    } else {
        std::lock_guard lock(CfitsioMutex());
        rs = ReadFits(file.bytes, planes, keys, message);
    }
    file.bytes = {};  // pixels are in `planes` now
    if (rs != DecodeStatus::Ok) {
        return Fail(rs, message);
    }
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    const std::uint32_t width = planes.width;
    const std::uint32_t height = planes.height;
    core::FitsRenderOptions o;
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
    o.fastPreview = request.quality == core::QualityTier::Preview;
    o.cancel = request.cancel;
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

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_CFITSIO
