// SPDX-License-Identifier: GPL-3.0-or-later
// Case-insensitive file extension filter for supported image formats.
#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace yaiv::core {

// Find the dot of the suffix, preserving .fits.gz, .fit.gz and .fts.gz as units.
std::size_t ExtensionDot(std::string_view fileName) noexcept;
bool IsGzipFits(std::string_view extension) noexcept;

// Returns the extension of the final path component, lower-cased (ASCII),
// without the leading dot. "C:/a.b/IMG.JPG" -> "jpg", "README" -> "",
// ".hidden" -> "" (a leading dot alone is not an extension).
std::string ExtractExtension(std::string_view utf8Path);

// Returns the final path component (accepts both '/' and '\\' separators).
std::string_view FileNamePart(std::string_view utf8Path) noexcept;

class ExtensionFilter {
public:
    ExtensionFilter() = default;
    ExtensionFilter(std::initializer_list<std::string_view> extensions);

    // Phase 1 set: the raster formats decoded by the built-in WIC codecs.
    static ExtensionFilter Phase1Defaults();
    // Camera RAW formats handled by the RAW decoder (embedded preview first).
    static ExtensionFilter RawDefaults();
    // Vector formats rasterised by the platform (Direct2D SVG on Windows).
    static ExtensionFilter VectorDefaults();
    // Phase 3B: modern codecs (libjxl / libavif / libheif, WIC store codecs as fallback).
    static ExtensionFilter ModernDefaults();      // jxl, avif, heic, heif, hif
    // Phase 3B: astronomical FITS (cfitsio).
    static ExtensionFilter FitsDefaults();        // fit, fits, fts, fz
    // Phase 3B: Photoshop documents (zero-dependency composite reader).
    static ExtensionFilter PhotoshopDefaults();   // psd, psb

    // Accepts "jpg", ".jpg" or "JPG".
    void Add(std::string_view extension);
    void Merge(const ExtensionFilter& other);

    bool ContainsExtension(std::string_view extension) const;
    bool Matches(std::string_view utf8Path) const;

    bool Empty() const noexcept { return extensions_.empty(); }
    // Sorted, lower-case, without dots.
    const std::vector<std::string>& Extensions() const noexcept { return extensions_; }

private:
    std::vector<std::string> extensions_;  // kept sorted & unique
};

}  // namespace yaiv::core
