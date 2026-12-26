// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/save_policy.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <system_error>

#include "yaiv/core/extension_filter.h"
#include "yaiv/core/image_metadata.h"
#include "yaiv/core/utf8.h"

namespace yaiv::core {

namespace {

std::string Normalize(std::string_view extension) {
    if (!extension.empty() && extension.front() == '.') {
        extension.remove_prefix(1);
    }
    return AsciiToLower(extension);
}

template <std::size_t N>
bool In(const std::array<std::string_view, N>& set, std::string_view value) {
    return std::find(set.begin(), set.end(), value) != set.end();
}

constexpr std::array<std::string_view, 12> kOverwritable = {"jpg", "jpeg", "jpe", "jfif", "jif", "jfi", "png",
                                                            "webp", "bmp", "dib", "tif", "tiff"};

constexpr std::array<std::string_view, 40> kProtectedOther = {
    "ai", "pdf", "eps", "emf", "wmf",
    "tga", "targa", "dds", "cur", "qoi", "pcx", "pbm", "pgm", "ppm", "pnm",
    "x3f", "psd", "psb", "fits", "fit", "fts", "fz", "svg", "svgz", "ico",
    "gif", "heic", "heif", "hif", "avif", "jxl", "jxr", "wdp",
    "exr", "hdr", "jp2", "j2k", "j2c", "jpc", "xisf"};

}  // namespace

bool IsOverwritableExtension(std::string_view extension) {
    return In(kOverwritable, Normalize(extension));
}

bool IsProtectedSourceExtension(std::string_view extension) {
    const std::string e = Normalize(extension);
    return IsGzipFits(e) || IsRawExtension(e) || In(kProtectedOther, e) || e == "hdp";
}

SourceSavePolicy ClassifySourcePath(std::string_view utf8Path) {
    return IsOverwritableExtension(ExtractExtension(utf8Path)) ? SourceSavePolicy::Overwritable
                                                               : SourceSavePolicy::ExportOnly;
}

std::string_view ExportFormatExtension(ExportFormat format) noexcept {
    switch (format) {
        case ExportFormat::Jpeg: return "jpg";
        case ExportFormat::Png: return "png";
        case ExportFormat::Webp: return "webp";
        case ExportFormat::Tiff: return "tiff";
        case ExportFormat::Bmp: return "bmp";
        case ExportFormat::Jxl: return "jxl";
        case ExportFormat::Avif: return "avif";
    }
    return "";
}

bool IsValidExportFormat(std::int32_t value) noexcept {
    return value >= 0 && value < kExportFormatCount;
}

bool ExportFormatSupportsHdr(ExportFormat format) noexcept {
    return format == ExportFormat::Jpeg || format == ExportFormat::Png || format == ExportFormat::Jxl ||
           format == ExportFormat::Avif;
}

bool ExportFormatSupportsAlpha(ExportFormat format, bool hdr) noexcept {
    if (hdr && !ExportFormatSupportsHdr(format)) {
        return false;
    }
    return format != ExportFormat::Jpeg;  // Ultra HDR JPEG has no alpha either
}

bool ExportFormatIsLossy(ExportFormat format) noexcept {
    return format == ExportFormat::Jpeg || format == ExportFormat::Webp || format == ExportFormat::Jxl ||
           format == ExportFormat::Avif;
}

std::optional<ExportFormat> ExportFormatForPath(std::string_view utf8Path) {
    const std::string e = ExtractExtension(utf8Path);
    if (e == "jpg" || e == "jpeg" || e == "jpe" || e == "jfif" || e == "jif" || e == "jfi") return ExportFormat::Jpeg;
    if (e == "png") return ExportFormat::Png;
    if (e == "webp") return ExportFormat::Webp;
    if (e == "tif" || e == "tiff") return ExportFormat::Tiff;
    if (e == "bmp" || e == "dib") return ExportFormat::Bmp;
    if (e == "jxl") return ExportFormat::Jxl;
    if (e == "avif") return ExportFormat::Avif;
    return std::nullopt;
}

std::optional<ExportFormat> OverwriteFormatForPath(std::string_view utf8Path) {
    if (!IsOverwritablePath(utf8Path)) {
        return std::nullopt;
    }
    return ExportFormatForPath(utf8Path);
}

std::string SuggestEditedFileName(std::string_view utf8FileName, ExportFormat format) {
    std::string_view name = FileNamePart(utf8FileName);
    const std::size_t dot = ExtensionDot(name);
    std::string_view stem = (dot == std::string_view::npos || dot == 0) ? name : name.substr(0, dot);
    std::string out(stem.empty() ? std::string_view("image") : stem);
    out += "_edited.";
    out += ExportFormatExtension(format);
    return out;
}

bool PathsReferToSameFile(std::string_view utf8A, std::string_view utf8B) {
    if (utf8A.empty() || utf8B.empty()) {
        return false;
    }
    const std::filesystem::path a = PathFromUtf8(utf8A);
    const std::filesystem::path b = PathFromUtf8(utf8B);
    std::error_code ec;
    if (std::filesystem::exists(a, ec) && std::filesystem::exists(b, ec)) {
        const bool same = std::filesystem::equivalent(a, b, ec);
        if (!ec) {
            return same;
        }
    }
    ec.clear();
    const std::filesystem::path na = std::filesystem::weakly_canonical(a, ec);
    if (ec) {
        return a.lexically_normal() == b.lexically_normal();
    }
    const std::filesystem::path nb = std::filesystem::weakly_canonical(b, ec);
    if (ec) {
        return a.lexically_normal() == b.lexically_normal();
    }
    return na == nb;
}

}  // namespace yaiv::core
