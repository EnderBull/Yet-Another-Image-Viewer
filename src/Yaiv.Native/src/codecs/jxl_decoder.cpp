// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/jxl_decoder.h"

#if defined(YAIV_HAVE_LIBJXL)

#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/decode.h>
#include <jxl/thread_parallel_runner.h>
#include <jxl/types.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <optional>
#include <vector>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/image_probe.h"

namespace yaiv::native::codecs {

namespace {

using core::DecodeResult;
using core::DecodeStatus;

constexpr unsigned kMaxJxlThreads = 4;
constexpr std::uint64_t kMaxJxlPixelBytes = 8ull << 30;

class JxlState {
public:
    JxlState() {
        dec_ = JxlDecoderCreate(nullptr);
        const auto totalThreads = core::ScopedDecodeThreadLimit::Cap(kMaxJxlThreads + 1);
        const std::size_t workers = std::min<std::size_t>(JxlThreadParallelRunnerDefaultNumWorkerThreads(), kMaxJxlThreads);
        runner_ = JxlThreadParallelRunnerCreate(nullptr, std::min<std::size_t>(std::max<std::size_t>(workers, 1), totalThreads - 1));
    }
    ~JxlState() {
        if (dec_ != nullptr) JxlDecoderDestroy(dec_);
        if (runner_ != nullptr) JxlThreadParallelRunnerDestroy(runner_);
    }
    JxlState(const JxlState&) = delete;
    JxlState& operator=(const JxlState&) = delete;
    JxlDecoder* Dec() const noexcept { return dec_; }
    void* Runner() const noexcept { return runner_; }

private:
    JxlDecoder* dec_ = nullptr;
    void* runner_ = nullptr;
};

std::optional<core::TransferFunction> MapTransfer(JxlTransferFunction tf) noexcept {
    switch (tf) {
        case JXL_TRANSFER_FUNCTION_SRGB:
        case JXL_TRANSFER_FUNCTION_709: return core::TransferFunction::Srgb;
        case JXL_TRANSFER_FUNCTION_LINEAR: return core::TransferFunction::Linear;
        case JXL_TRANSFER_FUNCTION_PQ: return core::TransferFunction::Pq;
        case JXL_TRANSFER_FUNCTION_HLG: return core::TransferFunction::Hlg;
        default: return std::nullopt;
    }
}

std::optional<core::ColorPrimaries> MapPrimaries(const JxlColorEncoding& e) noexcept {
    if (e.color_space == JXL_COLOR_SPACE_GRAY) {
        return core::ColorPrimaries::Bt709;
    }
    if (e.color_space != JXL_COLOR_SPACE_RGB || e.white_point != JXL_WHITE_POINT_D65) {
        return std::nullopt;
    }
    switch (e.primaries) {
        case JXL_PRIMARIES_SRGB: return core::ColorPrimaries::Bt709;
        case JXL_PRIMARIES_P3: return core::ColorPrimaries::DisplayP3;
        case JXL_PRIMARIES_2100: return core::ColorPrimaries::Bt2020;
        default: return std::nullopt;
    }
}

JxlColorEncoding Encoding(bool grey, JxlPrimaries primaries, JxlTransferFunction transfer) {
    JxlColorEncoding e;
    std::memset(&e, 0, sizeof(e));
    e.color_space = grey ? JXL_COLOR_SPACE_GRAY : JXL_COLOR_SPACE_RGB;
    e.white_point = JXL_WHITE_POINT_D65;
    e.primaries = primaries;
    e.transfer_function = transfer;
    e.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
    return e;
}

struct Plan {
    JxlDataType type = JXL_TYPE_UINT8;
    core::TransferFunction transfer = core::TransferFunction::Srgb;
    core::ColorPrimaries primaries = core::ColorPrimaries::Bt709;
    std::vector<std::uint8_t> icc;  // data profile when the encoding is not built-in
    bool hdr = false;
};

}  // namespace

DecodeResult JpegXlDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    FileBytes file = ReadAll(utf8Path);
    if (file.status != DecodeStatus::Ok) {
        return Fail(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                    "JPEG XL: cannot read file");
    }
    if (core::SniffImageContainer(file.bytes.data(), file.bytes.size()) != core::ImageContainer::JpegXl) {
        return Fail(DecodeStatus::Unsupported, "not a JPEG XL file");
    }
    JxlState state;
    JxlDecoder* dec = state.Dec();
    if (dec == nullptr || state.Runner() == nullptr ||
        JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, state.Runner()) != JXL_DEC_SUCCESS ||
        JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS ||
        JxlDecoderSetInput(dec, file.bytes.data(), file.bytes.size()) != JXL_DEC_SUCCESS) {
        return Fail(DecodeStatus::Unsupported, "libjxl: cannot initialise decoder");
    }
    JxlDecoderCloseInput(dec);

    JxlBasicInfo info;
    std::memset(&info, 0, sizeof(info));
    Plan plan;
    std::vector<std::uint8_t> pixels;
    bool done = false;
    while (!done) {
        if (request.cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec);
        if (st == JXL_DEC_BASIC_INFO) {
            if (JxlDecoderGetBasicInfo(dec, &info) != JXL_DEC_SUCCESS || info.xsize == 0 || info.ysize == 0) {
                return Fail(DecodeStatus::Unsupported, "libjxl: invalid basic info");
            }
        } else if (st == JXL_DEC_COLOR_ENCODING) {
            const bool grey = info.num_color_channels == 1;
            const bool floatSource = info.exponent_bits_per_sample > 0;
            JxlColorEncoding orig{};
            const bool haveOrig = JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &orig) == JXL_DEC_SUCCESS;
            const std::optional<core::TransferFunction> origTf = haveOrig ? MapTransfer(orig.transfer_function) : std::nullopt;
            const std::optional<core::ColorPrimaries> origPrim = haveOrig ? MapPrimaries(orig) : std::nullopt;
            bool resolved = false;
            if (info.uses_original_profile == JXL_FALSE) {
                // XYB: ask libjxl for the encoding we want.
                JxlColorEncoding pref{};
                if (origTf && origPrim && IsHdrTransfer(*origTf)) {
                    pref = orig;  // keep the PQ / HLG signal
                    plan.type = JXL_TYPE_UINT16;
                    plan.transfer = *origTf;
                    plan.primaries = *origPrim;
                    plan.hdr = true;
                } else if (!floatSource && info.bits_per_sample <= 8 && (!origPrim || *origPrim == core::ColorPrimaries::Bt709)) {
                    pref = Encoding(grey, JXL_PRIMARIES_SRGB, JXL_TRANSFER_FUNCTION_SRGB);
                    plan.type = JXL_TYPE_UINT8;
                } else {
                    pref = Encoding(grey, JXL_PRIMARIES_SRGB, JXL_TRANSFER_FUNCTION_LINEAR);
                    plan.type = JXL_TYPE_FLOAT;
                    plan.transfer = core::TransferFunction::Linear;
                    plan.hdr = floatSource;
                }
                resolved = JxlDecoderSetPreferredColorProfile(dec, &pref) == JXL_DEC_SUCCESS;
                if (!resolved) {
                    plan = Plan{};
                }
            }
            if (!resolved) {
                JxlColorEncoding data{};
                const bool haveData = JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_DATA, &data) == JXL_DEC_SUCCESS;
                const std::optional<core::TransferFunction> tf = haveData ? MapTransfer(data.transfer_function) : std::nullopt;
                const std::optional<core::ColorPrimaries> prim = haveData ? MapPrimaries(data) : std::nullopt;
                plan.type = floatSource ? JXL_TYPE_FLOAT : info.bits_per_sample > 8 ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8;
                if (tf && prim) {
                    plan.transfer = *tf;
                    plan.primaries = *prim;
                    plan.hdr = IsHdrTransfer(*tf) || (floatSource && *tf == core::TransferFunction::Linear);
                    if (IsHdrTransfer(*tf) && plan.type == JXL_TYPE_UINT8) {
                        plan.type = JXL_TYPE_UINT16;
                    }
                } else {
                    std::size_t iccSize = 0;
                    if (JxlDecoderGetICCProfileSize(dec, JXL_COLOR_PROFILE_TARGET_DATA, &iccSize) == JXL_DEC_SUCCESS &&
                        iccSize > 0 && iccSize < (64u << 20)) {
                        plan.icc.resize(iccSize);
                        if (JxlDecoderGetColorAsICCProfile(dec, JXL_COLOR_PROFILE_TARGET_DATA, plan.icc.data(), iccSize) !=
                            JXL_DEC_SUCCESS) {
                            plan.icc.clear();
                        }
                    }
                    plan.hdr = floatSource;
                }
            }
        } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            // RGB(A) output even for grey images (libjxl replicates grey).
            JxlPixelFormat format = {info.alpha_bits > 0 ? 4u : 3u, plan.type, JXL_NATIVE_ENDIAN, 0};
            std::size_t size = 0;
            if (JxlDecoderImageOutBufferSize(dec, &format, &size) != JXL_DEC_SUCCESS || size > kMaxJxlPixelBytes) {
                return Fail(DecodeStatus::OutOfMemory, "libjxl: image too large");
            }
            try {
                pixels.resize(size);
            } catch (const std::bad_alloc&) {
                return Fail(DecodeStatus::OutOfMemory, "JPEG XL: out of memory");
            }
            if (JxlDecoderSetImageOutBuffer(dec, &format, pixels.data(), pixels.size()) != JXL_DEC_SUCCESS) {
                return Fail(DecodeStatus::Unsupported, "libjxl: cannot set output buffer");
            }
        } else if (st == JXL_DEC_FULL_IMAGE || st == JXL_DEC_SUCCESS) {
            done = true;  // first frame is enough
        } else {
            return Fail(DecodeStatus::Unsupported, "libjxl: decode error");
        }
    }
    if (pixels.empty()) {
        return Fail(DecodeStatus::Unsupported, "libjxl: no pixels");
    }
    // libjxl applied the orientation: output size is the display size.
    const bool transposed = info.orientation >= JXL_ORIENT_TRANSPOSE;
    const std::uint32_t w = transposed ? info.ysize : info.xsize;
    const std::uint32_t h = transposed ? info.xsize : info.ysize;
    const std::size_t sampleBytes = plan.type == JXL_TYPE_UINT8 ? 1u : plan.type == JXL_TYPE_UINT16 ? 2u : 4u;
    const std::size_t channels = info.alpha_bits > 0 ? 4u : 3u;
    if (pixels.size() < static_cast<std::size_t>(w) * h * channels * sampleBytes) {
        return Fail(DecodeStatus::Corrupt, "libjxl: short output");
    }
    color::ConvertRequest cr;
    cr.view.data = pixels.data();
    cr.view.width = w;
    cr.view.height = h;
    cr.view.stride = static_cast<std::size_t>(w) * channels * sampleBytes;
    cr.view.type = plan.type == JXL_TYPE_UINT8 ? core::SampleType::U8
                   : plan.type == JXL_TYPE_UINT16 ? core::SampleType::U16
                                                  : core::SampleType::F32;
    cr.view.model = core::ColorModel::Rgb;
    cr.view.hasAlpha = info.alpha_bits > 0;
    cr.view.alphaPremultiplied = info.alpha_bits > 0 && info.alpha_premultiplied == JXL_TRUE;
    cr.icc = plan.icc;
    cr.fallback.transfer = plan.transfer;
    cr.fallback.primaries = plan.primaries;
    cr.fallback.floatIsEncoded = plan.type == JXL_TYPE_FLOAT && plan.transfer != core::TransferFunction::Linear;
    cr.forceScRgb = plan.hdr || plan.type == JXL_TYPE_FLOAT;
    cr.hdr = plan.hdr;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.cancel = request.cancel;
    core::DecodedImage image;
    image.formatName = "JPEG XL";
    const DecodeStatus s = color::ConvertToImage(image, cr);
    if (s != DecodeStatus::Ok) {
        return Fail(s, "JPEG XL colour conversion failed");
    }
    pixels = {};
    if ((image.flags & core::kImageFlagHdr) != 0 && !IsHdrTransfer(plan.transfer) &&
        image.contentPeakNits <= core::kScRgbWhiteNits * 1.05f) {
        image.flags &= ~static_cast<std::uint32_t>(core::kImageFlagHdr);  // float data within SDR range
        image.contentPeakNits = 0.0f;
    }
    if (info.bits_per_sample > 8) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (FinishFrame(image, 1, w, h, request) != DecodeStatus::Ok || !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "JPEG XL: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

}  // namespace yaiv::native::codecs

#endif  // YAIV_HAVE_LIBJXL
