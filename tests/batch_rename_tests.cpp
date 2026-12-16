// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decision Q21): variable-capsule batch rename — template parse /
// serialise, capsule rendering, Windows name sanitising, conflict detection,
// RAW+JPG pairs and the two-phase collision-proof execution with rollback.
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/batch_rename.h"
#include "yaiv/core/utf8.h"

using namespace yaiv::core;
namespace fs = std::filesystem;

namespace {

RenameItem Item(std::string path, std::string companion = {}) {
    RenameItem it;
    it.path = std::move(path);
    it.companionPath = std::move(companion);
    return it;
}

std::vector<RenameToken> Tpl(std::string_view text) {
    const RenameTemplateParse p = ParseRenameTemplate(text);
    return p.ok ? p.tokens : std::vector<RenameToken>{};
}

std::string ReadText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return s;
}

void Write(const fs::path& p, const std::string& text) {
    std::ofstream(p, std::ios::binary) << text;
}

std::set<std::string> Listing(const fs::path& dir) {
    std::set<std::string> names;
    for (const auto& e : fs::directory_iterator(dir)) {
        names.insert(PathToUtf8(e.path().filename()));
    }
    return names;
}

}  // namespace

TEST_CASE("preserve compressed FITS suffix on rename") {
    const RenamePlan plan = PlanBatchRename({Item("/d/M31.FiTs.GZ")}, Tpl("Field"), {"/d/M31.FiTs.GZ"});
    REQUIRE(plan.records.size() == 1);
    CHECK_EQ(plan.records[0].newName, std::string("Field.FiTs.GZ"));
}

TEST_CASE("template: parse capsules with parameters, literals and escaped braces") {
    const RenameTemplateParse p =
        ParseRenameTemplate("Trip_{date:YYYYMMDD,modified}_{seq:digits=4,start=10,step=5}{{x}}{res:\xC3\x97}{camera:fallback=Cam}");
    REQUIRE(p.ok);
    REQUIRE(p.tokens.size() == 7);
    CHECK(p.tokens[0] == RenameToken::Literal("Trip_"));
    CHECK(p.tokens[1].kind == RenameTokenKind::Date);
    CHECK(p.tokens[1].dateFormat == RenameDateFormat::YearMonthDayCompact);
    CHECK(p.tokens[1].source == RenameTimeSource::ModifiedOnly);
    CHECK(p.tokens[2] == RenameToken::Literal("_"));
    CHECK(p.tokens[3].kind == RenameTokenKind::Sequence);
    CHECK_EQ(p.tokens[3].digits, 4);
    CHECK_EQ(p.tokens[3].start, 10);
    CHECK_EQ(p.tokens[3].step, 5);
    CHECK(p.tokens[4] == RenameToken::Literal("{x}"));
    CHECK(p.tokens[5].kind == RenameTokenKind::Resolution);
    CHECK_EQ(p.tokens[5].separator, std::string("\xC3\x97"));
    CHECK(p.tokens[6].kind == RenameTokenKind::Camera);
    CHECK_EQ(p.tokens[6].text, std::string("Cam"));

    // Short forms.
    const auto shortSeq = Tpl("{seq:5}");
    REQUIRE(shortSeq.size() == 1);
    CHECK_EQ(shortSeq[0].digits, 5);
    const auto bare = Tpl("{name}{folder}{format}{time}{seq}");
    REQUIRE(bare.size() == 5);
    CHECK(bare[3].timeFormat == RenameTimeFormat::HourMinuteSecondDash);
    CHECK_EQ(bare[4].digits, 3);
    CHECK_EQ(bare[4].start, 1);
}

TEST_CASE("template: errors report the offending offset") {
    CHECK(!ParseRenameTemplate("a{unknown}").ok);
    CHECK_EQ(ParseRenameTemplate("a{unknown}").errorOffset, 1u);
    CHECK(!ParseRenameTemplate("{seq:9}").ok);       // digits 1..6
    CHECK(!ParseRenameTemplate("{seq:digits=0}").ok);
    CHECK(!ParseRenameTemplate("{date:DD.MM}").ok);
    CHECK(!ParseRenameTemplate("{name:x}").ok);
    CHECK(!ParseRenameTemplate("{res:-}").ok);
    CHECK(!ParseRenameTemplate("open{name").ok);
    CHECK(!ParseRenameTemplate("a}b").ok);
    CHECK_EQ(ParseRenameTemplate("a}b").errorOffset, 1u);
    CHECK(!ParseRenameTemplate("{na{me}").ok);
    CHECK(ParseRenameTemplate("").ok);
}

TEST_CASE("template: serialise -> parse is the identity") {
    std::vector<RenameToken> tokens;
    tokens.push_back(RenameToken::Literal("A{b}_"));
    RenameToken seq = RenameToken::Of(RenameTokenKind::Sequence);
    seq.digits = 6;
    seq.start = -3;
    seq.step = 2;
    tokens.push_back(seq);
    RenameToken date = RenameToken::Of(RenameTokenKind::Date);
    date.dateFormat = RenameDateFormat::YearMonthDayUnderscore;
    tokens.push_back(date);
    RenameToken time = RenameToken::Of(RenameTokenKind::Time);
    time.timeFormat = RenameTimeFormat::HourMinuteSecondCompact;
    time.source = RenameTimeSource::ModifiedOnly;
    tokens.push_back(time);
    RenameToken res = RenameToken::Of(RenameTokenKind::Resolution);
    res.separator = "_";
    tokens.push_back(res);
    RenameToken cam = RenameToken::Of(RenameTokenKind::Camera);
    cam.text = "NoCam";
    tokens.push_back(cam);
    tokens.push_back(RenameToken::Of(RenameTokenKind::OriginalName));
    tokens.push_back(RenameToken::Of(RenameTokenKind::Folder));
    tokens.push_back(RenameToken::Of(RenameTokenKind::Format));
    const std::string text = SerializeRenameTemplate(tokens);
    CHECK_EQ(text, std::string("A{{b}}_{seq:digits=6,start=-3,step=2}{date:YYYY_MM_DD,exif}{time:HHmmss,modified}"
                               "{res:sep=_}{camera:fallback=NoCam}{name}{folder}{format}"));
    const RenameTemplateParse back = ParseRenameTemplate(text);
    REQUIRE(back.ok);
    CHECK(back.tokens == tokens);
}

TEST_CASE("sanitise: illegal characters, trailing dots / spaces, device names") {
    CHECK_EQ(SanitizeFileStem("a<b>c:d\"e/f\\g|h?i*j"), std::string("a_b_c_d_e_f_g_h_i_j"));
    CHECK_EQ(SanitizeFileStem("tab\there"), std::string("tab_here"));
    CHECK_EQ(SanitizeFileStem("  name. . "), std::string("name"));
    CHECK_EQ(SanitizeFileStem("CON"), std::string("CON_"));
    CHECK_EQ(SanitizeFileStem("nul.backup"), std::string("nul_.backup"));
    CHECK_EQ(SanitizeFileStem("com7"), std::string("com7_"));
    CHECK_EQ(SanitizeFileStem("COM0"), std::string("COM0"));
    CHECK_EQ(SanitizeFileStem("CONSOLE"), std::string("CONSOLE"));
    CHECK_EQ(SanitizeFileStem("街拍_01"), std::string("街拍_01"));
    CHECK_EQ(SanitizeFileStem("..."), std::string(""));
}

TEST_CASE("dates: EXIF parsing and civil seconds") {
    const auto t = ParseExifDateTime("2024:05:06 07:08:09");
    REQUIRE(t.has_value());
    CHECK_EQ(t->year, 2024);
    CHECK_EQ(t->month, 5);
    CHECK_EQ(t->second, 9);
    CHECK(ParseExifDateTime("2024-05-06").has_value());
    CHECK(!ParseExifDateTime("0000:00:00 00:00:00").has_value());
    CHECK(!ParseExifDateTime("2024:13:01 00:00:00").has_value());
    CHECK(!ParseExifDateTime("garbage").has_value());
    const CivilTime c = CivilFromSeconds(1'709'210'096);  // 2024-02-29 12:34:56
    CHECK_EQ(c.year, 2024);
    CHECK_EQ(c.month, 2);
    CHECK_EQ(c.day, 29);
    CHECK_EQ(c.hour, 12);
    CHECK_EQ(c.minute, 34);
    CHECK_EQ(c.second, 56);
    const CivilTime before = CivilFromSeconds(-1);
    CHECK_EQ(before.year, 1969);
    CHECK_EQ(before.second, 59);
}

TEST_CASE("render: every capsule kind") {
    RenameItem it = Item("/photos/Tokyo Trip/DSC0042.ARW");
    it.captureTime = CivilTime{2024, 3, 9, 18, 5, 7};
    it.modifiedTime = CivilTime{2025, 1, 2, 3, 4, 5};
    it.camera = " ILCE-7M4 ";
    it.width = 7008;
    it.height = 4672;
    CHECK_EQ(RenderRenameStem(Tpl("{name}"), it, 0), std::string("DSC0042"));
    CHECK_EQ(RenderRenameStem(Tpl("{date}"), it, 0), std::string("2024-03-09"));
    CHECK_EQ(RenderRenameStem(Tpl("{date:YYMMDD}"), it, 0), std::string("240309"));
    CHECK_EQ(RenderRenameStem(Tpl("{date:YYYY_MM_DD,modified}"), it, 0), std::string("2025_01_02"));
    CHECK_EQ(RenderRenameStem(Tpl("{time}"), it, 0), std::string("18-05-07"));
    CHECK_EQ(RenderRenameStem(Tpl("{time:HHmmss,modified}"), it, 0), std::string("030405"));
    CHECK_EQ(RenderRenameStem(Tpl("{camera}"), it, 0), std::string("ILCE-7M4"));
    CHECK_EQ(RenderRenameStem(Tpl("{res}"), it, 0), std::string("7008x4672"));
    CHECK_EQ(RenderRenameStem(Tpl("{res:\xC3\x97}"), it, 0), std::string("7008\xC3\x97" "4672"));
    CHECK_EQ(RenderRenameStem(Tpl("{folder}"), it, 0), std::string("Tokyo Trip"));
    CHECK_EQ(RenderRenameStem(Tpl("{format}"), it, 0), std::string("ARW"));
    CHECK_EQ(RenderRenameStem(Tpl("{seq}"), it, 0), std::string("001"));
    CHECK_EQ(RenderRenameStem(Tpl("{seq:digits=2,start=9,step=3}"), it, 2), std::string("15"));
    CHECK_EQ(RenderRenameStem(Tpl("{seq:digits=3,start=1,step=-1}"), it, 3), std::string("-002"));
    // Missing facts: EXIF falls back to the modified time; unknown camera / size.
    RenameItem bare = Item("C:\\x\\a.png");
    bare.modifiedTime = CivilTime{2020, 12, 31, 23, 59, 58};
    CHECK_EQ(RenderRenameStem(Tpl("{date}_{time}"), bare, 0), std::string("2020-12-31_23-59-58"));
    CHECK_EQ(RenderRenameStem(Tpl("{camera:fallback=Phone}{res}x"), bare, 0), std::string("Phonex"));
    CHECK_EQ(RenderRenameStem(Tpl("{folder}"), bare, 0), std::string("x"));
    CHECK_EQ(RenderRenameStem(Tpl("a:b?"), bare, 0), std::string("a_b_"));
}

TEST_CASE("plan: keeps extensions, pairs share the stem, unchanged items are skipped") {
    const std::vector<RenameItem> items = {Item("/d/IMG_1.ARW", "/d/IMG_1.JPG"), Item("/d/b.png"),
                                           Item("/d/Shot_003.jpg")};
    const RenamePlan plan = PlanBatchRename(items, Tpl("Shot_{seq}"), {"/d/IMG_1.ARW", "/d/IMG_1.JPG", "/d/b.png",
                                                                      "/d/Shot_003.jpg"});
    REQUIRE(plan.records.size() == 3);
    CHECK_EQ(plan.records[0].newName, std::string("Shot_001.ARW"));
    CHECK_EQ(plan.records[0].companionOldName, std::string("IMG_1.JPG"));
    CHECK_EQ(plan.records[0].companionNewName, std::string("Shot_001.JPG"));
    CHECK(plan.records[0].status == RenameStatus::Ok);
    CHECK_EQ(plan.records[1].newName, std::string("Shot_002.png"));
    CHECK(plan.records[2].status == RenameStatus::Unchanged);
    CHECK_EQ(plan.okCount, 2u);
    CHECK_EQ(plan.conflictCount, 0u);
    CHECK(plan.Executable());
    CHECK_EQ(plan.phase1.size(), 3u);  // pair = 2 files
    CHECK_EQ(plan.phase2.size(), 3u);
    for (std::size_t i = 0; i < plan.phase1.size(); ++i) {
        CHECK_EQ(plan.phase1[i].to, plan.phase2[i].from);
        CHECK(plan.phase1[i].to.starts_with("/d/.yaiv-rename-"));
    }
}

TEST_CASE("plan: duplicates in the batch, names taken on disk, invalid names") {
    const std::vector<RenameItem> items = {Item("/d/a.jpg"), Item("/d/b.jpg"), Item("/d/c.png")};
    RenamePlan dup = PlanBatchRename(items, Tpl("same"), {"/d/a.jpg", "/d/b.jpg", "/d/c.png"});
    CHECK(dup.records[0].status == RenameStatus::DuplicateInBatch);
    CHECK(dup.records[1].status == RenameStatus::DuplicateInBatch);
    CHECK(dup.records[2].status == RenameStatus::Ok);  // same.png differs by extension
    CHECK_EQ(dup.conflictCount, 2u);
    CHECK(!dup.Executable());
    CHECK(dup.phase1.empty());

    RenamePlan disk = PlanBatchRename({Item("/d/a.jpg")}, Tpl("Keep"), {"/d/a.jpg", "/D/KEEP.JPG"});
    CHECK(disk.records[0].status == RenameStatus::ExistsOnDisk);  // case-insensitive
    CHECK(!disk.Executable());

    RenamePlan invalid = PlanBatchRename({Item("/d/a.jpg")}, Tpl("..."), {"/d/a.jpg"});
    CHECK(invalid.records[0].status == RenameStatus::InvalidName);
    const std::string longName(300, 'x');
    RenamePlan tooLong = PlanBatchRename({Item("/d/a.jpg")}, Tpl(longName), {"/d/a.jpg"});
    CHECK(tooLong.records[0].status == RenameStatus::InvalidName);

    // Renaming onto an unchanged item's current name is a batch duplicate.
    RenamePlan onto = PlanBatchRename({Item("/d/x.jpg"), Item("/d/y.jpg")}, Tpl("{seq:digits=1,start=1,step=0}"),
                                      {"/d/x.jpg", "/d/y.jpg", "/d/1.jpg"});
    CHECK(onto.records[0].status == RenameStatus::DuplicateInBatch);
}

TEST_CASE("plan: chains are allowed, a blocked item blocks the item waiting for its name") {
    // IMG_1 -> IMG_2, IMG_2 -> IMG_3 : IMG_2 is vacated by the batch.
    const std::vector<RenameItem> chain = {Item("/d/IMG_1.jpg"), Item("/d/IMG_2.jpg")};
    const auto next = Tpl("IMG_{seq:digits=1,start=2,step=1}");
    const RenamePlan plan = PlanBatchRename(chain, next, {"/d/IMG_1.jpg", "/d/IMG_2.jpg"});
    CHECK(plan.records[0].status == RenameStatus::Ok);
    CHECK(plan.records[1].status == RenameStatus::Ok);
    CHECK(plan.Executable());
    // A foreign IMG_3 blocks IMG_2 -> IMG_3, so IMG_2 stays and IMG_1 -> IMG_2 is blocked too.
    const RenamePlan blocked = PlanBatchRename(chain, next, {"/d/IMG_1.jpg", "/d/IMG_2.jpg", "/d/img_3.JPG"});
    CHECK(blocked.records[1].status == RenameStatus::ExistsOnDisk);
    CHECK(blocked.records[0].status == RenameStatus::ExistsOnDisk);
    CHECK_EQ(blocked.conflictCount, 2u);
    // Independent items are not affected by an unrelated conflict.
    const RenamePlan partial = PlanBatchRename({Item("/d/a.jpg"), Item("/d/b.jpg")},
                                               Tpl("{seq:digits=1,start=0,step=1}"),
                                               {"/d/a.jpg", "/d/b.jpg", "/d/1.jpg"});
    CHECK(partial.records[0].status == RenameStatus::Ok);
    CHECK(partial.records[1].status == RenameStatus::ExistsOnDisk);
    CHECK(!partial.Executable());
}

TEST_CASE("execute: real files — cycle swap, pair, case-only rename") {
    yaiv::test::ScopedTempDir dir("rename-exec");
    const fs::path d = dir.Path();
    Write(d / "IMG_1.jpg", "one");
    Write(d / "IMG_2.jpg", "two");
    Write(d / "IMG_3.ARW", "raw3");
    Write(d / "IMG_3.JPG", "jpg3");
    Write(d / "keep.txt", "foreign");
    const std::string base = dir.Utf8() + "/";
    // Reversed sequence 2, 1, 0: swaps IMG_1 <-> IMG_2 (a cycle) and renames the pair to IMG_0.
    const std::vector<RenameItem> items = {Item(base + "IMG_1.jpg"), Item(base + "IMG_2.jpg"),
                                           Item(base + "IMG_3.ARW", base + "IMG_3.JPG")};
    std::vector<std::string> existing;
    for (const auto& name : Listing(d)) existing.push_back(base + name);
    const RenamePlan plan = PlanBatchRename(items, Tpl("IMG_{seq:digits=1,start=2,step=-1}"), existing, 42);
    REQUIRE(plan.Executable());
    const RenameExecution run = ExecuteRenamePlan(plan, PortableMoveNoReplace);
    CHECK(run.ok);
    CHECK_EQ(run.completed, 4u);
    CHECK_EQ(ReadText(d / "IMG_2.jpg"), std::string("one"));
    CHECK_EQ(ReadText(d / "IMG_1.jpg"), std::string("two"));
    CHECK_EQ(ReadText(d / "IMG_0.ARW"), std::string("raw3"));
    CHECK_EQ(ReadText(d / "IMG_0.JPG"), std::string("jpg3"));
    CHECK((Listing(d) == std::set<std::string>{"IMG_0.ARW", "IMG_0.JPG", "IMG_1.jpg", "IMG_2.jpg", "keep.txt"}));

    // Case-only rename goes through the temporary name as well.
    const RenamePlan caseOnly = PlanBatchRename({Item(base + "keep.txt")}, Tpl("KEEP"), {base + "keep.txt"});
    REQUIRE(caseOnly.Executable());
    CHECK(ExecuteRenamePlan(caseOnly, PortableMoveNoReplace).ok);
    CHECK(Listing(d).contains("KEEP.txt"));
    CHECK(!PortableMoveNoReplace(base + "IMG_1.jpg", base + "IMG_2.jpg"));  // never replaces
}

TEST_CASE("execute: failures roll every completed step back") {
    const std::vector<RenameItem> items = {Item("/d/a.jpg"), Item("/d/b.jpg"), Item("/d/c.jpg")};
    const RenamePlan plan = PlanBatchRename(items, Tpl("n{seq}"), {"/d/a.jpg", "/d/b.jpg", "/d/c.jpg"});
    REQUIRE(plan.Executable());
    for (std::size_t failAt = 0; failAt < plan.phase1.size() + plan.phase2.size(); ++failAt) {
        std::set<std::string> files = {"/d/a.jpg", "/d/b.jpg", "/d/c.jpg"};
        std::size_t calls = 0;
        bool rollingBack = false;
        auto move = [&](const std::string& from, const std::string& to) {
            if (!rollingBack && calls++ == failAt) {
                rollingBack = true;
                return false;
            }
            if (!files.contains(from) || files.contains(to)) {
                return false;
            }
            files.erase(from);
            files.insert(to);
            return true;
        };
        const RenameExecution run = ExecuteRenamePlan(plan, move);
        CHECK(!run.ok);
        CHECK(run.rolledBack);
        CHECK_EQ(run.failedStep, failAt);
        CHECK((files == std::set<std::string>{"/d/a.jpg", "/d/b.jpg", "/d/c.jpg"}));
    }
    RenamePlan empty;
    CHECK(!ExecuteRenamePlan(empty, PortableMoveNoReplace).ok);
}

TEST_CASE("Windows reserves COM and LPT with superscript digits") {
    CHECK_EQ(SanitizeFileStem("COM\xC2\xB9"), std::string("COM\xC2\xB9_"));
    CHECK_EQ(SanitizeFileStem("lpt\xC2\xB2.backup"), std::string("lpt\xC2\xB2_.backup"));
}

TEST_CASE("execute: reports files left at temporary and final names after rollback failures") {
    const std::vector<RenameItem> items = {Item("/d/a.jpg"), Item("/d/b.jpg"), Item("/d/c.jpg")};
    const RenamePlan plan = PlanBatchRename(items, Tpl("n{seq}"), {"/d/a.jpg", "/d/b.jpg", "/d/c.jpg"});
    REQUIRE(plan.Executable());
    const auto& first = plan.phase1;
    const auto& second = plan.phase2;
    const auto run = ExecuteRenamePlan(plan, [&](const std::string& from, const std::string& to) {
        return !(from == first[2].to && to == second[2].to) &&
               !(from == second[0].to && to == first[0].to) &&
               !(from == first[1].to && to == first[1].from);
    });
    CHECK(!run.ok);
    CHECK(!run.rolledBack);
    REQUIRE(run.unrecovered.size() == 2);
    CHECK_EQ(run.unrecovered[0].currentPath, second[0].to);
    CHECK_EQ(run.unrecovered[0].originalPath, first[0].from);
    CHECK_EQ(run.unrecovered[1].currentPath, first[1].to);
    CHECK_EQ(run.unrecovered[1].originalPath, first[1].from);
}

YAIV_TEST_MAIN()
