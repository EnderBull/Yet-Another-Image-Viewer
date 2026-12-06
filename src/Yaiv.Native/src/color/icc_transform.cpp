// SPDX-License-Identifier: GPL-3.0-or-later
#include "color/icc_transform.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

#include "codecs/codec_common.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/icc_profile.h"
#include "yaiv/core/pixel_convert.h"

#if defined(YAIV_HAVE_LCMS2)
#include <lcms2.h>
#if defined(YAIV_HAVE_LCMS2_FASTFLOAT)
#include <lcms2_fast_float.h>
#endif
#endif

namespace yaiv::native::color {

namespace {

using core::DecodeStatus;

bool ModelMatches(core::IccColorSpace space, core::ColorModel model) noexcept {
    switch (space) {
        case core::IccColorSpace::Rgb: return model == core::ColorModel::Rgb;
        case core::IccColorSpace::Gray: return model == core::ColorModel::Gray;
        case core::IccColorSpace::Cmyk: return model == core::ColorModel::Cmyk;
        default: return false;
    }
}

#if defined(YAIV_HAVE_LCMS2)
float LoadAlpha(const std::uint8_t* p, core::SampleType type) noexcept {
    switch (type) {
        case core::SampleType::U8: return static_cast<float>(*p) / 255.0f;
        case core::SampleType::U16: {
            std::uint16_t v;
            std::memcpy(&v, p, 2);
            return static_cast<float>(v) / 65535.0f;
        }
        case core::SampleType::F32:
        default: {
            float v;
            std::memcpy(&v, p, 4);
            return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
        }
    }
}

void SilentLog(cmsContext, cmsUInt32Number, const char*) {}

// Per-thread lcms2 state: no context, plug-in or profile is ever shared.
class ThreadLcms {
public:
    ThreadLcms() {
        ctx_ = cmsCreateContext(nullptr, nullptr);
        if (ctx_ == nullptr) {
            return;
        }
        cmsSetLogErrorHandlerTHR(ctx_, SilentLog);
#if defined(YAIV_HAVE_LCMS2_FASTFLOAT)
        cmsPluginTHR(ctx_, cmsFastFloatExtensions());
#endif
        srgb_ = cmsCreate_sRGBProfileTHR(ctx_);
        const cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
        const cmsCIExyYTRIPLE bt709 = {{0.64, 0.33, 1.0}, {0.30, 0.60, 1.0}, {0.15, 0.06, 1.0}};
        cmsToneCurve* lin = cmsBuildGamma(ctx_, 1.0);
        if (lin != nullptr) {
            cmsToneCurve* curves[3] = {lin, lin, lin};
            linear_ = cmsCreateRGBProfileTHR(ctx_, &d65, &bt709, curves);
            cmsFreeToneCurve(lin);
        }
    }
    ~ThreadLcms() {
        if (srgb_ != nullptr) cmsCloseProfile(srgb_);
        if (linear_ != nullptr) cmsCloseProfile(linear_);
        if (ctx_ != nullptr) cmsDeleteContext(ctx_);
    }
    ThreadLcms(const ThreadLcms&) = delete;
    ThreadLcms& operator=(const ThreadLcms&) = delete;

    bool Ready() const noexcept { return ctx_ != nullptr && srgb_ != nullptr && linear_ != nullptr; }
    cmsContext Context() const noexcept { return ctx_; }
    cmsHPROFILE Srgb() const noexcept { return srgb_; }
    cmsHPROFILE Linear() const noexcept { return linear_; }

private:
    cmsContext ctx_ = nullptr;
    cmsHPROFILE srgb_ = nullptr;
    cmsHPROFILE linear_ = nullptr;
};

ThreadLcms& Lcms() {
    thread_local ThreadLcms state;
    return state;
}

struct ProfileHandle {
    cmsHPROFILE h = nullptr;
    ~ProfileHandle() {
        if (h != nullptr) cmsCloseProfile(h);
    }
};

struct TransformHandle {
    cmsHTRANSFORM t = nullptr;
    ~TransformHandle() {
        if (t != nullptr) cmsDeleteTransform(t);
    }
};

cmsUInt32Number InputFormat(const core::PixelView& v) noexcept {
    cmsUInt32Number pt = PT_RGB;
    cmsUInt32Number channels = 3;
    if (v.model == core::ColorModel::Gray) {
        pt = PT_GRAY;
        channels = 1;
    } else if (v.model == core::ColorModel::Cmyk) {
        pt = PT_CMYK;
        channels = 4;
    }
    const cmsUInt32Number bytes = v.type == core::SampleType::U8 ? 1u : v.type == core::SampleType::U16 ? 2u : 4u;
    cmsUInt32Number f = COLORSPACE_SH(pt) | CHANNELS_SH(channels) | BYTES_SH(bytes) | EXTRA_SH(v.hasAlpha ? 1u : 0u);
    if (v.type == core::SampleType::F32) {
        f |= FLOAT_SH(1);
    }
    if (v.model == core::ColorModel::Cmyk && v.cmykInverted) {
        f |= FLAVOR_SH(1);  // 0 = full ink (Adobe / Photoshop)
    }
    return f;
}

// Converts the view through lcms2 into `image` (sRGB BGRA8 or linear RGBA16F).
DecodeStatus LcmsConvert(core::DecodedImage& image, const ConvertRequest& r, bool toScRgb, cmsHPROFILE source) {
    ThreadLcms& lcms = Lcms();
    const core::PixelView& v = r.view;
    const bool rgbSource = v.model == core::ColorModel::Rgb;
    const cmsUInt32Number intent = rgbSource ? INTENT_RELATIVE_COLORIMETRIC : INTENT_PERCEPTUAL;
    const cmsUInt32Number outFormat = toScRgb ? TYPE_RGB_FLT : TYPE_RGB_8;
    TransformHandle xf;
    xf.t = cmsCreateTransformTHR(lcms.Context(), source, InputFormat(v), toScRgb ? lcms.Linear() : lcms.Srgb(),
                                 outFormat, intent, cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOCACHE);
    if (xf.t == nullptr) {
        return DecodeStatus::Unsupported;
    }
    core::FrameBuffer frame = core::FrameBuffer::Allocate(
        v.width, v.height, toScRgb ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        return DecodeStatus::OutOfMemory;
    }
    constexpr std::uint32_t kStrip = 64;
    const std::size_t outPixel = toScRgb ? 12u : 3u;
    const std::size_t outStride = static_cast<std::size_t>(v.width) * outPixel;
    std::vector<std::uint8_t> strip;
    try {
        strip.resize(outStride * kStrip);
    } catch (const std::bad_alloc&) {
        return DecodeStatus::OutOfMemory;
    }
    const std::size_t sampleBytes = core::SampleBytes(v.type);
    const std::size_t pxBytes = v.Channels() * sampleBytes;
    const std::size_t alphaOffset = core::ColorChannels(v.model) * sampleBytes;
    const auto* base = static_cast<const std::uint8_t*>(v.data);
    bool transparent = false;
    for (std::uint32_t y0 = 0; y0 < v.height; y0 += kStrip) {
        if (r.cancel.IsCancelled()) {
            return DecodeStatus::Cancelled;
        }
        const std::uint32_t rows = std::min(kStrip, v.height - y0);
        cmsDoTransformLineStride(xf.t, base + static_cast<std::size_t>(y0) * v.stride, strip.data(), v.width, rows,
                                 static_cast<cmsUInt32Number>(v.stride), static_cast<cmsUInt32Number>(outStride), 0, 0);
        for (std::uint32_t k = 0; k < rows; ++k) {
            const std::uint8_t* src = base + static_cast<std::size_t>(y0 + k) * v.stride;
            const std::uint8_t* conv = strip.data() + static_cast<std::size_t>(k) * outStride;
            if (toScRgb) {
                auto* dst = reinterpret_cast<std::uint16_t*>(frame.Row(y0 + k));
                for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
                    const float a = v.hasAlpha ? LoadAlpha(src + alphaOffset, v.type) : 1.0f;
                    transparent |= a < 1.0f;
                    float rgb[3];
                    std::memcpy(rgb, conv + static_cast<std::size_t>(x) * 12, sizeof(rgb));
                    for (int c = 0; c < 3; ++c) {
                        const float value = rgb[c] * a;
                        dst[c] = core::FloatToHalf(value == value ? value : 0.0f);
                    }
                    dst[3] = core::FloatToHalf(a);
                }
            } else {
                auto* dst = reinterpret_cast<std::uint8_t*>(frame.Row(y0 + k));
                for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
                    const std::uint8_t* c = conv + static_cast<std::size_t>(x) * 3;
                    std::uint32_t a = 255;
                    if (v.hasAlpha) {
                        a = static_cast<std::uint32_t>(LoadAlpha(src + alphaOffset, v.type) * 255.0f + 0.5f);
                    }
                    if (a != 255) {
                        transparent = true;
                        dst[0] = static_cast<std::uint8_t>((c[2] * a + 127u) / 255u);
                        dst[1] = static_cast<std::uint8_t>((c[1] * a + 127u) / 255u);
                        dst[2] = static_cast<std::uint8_t>((c[0] * a + 127u) / 255u);
                    } else {
                        dst[0] = c[2];
                        dst[1] = c[1];
                        dst[2] = c[0];
                    }
                    dst[3] = static_cast<std::uint8_t>(a);
                }
            }
        }
    }
    if (transparent) {
        image.flags |= core::kImageFlagHasAlpha;
    }
    if (v.type != core::SampleType::U8) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (toScRgb && r.hdr) {
        image.flags |= core::kImageFlagHdr;
        image.contentPeakNits = core::MeasureContentPeakNits(frame);
    }
    image.frame = std::move(frame);
    return DecodeStatus::Ok;
}

#endif  // YAIV_HAVE_LCMS2

}  // namespace

bool LcmsAvailable() noexcept {
#if defined(YAIV_HAVE_LCMS2)
    return true;
#else
    return false;
#endif
}

DecodeStatus ConvertToImage(core::DecodedImage& image, const ConvertRequest& r, std::string* note) {
    if (!r.view.Valid()) {
        return DecodeStatus::Corrupt;
    }
    core::IccSummary summary;
    if (!r.icc.empty()) {
        summary = core::ParseIccProfile(r.icc.data(), r.icc.size());
        if (summary.valid && !ModelMatches(summary.colorSpace, r.view.model)) {
            summary = core::IccSummary{};  // profile does not describe these pixels: ignore it
        }
    }
    if (summary.valid && core::IccIsBuiltinEquivalent(summary)) {
        core::PackOptions o = r.fallback;
        o.transfer = summary.transfer;
        o.primaries = summary.colorSpace == core::IccColorSpace::Gray ? core::ColorPrimaries::Bt709 : summary.primaries;
        const bool scRgb = r.forceScRgb || (r.allowWideGamut && core::NeedsScRgb(o.transfer, o.primaries));
        if (note != nullptr) *note = "icc:builtin";
        return codecs::PackInto(image, r.view, o, scRgb, r.hdr);
    }
#if defined(YAIV_HAVE_LCMS2)
    const bool lcmsUsable = summary.valid && !(r.view.type == core::SampleType::F32 && r.view.model == core::ColorModel::Cmyk) &&
                            !(r.view.hasAlpha && r.view.alphaPremultiplied) && r.view.stride <= std::numeric_limits<cmsUInt32Number>::max();
    if (lcmsUsable && Lcms().Ready()) {
        ProfileHandle profile;
        profile.h = cmsOpenProfileFromMemTHR(Lcms().Context(), r.icc.data(), static_cast<cmsUInt32Number>(r.icc.size()));
        if (profile.h != nullptr) {
            const bool wide = r.view.model == core::ColorModel::Rgb && r.allowWideGamut;
            const DecodeStatus s = LcmsConvert(image, r, r.forceScRgb || wide, profile.h);
            if (s != DecodeStatus::Unsupported) {
                if (note != nullptr) *note = "icc:lcms2";
                return s;
            }
        }
    }
#endif
    const bool scRgb = r.forceScRgb || (r.allowWideGamut && core::NeedsScRgb(r.fallback.transfer, r.fallback.primaries));
    if (note != nullptr) *note = summary.valid ? "icc:unsupported" : "no-icc";
    return codecs::PackInto(image, r.view, r.fallback, scRgb, r.hdr);
}

void DescribeLinearBase(const core::PixelView& view, std::span<const std::uint8_t> icc, core::PixelView& outView,
                        core::PackOptions& outOptions, std::vector<float>& storage) {
    outView = view;
    outOptions = core::PackOptions{};
    if (icc.empty()) {
        return;
    }
    const core::IccSummary s = core::ParseIccProfile(icc.data(), icc.size());
    if (!s.valid || !ModelMatches(s.colorSpace, view.model)) {
        return;
    }
    if (core::IccIsBuiltinEquivalent(s)) {
        outOptions.transfer = s.transfer;
        outOptions.primaries = s.colorSpace == core::IccColorSpace::Gray ? core::ColorPrimaries::Bt709 : s.primaries;
        return;
    }
#if !defined(YAIV_HAVE_LCMS2)
    (void)storage;  // non built-in profiles need lcms2; the base is treated as sRGB
#else
    if (view.model == core::ColorModel::Cmyk || !Lcms().Ready() || view.stride > std::numeric_limits<cmsUInt32Number>::max()) {
        return;
    }
    ProfileHandle profile;
    profile.h = cmsOpenProfileFromMemTHR(Lcms().Context(), icc.data(), static_cast<cmsUInt32Number>(icc.size()));
    if (profile.h == nullptr) {
        return;
    }
    TransformHandle xf;
    xf.t = cmsCreateTransformTHR(Lcms().Context(), profile.h, InputFormat(view), Lcms().Linear(), TYPE_RGB_FLT,
                                 INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
    if (xf.t == nullptr) {
        return;
    }
    try {
        storage.assign(static_cast<std::size_t>(view.width) * view.height * 3, 0.0f);
    } catch (const std::bad_alloc&) {
        storage.clear();
        return;
    }
    const std::size_t outStride = static_cast<std::size_t>(view.width) * 12;
    cmsDoTransformLineStride(xf.t, view.data, storage.data(), view.width, view.height,
                             static_cast<cmsUInt32Number>(view.stride), static_cast<cmsUInt32Number>(outStride), 0, 0);
    outView = core::PixelView{};
    outView.data = storage.data();
    outView.width = view.width;
    outView.height = view.height;
    outView.stride = outStride;
    outView.type = core::SampleType::F32;
    outView.model = core::ColorModel::Rgb;
    outOptions.transfer = core::TransferFunction::Linear;
    outOptions.primaries = core::ColorPrimaries::Bt709;
#endif
}

}  // namespace yaiv::native::color
