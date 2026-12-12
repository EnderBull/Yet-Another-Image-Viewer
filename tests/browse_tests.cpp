// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4 (decision Q11): folder sort orders (natural name / modified time /
// file size, ascending / descending) with the current image kept, size and
// time captured by the directory scan, and Remove (delete to recycle bin).
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/image_list.h"
#include "yaiv/core/utf8.h"

using namespace yaiv::core;

namespace {

std::vector<std::string> Names(const ImageList& list) {
    std::vector<std::string> out;
    for (const std::string& p : list.Paths()) {
        out.emplace_back(FileNamePart(p));
    }
    return out;
}

ImageList Sample() {
    ImageList list;
    list.Assign({"/d/IMG_10.jpg", "/d/IMG_2.jpg", "/d/IMG_1.jpg", "/d/a.png"},
                {ImageFileInfo{300, 40}, ImageFileInfo{100, 10}, ImageFileInfo{300, 30}, ImageFileInfo{50, 20}});
    return list;
}

}  // namespace

TEST_CASE("sort: natural name is the default and ignores the infos") {
    const ImageList list = Sample();
    CHECK(list.GetSortOrder() == SortOrder{});
    CHECK(Names(list) == (std::vector<std::string>{"a.png", "IMG_1.jpg", "IMG_2.jpg", "IMG_10.jpg"}));
    CHECK_EQ(list.CurrentIndex(), 0u);
    REQUIRE(list.Infos().size() == 4);
    CHECK_EQ(list.Infos()[3].size, 300u);  // follows its path
}

TEST_CASE("sort: time / size orders, descending, ties fall back to ascending natural names") {
    ImageList list = Sample();
    CHECK(list.SetSortOrder({SortKey::ModifiedTime, false}));
    CHECK(Names(list) == (std::vector<std::string>{"IMG_2.jpg", "a.png", "IMG_1.jpg", "IMG_10.jpg"}));
    CHECK(list.SetSortOrder({SortKey::ModifiedTime, true}));
    CHECK(Names(list) == (std::vector<std::string>{"IMG_10.jpg", "IMG_1.jpg", "a.png", "IMG_2.jpg"}));
    CHECK(list.SetSortOrder({SortKey::FileSize, false}));
    CHECK(Names(list) == (std::vector<std::string>{"a.png", "IMG_2.jpg", "IMG_1.jpg", "IMG_10.jpg"}));
    CHECK(list.SetSortOrder({SortKey::FileSize, true}));
    // 300-byte tie: IMG_1 before IMG_10 in both directions.
    CHECK(Names(list) == (std::vector<std::string>{"IMG_1.jpg", "IMG_10.jpg", "IMG_2.jpg", "a.png"}));
    CHECK(list.SetSortOrder({SortKey::NaturalName, true}));
    CHECK(Names(list) == (std::vector<std::string>{"IMG_10.jpg", "IMG_2.jpg", "IMG_1.jpg", "a.png"}));
    CHECK(!list.SetSortOrder({SortKey::NaturalName, true}));  // unchanged
    CHECK(SortLess({SortKey::FileSize, true}, "/x/b", {5, 0}, "/x/a", {1, 0}));
    CHECK(!SortLess({SortKey::FileSize, true}, "/x/b", {5, 0}, "/x/b", {5, 0}));  // irreflexive
}

TEST_CASE("sort: the current image stays selected; a new folder starts at the first image of the order") {
    ImageList list = Sample();
    REQUIRE(list.SelectPath("/d/IMG_2.jpg"));
    list.SetSortOrder({SortKey::FileSize, true});
    REQUIRE(list.Current() != nullptr);
    CHECK_EQ(*list.Current(), std::string("/d/IMG_2.jpg"));
    CHECK_EQ(list.CurrentIndex(), 2u);
    // Assign keeps the order setting (persisted preference), selects the first entry.
    list.Assign({"/e/small.jpg", "/e/big.jpg"}, {ImageFileInfo{1, 0}, ImageFileInfo{9, 0}});
    CHECK(Names(list) == (std::vector<std::string>{"big.jpg", "small.jpg"}));
    CHECK_EQ(list.CurrentIndex(), 0u);
    // Paths without infos (legacy Assign) still sort deterministically.
    list.Assign(std::vector<std::string>{"/f/b.jpg", "/f/a.jpg", "/f/a.jpg"});
    CHECK(Names(list) == (std::vector<std::string>{"a.jpg", "b.jpg"}));
}

TEST_CASE("remove: selection moves to the next image, the previous at the end, none when empty") {
    ImageList list = Sample();  // a, IMG_1, IMG_2, IMG_10
    REQUIRE(list.Select(1));
    CHECK(list.Remove(1));
    CHECK_EQ(list.Size(), 3u);
    CHECK_EQ(*list.Current(), std::string("/d/IMG_2.jpg"));
    CHECK_EQ(list.Infos().size(), 3u);
    CHECK(list.Remove(0));  // before the current: index shifts, same image
    CHECK_EQ(*list.Current(), std::string("/d/IMG_2.jpg"));
    CHECK_EQ(list.CurrentIndex(), 0u);
    REQUIRE(list.Select(1));
    CHECK(list.Remove(1));  // last one: falls back to the new last
    CHECK_EQ(*list.Current(), std::string("/d/IMG_2.jpg"));
    CHECK(!list.Remove(5));
    CHECK(list.Remove(0));
    CHECK(list.Empty());
    CHECK(list.Current() == nullptr);
    CHECK(list.Navigate(NavCommand::Next) == NavResult::Empty);
}

TEST_CASE("directory scan: captures size and modified time for every file") {
    yaiv::test::ScopedTempDir dir("sort");
    namespace fs = std::filesystem;
    const auto write = [&](const char* name, std::size_t bytes, int ageSeconds) {
        const fs::path p = dir.Path() / name;
        std::ofstream(p, std::ios::binary) << std::string(bytes, 'x');
        fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::seconds(ageSeconds));
    };
    write("old_big.jpg", 3000, 3600);
    write("new_small.jpg", 10, 60);
    write("mid.jpg", 500, 600);
    const ExtensionFilter filter({"jpg"});
    ScanResult scan = ScanImageTarget(dir.Utf8(), filter);
    REQUIRE(scan.status == ScanStatus::Ok);
    REQUIRE(scan.infos.size() == scan.files.size());
    ImageList list;
    list.SetSortOrder({SortKey::ModifiedTime, true});
    list.Assign(std::move(scan.files), std::move(scan.infos), &filter);
    CHECK(Names(list) == (std::vector<std::string>{"new_small.jpg", "mid.jpg", "old_big.jpg"}));
    list.SetSortOrder({SortKey::FileSize, false});
    CHECK(Names(list) == (std::vector<std::string>{"new_small.jpg", "mid.jpg", "old_big.jpg"}));
    CHECK_EQ(list.Infos()[2].size, 3000u);

    // File target (selected file) also carries its info.
    ScanResult one = ScanImageTarget(dir.Utf8() + "/mid.jpg", filter);
    REQUIRE(one.status == ScanStatus::Ok);
    CHECK_EQ(one.infos.size(), one.files.size());
}

TEST_CASE("directory scan: a casing alias is selected once, distinct files are both preserved") {
    namespace fs = std::filesystem;
    yaiv::test::ScopedTempDir dir("scan-case");
    const auto first = dir.Path() / "IMG_2.jpg";
    const auto second = dir.Path() / "img_2.JPG";
    std::ofstream(first, std::ios::binary) << "first";
    std::ofstream(dir.Path() / "IMG_1.jpg", std::ios::binary) << "other";
    const bool alias = fs::exists(second);
    if (!alias) {
        std::ofstream(second, std::ios::binary) << "second";
    }
    const ExtensionFilter filter({"jpg"});
    auto scan = ScanImageTarget(PathToUtf8(second), filter);
    REQUIRE(scan.status == ScanStatus::Ok);
    REQUIRE(scan.files.size() == (alias ? 2u : 3u));
    REQUIRE(scan.infos.size() == scan.files.size());
    CHECK_EQ(scan.selectedPath, PathToUtf8(alias ? first : second));
    ImageList list;
    list.Assign(std::move(scan.files), std::move(scan.infos), &filter);
    REQUIRE(list.SelectPath(scan.selectedPath));
    CHECK_EQ(*list.Current(), PathToUtf8(alias ? first : second));
    CHECK_EQ(list.Infos()[list.CurrentIndex()].size, alias ? 5u : 6u);
    REQUIRE(list.SelectPath(PathToUtf8(first)));
    CHECK_EQ(*list.Current(), PathToUtf8(first));
}

TEST_CASE("image list: only a fresh scan changes the cache identity") {
    ImageList list = Sample();
    const auto first = list.ScanId();
    CHECK(first != 0);
    list.SetSortOrder({SortKey::FileSize, true});
    REQUIRE(list.Remove(0));
    CHECK_EQ(list.ScanId(), first);
    list.Assign(list.Paths(), list.Infos());  // even identical metadata may hide a replaced file
    CHECK(list.ScanId() != first);
    CHECK(list.ScanId() != Sample().ScanId());
}

YAIV_TEST_MAIN()
