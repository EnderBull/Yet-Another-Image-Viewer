// SPDX-License-Identifier: GPL-3.0-or-later
#include "raw/raw_decoder.h"

#include <algorithm>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#if defined(YAIV_HAVE_GPR)
#include "gpr.h"
#endif
#include "wic/wic_decoder.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/raw_preview_extractor.h"
#include "yaiv/core/raw_tone_match.h"
#include "yaiv/core/utf8.h"

#if defined(YAIV_HAVE_TURBOJPEG)
#include "codecs/jpeg_decoder.h"
#endif

#if defined(YAIV_HAVE_LIBRAW)
#include "libraw_preview.h"
#include "raw_unpack.h"
#include "dng_sdk_reader.h"
#include "spp_develop.h"
#include <windows.h>
#include <cstring>
#include <filesystem>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif

namespace yaiv::native::raw {

using core::DecodeResult;
using core::DecodeStatus;
using core::RawPreviewStatus;

namespace {

DecodeResult Make(DecodeStatus status, std::string message) {
    DecodeResult r;
    r.status = status;
    r.message = std::move(message);
    return r;
}

bool ContainsName(const char* name, const char* needle) {
    if (!name) return false;
    const std::size_t length = std::strlen(needle);
    for (; *name; ++name) {
        if (_strnicmp(name, needle, length) == 0) return true;
    }
    return false;
}

bool IsQuattroName(const char* name) { return ContainsName(name, "quattro"); }

DecodeStatus MapPreviewStatus(RawPreviewStatus s) noexcept {
    switch (s) {
        case RawPreviewStatus::Ok: return DecodeStatus::Ok;
        case RawPreviewStatus::NotFound: return DecodeStatus::NotFound;
        case RawPreviewStatus::NotRaw: return DecodeStatus::Unsupported;
        case RawPreviewStatus::NoPreview: return DecodeStatus::Unsupported;
        case RawPreviewStatus::Corrupt: return DecodeStatus::Corrupt;
        case RawPreviewStatus::OutOfMemory: return DecodeStatus::OutOfMemory;
        case RawPreviewStatus::IoError:
        default: return DecodeStatus::Failed;
    }
}

std::string Upper(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return s;
}

// Stage one: embedded JPEG. `largest` ignores the box (Full-tier fallback).
// `asFull` is used for X3F: the camera writes a SPP-resolution, SPP-coloured
// JPEG (called "full color" by Sigma) into the container. It is the native
// colour rendition of the file, not a downscaled thumbnail, so do not mark it
// as a fallback preview when it is returned for a Full request.
DecodeResult DecodeEmbeddedPreview(std::string_view utf8Path, const core::DecodeRequest& request, bool largest,
                                   bool asFull = false) {
    const std::uint32_t boxW = largest ? 0 : request.maxWidth;
    const std::uint32_t boxH = largest ? 0 : request.maxHeight;
    core::RawPreview preview = core::ExtractRawPreviewFile(utf8Path, boxW, boxH);
    if (preview.status != RawPreviewStatus::Ok) {
        return Make(MapPreviewStatus(preview.status), "RAW: no usable embedded preview");
    }
    if (asFull && (preview.width < 1200 || preview.height < 800 ||
                   static_cast<std::uint64_t>(preview.width) * preview.height < 1'000'000)) {
        return Make(DecodeStatus::Unsupported, "RAW: preview is too small for Full tier");
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }
    // Orientation of the RAW container wins over the JPEG's own EXIF (and is
    // applied exactly once — the stream's metadata is not read again).
    const int orientation = request.applyExifOrientation ? preview.orientation : 1;
    DecodeResult r;
#if defined(YAIV_HAVE_TURBOJPEG)
    // Phase 3B: SIMD libjpeg-turbo with native IDCT scaling (burst playback).
    core::DecodeRequest jpegRequest = request;
    jpegRequest.allowHdrPromotion = false;  // embedded previews are SDR
    r = codecs::DecodeJpegMemory(reinterpret_cast<const std::uint8_t*>(preview.jpeg.data()), preview.jpeg.size(),
                                 jpegRequest, orientation);
    if (r.status != DecodeStatus::Ok && r.status != DecodeStatus::Cancelled)
#endif
    {
        r = wic::DecodeMemory(preview.jpeg.data(), preview.jpeg.size(), request, orientation);
    }
    if (r.status != DecodeStatus::Ok) {
        return r;
    }
    r.image.formatName = preview.format;
    if (!asFull) {
        r.image.flags |= core::kImageFlagEmbeddedPreview;

        // Report the largest embedded rendition as the source size when a smaller
        // one was decoded (same aspect ratio only), so the viewer knows there is
        // more resolution to fetch when the user zooms in.
        const int o = request.applyExifOrientation ? preview.orientation : 1;
        const bool swap = core::OrientationSwapsAxes(o);
        const std::uint32_t lw = swap ? preview.largestHeight : preview.largestWidth;
        const std::uint32_t lh = swap ? preview.largestWidth : preview.largestHeight;
        if (lw > r.image.sourceWidth && lh > r.image.sourceHeight && r.image.sourceWidth > 0 &&
            r.image.sourceHeight > 0) {
            const double a = static_cast<double>(lw) / lh;
            const double b = static_cast<double>(r.image.sourceWidth) / r.image.sourceHeight;
            if (a / b > 0.98 && a / b < 1.02) {
                r.image.sourceWidth = lw;
                r.image.sourceHeight = lh;
                r.image.flags |= core::kImageFlagDownscaled;
            }
        }
    }
    return r;
}

#if defined(YAIV_HAVE_LIBRAW)

int LibRawProgress(void* data, enum LibRaw_progress, int, int) {
    const auto* cancel = static_cast<const core::CancellationToken*>(data);
    return cancel != nullptr && cancel->IsCancelled() ? 1 : 0;
}

// Nikon's bit reader consumes a byte at a time without progress callbacks.
// Relay navigation cancellation into its own row check, on the decoding
// thread, without posting a timer or racing LibRaw's recycle().
class NikonInput final : public LibRaw_buffer_datastream {
public:
    NikonInput(const void* data, size_t bytes, core::CancellationToken cancel)
        : LibRaw_buffer_datastream(data, bytes), cancel_(cancel) {}
    void BeginUnpack(LibRaw& raw) noexcept { raw_ = &raw; }
    int get_char() override {
        if (++bytes_ == 0 && raw_ && cancel_.IsCancelled()) raw_->setCancelFlag();
        return LibRaw_buffer_datastream::get_char();
    }

private:
    core::CancellationToken cancel_;
    LibRaw* raw_ = nullptr;
    std::uint16_t bytes_ = 0; // Poll every 64 KiB.
};

struct ProcessedImage {
    libraw_processed_image_t* image = nullptr;
    ~ProcessedImage() {
        if (image != nullptr) {
            LibRaw::dcraw_clear_mem(image);
        }
    }
};

DecodeResult RenderRaw(std::string_view utf8Path, const core::DecodeRequest& request, core::FrameBuffer& refPreview,
                       const std::uint16_t* rgb16, std::uint32_t bufferWidth, std::uint32_t bufferHeight,
                       std::uint32_t width, std::uint32_t height, float colorBalanceLimit = 1.18f) {
    const core::RawToneCurve curve = core::FitRawToneCurveWithBalance(
        rgb16, bufferWidth, bufferHeight, refPreview.Valid() ? &refPreview : nullptr, colorBalanceLimit);
    refPreview = {};

    const bool toScRgb = request.allowHdrPromotion || request.format == core::PixelFormat::Rgba16FloatPremultiplied;
    core::DecodedImage image;
    // The compact rounding bits are useful only for full, unscaled images
    // that fit the clipboard's pixel limit. Avoid extra commit under pressure.
    const auto pixels = static_cast<std::uint64_t>(width) * height;
    MEMORYSTATUSEX mem{sizeof(mem)};
    const bool keepCopy = toScRgb && request.quality == core::QualityTier::Full &&
                          (!request.maxWidth || width <= request.maxWidth) &&
                          (!request.maxHeight || height <= request.maxHeight) &&
                          bufferWidth == width && bufferHeight == height &&
                          pixels <= (128ull << 20) && GlobalMemoryStatusEx(&mem) &&
                          (std::min)(mem.ullAvailPhys, mem.ullAvailPageFile) > (1ull << 30) + pixels * 9;
    image.frame = core::ApplyRawToneCurve(rgb16, bufferWidth, bufferHeight, curve, toScRgb, request.cancel,
                                          keepCopy ? &image.rawCopy : nullptr);
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }
    if (!image.frame.Valid()) {
        return Make(DecodeStatus::OutOfMemory, "LibRaw: out of memory");
    }

    image.formatName = Upper(core::ExtractExtension(utf8Path));
    image.flags |= core::kImageFlagHighBitDepth;
    // dcraw_make_mem_image already applied the flip: the buffer is upright.
    if (codecs::FinishFrame(image, 1, width, height, request) != DecodeStatus::Ok ||
        !codecs::ApplyFormatPolicy(image, request)) {
        return Make(DecodeStatus::OutOfMemory, "LibRaw: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    return r;
}

// Load the optional, separately built SDK only beside this module. The returned
// samples remain owned by the allocating runtime until rendering has finished.
struct DngReader {
    YaivDngRead read = nullptr;
    YaivDngFree release = nullptr;
    DngReader() {
#if defined(YAIV_DNG_READER)
        wchar_t path[32768];
        const auto length = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, 32768);
        if (!length || length >= 32768) return;
        const auto dll = std::filesystem::path(path).parent_path() / L"Yaiv.Dng.dll";
        const auto module = LoadLibraryExW(dll.c_str(), nullptr,
                                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return;
        read = reinterpret_cast<YaivDngRead>(GetProcAddress(module, "yaiv_dng_read"));
        release = reinterpret_cast<YaivDngFree>(GetProcAddress(module, "yaiv_dng_free"));
#endif
    }
};

DecodeResult DecodeDng(std::string_view path, const core::DecodeRequest& request, codecs::FileBytes& file,
                       core::FrameBuffer& refPreview) {
    static const DngReader reader;
    if (!reader.read || !reader.release) return Make(DecodeStatus::Unsupported, "DNG SDK unavailable");
    auto cancelled = [](void* token) -> int {
        return static_cast<const core::CancellationToken*>(token)->IsCancelled();
    };
    YaivDngFrame frame{};
    const int status = reader.read(file.bytes.data(), file.bytes.size(), request.quality == core::QualityTier::Preview,
                                   request.applyExifOrientation, cancelled,
                                   const_cast<core::CancellationToken*>(&request.cancel), &frame);
    std::unique_ptr<void, YaivDngFree> owner(frame.owner, reader.release);
    decltype(file.bytes){}.swap(file.bytes);
    if (request.cancel.IsCancelled() || status == LIBRAW_CANCELLED_BY_CALLBACK)
        return Make(DecodeStatus::Cancelled, "cancelled");
    if (status == LIBRAW_UNSUFFICIENT_MEMORY) return Make(DecodeStatus::OutOfMemory, "DNG: out of memory");
    if (status != LIBRAW_SUCCESS || !owner || !frame.pixels || !frame.width || !frame.height)
        return Make(DecodeStatus::Unsupported, "DNG: unsupported or damaged RAW");
    auto result = RenderRaw(path, request, refPreview, frame.pixels, frame.width, frame.height,
                            frame.fullWidth, frame.fullHeight);
    result.image.expensiveDngPreview = request.quality == core::QualityTier::Preview;
    return result;
}

DecodeResult DecodeLibRawPreview(std::string_view utf8Path, const core::DecodeRequest& request) {
    const std::string format = Upper(core::ExtractExtension(utf8Path));
    // Try LibRaw's vendor thumbnail before the heavier half-size demosaic.
    if (format != "3FR" && format != "IIQ" && format != "NRW" && format != "FFF" &&
        format != "CRW" && format != "SRF" && format != "SR2" &&
        format != "MRW" && format != "X3F" && format != "DCR" && format != "KDC" && format != "ERF") {
        return Make(DecodeStatus::Unsupported, {});
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }
    auto raw = std::make_unique<LibRaw>();
    const auto path = core::PathFromUtf8(utf8Path);
    if (raw->open_file(path.c_str()) != LIBRAW_SUCCESS) {
        return Make(DecodeStatus::Unsupported, "LibRaw: cannot open file");
    }
    return UnpackPreview(*raw, format, request);
}

// Stage two with LibRaw: camera white balance, un-stretched 16-bit linear
// sRGB-primaries output, smoothly tone-matched to the RAW's own embedded
// camera preview so Stage-2 sharpening does not jump to lifted shadows or
// compressed highlights.
DecodeResult DecodeLibRaw(std::string_view utf8Path, const core::DecodeRequest& request) {
    const auto extension = core::ExtractExtension(utf8Path);
    const bool x3f = extension == "x3f";
    // The three X3F planes are already sampled at the sensor's native sizes.
    // Apply viewer scaling after LibRaw has reconstructed the full image.
    const bool halfSize = request.quality == core::QualityTier::Preview && !x3f;
    codecs::FileBytes file;
    if (!x3f) {
        file = codecs::ReadAll(utf8Path, 2ull << 30);
        if (file.status != DecodeStatus::Ok) {
            return Make(file.status == DecodeStatus::NotFound ? DecodeStatus::NotFound : DecodeStatus::Unsupported,
                        "LibRaw: cannot read file");
        }
    }
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }

#if defined(YAIV_HAVE_GPR)
    if (extension == "gpr") {
        auto decoded = DecodeGpr(file.bytes, request);
        if (decoded.status != DecodeStatus::Ok || halfSize) return decoded;
    }
#endif
    // Decode a tiny (~256 px) copy of the embedded camera preview as the tonal
    // reference for Stage-2 RAW. X3F keeps its compressed planes on disk and
    // leaves file.bytes empty, so its preview is read lazily from the file.
    core::FrameBuffer refPreview;
    auto readPreviewReference = [&]() {
        core::MemoryByteSource memSrc(std::as_bytes(std::span<const std::uint8_t>(file.bytes)));
        core::RawPreview preview = x3f ? core::ExtractRawPreviewFile(utf8Path, 256, 256)
                                       : core::ExtractRawPreview(memSrc, extension, 256, 256);
        if (preview.status == RawPreviewStatus::Ok && !preview.jpeg.empty() && !request.cancel.IsCancelled()) {
            core::DecodeRequest refReq;
            refReq.quality = core::QualityTier::Preview;
            refReq.format = core::PixelFormat::Bgra8Premultiplied;
            refReq.maxWidth = 256;
            refReq.maxHeight = 256;
            refReq.applyExifOrientation = request.applyExifOrientation;
            refReq.allowHdrPromotion = false;
            refReq.cancel = request.cancel;
            const int orientation = request.applyExifOrientation ? preview.orientation : 1;
            DecodeResult rr;
#if defined(YAIV_HAVE_TURBOJPEG)
            rr = codecs::DecodeJpegMemory(reinterpret_cast<const std::uint8_t*>(preview.jpeg.data()),
                                          preview.jpeg.size(), refReq, orientation);
            if (rr.status != DecodeStatus::Ok && rr.status != DecodeStatus::Cancelled)
#endif
            {
                rr = wic::DecodeMemory(preview.jpeg.data(), preview.jpeg.size(), refReq, orientation);
            }
            if (rr.status == DecodeStatus::Ok && rr.image.frame.Valid() &&
                rr.image.frame.Format() == core::PixelFormat::Bgra8Premultiplied) {
                refPreview = std::move(rr.image.frame);
            }
        }
    };
    // All non-X3F RAW formats keep their existing stage-2 tonal reference.
    if (!halfSize && !x3f) readPreviewReference();
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }

    try {
        std::optional<NikonInput> nikon;
        bool quattroNormal = false;
        bool dp2Quattro = false;
        bool developFoveon = false;
        if (!halfSize && core::ExtractExtension(utf8Path) == "nef")
            nikon.emplace(file.bytes.data(), file.bytes.size(), request.cancel);
        auto raw = std::make_unique<CameraRaw>(file.bytes.data(), file.bytes.size());
        libraw_output_params_t& p = raw->imgdata.params;
        p.half_size = halfSize ? 1 : 0;
        p.use_camera_wb = 1;
        p.use_auto_wb = 0;
        p.use_camera_matrix = 1;
        p.output_bps = 16;
        p.output_color = 1;   // sRGB / BT.709 primaries
        p.gamm[0] = 1.0;      // linear sensor output
        p.gamm[1] = 1.0;
        p.no_auto_bright = 1; // keep raw highlight headroom; tone curve fitted cleanly below
        p.highlight = 0;      // clean clip without magenta highlight artefacts
        p.user_flip = request.applyExifOrientation ? -1 : 0;
        raw->set_progress_handler(LibRawProgress, const_cast<core::CancellationToken*>(&request.cancel));
        int status;
        if (x3f) {
            // LibRaw can seek straight to the compressed planes in the X3F directory.
            status = raw->open_file(core::PathFromUtf8(utf8Path).c_str());
            // dp0/1/2/3 Quattro and sd Quattro share the 5446x3624 LibRaw
            // canvas and the 5424x3616 camera/developer active area. The
            // larger sd Quattro H has a different active area and stays on
            // the generic path until its crop and profile are calibrated.
            quattroNormal =
                status == LIBRAW_SUCCESS && raw->imgdata.sizes.width == 5446 &&
                raw->imgdata.sizes.height == 3624 &&
                (IsQuattroName(raw->imgdata.idata.normalized_model) ||
                 IsQuattroName(raw->imgdata.idata.model));
            dp2Quattro = quattroNormal &&
                         (ContainsName(raw->imgdata.idata.normalized_model, "dp2 Quattro") ||
                          ContainsName(raw->imgdata.idata.model, "dp2 Quattro"));
            // The other X3F families keep their established LibRaw rendering.
            // Normal Quattro uses the raw's own preview as the exposure and tone
            // reference, in the same way as the Bayer RAW paths above.
            developFoveon = quattroNormal && request.quality == core::QualityTier::Full &&
                            (!request.applyExifOrientation || raw->imgdata.sizes.flip == 0);
            if (developFoveon) readPreviewReference();
            // SD9/SD10 predate the full-size JPEG rendition. LibRaw still
            // provides a small camera-rendered thumbnail for those files; use
            // it as the colour/tone reference instead of falling back to an
            // uncalibrated neutral rendering.
            if (!refPreview.Valid() && !request.cancel.IsCancelled()) {
                core::DecodeRequest thumbRequest = request;
                thumbRequest.quality = core::QualityTier::Preview;
                thumbRequest.format = core::PixelFormat::Bgra8Premultiplied;
                thumbRequest.maxWidth = 256;
                thumbRequest.maxHeight = 256;
                thumbRequest.allowHdrPromotion = false;
                DecodeResult thumb = DecodeLibRawPreview(utf8Path, thumbRequest);
                if (thumb.status == DecodeStatus::Ok && thumb.image.frame.Valid() &&
                    thumb.image.frame.Format() == core::PixelFormat::Bgra8Premultiplied) {
                    refPreview = std::move(thumb.image.frame);
                }
            }
        } else if (nikon) {
            status = raw->open_datastream(&*nikon);
        } else {
            status = raw->open_buffer(file.bytes.data(), file.bytes.size());
        }
        const bool dng = !x3f && (raw->imgdata.idata.dng_version || extension == "dng");
        // JPEG XL has no native LibRaw unpacker. Preserve an uncompressed
        // camera preview as a tone reference before unpack() resets the state.
        libraw_decoder_info_t decoder{};
        const bool jxl = status == LIBRAW_SUCCESS && dng &&
            raw->get_decoder_info(&decoder) == LIBRAW_SUCCESS && decoder.decoder_name &&
            std::string_view(decoder.decoder_name) == "jxl_dng_load_raw_placeholder()";
        if (jxl && !refPreview.Valid() && raw->imgdata.thumbnail.twidth && raw->imgdata.thumbnail.theight) {
            core::DecodeRequest ref;
            ref.quality = core::QualityTier::Preview;
            ref.format = core::PixelFormat::Bgra8Premultiplied;
            ref.maxWidth = ref.maxHeight = 256;
            ref.allowHdrPromotion = false;
            ref.applyExifOrientation = request.applyExifOrientation;
            ref.cancel = request.cancel;
            auto result = UnpackPreview(*raw, "DNG", ref);
            if (result.status == DecodeStatus::Ok) refPreview = std::move(result.image.frame);
        }
        if (request.cancel.IsCancelled()) return Make(DecodeStatus::Cancelled, "cancelled");
        // The placeholder always fails after allocating a sensor buffer.
        if (jxl) {
            raw.reset();
            return DecodeDng(utf8Path, request, file, refPreview);
        }
        if (status == LIBRAW_SUCCESS) {
            if (nikon) nikon->BeginUnpack(*raw);
            status = raw->unpack();
        }
        if (request.cancel.IsCancelled() || status == LIBRAW_CANCELLED_BY_CALLBACK)
            return Make(DecodeStatus::Cancelled, "cancelled");
        if (status == LIBRAW_UNSUFFICIENT_MEMORY) return Make(DecodeStatus::OutOfMemory, "RAW: out of memory");
        if (status != LIBRAW_SUCCESS) {
            // The standard LibRaw build only has a placeholder for compression 52546.
            // Retry from the same bytes, preserving all file identity and cache keys.
            if (dng) {
                raw.reset();
                return DecodeDng(utf8Path, request, file, refPreview);
            }
            return Make(DecodeStatus::Unsupported, "LibRaw: unsupported or damaged RAW");
        }
        const std::uint32_t rawWidth = raw->imgdata.sizes.width;
        const std::uint32_t rawHeight = raw->imgdata.sizes.height;
        const int processed = raw->dcraw_process();
        if (request.cancel.IsCancelled() || processed == LIBRAW_CANCELLED_BY_CALLBACK) {
            return Make(DecodeStatus::Cancelled, "cancelled");
        }
        if (processed != LIBRAW_SUCCESS) {
            return Make(DecodeStatus::Unsupported, "LibRaw: processing failed");
        }
        int error = 0;
        ProcessedImage out;
        out.image = raw->MakeLinearImage(&error);
        if (out.image == nullptr || error != LIBRAW_SUCCESS || out.image->type != LIBRAW_IMAGE_BITMAP ||
            out.image->colors != 3 || out.image->bits != 16 || out.image->width == 0 || out.image->height == 0) {
            return Make(DecodeStatus::Unsupported, "LibRaw: unexpected output image");
        }
        const bool axesSwapped = request.applyExifOrientation && (raw->imgdata.sizes.flip & 4) != 0;
        raw->recycle();
        file.bytes = {};

        const std::uint32_t width = halfSize && rawWidth != 0 && rawHeight != 0
                                        ? (axesSwapped ? rawHeight : rawWidth) : out.image->width;
        const std::uint32_t height = halfSize && rawWidth != 0 && rawHeight != 0
                                         ? (axesSwapped ? rawWidth : rawHeight) : out.image->height;
        const auto* pixels = reinterpret_cast<const std::uint16_t*>(out.image->data);
        std::uint32_t renderedWidth = width;
        std::uint32_t renderedHeight = height;
        std::vector<std::uint16_t> foveon;
        bool calibratedColor = false;
        std::vector<std::uint16_t> legacyFoveon;
        if (developFoveon && out.image->width >= 5424 && out.image->height >= 3616) {
            // Normal Quattro's active area, as written by its developer, is
            // 5424x3616 at (12,4) inside LibRaw's 5446x3624 buffer.
            renderedWidth = 5424;
            renderedHeight = 3616;
            foveon.resize(static_cast<std::size_t>(renderedWidth) * renderedHeight * 3);
            for (std::uint32_t y = 0; y < renderedHeight; ++y) {
                std::memcpy(foveon.data() + static_cast<std::size_t>(y) * renderedWidth * 3,
                            pixels + (static_cast<std::size_t>(y + 4) * out.image->width + 12) * 3,
                            static_cast<std::size_t>(renderedWidth) * 3 * sizeof(std::uint16_t));
            }
            if (!dp2Quattro && refPreview.Valid()) {
                SppColorMatrix matrix;
                if (FitPreviewColorMatrix(foveon.data(), renderedWidth, renderedHeight, refPreview, matrix)) {
                    ApplyColorMatrix(foveon.data(), renderedWidth, renderedHeight, matrix);
                    calibratedColor = true;
                }
            }
            SppDevelopOptions foveonOptions;
            foveonOptions.contrast = 1.0f;
            foveonOptions.sharpness = 1.0f;
            if (!DevelopFoveon(foveon.data(), renderedWidth, renderedHeight, request.cancel, foveonOptions)) {
                return Make(request.cancel.IsCancelled() ? DecodeStatus::Cancelled : DecodeStatus::Unsupported,
                            "Foveon: development failed");
            }
            pixels = foveon.data();
        } else if (x3f && refPreview.Valid() && request.quality == core::QualityTier::Full) {
            // SD9/SD10 have no full-size JPEG; their LibRaw thumbnail supplies
            // the camera white balance and colour matrix that LibRaw's Foveon
            // unpacker does not provide.
            const std::size_t samples = static_cast<std::size_t>(width) * height * 3;
            legacyFoveon.assign(pixels, pixels + samples);
            SppColorMatrix matrix;
            if (FitPreviewColorMatrix(legacyFoveon.data(), width, height, refPreview, matrix)) {
                ApplyColorMatrix(legacyFoveon.data(), width, height, matrix);
                SppDevelopOptions foveonOptions;
                foveonOptions.contrast = 1.0f;
                foveonOptions.sharpness = 1.0f;
                if (!DevelopFoveon(legacyFoveon.data(), width, height, request.cancel, foveonOptions)) {
                    return Make(request.cancel.IsCancelled() ? DecodeStatus::Cancelled : DecodeStatus::Unsupported,
                                "Foveon: development failed");
                }
                pixels = legacyFoveon.data();
                calibratedColor = true;
            }
        }
        const float colorBalanceLimit = calibratedColor && !quattroNormal ? 3.0f
                                        : calibratedColor                  ? 1.0f
                                        : quattroNormal                   ? 3.0f
                                                                          : 1.18f;
        return RenderRaw(utf8Path, request, refPreview, pixels, renderedWidth, renderedHeight, renderedWidth,
                         renderedHeight, colorBalanceLimit);
    } catch (const std::bad_alloc&) {
        return Make(DecodeStatus::OutOfMemory, "LibRaw: out of memory");
    } catch (...) {
        return Make(DecodeStatus::Unsupported, "LibRaw: exception");
    }
}

#endif  // YAIV_HAVE_LIBRAW

}  // namespace

DecodeResult QuickDngThumbnail(std::string_view path, const core::DecodeRequest& request) {
#if defined(YAIV_HAVE_LIBRAW)
    // A TIFF thumbnail can differ from the active crop. Only use it temporarily.
    auto raw = std::make_unique<LibRaw>(0);
    libraw_decoder_info_t decoder{};
    if (!request.cancel.IsCancelled() && core::ExtractExtension(path) == "dng" &&
        raw->open_file(core::PathFromUtf8(path).c_str()) == LIBRAW_SUCCESS &&
        raw->get_decoder_info(&decoder) == LIBRAW_SUCCESS && decoder.decoder_name &&
        std::string_view(decoder.decoder_name) == "jxl_dng_load_raw_placeholder()" &&
        raw->imgdata.thumbnail.twidth && raw->imgdata.thumbnail.theight) {
        return UnpackPreview(*raw, "DNG", request);
    }
#endif
    return Make(DecodeStatus::Unsupported, {});
}

std::vector<std::string> RawDecoder::Extensions() const {
    return core::ExtensionFilter::RawDefaults().Extensions();
}

DecodeResult RawDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Make(DecodeStatus::Cancelled, "cancelled");
    }
    if (request.quality == core::QualityTier::Preview) {
        DecodeResult preview = DecodeEmbeddedPreview(utf8Path, request, false);
        if (preview.status == DecodeStatus::Ok || preview.status == DecodeStatus::Cancelled ||
            preview.status == DecodeStatus::NotFound) {
            return preview;
        }
#if defined(YAIV_HAVE_LIBRAW)
        if (!request.finalThumbnail && core::ExtractExtension(utf8Path) == "dng") {
            auto quick = QuickDngThumbnail(utf8Path, request);
            if (quick.status == DecodeStatus::Ok || quick.status == DecodeStatus::Cancelled) return quick;
        }
        DecodeResult thumbnail = DecodeLibRawPreview(utf8Path, request);
        if (thumbnail.status == DecodeStatus::Ok || thumbnail.status == DecodeStatus::Cancelled) {
            return thumbnail;
        }
        DecodeResult half = DecodeLibRaw(utf8Path, request);
        if (half.status == DecodeStatus::Ok || half.status == DecodeStatus::Cancelled ||
            half.status == DecodeStatus::NotFound) {
            return half;
        }
#endif
        // Keep the system fallback for cameras LibRaw cannot read.
        DecodeResult viaWic = wic::DecodeFile(utf8Path, request);
        if (viaWic.status == DecodeStatus::Ok || viaWic.status == DecodeStatus::Cancelled) {
            return viaWic;
        }
        return preview;
    }

#if defined(YAIV_HAVE_LIBRAW)
    // Sigma's X3F contains a full-size camera/SPP-coloured JPEG next to the
    // compressed sensor planes. LibRaw delivers only the raw planes and has no
    // usable camera colour matrix for Foveon, so a raw-first path produces
    // lifeless or colour-shifted pictures. Prefer the file's native full-size
    // colour rendition, which also has the canvas size SPP exports. Old models
    // without such a JPEG continue through LibRaw below.
    if (core::ExtractExtension(utf8Path) == "x3f") {
        DecodeResult foveon = DecodeEmbeddedPreview(utf8Path, request, true, true);
        if (foveon.status == DecodeStatus::Ok || foveon.status == DecodeStatus::Cancelled ||
            foveon.status == DecodeStatus::NotFound) {
            return foveon;
        }
    }
    // Phase 3B: full LibRaw demosaic first; WIC / embedded preview otherwise.
    {
        DecodeResult libraw = DecodeLibRaw(utf8Path, request);
        if (libraw.status == DecodeStatus::Ok || libraw.status == DecodeStatus::Cancelled ||
            libraw.status == DecodeStatus::NotFound) {
            return libraw;
        }
    }
#endif

    // Stage two: the system WIC RAW codec, when the user installed one.
    DecodeResult full = wic::DecodeFile(utf8Path, request);
    if (full.status == DecodeStatus::Ok) {
        full.image.formatName = Upper(core::ExtractExtension(utf8Path));
        return full;
    }
    if (full.status == DecodeStatus::Cancelled || full.status == DecodeStatus::NotFound) {
        return full;
    }
    // Graceful fallback: highest-resolution embedded preview, flagged.
    DecodeResult fallback = DecodeEmbeddedPreview(utf8Path, request, true);
    if (fallback.status == DecodeStatus::Ok) {
        return fallback;
    }
#if defined(YAIV_HAVE_LIBRAW)
    DecodeResult thumbnail = DecodeLibRawPreview(utf8Path, request);
    if (thumbnail.status == DecodeStatus::Ok || thumbnail.status == DecodeStatus::Cancelled) {
        return thumbnail;
    }
#endif
    return full;
}

}  // namespace yaiv::native::raw
