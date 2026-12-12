// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decisions Q6 / Q13 / Q14): platform-neutral implementation of the
// yaiv_edit_* / export part of yaiv_native.h. Pixels are edited by the Yaiv.Core
// linear float pipeline; encoders (src/edit/edit_encoders.cpp), the atomic file
// writer and the DirectWrite text rasteriser plug in underneath.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "abi_types.h"
#include "codecs/tiff_decoder.h"
#include "edit/atomic_file.h"
#include "edit/edit_encoders.h"
#include "edit/text_rasterizer.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/edit_model.h"
#include "yaiv/core/edit_pipeline.h"
#include "yaiv/core/exif_preserve.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/pixel_pack.h"
#include "yaiv/core/save_policy.h"
#include "yaiv/core/utf8.h"
#include "yaiv_native.h"

static_assert(sizeof(yaiv_edit_point) == 8, "yaiv_edit_point layout is mirrored in C#");
static_assert(sizeof(yaiv_edit_params) == 64, "yaiv_edit_params layout is mirrored in C#");
static_assert(offsetof(yaiv_edit_params, straighten_deg) == 16, "yaiv_edit_params layout is mirrored in C#");
static_assert(offsetof(yaiv_edit_params, brightness) == 36, "yaiv_edit_params layout is mirrored in C#");
static_assert(offsetof(yaiv_edit_params, preview_max_edge) == 48, "yaiv_edit_params layout is mirrored in C#");
static_assert(offsetof(yaiv_edit_params, skip_annotations) == 56, "yaiv_edit_params layout is mirrored in C#");
static_assert(sizeof(void*) != 8 || sizeof(yaiv_edit_annotation) == 48, "yaiv_edit_annotation layout is mirrored in C#");
static_assert(offsetof(yaiv_edit_annotation, color) == 4, "yaiv_edit_annotation layout is mirrored in C#");
static_assert(offsetof(yaiv_edit_annotation, size) == 12, "yaiv_edit_annotation layout is mirrored in C#");
static_assert(offsetof(yaiv_edit_annotation, font_size) == 32, "yaiv_edit_annotation layout is mirrored in C#");
static_assert(sizeof(void*) != 8 || offsetof(yaiv_edit_annotation, utf8_text) == 40,
              "yaiv_edit_annotation layout is mirrored in C#");
static_assert(sizeof(yaiv_export_options) == 32, "yaiv_export_options layout is mirrored in C#");
static_assert(offsetof(yaiv_export_options, allow_overwrite) == 24, "yaiv_export_options layout is mirrored in C#");
static_assert(static_cast<int>(YAIV_ANNOT_BLUR) == static_cast<int>(yaiv::core::AnnotationType::Blur),
              "YAIV_ANNOT_* mirrors core::AnnotationType");
static_assert(static_cast<int>(YAIV_ANNOT_TEXT) == static_cast<int>(yaiv::core::AnnotationType::Text),
              "YAIV_ANNOT_* mirrors core::AnnotationType");
static_assert(static_cast<int>(YAIV_CROP_16_9) == static_cast<int>(yaiv::core::CropAspect::R16x9),
              "YAIV_CROP_* mirrors core::CropAspect");
static_assert(static_cast<int>(YAIV_EXPORT_AVIF) == static_cast<int>(yaiv::core::ExportFormat::Avif),
              "YAIV_EXPORT_* mirrors core::ExportFormat");
static_assert(static_cast<int>(YAIV_EXPORT_BMP) == static_cast<int>(yaiv::core::ExportFormat::Bmp),
              "YAIV_EXPORT_* mirrors core::ExportFormat");

namespace {

namespace core = yaiv::core;
namespace edit = yaiv::native::edit;

constexpr std::int32_t kMaxAnnotations = 100000;
constexpr std::int32_t kMaxPoints = 10'000'000;
constexpr std::size_t kMaxTextBytes = 1u << 16;
constexpr std::uint64_t kMaxExifScanBytes = 512ull << 20;  // whole file up to this size, else its head
constexpr std::uint64_t kExifHeadBytes = 64ull << 20;
constexpr float kHdrWhite = core::kHdrReferenceWhiteNits / core::kScRgbWhiteNits;

bool CanReplaceFile(const char* path, bool canWriteHdrPng) {
    const auto format = core::OverwriteFormatForPath(path);
    if (!format) {
        return false;
    }
    std::ifstream file(core::PathFromUtf8(path), std::ios::binary);
    if (!file) {
        return false;
    }
    std::uint8_t header[30]{};  // RIFF + WEBP + complete VP8X header
    file.read(reinterpret_cast<char*>(header), sizeof(header));
    const auto size = static_cast<std::size_t>(file.gcount());
    const auto container = core::SniffImageContainer(header, size);
    if (container == core::ImageContainer::Png) {
        const auto png = core::ProbePngFile(path);
        if (*format != core::ExportFormat::Png || !png || png->animationFrames != 0) {
            return false;
        }
        // SDR export packs 8-bit samples. Only the HDR pipeline can keep a
        // 16-bit PNG, and it must not be used to replace a 16-bit SDR source.
        return png->bitDepth <= 8 || (canWriteHdrPng && png->cicp && core::IsHdrCicp(*png->cicp));
    }
    if (container == core::ImageContainer::WebP) {
        if (*format != core::ExportFormat::Webp || file.bad() || size < 20) {
            return false;
        }
        // Animation requires an extended VP8X header with its animation bit
        // set. Check the destination even if the source is a still picture.
        if (std::memcmp(header + 12, "VP8X", 4) == 0) {
            return size == sizeof(header) && (header[20] & 0x02u) == 0;
        }
        return std::memcmp(header + 12, "VP8 ", 4) == 0 || std::memcmp(header + 12, "VP8L", 4) == 0;
    }
    const bool tiff = container == core::ImageContainer::Tiff;
    if (!tiff) {
        return *format != core::ExportFormat::Tiff && *format != core::ExportFormat::Webp &&
               *format != core::ExportFormat::Png && !file.bad();
    }
#if defined(YAIV_HAVE_LIBTIFF)
    return *format == core::ExportFormat::Tiff && yaiv::native::codecs::CanOverwriteTiff(path);
#else
    return false;
#endif
}

core::ColorRgba8 Color(const uint8_t c[4]) noexcept {
    return core::ColorRgba8{c[0], c[1], c[2], c[3]};
}

// Validates and converts the C structs into an EditState.
yaiv_status BuildState(const yaiv_edit_params* params, const yaiv_edit_annotation* annotations, int32_t annotationCount,
                       const yaiv_edit_point* points, int32_t pointCount, core::EditState& out) {
    if (params == nullptr || params->struct_size < sizeof(yaiv_edit_params) || annotationCount < 0 ||
        annotationCount > kMaxAnnotations || pointCount < 0 || pointCount > kMaxPoints ||
        (annotationCount > 0 && annotations == nullptr) || (pointCount > 0 && points == nullptr)) {
        return YAIV_E_INVALID_ARG;
    }
    out = core::EditState{};
    out.rotateQuarter = params->rotate_quarter;
    out.flipH = params->flip_h != 0;
    out.flipV = params->flip_v != 0;
    out.straightenDeg = params->straighten_deg;
    out.crop = {params->crop_x, params->crop_y, params->crop_width, params->crop_height};
    out.aspect = static_cast<core::CropAspect>(params->crop_aspect);
    out.brightness = params->brightness;
    out.contrast = params->contrast;
    out.saturation = params->saturation;
    out.annotations.reserve(static_cast<std::size_t>(annotationCount));
    for (int32_t i = 0; i < annotationCount; ++i) {
        const yaiv_edit_annotation& a = annotations[i];
        if (a.type < YAIV_ANNOT_BRUSH || a.type > YAIV_ANNOT_BLUR || a.first_point < 0 || a.point_count < 0 ||
            a.first_point > pointCount || a.point_count > pointCount - a.first_point) {
            return YAIV_E_INVALID_ARG;
        }
        core::EditAnnotation e;
        e.type = static_cast<core::AnnotationType>(a.type);
        e.points.reserve(static_cast<std::size_t>(a.point_count));
        for (int32_t k = 0; k < a.point_count; ++k) {
            const yaiv_edit_point& p = points[a.first_point + k];
            e.points.push_back({p.x, p.y});
        }
        e.color = Color(a.color);
        e.backgroundColor = Color(a.background);
        e.size = a.size;
        e.strength = a.strength;
        e.filled = (a.flags & YAIV_ANNOT_FLAG_FILLED) != 0;
        e.strokeRegion = (a.flags & YAIV_ANNOT_FLAG_STROKE_REGION) != 0;
        e.textOutline = (a.flags & YAIV_ANNOT_FLAG_TEXT_OUTLINE) != 0;
        e.textBackground = (a.flags & YAIV_ANNOT_FLAG_TEXT_BACKGROUND) != 0;
        e.fontSize = a.font_size;
        if (e.type == core::AnnotationType::Text) {
            e.textOutlineWidth = a.size > 0.0f ? a.size : 0.0f;
            e.outlineColor = Color(a.outline_color);
        }
        if (e.type == core::AnnotationType::Text && a.utf8_text != nullptr) {
            std::size_t n = 0;
            while (n < kMaxTextBytes && a.utf8_text[n] != '\0') {
                ++n;
            }
            e.text.assign(a.utf8_text, n);
        }
        out.annotations.push_back(std::move(e));
    }
    core::SanitizeEditState(out);
    return YAIV_OK;
}

yaiv_status FromRender(core::EditRenderStatus s) noexcept {
    switch (s) {
        case core::EditRenderStatus::Ok: return YAIV_OK;
        case core::EditRenderStatus::InvalidArgument: return YAIV_E_INVALID_ARG;
        case core::EditRenderStatus::OutOfMemory: return YAIV_E_OUT_OF_MEMORY;
        case core::EditRenderStatus::Cancelled: return YAIV_E_CANCELLED;
    }
    return YAIV_E_FAILED;
}

// One-entry cache of the float proxy used by previews: dragging a colour
// slider or drawing re-renders from the same screen-sized proxy instead of
// converting the full-resolution source every time.
struct ProxyCache {
    std::mutex mutex;
    std::weak_ptr<const core::DecodedImage> source;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::shared_ptr<const core::FloatImage> proxy;
};

ProxyCache& Proxies() {
    static ProxyCache cache;
    return cache;
}

std::shared_ptr<const core::FloatImage> GetProxy(const std::shared_ptr<const core::DecodedImage>& source,
                                                 std::uint32_t width, std::uint32_t height) {
    ProxyCache& cache = Proxies();
    {
        std::lock_guard lock(cache.mutex);
        if (cache.proxy && cache.width == width && cache.height == height && !cache.source.expired() &&
            cache.source.lock() == source) {
            return cache.proxy;
        }
    }
    const core::FrameBuffer& frame = source->frame;
    std::shared_ptr<const core::FloatImage> made;
    if (width == frame.Width() && height == frame.Height()) {
        made = std::make_shared<const core::FloatImage>(core::FloatFromFrame(frame));
    } else {
        const core::FrameBuffer small = core::ResampleArea(frame, width, height);
        if (!small.Valid()) {
            return nullptr;
        }
        made = std::make_shared<const core::FloatImage>(core::FloatFromFrame(small));
    }
    if (!made->Valid()) {
        return nullptr;
    }
    std::lock_guard lock(cache.mutex);
    cache.source = source;
    cache.width = width;
    cache.height = height;
    cache.proxy = made;
    return made;
}

std::uint32_t Scaled(std::uint32_t v, double s) noexcept {
    return static_cast<std::uint32_t>(std::clamp<double>(std::round(v * s), 1.0, static_cast<double>(v)));
}

std::vector<std::uint8_t> ReadForExif(const char* utf8Path) {
    std::vector<std::uint8_t> bytes;
    if (utf8Path == nullptr || *utf8Path == '\0') {
        return bytes;
    }
    const std::filesystem::path path = core::PathFromUtf8(utf8Path);
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size == 0) {
        return bytes;
    }
    const std::uint64_t n = size <= kMaxExifScanBytes ? size : kExifHeadBytes;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return bytes;
    }
    bytes.resize(static_cast<std::size_t>(n));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(n));
    bytes.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
    return bytes;
}

bool IsHdrSource(const core::DecodedImage& img) noexcept {
    return (img.flags & core::kImageFlagHdr) != 0 && img.frame.Format() == core::PixelFormat::Rgba16FloatPremultiplied;
}

}  // namespace

extern "C" {

int32_t YAIV_CALL yaiv_is_overwritable_path(const char* utf8Path) {
    if (utf8Path == nullptr) {
        return 0;
    }
    try {
        return core::IsOverwritablePath(utf8Path) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

int32_t YAIV_CALL yaiv_edit_can_overwrite_file(const char* utf8Path) {
    try {
        // This query checks the original format. Export also checks the
        // actual output mode before encoding and again before replacement.
        return utf8Path != nullptr && CanReplaceFile(utf8Path, true) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

int32_t YAIV_CALL yaiv_export_format_supported(yaiv_export_format format, int32_t hdr) {
    if (!core::IsValidExportFormat(format)) {
        return 0;
    }
    return edit::ExportFormatAvailable(static_cast<core::ExportFormat>(format), hdr != 0) ? 1 : 0;
}

yaiv_status YAIV_CALL yaiv_edit_inscribed_crop(uint32_t width, uint32_t height, int32_t rotateQuarter,
                                               float straightenDeg, yaiv_crop_aspect aspect, yaiv_rect_f* outCrop) {
    if (outCrop == nullptr || width == 0 || height == 0 || aspect < YAIV_CROP_FREE || aspect > YAIV_CROP_16_9 ||
        !std::isfinite(straightenDeg)) {
        return YAIV_E_INVALID_ARG;
    }
    const auto [ow, oh] = core::OrientedSize(width, height, rotateQuarter);
    const float angle = std::clamp(straightenDeg, -core::kMaxStraightenDeg, core::kMaxStraightenDeg);
    const float ratio = core::CropAspectRatio(static_cast<core::CropAspect>(aspect), ow, oh);
    // Rotated pictures keep a 2 px margin so the resampling kernel stays inside.
    const core::NormRect r = core::MaxInscribedCrop(ow, oh, angle, ratio, angle != 0.0f ? 2.0f : 0.0f);
    *outCrop = yaiv_rect_f{r.x, r.y, r.w, r.h};
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_edit_render_preview(const yaiv_image* source, const yaiv_edit_params* params,
                                               const yaiv_edit_annotation* annotations, int32_t annotationCount,
                                               const yaiv_edit_point* points, int32_t pointCount, int32_t* cancelFlag,
                                               yaiv_image** outImage) {
    if (outImage == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outImage = nullptr;
    if (source == nullptr || !source->image || !source->image->frame.Valid()) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        core::EditState state;
        const yaiv_status built = BuildState(params, annotations, annotationCount, points, pointCount, state);
        if (built != YAIV_OK) {
            return built;
        }
        const core::DecodedImage& src = *source->image;
        const bool hdr = IsHdrSource(src);
        const std::uint32_t W = src.frame.Width();
        const std::uint32_t H = src.frame.Height();
        // Full-resolution output size (what an export would produce).
        const auto [ow, oh] = core::OrientedSize(W, H, state.rotateQuarter);
        const core::PixelRect fullCrop = core::CropToPixels(state.crop, ow, oh);
        double scale = 1.0;
        if (params->preview_max_edge > 0) {
            const double edge = std::max(fullCrop.width, fullCrop.height);
            scale = std::min(1.0, params->preview_max_edge / edge);
        }
        const std::shared_ptr<const core::FloatImage> proxy = GetProxy(source->image, Scaled(W, scale), Scaled(H, scale));
        if (!proxy) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        const core::TextRasterizer text = edit::PlatformTextRasterizer();
        core::EditRenderOptions options;
        options.referenceWhite = hdr ? kHdrWhite : 1.0f;
        options.filter = core::ResampleFilter::Bilinear;
        options.text = text ? &text : nullptr;
        options.cancel = core::CancellationToken(cancelFlag);
        options.skipAnnotations = params->skip_annotations != 0;
        core::EditRenderResult rendered = core::RenderEdit(*proxy, state, options);
        if (rendered.status != core::EditRenderStatus::Ok) {
            return FromRender(rendered.status);
        }
        core::DecodedImage out;
        out.sourceWidth = fullCrop.width;
        out.sourceHeight = fullCrop.height;
        out.formatName = "EDIT";
        if (core::HasTransparency(rendered.image)) {
            out.flags |= core::kImageFlagHasAlpha;
        }
        if (rendered.image.width < fullCrop.width || rendered.image.height < fullCrop.height) {
            out.flags |= core::kImageFlagDownscaled;
        }
        if (hdr) {
            out.contentPeakNits = core::MeasurePeakNits(rendered.image);
            out.frame = core::ToScRgbFrame(rendered.image);
            out.flags |= core::kImageFlagHdr | core::kImageFlagHighBitDepth;
        } else {
            core::ToneMapToSdr(rendered.image, false, 0.0f);
            out.frame = core::ToBgra8Frame(rendered.image);
        }
        if (!out.frame.Valid()) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        *outImage = new yaiv_image{std::make_shared<const core::DecodedImage>(std::move(out))};
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_edit_export_file(const yaiv_image* source, const char* utf8SourcePath,
                                            const char* utf8DestPath, const yaiv_edit_params* params,
                                            const yaiv_edit_annotation* annotations, int32_t annotationCount,
                                            const yaiv_edit_point* points, int32_t pointCount,
                                            const yaiv_export_options* options, int32_t* cancelFlag) {
    if (source == nullptr || !source->image || !source->image->frame.Valid() || utf8DestPath == nullptr ||
        *utf8DestPath == '\0' || options == nullptr || options->struct_size < sizeof(yaiv_export_options) ||
        !core::IsValidExportFormat(options->format)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        core::EditState state;
        const yaiv_status built = BuildState(params, annotations, annotationCount, points, pointCount, state);
        if (built != YAIV_OK) {
            return built;
        }
        const core::DecodedImage& src = *source->image;
        const bool hdrContent = IsHdrSource(src);
        const auto format = static_cast<core::ExportFormat>(options->format);
        const bool hdr = options->hdr != 0 && hdrContent;  // SDR sources always export SDR
        const bool writesHdrPng = hdr && format == core::ExportFormat::Png;
        const bool allowOverwrite = options->allow_overwrite != 0;
        const bool destExists = [&] {
            std::error_code ec;
            return std::filesystem::exists(core::PathFromUtf8(utf8DestPath), ec);
        }();
        // Original-file safety (decision Q6).
        if (utf8SourcePath != nullptr && *utf8SourcePath != '\0' &&
            core::PathsReferToSameFile(utf8SourcePath, utf8DestPath)) {
            const std::optional<core::ExportFormat> keep = core::OverwriteFormatForPath(utf8SourcePath);
            if (!keep || (src.flags & core::kImageFlagAnimated) != 0 || !allowOverwrite ||
                !CanReplaceFile(utf8SourcePath, writesHdrPng)) {
                return YAIV_E_PROTECTED_SOURCE;
            }
            if (*keep != format) {
                return YAIV_E_INVALID_ARG;  // overwriting keeps the file type
            }
        }
        if (destExists) {
            if (!CanReplaceFile(utf8DestPath, writesHdrPng)) {
                return YAIV_E_PROTECTED_SOURCE;  // never replace a RAW / PSD / ... file with an export
            }
            if (!allowOverwrite) {
                return YAIV_E_FILE_EXISTS;
            }
        }
        if (!edit::ExportFormatAvailable(format, hdr)) {
            return YAIV_E_UNSUPPORTED;
        }
        const core::FloatImage full = core::FloatFromFrame(src.frame);
        if (!full.Valid()) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        const core::TextRasterizer text = edit::PlatformTextRasterizer();
        core::EditRenderOptions renderOptions;
        renderOptions.referenceWhite = hdrContent ? kHdrWhite : 1.0f;
        renderOptions.filter = core::ResampleFilter::Mitchell;
        renderOptions.text = text ? &text : nullptr;
        renderOptions.cancel = core::CancellationToken(cancelFlag);
        core::EditRenderResult rendered = core::RenderEdit(full, state, renderOptions);
        if (rendered.status != core::EditRenderStatus::Ok) {
            return FromRender(rendered.status);
        }
        edit::ExportJob job;
        job.format = format;
        job.hdr = hdr;
        job.hdrContent = hdrContent;
        job.quality = options->quality <= 0 ? 90 : std::clamp(options->quality, 1, 100);
        job.gainmapDownscale = options->gainmap_downscale <= 0 ? 2u : static_cast<std::uint32_t>(options->gainmap_downscale);
        job.image = &rendered.image;
        if (options->keep_exif != 0) {
            const std::vector<std::uint8_t> bytes = ReadForExif(utf8SourcePath);
            if (!bytes.empty()) {
                job.exif = core::PrepareExifForExport(bytes.data(), bytes.size(), rendered.image.width,
                                                      rendered.image.height);
            }
        }
        if (renderOptions.cancel.IsCancelled()) {
            return YAIV_E_CANCELLED;
        }
        const edit::EncodeOutcome encoded = edit::EncodeExport(job);
        switch (encoded.status) {
            case edit::EncodeStatus::Ok: break;
            case edit::EncodeStatus::Unsupported: return YAIV_E_UNSUPPORTED;
            case edit::EncodeStatus::OutOfMemory: return YAIV_E_OUT_OF_MEMORY;
            case edit::EncodeStatus::Failed: return YAIV_E_FAILED;
        }
        if (renderOptions.cancel.IsCancelled()) {
            return YAIV_E_CANCELLED;
        }
        if (destExists && !CanReplaceFile(utf8DestPath, writesHdrPng)) {
            return YAIV_E_PROTECTED_SOURCE;
        }
        const edit::WriteResult written =
            edit::WriteFileAtomic(utf8DestPath, encoded.bytes.data(), encoded.bytes.size(), allowOverwrite && destExists);
        switch (written.status) {
            case edit::WriteStatus::Ok: return YAIV_OK;
            case edit::WriteStatus::InvalidArgument: return YAIV_E_INVALID_ARG;
            case edit::WriteStatus::NotFound: return YAIV_E_NOT_FOUND;
            case edit::WriteStatus::Exists: return YAIV_E_FILE_EXISTS;
            case edit::WriteStatus::IoError: return YAIV_E_IO;
        }
        return YAIV_E_FAILED;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_edit_export_resized_file(const yaiv_image* source, const char* utf8SourcePath,
                                                    const char* utf8DestPath, uint32_t targetWidth,
                                                    uint32_t targetHeight, const yaiv_export_options* options,
                                                    int32_t* cancelFlag) {
    if (source == nullptr || !source->image || !source->image->frame.Valid() || utf8DestPath == nullptr ||
        *utf8DestPath == '\0' || targetWidth == 0 || targetHeight == 0 || targetWidth > 16384u ||
        targetHeight > 16384u || options == nullptr || options->struct_size < sizeof(yaiv_export_options) ||
        !core::IsValidExportFormat(options->format)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const core::DecodedImage& src = *source->image;
        const bool hdrContent = IsHdrSource(src);
        const auto format = static_cast<core::ExportFormat>(options->format);
        const bool hdr = options->hdr != 0 && hdrContent;
        const bool writesHdrPng = hdr && format == core::ExportFormat::Png;
        const bool allowOverwrite = options->allow_overwrite != 0;
        const bool destExists = [&] {
            std::error_code ec;
            return std::filesystem::exists(core::PathFromUtf8(utf8DestPath), ec);
        }();
        if (utf8SourcePath != nullptr && *utf8SourcePath != '\0' &&
            core::PathsReferToSameFile(utf8SourcePath, utf8DestPath)) {
            const std::optional<core::ExportFormat> keep = core::OverwriteFormatForPath(utf8SourcePath);
            if (!keep || (src.flags & core::kImageFlagAnimated) != 0 || !allowOverwrite ||
                !CanReplaceFile(utf8SourcePath, writesHdrPng)) {
                return YAIV_E_PROTECTED_SOURCE;
            }
            if (*keep != format) {
                return YAIV_E_INVALID_ARG;
            }
        }
        if (destExists) {
            if (!CanReplaceFile(utf8DestPath, writesHdrPng)) {
                return YAIV_E_PROTECTED_SOURCE;
            }
            if (!allowOverwrite) {
                return YAIV_E_FILE_EXISTS;
            }
        }
        const core::CancellationToken cancel(cancelFlag);
        if (!edit::ExportFormatAvailable(format, hdr)) {
            return YAIV_E_UNSUPPORTED;
        }
        const core::FloatImage full = core::FloatFromFrame(src.frame);
        if (!full.Valid()) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        if (cancel.IsCancelled()) {
            return YAIV_E_CANCELLED;
        }
        core::FloatImage resized = core::ResizeFloat(full, targetWidth, targetHeight, cancel);
        if (cancel.IsCancelled()) {
            return YAIV_E_CANCELLED;
        }
        if (!resized.Valid()) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        edit::ExportJob job;
        job.format = format;
        job.hdr = hdr;
        job.hdrContent = hdrContent;
        job.quality = options->quality <= 0 ? 90 : std::clamp(options->quality, 1, 100);
        job.gainmapDownscale = options->gainmap_downscale <= 0 ? 2u : static_cast<std::uint32_t>(options->gainmap_downscale);
        job.image = &resized;
        if (options->keep_exif != 0) {
            const std::vector<std::uint8_t> bytes = ReadForExif(utf8SourcePath);
            if (!bytes.empty()) {
                job.exif = core::PrepareExifForExport(bytes.data(), bytes.size(), resized.width, resized.height);
            }
        }
        if (cancel.IsCancelled()) {
            return YAIV_E_CANCELLED;
        }
        const edit::EncodeOutcome encoded = edit::EncodeExport(job);
        switch (encoded.status) {
            case edit::EncodeStatus::Ok: break;
            case edit::EncodeStatus::Unsupported: return YAIV_E_UNSUPPORTED;
            case edit::EncodeStatus::OutOfMemory: return YAIV_E_OUT_OF_MEMORY;
            case edit::EncodeStatus::Failed: return YAIV_E_FAILED;
        }
        if (cancel.IsCancelled()) {
            return YAIV_E_CANCELLED;
        }
        if (destExists && !CanReplaceFile(utf8DestPath, writesHdrPng)) {
            return YAIV_E_PROTECTED_SOURCE;
        }
        const edit::WriteResult written =
            edit::WriteFileAtomic(utf8DestPath, encoded.bytes.data(), encoded.bytes.size(), allowOverwrite && destExists);
        switch (written.status) {
            case edit::WriteStatus::Ok: return YAIV_OK;
            case edit::WriteStatus::InvalidArgument: return YAIV_E_INVALID_ARG;
            case edit::WriteStatus::NotFound: return YAIV_E_NOT_FOUND;
            case edit::WriteStatus::Exists: return YAIV_E_FILE_EXISTS;
            case edit::WriteStatus::IoError: return YAIV_E_IO;
        }
        return YAIV_E_FAILED;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_edit_measure_text(const char* utf8Text, float fontPx, int32_t includeBackground,
                                             float outlineWidthFraction, yaiv_rect_f* outBounds) {
    if (outBounds == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outBounds = yaiv_rect_f{0.0f, 0.0f, 0.0f, 0.0f};
    if (utf8Text == nullptr || utf8Text[0] == '\0' || !std::isfinite(fontPx) || fontPx < 1.0f || fontPx > 4096.0f) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::size_t n = 0;
        while (n < kMaxTextBytes && utf8Text[n] != '\0') {
            ++n;
        }
        core::TextRasterizer raster = edit::PlatformTextRasterizer();
        if (!raster) {
            return YAIV_E_UNSUPPORTED;
        }
        core::TextMask mask;
        if (!raster(std::string_view(utf8Text, n), fontPx, mask) || mask.width == 0 || mask.height == 0 ||
            mask.alpha.size() != static_cast<std::size_t>(mask.width) * mask.height) {
            return YAIV_E_FAILED;
        }
        float left = -static_cast<float>(mask.originX);
        float top = -static_cast<float>(mask.originY);
        float right = left + static_cast<float>(mask.width);
        float bottom = top + static_cast<float>(mask.height);

        if (includeBackground != 0) {
            const float pad = std::max(2.0f, fontPx * 0.15f);
            left -= pad;
            top -= pad;
            right += pad;
            bottom += pad;
        } else {
            // Scan tight visible glyph ink so the selection box hugs actual pixels (no ascender/descender air).
            std::uint32_t minX = mask.width;
            std::uint32_t minY = mask.height;
            std::uint32_t maxX = 0;
            std::uint32_t maxY = 0;
            bool any = false;
            for (std::uint32_t y = 0; y < mask.height; ++y) {
                const std::uint8_t* row = mask.alpha.data() + static_cast<std::size_t>(y) * mask.width;
                for (std::uint32_t x = 0; x < mask.width; ++x) {
                    if (row[x] > 8u) {
                        if (!any) {
                            minX = maxX = x;
                            minY = maxY = y;
                            any = true;
                        } else {
                            if (x < minX) minX = x;
                            if (x > maxX) maxX = x;
                            if (y < minY) minY = y;
                            if (y > maxY) maxY = y;
                        }
                    }
                }
            }
            if (any) {
                left = static_cast<float>(static_cast<int>(minX) - mask.originX);
                top = static_cast<float>(static_cast<int>(minY) - mask.originY);
                right = static_cast<float>(static_cast<int>(maxX) + 1 - mask.originX);
                bottom = static_cast<float>(static_cast<int>(maxY) + 1 - mask.originY);
            }
        }
        if (std::isfinite(outlineWidthFraction) && outlineWidthFraction > 0.0f) {
            const float r = std::max(1.0f, std::round(fontPx * std::clamp(outlineWidthFraction, 0.0f, 0.30f)));
            const float oLeft = -static_cast<float>(mask.originX) - r;
            const float oTop = -static_cast<float>(mask.originY) - r;
            const float oRight = -static_cast<float>(mask.originX) + static_cast<float>(mask.width) + r;
            const float oBottom = -static_cast<float>(mask.originY) + static_cast<float>(mask.height) + r;
            if (includeBackground == 0) {
                left -= r;
                top -= r;
                right += r;
                bottom += r;
            } else {
                left = std::min(left, oLeft);
                top = std::min(top, oTop);
                right = std::max(right, oRight);
                bottom = std::max(bottom, oBottom);
            }
        }
        outBounds->x = left;
        outBounds->y = top;
        outBounds->width = std::max(1.0f, right - left);
        outBounds->height = std::max(1.0f, bottom - top);
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

void YAIV_CALL yaiv_edit_trim(void) {
    ProxyCache& cache = Proxies();
    std::shared_ptr<const core::FloatImage> drop;
    {
        std::lock_guard lock(cache.mutex);
        drop = std::move(cache.proxy);
        cache.source.reset();
        cache.width = cache.height = 0;
    }
}

}  // extern "C"
