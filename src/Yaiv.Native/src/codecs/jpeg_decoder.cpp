// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/jpeg_decoder.h"

#if defined(YAIV_HAVE_TURBOJPEG)

#include <turbojpeg.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <optional>
#include <span>
#include <vector>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/gainmap.h"
#include "yaiv/core/icc_profile.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/jpeg_metadata.h"
#include "yaiv/core/pixel_pack.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

class TjHandle {
public:
    TjHandle() noexcept : h_(tj3Init(TJINIT_DECOMPRESS)) {}
    ~TjHandle() {
        if (h_ != nullptr) {
            tj3Destroy(h_);
        }
    }
    TjHandle(const TjHandle&) = delete;
    TjHandle& operator=(const TjHandle&) = delete;
    tjhandle Get() const noexcept { return h_; }

private:
    tjhandle h_;
};

struct Header {
    int width = 0;
    int height = 0;
    int colorspace = TJCS_YCbCr;
    int precision = 8;
    bool lossless = false;
};

bool ReadHeader(tjhandle h, const std::uint8_t* data, std::size_t size, Header& out) noexcept {
    if (tj3DecompressHeader(h, data, size) != 0) {
        return false;
    }
    out.width = tj3Get(h, TJPARAM_JPEGWIDTH);
    out.height = tj3Get(h, TJPARAM_JPEGHEIGHT);
    out.colorspace = tj3Get(h, TJPARAM_COLORSPACE);
    out.precision = tj3Get(h, TJPARAM_PRECISION);
    out.lossless = tj3Get(h, TJPARAM_LOSSLESS) == 1;
    return out.width > 0 && out.height > 0;
}

// Smallest native IDCT scaling factor whose output still covers (targetW, targetH).
tjscalingfactor PickScale(int width, int height, std::uint32_t targetW, std::uint32_t targetH) noexcept {
    tjscalingfactor best = TJUNSCALED;
    if (targetW == 0 || targetH == 0) {
        return best;
    }
    int count = 0;
    const tjscalingfactor* factors = tj3GetScalingFactors(&count);
    if (factors == nullptr) {
        return best;
    }
    long long bestArea = static_cast<long long>(width) * height;
    for (int i = 0; i < count; ++i) {
        const tjscalingfactor f = factors[i];
        if (f.num <= 0 || f.denom <= 0 || f.num > f.denom) {
            continue;  // never upscale
        }
        const int w = TJSCALED(width, f);
        const int h = TJSCALED(height, f);
        const long long area = static_cast<long long>(w) * h;
        if (static_cast<std::uint32_t>(w) >= targetW && static_cast<std::uint32_t>(h) >= targetH && area < bestArea) {
            best = f;
            bestArea = area;
        }
    }
    return best;
}

// Decodes with the scaling factor into an interleaved buffer of `pixelFormat`.
bool DecodePixels(tjhandle h, const std::uint8_t* data, std::size_t size, tjscalingfactor scale, int pixelFormat,
                  std::uint8_t* dst, int pitch) noexcept {
    if (tj3SetScalingFactor(h, scale) != 0) {
        return false;
    }
    if (tj3Decompress8(h, data, size, dst, pitch, pixelFormat) != 0) {
        // Warnings (e.g. a truncated stream) still produce a usable image.
        return tj3GetErrorCode(h) == TJERR_WARNING;
    }
    return true;
}

struct Decoded8 {
    std::vector<std::uint8_t> pixels;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    int channels = 0;
};

std::optional<Decoded8> DecodeToBuffer(tjhandle h, const std::uint8_t* data, std::size_t size, const Header& hdr,
                                       tjscalingfactor scale, int pixelFormat, int channels) {
    Decoded8 out;
    out.width = static_cast<std::uint32_t>(TJSCALED(hdr.width, scale));
    out.height = static_cast<std::uint32_t>(TJSCALED(hdr.height, scale));
    out.channels = channels;
    try {
        out.pixels.resize(static_cast<std::size_t>(out.width) * out.height * static_cast<std::size_t>(channels));
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    }
    if (!DecodePixels(h, data, size, scale, pixelFormat, out.pixels.data(), static_cast<int>(out.width) * channels)) {
        return std::nullopt;
    }
    return out;
}

// Ultra HDR: compose base + gain map. nullopt -> caller decodes SDR.
std::optional<core::DecodedImage> TryGainmap(tjhandle h, const std::uint8_t* data, std::size_t size,
                                             const core::JpegMetadata& meta, const Header& hdr, tjscalingfactor scale,
                                             const core::DecodeRequest& request) {
    if (!request.allowHdrPromotion || hdr.colorspace == TJCS_CMYK || hdr.colorspace == TJCS_YCCK) {
        return std::nullopt;
    }
    const std::optional<core::GainmapSource> source = core::FindGainmap(data, size, meta);
    if (!source) {
        return std::nullopt;
    }
    TjHandle gh;
    Header ghdr;
    const std::uint8_t* gdata = data + source->offset;
    if (gh.Get() == nullptr || !ReadHeader(gh.Get(), gdata, source->length, ghdr) || ghdr.precision != 8) {
        return std::nullopt;
    }
    const bool grey = ghdr.colorspace == TJCS_GRAY;
    // Gain map only needs the resolution of the (scaled) base.
    const auto baseW = static_cast<std::uint32_t>(TJSCALED(hdr.width, scale));
    const auto baseH = static_cast<std::uint32_t>(TJSCALED(hdr.height, scale));
    const auto wantW = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, static_cast<std::uint64_t>(ghdr.width) * baseW / static_cast<std::uint32_t>(hdr.width)));
    const auto wantH = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, static_cast<std::uint64_t>(ghdr.height) * baseH / static_cast<std::uint32_t>(hdr.height)));
    const tjscalingfactor gscale = PickScale(ghdr.width, ghdr.height, wantW, wantH);
    std::optional<Decoded8> gain =
        DecodeToBuffer(gh.Get(), gdata, source->length, ghdr, gscale, grey ? TJPF_GRAY : TJPF_RGB, grey ? 1 : 3);
    if (!gain || request.cancel.IsCancelled()) {
        return std::nullopt;
    }
    std::optional<Decoded8> base = DecodeToBuffer(h, data, size, hdr, scale, TJPF_RGB, 3);
    if (!base || request.cancel.IsCancelled()) {
        return std::nullopt;
    }
    core::PixelView view;
    view.data = base->pixels.data();
    view.width = base->width;
    view.height = base->height;
    view.stride = static_cast<std::size_t>(base->width) * 3;
    view.type = core::SampleType::U8;
    view.model = core::ColorModel::Rgb;
    core::PixelView linearView;
    core::PackOptions linearOptions;
    std::vector<float> storage;
    color::DescribeLinearBase(view, meta.icc, linearView, linearOptions, storage);

    core::GainmapImage gm;
    gm.data = gain->pixels.data();
    gm.width = gain->width;
    gm.height = gain->height;
    gm.bytesPerPixel = static_cast<std::uint32_t>(gain->channels);
    gm.stride = static_cast<std::size_t>(gain->width) * gm.bytesPerPixel;
    core::PackResult packed = core::ComposeGainmapHdr(linearView, linearOptions, gm, source->metadata);
    if (!packed.frame.Valid()) {
        return std::nullopt;
    }
    core::DecodedImage image;
    image.frame = std::move(packed.frame);
    image.flags = core::kImageFlagHdr;
    image.contentPeakNits = packed.contentPeakNits;
    return image;
}

}  // namespace

DecodeResult DecodeJpegMemory(const std::uint8_t* data, std::size_t size, const core::DecodeRequest& request,
                              int orientationOverride) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    if (core::SniffImageContainer(data, size) != core::ImageContainer::Jpeg) {
        return Fail(DecodeStatus::Unsupported, "not a JPEG stream");
    }
    const core::JpegMetadata meta = core::ParseJpegMetadata(data, size);
    TjHandle h;
    Header hdr;
    if (h.Get() == nullptr || !ReadHeader(h.Get(), data, size, hdr) || hdr.precision != 8 || hdr.lossless) {
        return Fail(DecodeStatus::Unsupported, "libjpeg-turbo: unsupported JPEG (lossless / 12-bit / damaged header)");
    }
    const int orientation = orientationOverride >= 1 && orientationOverride <= 8 ? orientationOverride : meta.orientation;
    const int o = request.applyExifOrientation ? orientation : 1;

    // Box in stored orientation.
    std::uint32_t boxW = request.maxWidth;
    std::uint32_t boxH = request.maxHeight;
    if (core::OrientationSwapsAxes(o)) {
        std::swap(boxW, boxH);
    }
    const auto target = core::FitWithin(static_cast<std::uint32_t>(hdr.width), static_cast<std::uint32_t>(hdr.height), boxW, boxH);
    const bool scaledRequest = target.first < static_cast<std::uint32_t>(hdr.width);
    const tjscalingfactor scale =
        scaledRequest ? PickScale(hdr.width, hdr.height, target.first, target.second) : TJUNSCALED;
    if (request.quality == core::QualityTier::Preview) {
        tj3Set(h.Get(), TJPARAM_FASTDCT, 1);
    }

    core::DecodedImage image;
    image.formatName = "JPEG";
    if (std::optional<core::DecodedImage> hdrImage = TryGainmap(h.Get(), data, size, meta, hdr, scale, request)) {
        image = std::move(*hdrImage);
        image.formatName = "JPEG";
    } else {
        if (request.cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        const bool cmyk = hdr.colorspace == TJCS_CMYK || hdr.colorspace == TJCS_YCCK;
        bool plainSrgb = !cmyk && meta.icc.empty();
        if (!cmyk && !meta.icc.empty()) {
            const core::IccSummary s = core::ParseIccProfile(meta.icc.data(), meta.icc.size());
            plainSrgb = !s.valid || core::IccIsSrgbEquivalent(s) ||
                        (s.colorSpace != core::IccColorSpace::Rgb && s.colorSpace != core::IccColorSpace::Gray);
        }
        const auto outW = static_cast<std::uint32_t>(TJSCALED(hdr.width, scale));
        const auto outH = static_cast<std::uint32_t>(TJSCALED(hdr.height, scale));
        if (plainSrgb) {
            // Fast path: straight into the BGRA8 frame (alpha filled with 0xFF).
            image.frame = core::FrameBuffer::Allocate(outW, outH, core::PixelFormat::Bgra8Premultiplied);
            if (!image.frame.Valid()) {
                return Fail(DecodeStatus::OutOfMemory, "libjpeg-turbo: cannot allocate frame");
            }
            if (!DecodePixels(h.Get(), data, size, scale, TJPF_BGRA, reinterpret_cast<std::uint8_t*>(image.frame.Data()),
                              static_cast<int>(image.frame.Stride()))) {
                return Fail(DecodeStatus::Unsupported, std::string("libjpeg-turbo: ") + tj3GetErrorStr(h.Get()));
            }
        } else {
            const bool grey = hdr.colorspace == TJCS_GRAY;
            const int pf = cmyk ? TJPF_CMYK : grey ? TJPF_GRAY : TJPF_RGB;
            const int channels = cmyk ? 4 : grey ? 1 : 3;
            std::optional<Decoded8> px = DecodeToBuffer(h.Get(), data, size, hdr, scale, pf, channels);
            if (!px) {
                return Fail(DecodeStatus::Unsupported, std::string("libjpeg-turbo: ") + tj3GetErrorStr(h.Get()));
            }
            color::ConvertRequest cr;
            cr.view.data = px->pixels.data();
            cr.view.width = px->width;
            cr.view.height = px->height;
            cr.view.stride = static_cast<std::size_t>(px->width) * static_cast<std::size_t>(channels);
            cr.view.type = core::SampleType::U8;
            cr.view.model = cmyk ? core::ColorModel::Cmyk : grey ? core::ColorModel::Gray : core::ColorModel::Rgb;
            cr.view.cmykInverted = cmyk && core::JpegCmykIsInverted(meta);
            cr.icc = meta.icc;
            cr.allowWideGamut = request.allowHdrPromotion;
            cr.cancel = request.cancel;
            const DecodeStatus s = color::ConvertToImage(image, cr);
            if (s != DecodeStatus::Ok) {
                return Fail(s, "JPEG colour conversion failed");
            }
        }
    }
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    const DecodeStatus fin = FinishFrame(image, orientation, static_cast<std::uint32_t>(hdr.width),
                                         static_cast<std::uint32_t>(hdr.height), request);
    if (fin != DecodeStatus::Ok || !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "JPEG: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

std::vector<std::string> JpegDecoder::Extensions() const {
    return {"jpg", "jpeg", "jpe", "jfif", "jif", "jfi"};
}

DecodeResult JpegDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                    "JPEG: cannot read file");
    }
    return DecodeJpegMemory(file.bytes.data(), file.bytes.size(), request, 0);
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_TURBOJPEG
