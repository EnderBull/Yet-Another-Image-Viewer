// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decisions Q19 / Q21): format badges, YAIV_SORT_FORMAT order of the
// image list, RAW+JPG pairing, format groups with collapsed state, and the
// Unix-epoch modified time captured by the folder scan.
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/gallery_model.h"
#include "yaiv/core/image_list.h"

using namespace yaiv::core;

namespace {

std::vector<std::string> Names(const ImageList& list) {
    std::vector<std::string> out;
    for (const std::string& p : list.Paths()) {
        out.emplace_back(FileNamePart(p));
    }
    return out;
}

std::vector<std::string> EntryNames(const GalleryModel& model) {
    std::vector<std::string> out;
    for (const GalleryEntry& e : model.entries) {
        out.emplace_back(FileNamePart(e.primaryPath));
    }
    return out;
}

std::vector<GalleryItem> Items(std::initializer_list<std::pair<const char*, std::uint64_t>> list) {
    std::vector<GalleryItem> items;
    std::int64_t t = 1000;
    for (const auto& [path, size] : list) {
        items.push_back(GalleryItem{path, ImageFileInfo{size, t}});
        t += 10;
    }
    return items;
}

}  // namespace

TEST_CASE("badge: aliases, RAW extensions, unknown and missing extensions") {
    CHECK_EQ(FormatBadgeFromPath("C:\\a\\IMG_1.JPG"), std::string("JPG"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.jpeg"), std::string("JPG"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.jfif"), std::string("JPG"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.tif"), std::string("TIFF"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.TIFF"), std::string("TIFF"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.fts"), std::string("FITS"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.fit"), std::string("FITS"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.wdp"), std::string("JXR"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.hif"), std::string("HEIC"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.arw"), std::string("ARW"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.Cr3"), std::string("CR3"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.rw2"), std::string("RW2"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.psb"), std::string("PSB"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.webp"), std::string("WEBP"));
    CHECK_EQ(FormatBadgeFromPath("/a/b.svg"), std::string("SVG"));
    CHECK_EQ(FormatBadgeFromPath("/a.dir/README"), std::string("FILE"));
    CHECK(IsCameraRawPath("/x/DSC0001.NEF"));
    CHECK(IsCameraRawPath("/x/a.dng"));
    CHECK(!IsCameraRawPath("/x/a.jpg"));
    CHECK(IsJpegPath("/x/a.JPE"));
    CHECK(!IsJpegPath("/x/a.png"));
}

TEST_CASE("image list: format sort order, natural names inside a format, descending") {
    ImageList list;
    list.Assign({"/d/IMG_10.jpg", "/d/IMG_2.ARW", "/d/IMG_1.png", "/d/IMG_2.jpg", "/d/b.tiff", "/d/a.tif"});
    CHECK(list.SetSortOrder({SortKey::Format, false}));
    CHECK(Names(list) ==
          (std::vector<std::string>{"IMG_2.ARW", "IMG_2.jpg", "IMG_10.jpg", "IMG_1.png", "a.tif", "b.tiff"}));
    CHECK(list.SetSortOrder({SortKey::Format, true}));
    // Formats reversed, names inside a format stay ascending (tie rule).
    CHECK(Names(list) ==
          (std::vector<std::string>{"a.tif", "b.tiff", "IMG_1.png", "IMG_2.jpg", "IMG_10.jpg", "IMG_2.ARW"}));
}

TEST_CASE("gallery: without combining every file is its own card") {
    const auto items = Items({{"/s/IMG_1.ARW", 20}, {"/s/IMG_1.JPG", 5}, {"/s/IMG_2.jpg", 6}});
    const GalleryModel m = BuildGalleryEntries(items, GalleryOptions{});
    REQUIRE(m.entries.size() == 3);
    CHECK(m.groups.empty());
    CHECK(EntryNames(m) == (std::vector<std::string>{"IMG_1.ARW", "IMG_1.JPG", "IMG_2.jpg"}));
    CHECK_EQ(m.entries[0].badge, std::string("ARW"));
    CHECK(!m.entries[0].IsPair());
    CHECK_EQ(m.entries[0].thumbnailPath, m.entries[0].primaryPath);
    CHECK_EQ(m.entries[0].totalSize, 20u);
}

TEST_CASE("gallery: legacy camera originals pair with JPEG aliases and preserve format badges") {
    GalleryOptions options;
    options.combineRawJpg = true;
    for (const char* ext : {"nrw", "fff", "gpr", "crw", "srf", "sr2", "mrw", "x3f", "dcr", "kdc", "erf"}) {
        const std::string path = std::string("camera.") + ext;
        CHECK(IsCameraRawPath(path));
        const auto items = Items({{path.c_str(), 42}, {"camera.JIF", 5}});
        const GalleryModel model = BuildGalleryEntries(items, options);
        REQUIRE(model.entries.size() == 1);
        CHECK(model.entries[0].IsPair());
    }
    CHECK(IsJpegPath("camera.JFI"));
    CHECK_EQ(FormatBadgeFromPath("M31.FITS.GZ"), std::string("FITS"));
    CHECK_EQ(FormatBadgeFromPath("sample.TARGA"), std::string("TGA"));
}

TEST_CASE("gallery: RAW+JPG pairs by case-insensitive stem in the same folder") {
    const auto items = Items({{"/s/img_1.jpg", 5},
                              {"/s/IMG_1.ARW", 20},
                              {"/s/IMG_2.CR3", 30},   // no JPEG
                              {"/s/IMG_3.jpg", 7},    // no RAW
                              {"/other/IMG_2.JPG", 8},  // other folder: not a partner
                              {"/s/IMG_4.png", 9}});    // PNG never pairs
    GalleryOptions o;
    o.combineRawJpg = true;
    const GalleryModel m = BuildGalleryEntries(items, o);
    REQUIRE(m.entries.size() == 5);
    const GalleryEntry& pair = m.entries[0];
    CHECK(pair.IsPair());
    CHECK_EQ(pair.badge, std::string(kRawJpgBadge));
    CHECK_EQ(std::string(FileNamePart(pair.primaryPath)), std::string("IMG_1.ARW"));
    CHECK_EQ(std::string(FileNamePart(pair.companionPath)), std::string("img_1.jpg"));
    CHECK_EQ(pair.thumbnailPath, pair.companionPath);  // JPEG decodes fastest
    CHECK_EQ(pair.primaryIndex, 1u);
    CHECK_EQ(pair.companionIndex, 0u);
    CHECK_EQ(pair.totalSize, 25u);
    CHECK_EQ(pair.info.size, 20u);  // RAW's info drives the sort
    int pairs = 0;
    for (const GalleryEntry& e : m.entries) {
        pairs += e.IsPair() ? 1 : 0;
    }
    CHECK_EQ(pairs, 1);
}

TEST_CASE("gallery: duplicate candidates pair the first RAW with the first JPEG, others stay single") {
    const auto items = Items({{"/s/A.cr2", 1}, {"/s/a.dng", 2}, {"/s/A.jpg", 3}, {"/s/a.JPEG", 4}});
    GalleryOptions o;
    o.combineRawJpg = true;
    const GalleryModel m = BuildGalleryEntries(items, o);
    REQUIRE(m.entries.size() == 3);
    int pairs = 0;
    for (const GalleryEntry& e : m.entries) {
        if (e.IsPair()) {
            ++pairs;
            CHECK_EQ(std::string(FileNamePart(e.primaryPath)), std::string("A.cr2"));
            CHECK_EQ(std::string(FileNamePart(e.companionPath)), std::string("a.JPEG"));  // "a.jpeg" < "a.jpg"
        }
    }
    CHECK_EQ(pairs, 1);
}

TEST_CASE("gallery: sort keys apply to the cards (pair uses the RAW's facts)") {
    auto items = Items({{"/s/c.png", 100}, {"/s/a.jpg", 300}, {"/s/b.ARW", 50}, {"/s/b.jpg", 400}});
    GalleryOptions o;
    o.combineRawJpg = true;
    o.sort = SortOrder{SortKey::FileSize, false};
    GalleryModel m = BuildGalleryEntries(items, o);
    CHECK(EntryNames(m) == (std::vector<std::string>{"b.ARW", "c.png", "a.jpg"}));
    o.sort = SortOrder{SortKey::Format, false};
    m = BuildGalleryEntries(items, o);
    CHECK(EntryNames(m) == (std::vector<std::string>{"a.jpg", "c.png", "b.ARW"}));  // JPG < PNG < RAW+JPG
    o.sort = SortOrder{SortKey::NaturalName, true};
    m = BuildGalleryEntries(items, o);
    CHECK(EntryNames(m) == (std::vector<std::string>{"c.png", "b.ARW", "a.jpg"}));
}

TEST_CASE("gallery: groups by badge, group-major entries, collapsed flags, counts") {
    const auto items = Items({{"/s/IMG_3.jpg", 1},
                              {"/s/IMG_1.ARW", 1},
                              {"/s/IMG_1.jpg", 1},
                              {"/s/IMG_2.ARW", 1},
                              {"/s/x.png", 1},
                              {"/s/IMG_10.jpg", 1}});
    GalleryOptions o;
    o.combineRawJpg = true;
    o.groupByFormat = true;
    o.collapsedFormats = {"arw", "raw+jpg"};
    const GalleryModel m = BuildGalleryEntries(items, o);
    REQUIRE(m.groups.size() == 4);
    CHECK_EQ(m.groups[0].key, std::string("ARW"));
    CHECK_EQ(m.groups[1].key, std::string("JPG"));
    CHECK_EQ(m.groups[2].key, std::string("PNG"));
    CHECK_EQ(m.groups[3].key, std::string("RAW+JPG"));
    CHECK(m.groups[0].collapsed);
    CHECK(!m.groups[1].collapsed);
    CHECK(m.groups[3].collapsed);
    CHECK_EQ(m.groups[1].totalCount, 2u);
    CHECK_EQ(m.groups[1].first, 1u);
    CHECK(m.groups[1].entryIndices == (std::vector<std::size_t>{1, 2}));
    CHECK(EntryNames(m) == (std::vector<std::string>{"IMG_2.ARW", "IMG_3.jpg", "IMG_10.jpg", "x.png", "IMG_1.ARW"}));
    for (std::size_t g = 0; g < m.groups.size(); ++g) {
        for (const std::size_t i : m.groups[g].entryIndices) {
            CHECK_EQ(m.entries[i].groupIndex, g);
            CHECK_EQ(m.entries[i].badge, m.groups[g].key);
        }
    }
    // Format sort descending reverses the group order.
    o.sort = SortOrder{SortKey::Format, true};
    const GalleryModel r = BuildGalleryEntries(items, o);
    REQUIRE(r.groups.size() == 4);
    CHECK_EQ(r.groups[0].key, std::string("RAW+JPG"));
    CHECK_EQ(r.groups[3].key, std::string("ARW"));
    // The specification's positional signature is the same function.
    const GalleryModel s = BuildGalleryEntries(items, true, SortKey::NaturalName, false, true, {"JPG"});
    REQUIRE(s.groups.size() == 4);
    CHECK(s.groups[1].collapsed);
    CHECK(!s.groups[0].collapsed);
}

TEST_CASE("gallery: empty input") {
    GalleryOptions o;
    o.groupByFormat = true;
    o.combineRawJpg = true;
    const GalleryModel m = BuildGalleryEntries({}, o);
    CHECK(m.entries.empty());
    CHECK(m.groups.empty());
}

TEST_CASE("scan: modified time is Unix-epoch nanoseconds (round trip through the file clock)") {
    yaiv::test::ScopedTempDir dir("gallery-mtime");
    const std::string a = dir.Touch("a.jpg");
    const std::int64_t wanted = 1'700'000'000LL * 1'000'000'000LL;  // 2023-11-14 22:13:20 UTC
    std::error_code ec;
    std::filesystem::last_write_time(PathFromUtf8(a), UnixNsToFileTime(wanted), ec);
    REQUIRE(!ec);
    const ScanResult scan = ScanImageTarget(dir.Utf8(), ExtensionFilter{"jpg"});
    REQUIRE(scan.status == ScanStatus::Ok);
    REQUIRE(scan.infos.size() == 1);
    CHECK_NEAR(static_cast<double>(scan.infos[0].modifiedTime) / 1e9, 1'700'000'000.0, 1e-3);
    CHECK_EQ(scan.infos[0].size, 1u);
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    CHECK_NEAR(static_cast<double>(FileTimeToUnixNs(std::filesystem::file_time_type::clock::now())) / 1e9,
               static_cast<double>(now) / 1e9, 5.0);
}

YAIV_TEST_MAIN()
