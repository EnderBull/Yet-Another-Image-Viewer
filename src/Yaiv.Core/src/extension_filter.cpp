// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/extension_filter.h"

#include <algorithm>

#include "yaiv/core/utf8.h"

namespace yaiv::core {

std::string_view FileNamePart(std::string_view utf8Path) noexcept {
    const std::size_t sep = utf8Path.find_last_of("/\\");
    return sep == std::string_view::npos ? utf8Path : utf8Path.substr(sep + 1);
}

bool IsGzipFits(std::string_view ext) noexcept {
    return ext == "fit.gz" || ext == "fits.gz" || ext == "fts.gz";
}

std::size_t ExtensionDot(std::string_view name) noexcept {
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos || dot < 5 || name.size() - dot != 3) return dot;
    auto prev = name.rfind('.', dot - 1);
    if (prev == std::string_view::npos || prev == 0 || dot - prev > 5) return dot;
    char suffix[7]{};
    auto ext = name.substr(prev + 1);
    for (std::size_t i = 0; i < ext.size(); ++i) {
        const char c = ext[i];
        suffix[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    }
    return IsGzipFits({suffix, ext.size()}) ? prev : dot;
}

std::string ExtractExtension(std::string_view utf8Path) {
    const std::string_view name = FileNamePart(utf8Path);
    const std::size_t dot = ExtensionDot(name);
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size()) {
        return {};
    }
    return AsciiToLower(name.substr(dot + 1));
}

ExtensionFilter::ExtensionFilter(std::initializer_list<std::string_view> extensions) {
    for (std::string_view e : extensions) {
        Add(e);
    }
}

ExtensionFilter ExtensionFilter::Phase1Defaults() {
    return ExtensionFilter{
        "jpg", "jpeg", "jpe", "jfif", "jif", "jfi",  // JPEG
        "png", "apng",                 // PNG and animated PNG
        "webp",                        // WebP (Windows WebP codec)
        "bmp", "dib",                  // BMP
        "gif",                         // GIF (first frame in Phase 1)
        "tif", "tiff",                 // TIFF
        "ico",                         // ICO
        "jxr", "wdp", "hdp",           // JPEG XR (built-in WIC codec)
    };
}

ExtensionFilter ExtensionFilter::RawDefaults() {
    return ExtensionFilter{
        "dng",  // Adobe DNG
        "arw",  // Sony
        "nef",  // Nikon
        "cr2",  // Canon (TIFF based)
        "cr3",  // Canon (ISO BMFF based)
        "orf",  // Olympus / OM System
        "rw2",  // Panasonic
        "rwl",  // Leica
        "raf",  // Fujifilm
        "pef",  // Pentax
        "srw",  // Samsung
        "3fr",  // Hasselblad
        "iiq",  // Phase One
        "nrw", "fff", "gpr", "crw", "srf", "sr2", "mrw", "x3f", "dcr", "kdc", "erf",
    };
}

ExtensionFilter ExtensionFilter::VectorDefaults() {
    return ExtensionFilter{"svg", "svgz"};
}

ExtensionFilter ExtensionFilter::ModernDefaults() {
    return ExtensionFilter{
        "jxl",                  // JPEG XL
        "avif",                 // AV1 Image File Format
        "heic", "heif", "hif",  // HEIF (HEVC / AV1 / JPEG coded); .hif = Fujifilm / Canon HEIF
    };
}

ExtensionFilter ExtensionFilter::FitsDefaults() {
    return ExtensionFilter{"fit", "fits", "fts", "fz", "fit.gz", "fits.gz", "fts.gz"};
}

ExtensionFilter ExtensionFilter::PhotoshopDefaults() {
    return ExtensionFilter{"psd", "psb"};
}

void ExtensionFilter::Add(std::string_view extension) {
    if (!extension.empty() && extension.front() == '.') {
        extension.remove_prefix(1);
    }
    if (extension.empty()) {
        return;
    }
    std::string lower = AsciiToLower(extension);
    const auto it = std::lower_bound(extensions_.begin(), extensions_.end(), lower);
    if (it == extensions_.end() || *it != lower) {
        extensions_.insert(it, std::move(lower));
    }
}

void ExtensionFilter::Merge(const ExtensionFilter& other) {
    for (const std::string& e : other.extensions_) {
        Add(e);
    }
}

bool ExtensionFilter::ContainsExtension(std::string_view extension) const {
    if (!extension.empty() && extension.front() == '.') {
        extension.remove_prefix(1);
    }
    const std::string lower = AsciiToLower(extension);
    return std::binary_search(extensions_.begin(), extensions_.end(), lower);
}

bool ExtensionFilter::Matches(std::string_view utf8Path) const {
    const std::string ext = ExtractExtension(utf8Path);
    return !ext.empty() && std::binary_search(extensions_.begin(), extensions_.end(), ext);
}

}  // namespace yaiv::core
