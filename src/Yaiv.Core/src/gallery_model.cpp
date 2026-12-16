// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/gallery_model.h"

#include <algorithm>
#include <numeric>
#include <unordered_map>

#include "yaiv/core/extension_filter.h"
#include "yaiv/core/image_metadata.h"
#include "yaiv/core/natural_sort.h"
#include "yaiv/core/utf8.h"

namespace yaiv::core {
namespace {

struct BadgeAlias {
    std::string_view extension;
    std::string_view badge;
};

// Several extensions share one badge; everything else is its upper-cased extension.
constexpr BadgeAlias kAliases[] = {
    {"jif", "JPG"}, {"jfi", "JPG"}, {"targa", "TGA"},
    {"fit.gz", "FITS"}, {"fits.gz", "FITS"}, {"fts.gz", "FITS"},
    {"jpg", "JPG"},   {"jpeg", "JPG"}, {"jpe", "JPG"},  {"jfif", "JPG"}, {"tif", "TIFF"}, {"tiff", "TIFF"},
    {"dib", "BMP"},   {"fit", "FITS"}, {"fits", "FITS"}, {"fts", "FITS"}, {"fz", "FITS"}, {"wdp", "JXR"},
    {"hdp", "JXR"},
    {"heif", "HEIC"}, {"hif", "HEIC"},
};

std::string AsciiUpper(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return out;
}

// Folded "<directory>/<stem>" of a path: the RAW + JPEG pairing key.
std::u32string PairKey(std::string_view utf8Path) {
    const std::string_view name = FileNamePart(utf8Path);
    const std::string_view directory = utf8Path.substr(0, utf8Path.size() - name.size());
    const std::size_t dot = name.find_last_of('.');
    const std::string_view stem = (dot == std::string_view::npos || dot == 0) ? name : name.substr(0, dot);
    std::u32string key;
    key.reserve(utf8Path.size());
    auto append = [&key](std::string_view part) {
        std::size_t pos = 0;
        while (pos < part.size()) {
            char32_t cp = DecodeUtf8(part, pos);
            if (cp == U'\\') {
                cp = U'/';
            }
            key.push_back(SimpleCaseFold(cp));
        }
    };
    append(directory);
    key.push_back(U'\n');  // cannot occur in a path: separates folder and stem
    append(stem);
    return key;
}

struct U32Hash {
    std::size_t operator()(const std::u32string& s) const noexcept {
        std::uint64_t h = 1469598103934665603ull;
        for (const char32_t c : s) {
            h = (h ^ static_cast<std::uint64_t>(c)) * 1099511628211ull;
        }
        return static_cast<std::size_t>(h);
    }
};

bool EqualsIgnoreAsciiCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        char x = a[i];
        char y = b[i];
        if (x >= 'a' && x <= 'z') x = static_cast<char>(x - 'a' + 'A');
        if (y >= 'a' && y <= 'z') y = static_cast<char>(y - 'a' + 'A');
        if (x != y) {
            return false;
        }
    }
    return true;
}

int CompareEntries(const SortOrder& order, const GalleryEntry& a, const GalleryEntry& b) {
    if (order.key == SortKey::Format) {
        const int byBadge = a.badge.compare(b.badge);
        if (byBadge != 0) {
            return order.descending ? -byBadge : byBadge;
        }
        // Same format: ascending natural name (SortLess tie rule).
        const SortOrder byName{SortKey::NaturalName, false};
        if (SortLess(byName, a.primaryPath, a.info, b.primaryPath, b.info)) return -1;
        if (SortLess(byName, b.primaryPath, b.info, a.primaryPath, a.info)) return 1;
        return 0;
    }
    if (SortLess(order, a.primaryPath, a.info, b.primaryPath, b.info)) return -1;
    if (SortLess(order, b.primaryPath, b.info, a.primaryPath, a.info)) return 1;
    return 0;
}

}  // namespace

std::string FormatBadgeFromPath(std::string_view utf8Path) {
    const std::string extension = ExtractExtension(utf8Path);
    if (extension.empty()) {
        return "FILE";
    }
    for (const BadgeAlias& alias : kAliases) {
        if (alias.extension == extension) {
            return std::string(alias.badge);
        }
    }
    return AsciiUpper(extension);
}

bool IsCameraRawPath(std::string_view utf8Path) {
    const std::string extension = ExtractExtension(utf8Path);
    return !extension.empty() && IsRawExtension(extension);
}

bool IsJpegPath(std::string_view utf8Path) {
    const std::string extension = ExtractExtension(utf8Path);
    return extension == "jpg" || extension == "jpeg" || extension == "jpe" || extension == "jfif" ||
           extension == "jif" || extension == "jfi";
}

GalleryModel BuildGalleryEntries(const std::vector<GalleryItem>& items, const GalleryOptions& options) {
    GalleryModel model;
    model.entries.reserve(items.size());

    // Natural order of the inputs: decides which RAW / JPEG pair up when a stem
    // has several candidates (first RAW with first JPEG), deterministic.
    std::vector<std::size_t> natural(items.size());
    std::iota(natural.begin(), natural.end(), std::size_t{0});
    const SortOrder byName{};
    std::sort(natural.begin(), natural.end(), [&](std::size_t a, std::size_t b) {
        return SortLess(byName, items[a].path, items[a].info, items[b].path, items[b].info);
    });

    std::vector<std::size_t> partner(items.size(), GalleryEntry::npos);
    if (options.combineRawJpg) {
        struct Candidates {
            std::size_t raw = GalleryEntry::npos;
            std::size_t jpeg = GalleryEntry::npos;
        };
        std::unordered_map<std::u32string, Candidates, U32Hash> byStem;
        byStem.reserve(items.size());
        for (const std::size_t i : natural) {
            const bool raw = IsCameraRawPath(items[i].path);
            const bool jpeg = !raw && IsJpegPath(items[i].path);
            if (!raw && !jpeg) {
                continue;
            }
            Candidates& c = byStem[PairKey(items[i].path)];
            if (raw && c.raw == GalleryEntry::npos) {
                c.raw = i;
            } else if (jpeg && c.jpeg == GalleryEntry::npos) {
                c.jpeg = i;
            }
        }
        for (const auto& [key, c] : byStem) {
            if (c.raw != GalleryEntry::npos && c.jpeg != GalleryEntry::npos) {
                partner[c.raw] = c.jpeg;
                partner[c.jpeg] = c.raw;
            }
        }
    }

    for (const std::size_t i : natural) {
        const std::size_t other = partner[i];
        if (other != GalleryEntry::npos && !IsCameraRawPath(items[i].path)) {
            continue;  // the JPEG half of a pair: emitted with its RAW
        }
        GalleryEntry e;
        e.primaryPath = items[i].path;
        e.primaryIndex = i;
        e.info = items[i].info;
        e.totalSize = items[i].info.size;
        if (other != GalleryEntry::npos) {
            e.companionPath = items[other].path;
            e.companionIndex = other;
            e.thumbnailPath = items[other].path;
            e.badge = std::string(kRawJpgBadge);
            e.totalSize += items[other].info.size;
        } else {
            e.thumbnailPath = items[i].path;
            e.badge = FormatBadgeFromPath(items[i].path);
        }
        model.entries.push_back(std::move(e));
    }

    std::stable_sort(model.entries.begin(), model.entries.end(), [&](const GalleryEntry& a, const GalleryEntry& b) {
        return CompareEntries(options.sort, a, b) < 0;
    });

    if (!options.groupByFormat) {
        return model;
    }

    std::vector<std::string> keys;
    for (const GalleryEntry& e : model.entries) {
        if (std::find(keys.begin(), keys.end(), e.badge) == keys.end()) {
            keys.push_back(e.badge);
        }
    }
    const bool reversed = options.sort.key == SortKey::Format && options.sort.descending;
    std::sort(keys.begin(), keys.end(), [&](const std::string& a, const std::string& b) {
        const int c = NaturalCompare(a, b);
        return reversed ? c > 0 : c < 0;
    });

    std::vector<GalleryEntry> ordered;
    ordered.reserve(model.entries.size());
    model.groups.reserve(keys.size());
    for (const std::string& key : keys) {
        GalleryGroup group;
        group.key = key;
        group.first = ordered.size();
        for (const std::string& c : options.collapsedFormats) {
            if (EqualsIgnoreAsciiCase(c, key)) {
                group.collapsed = true;
                break;
            }
        }
        const std::size_t groupIndex = model.groups.size();
        for (GalleryEntry& e : model.entries) {
            if (e.badge == key) {
                e.groupIndex = groupIndex;
                group.entryIndices.push_back(ordered.size());
                ordered.push_back(std::move(e));
            }
        }
        group.totalCount = group.entryIndices.size();
        model.groups.push_back(std::move(group));
    }
    model.entries = std::move(ordered);
    return model;
}

GalleryModel BuildGalleryEntries(const std::vector<GalleryItem>& items, bool combineRawJpg, SortKey sortKey,
                                 bool descending, bool groupByFormat,
                                 const std::vector<std::string>& collapsedFormats) {
    GalleryOptions options;
    options.combineRawJpg = combineRawJpg;
    options.sort = SortOrder{sortKey, descending};
    options.groupByFormat = groupByFormat;
    options.collapsedFormats = collapsedFormats;
    return BuildGalleryEntries(items, options);
}

}  // namespace yaiv::core
