// SPDX-License-Identifier: GPL-3.0-or-later
#include "color/icc_transform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <thread>
#include <vector>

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

// Multi-threaded fast path for ANY RGB matrix-shaper ICC profile (Adobe RGB,
// ProPhoto RGB, Display P3, ColorMatch, custom monitor profiles without A2B0).
DecodeStatus MatrixShaperConvert(core::DecodedImage& image, const ConvertRequest& r, bool toScRgb,
                                 const core::IccMatrixShaper& ms) {
    const core::PixelView& v = r.view;
    core::FrameBuffer frame = core::FrameBuffer::Allocate(
        v.width, v.height, toScRgb ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        return DecodeStatus::OutOfMemory;
    }

    constexpr int kSrgbLutSize = 4096;
    std::array<std::uint8_t, kSrgbLutSize + 1> srgbEnc{};
    if (!toScRgb) {
        for (int i = 0; i <= kSrgbLutSize; ++i) {
            const float e = core::LinearToSrgb(static_cast<float>(i) / static_cast<float>(kSrgbLutSize));
            const float c = e <= 0.0f ? 0.0f : (e >= 1.0f ? 1.0f : e);
            srgbEnc[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(c * 255.0f + 0.5f);
        }
    }

    const float* lutR = ms.trcLut[0].data();
    const float* lutG = ms.trcLut[1].data();
    const float* lutB = ms.trcLut[2].data();
    const core::Matrix3 m = ms.toBt709;
    const auto* base = static_cast<const std::uint8_t*>(v.data);
    const bool is16 = v.type == core::SampleType::U16;
    const bool hasAlpha = v.hasAlpha;
    const std::size_t pxBytes = v.Channels() * (is16 ? 2u : 1u);
    const std::uint16_t halfOne = core::FloatToHalf(1.0f);

    std::atomic<bool> cancelled{false};
    std::atomic<bool> transparent{false};

    auto runBand = [&](std::uint32_t yBegin, std::uint32_t yEnd) {
        bool localTrans = false;
        for (std::uint32_t y = yBegin; y < yEnd; ++y) {
            if ((y & 63u) == 0 && (cancelled.load(std::memory_order_relaxed) || r.cancel.IsCancelled())) {
                cancelled.store(true, std::memory_order_relaxed);
                return;
            }
            const std::uint8_t* src = base + static_cast<std::size_t>(y) * v.stride;
            if (toScRgb) {
                auto* dst = reinterpret_cast<std::uint16_t*>(frame.Row(y));
                if (is16 && !hasAlpha) {
                    const auto* s16 = reinterpret_cast<const std::uint16_t*>(src);
                    for (std::uint32_t x = 0; x < v.width; ++x, s16 += 3, dst += 4) {
                        const float lr = lutR[s16[0]];
                        const float lg = lutG[s16[1]];
                        const float lb = lutB[s16[2]];
                        dst[0] = core::FloatToHalf(m[0] * lr + m[1] * lg + m[2] * lb);
                        dst[1] = core::FloatToHalf(m[3] * lr + m[4] * lg + m[5] * lb);
                        dst[2] = core::FloatToHalf(m[6] * lr + m[7] * lg + m[8] * lb);
                        dst[3] = halfOne;
                    }
                } else {
                    for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
                        float lr, lg, lb, a = 1.0f;
                        if (is16) {
                            const auto* s16 = reinterpret_cast<const std::uint16_t*>(src);
                            lr = lutR[s16[0]];
                            lg = lutG[s16[1]];
                            lb = lutB[s16[2]];
                            if (hasAlpha) {
                                a = static_cast<float>(s16[3]) * (1.0f / 65535.0f);
                                localTrans |= a < 1.0f;
                            }
                        } else {
                            lr = lutR[src[0]];
                            lg = lutG[src[1]];
                            lb = lutB[src[2]];
                            if (hasAlpha) {
                                a = static_cast<float>(src[3]) * (1.0f / 255.0f);
                                localTrans |= a < 1.0f;
                            }
                        }
                        dst[0] = core::FloatToHalf((m[0] * lr + m[1] * lg + m[2] * lb) * a);
                        dst[1] = core::FloatToHalf((m[3] * lr + m[4] * lg + m[5] * lb) * a);
                        dst[2] = core::FloatToHalf((m[6] * lr + m[7] * lg + m[8] * lb) * a);
                        dst[3] = core::FloatToHalf(a);
                    }
                }
            } else {
                auto* dst = reinterpret_cast<std::uint8_t*>(frame.Row(y));
                auto enc8 = [&](float lin) noexcept {
                    const float c = lin <= 0.0f ? 0.0f : (lin >= 1.0f ? 1.0f : lin);
                    return srgbEnc[static_cast<std::size_t>(c * static_cast<float>(kSrgbLutSize) + 0.5f)];
                };
                for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
                    float lr, lg, lb;
                    std::uint32_t a8 = 255u;
                    if (is16) {
                        const auto* s16 = reinterpret_cast<const std::uint16_t*>(src);
                        lr = lutR[s16[0]];
                        lg = lutG[s16[1]];
                        lb = lutB[s16[2]];
                        if (hasAlpha) {
                            a8 = (static_cast<std::uint32_t>(s16[3]) * 255u + 32767u) / 65535u;
                        }
                    } else {
                        lr = lutR[src[0]];
                        lg = lutG[src[1]];
                        lb = lutB[src[2]];
                        if (hasAlpha) {
                            a8 = src[3];
                        }
                    }
                    const std::uint32_t r8 = enc8(m[0] * lr + m[1] * lg + m[2] * lb);
                    const std::uint32_t g8 = enc8(m[3] * lr + m[4] * lg + m[5] * lb);
                    const std::uint32_t b8 = enc8(m[6] * lr + m[7] * lg + m[8] * lb);
                    if (a8 != 255u) {
                        localTrans = true;
                        dst[0] = static_cast<std::uint8_t>((b8 * a8 + 127u) / 255u);
                        dst[1] = static_cast<std::uint8_t>((g8 * a8 + 127u) / 255u);
                        dst[2] = static_cast<std::uint8_t>((r8 * a8 + 127u) / 255u);
                    } else {
                        dst[0] = static_cast<std::uint8_t>(b8);
                        dst[1] = static_cast<std::uint8_t>(g8);
                        dst[2] = static_cast<std::uint8_t>(r8);
                    }
                    dst[3] = static_cast<std::uint8_t>(a8);
                }
            }
        }
        if (localTrans) {
            transparent.store(true, std::memory_order_relaxed);
        }
    };

    const std::uint64_t pixels = static_cast<std::uint64_t>(v.width) * v.height;
    const unsigned hw = core::ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency());
    const unsigned threads = (pixels >= 500'000 && v.height >= 64 && hw >= 2) ? std::min<unsigned>(8u, hw) : 1u;
    if (threads <= 1) {
        runBand(0, v.height);
    } else {
        std::vector<std::thread> workers;
        workers.reserve(threads - 1);
        for (unsigned t = 1; t < threads; ++t) {
            const std::uint32_t b = static_cast<std::uint32_t>((static_cast<std::uint64_t>(v.height) * t) / threads);
            const std::uint32_t e = static_cast<std::uint32_t>((static_cast<std::uint64_t>(v.height) * (t + 1)) / threads);
            workers.emplace_back(runBand, b, e);
        }
        runBand(0, static_cast<std::uint32_t>(static_cast<std::uint64_t>(v.height) / threads));
        for (auto& w : workers) {
            w.join();
        }
    }
    if (cancelled.load(std::memory_order_relaxed)) {
        return DecodeStatus::Cancelled;
    }
    if (transparent.load(std::memory_order_relaxed)) {
        image.flags |= core::kImageFlagHasAlpha;
    }
    if (is16) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (toScRgb && r.hdr) {
        image.flags |= core::kImageFlagHdr;
        image.contentPeakNits = core::MeasureContentPeakNits(frame);
    }
    image.frame = std::move(frame);
    return DecodeStatus::Ok;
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
// Parallelises across worker threads (each using its own thread-local lcms2
// context) on large images so CMYK / CLUT PSDs and TIFFs scale across cores.
DecodeStatus LcmsConvert(core::DecodedImage& image, const ConvertRequest& r, bool toScRgb) {
    const core::PixelView& v = r.view;
    const bool rgbSource = v.model == core::ColorModel::Rgb;
    const cmsUInt32Number intent = rgbSource ? INTENT_RELATIVE_COLORIMETRIC : INTENT_PERCEPTUAL;
    const cmsUInt32Number outFormat = toScRgb ? TYPE_RGB_FLT : TYPE_RGB_8;
    const cmsUInt32Number inFormat = InputFormat(v);

    {
        ThreadLcms& lcms = Lcms();
        if (!lcms.Ready()) {
            return DecodeStatus::Unsupported;
        }
        ProfileHandle probeProf;
        probeProf.h = cmsOpenProfileFromMemTHR(lcms.Context(), r.icc.data(), static_cast<cmsUInt32Number>(r.icc.size()));
        if (probeProf.h == nullptr) {
            return DecodeStatus::Unsupported;
        }
        TransformHandle probeXf;
        probeXf.t = cmsCreateTransformTHR(lcms.Context(), probeProf.h, inFormat, toScRgb ? lcms.Linear() : lcms.Srgb(),
                                          outFormat, intent, cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOCACHE);
        if (probeXf.t == nullptr) {
            return DecodeStatus::Unsupported;
        }
    }

    core::FrameBuffer frame = core::FrameBuffer::Allocate(
        v.width, v.height, toScRgb ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        return DecodeStatus::OutOfMemory;
    }

    constexpr std::uint32_t kStrip = 64;
    const std::size_t outPixel = toScRgb ? 12u : 3u;
    const std::size_t outStride = static_cast<std::size_t>(v.width) * outPixel;
    const std::size_t sampleBytes = core::SampleBytes(v.type);
    const std::size_t pxBytes = v.Channels() * sampleBytes;
    const std::size_t alphaOffset = core::ColorChannels(v.model) * sampleBytes;
    const auto* base = static_cast<const std::uint8_t*>(v.data);

    std::atomic<bool> cancelled{false};
    std::atomic<bool> oom{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> transparent{false};

    auto runBand = [&](std::uint32_t yBegin, std::uint32_t yEnd) {
        try {
            ThreadLcms& lcms = Lcms();
            if (!lcms.Ready()) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            ProfileHandle prof;
            prof.h = cmsOpenProfileFromMemTHR(lcms.Context(), r.icc.data(), static_cast<cmsUInt32Number>(r.icc.size()));
            if (prof.h == nullptr) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            TransformHandle xf;
            xf.t = cmsCreateTransformTHR(lcms.Context(), prof.h, inFormat, toScRgb ? lcms.Linear() : lcms.Srgb(),
                                         outFormat, intent, cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOCACHE);
            if (xf.t == nullptr) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
            std::vector<std::uint8_t> strip(outStride * kStrip);
            bool localTrans = false;
            for (std::uint32_t y0 = yBegin; y0 < yEnd; y0 += kStrip) {
                if (cancelled.load(std::memory_order_relaxed) || r.cancel.IsCancelled()) {
                    cancelled.store(true, std::memory_order_relaxed);
                    return;
                }
                const std::uint32_t rows = std::min(kStrip, yEnd - y0);
                cmsDoTransformLineStride(xf.t, base + static_cast<std::size_t>(y0) * v.stride, strip.data(), v.width, rows,
                                         static_cast<cmsUInt32Number>(v.stride), static_cast<cmsUInt32Number>(outStride), 0, 0);
                for (std::uint32_t k = 0; k < rows; ++k) {
                    const std::uint8_t* src = base + static_cast<std::size_t>(y0 + k) * v.stride;
                    const std::uint8_t* conv = strip.data() + static_cast<std::size_t>(k) * outStride;
                    if (toScRgb) {
                        auto* dst = reinterpret_cast<std::uint16_t*>(frame.Row(y0 + k));
                        for (std::uint32_t x = 0; x < v.width; ++x, src += pxBytes, dst += 4) {
                            const float a = v.hasAlpha ? LoadAlpha(src + alphaOffset, v.type) : 1.0f;
                            localTrans |= a < 1.0f;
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
                                localTrans = true;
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
            if (localTrans) {
                transparent.store(true, std::memory_order_relaxed);
            }
        } catch (const std::bad_alloc&) {
            oom.store(true, std::memory_order_relaxed);
        }
    };

    const std::uint64_t pixels = static_cast<std::uint64_t>(v.width) * v.height;
    const unsigned hw = core::ScopedDecodeThreadLimit::Cap(std::thread::hardware_concurrency());
    const unsigned threads = (pixels >= 500'000 && v.height >= 128 && hw >= 2) ? std::min<unsigned>(8u, hw) : 1u;
    if (threads <= 1) {
        runBand(0, v.height);
    } else {
        std::vector<std::thread> workers;
        workers.reserve(threads - 1);
        for (unsigned t = 1; t < threads; ++t) {
            const std::uint32_t b = static_cast<std::uint32_t>((static_cast<std::uint64_t>(v.height) * t) / threads);
            const std::uint32_t e = static_cast<std::uint32_t>((static_cast<std::uint64_t>(v.height) * (t + 1)) / threads);
            workers.emplace_back(runBand, b, e);
        }
        runBand(0, static_cast<std::uint32_t>(static_cast<std::uint64_t>(v.height) / threads));
        for (auto& w : workers) {
            w.join();
        }
    }
    if (oom.load(std::memory_order_relaxed)) {
        return DecodeStatus::OutOfMemory;
    }
    if (cancelled.load(std::memory_order_relaxed)) {
        return DecodeStatus::Cancelled;
    }
    if (failed.load(std::memory_order_relaxed)) {
        return DecodeStatus::Unsupported;
    }
    if (transparent.load(std::memory_order_relaxed)) {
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

std::vector<std::uint16_t> MakeDisplayLut(std::span<const std::uint8_t> icc) {
#if defined(YAIV_HAVE_LCMS2)
    auto& lcms = Lcms();
    if (!lcms.Ready() || icc.empty() || icc.size() > std::numeric_limits<cmsUInt32Number>::max()) {
        return {};
    }
    ProfileHandle display{cmsOpenProfileFromMemTHR(lcms.Context(), icc.data(), static_cast<cmsUInt32Number>(icc.size()))};
    if (!display.h || cmsGetDeviceClass(display.h) != cmsSigDisplayClass || cmsGetColorSpace(display.h) != cmsSigRgbData) {
        return {};
    }
    TransformHandle transform{cmsCreateTransformTHR(lcms.Context(), lcms.Linear(), TYPE_RGB_FLT, display.h,
                                                    TYPE_RGB_FLT, INTENT_RELATIVE_COLORIMETRIC,
                                                    cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOOPTIMIZE)};
    if (!transform.t) {
        return {};
    }
    constexpr auto edge = kDisplayLutEdge;
    std::array<float, edge> values{};
    for (std::uint32_t i = 0; i < edge; ++i) {
        values[i] = core::SrgbToLinear(-0.75f + 2.0f * static_cast<float>(i) / (edge - 1));
    }
    std::vector<std::uint16_t> lut(static_cast<std::size_t>(edge) * edge * edge * 4);
    std::array<float, edge * 3> row{};
    std::array<float, edge * 3> converted{};
    auto out = lut.begin();
    for (float blue : values) {
        for (float green : values) {
            for (std::uint32_t red = 0; red < edge; ++red) {
                row[red * 3] = values[red];
                row[red * 3 + 1] = green;
                row[red * 3 + 2] = blue;
            }
            cmsDoTransform(transform.t, row.data(), converted.data(), edge);
            for (std::uint32_t red = 0; red < edge; ++red) {
                for (std::uint32_t channel = 0; channel < 3; ++channel) {
                    const float value = converted[red * 3 + channel];
                    if (!std::isfinite(value)) {
                        return {};
                    }
                    *out++ = static_cast<std::uint16_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 65535.0f));
                }
                *out++ = 65535;
            }
        }
    }
    return lut;
#else
    (void)icc;
    return {};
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
    // General RGB matrix-shaper ICC fast path (Adobe RGB, ProPhoto RGB, etc.):
    // exact D50->D65 Bradford matrix + 1D TRC LUT, multi-threaded across cores.
    if (summary.valid && summary.matrixShaper && r.view.model == core::ColorModel::Rgb &&
        (r.view.type == core::SampleType::U8 || r.view.type == core::SampleType::U16) &&
        !(r.view.hasAlpha && r.view.alphaPremultiplied)) {
        const std::size_t lutSize = r.view.type == core::SampleType::U16 ? 65536u : 256u;
        const std::optional<core::IccMatrixShaper> ms = core::ExtractIccMatrixShaper(r.icc.data(), r.icc.size(), lutSize);
        if (ms) {
            const bool scRgb = r.forceScRgb || r.allowWideGamut;
            if (note != nullptr) *note = "icc:matrix-shaper";
            return MatrixShaperConvert(image, r, scRgb, *ms);
        }
    }
#if defined(YAIV_HAVE_LCMS2)
    const bool lcmsUsable = summary.valid && !(r.view.type == core::SampleType::F32 && r.view.model == core::ColorModel::Cmyk) &&
                            !(r.view.hasAlpha && r.view.alphaPremultiplied) && r.view.stride <= std::numeric_limits<cmsUInt32Number>::max();
    if (lcmsUsable && Lcms().Ready()) {
        const bool wide = r.view.model == core::ColorModel::Rgb && r.allowWideGamut;
        const DecodeStatus s = LcmsConvert(image, r, r.forceScRgb || wide);
        if (s != DecodeStatus::Unsupported) {
            if (note != nullptr) *note = "icc:lcms2";
            return s;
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
