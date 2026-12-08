// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decision Q21): variable-capsule batch rename.
//
//   - RenameToken: structured "capsules" (literal text, original name,
//     zero-padded sequence, date, time, camera, resolution, folder, format)
//     with editable parameters; serialised as a template string such as
//     "Street_{date:YYYY-MM-DD}_{seq:digits=3,start=1,step=1}" ("{{" / "}}"
//     are literal braces);
//   - SanitizeFileStem: Windows-safe names (<>:"/\|?* and control characters
//     -> '_', no trailing dots / spaces, reserved device names escaped);
//   - PlanBatchRename: the new name of every item (each file keeps its own
//     extension; both files of a RAW+JPG pair get the same new stem), the
//     per-item status, and a two-phase collision-proof plan (every source is
//     first moved to a unique temporary name in its folder, then to its final
//     name), so chains and cycles such as IMG_1 -> IMG_2, IMG_2 -> IMG_1 work;
//   - ExecuteRenamePlan: runs the plan through a caller supplied "move without
//     replacing" primitive and rolls every completed step back on failure.
// Pure C++20.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace yaiv::core {

enum class RenameTokenKind : std::int32_t {
    Literal = 0,
    OriginalName = 1,  // {name}
    Sequence = 2,      // {seq}
    Date = 3,          // {date}
    Time = 4,          // {time}
    Camera = 5,        // {camera}
    Resolution = 6,    // {res}
    Folder = 7,        // {folder}
    Format = 8,        // {format}
};

enum class RenameDateFormat : std::int32_t {
    YearMonthDayDash = 0,        // YYYY-MM-DD
    YearMonthDayCompact = 1,     // YYYYMMDD
    ShortYearMonthDay = 2,       // YYMMDD
    YearMonthDayUnderscore = 3,  // YYYY_MM_DD
};

enum class RenameTimeFormat : std::int32_t {
    HourMinuteSecondDash = 0,  // HH-mm-ss
    HourMinuteSecondCompact = 1,  // HHmmss
};

enum class RenameTimeSource : std::int32_t {
    ExifOrModified = 0,  // capture time (EXIF DateTimeOriginal), else the file's modified time
    ModifiedOnly = 1,
};

struct RenameToken {
    RenameTokenKind kind = RenameTokenKind::Literal;
    std::string text;                 // Literal: the text; Camera: fallback when unknown
    std::int32_t digits = 3;          // Sequence: zero padding 1..6
    std::int64_t start = 1;           // Sequence
    std::int64_t step = 1;            // Sequence
    RenameDateFormat dateFormat = RenameDateFormat::YearMonthDayDash;
    RenameTimeFormat timeFormat = RenameTimeFormat::HourMinuteSecondDash;
    RenameTimeSource source = RenameTimeSource::ExifOrModified;  // Date / Time
    std::string separator = "x";      // Resolution: "x", "×" or "_"

    static RenameToken Literal(std::string text);
    static RenameToken Of(RenameTokenKind kind);
    friend bool operator==(const RenameToken&, const RenameToken&) = default;
};

// Canonical template text (parameters always written out, defaults included).
std::string SerializeRenameTemplate(const std::vector<RenameToken>& tokens);

struct RenameTemplateParse {
    std::vector<RenameToken> tokens;
    bool ok = false;
    std::size_t errorOffset = 0;  // byte offset of the first problem when !ok
};
// Accepts the canonical form and short forms: {seq:3}, {date:YYYYMMDD,modified},
// {time:HHmmss}, {res:×}, {camera:fallback=Unknown}. Adjacent literals merge.
RenameTemplateParse ParseRenameTemplate(std::string_view text);

// Windows-safe file stem (no extension). May return an empty string.
std::string SanitizeFileStem(std::string_view stem);

// A wall-clock (local) date + time, already in the photographer's time zone.
struct CivilTime {
    std::int32_t year = 0;
    std::int32_t month = 0;   // 1..12
    std::int32_t day = 0;     // 1..31
    std::int32_t hour = 0;
    std::int32_t minute = 0;
    std::int32_t second = 0;
    bool Valid() const noexcept;
};
// "YYYY:MM:DD HH:MM:SS" (EXIF; '-' separators accepted too).
std::optional<CivilTime> ParseExifDateTime(std::string_view text);
// Seconds since 1970-01-01 00:00:00 of the same wall clock (no time zone).
CivilTime CivilFromSeconds(std::int64_t civilSeconds) noexcept;

struct RenameItem {
    std::string path;            // primary file (UTF-8, absolute)
    std::string companionPath;   // RAW+JPG pair: the JPEG (same folder), empty otherwise
    std::optional<CivilTime> captureTime;   // EXIF DateTimeOriginal
    std::optional<CivilTime> modifiedTime;  // file modified time, local wall clock
    std::string camera;          // EXIF model ("ILCE-7M4"), may be empty
    std::uint32_t width = 0;     // pixels, 0 = unknown
    std::uint32_t height = 0;
};

enum class RenameStatus : std::int32_t {
    Ok = 0,
    Unchanged = 1,         // the new name equals the current one (skipped)
    DuplicateInBatch = 2,  // two items would get the same name
    ExistsOnDisk = 3,      // another file (not part of the batch) already has the name
    InvalidName = 4,       // empty / too long after sanitising
};

struct RenameRecord {
    std::string oldName;           // file name of the primary, with extension
    std::string newName;
    std::string companionOldName;  // pair only
    std::string companionNewName;
    RenameStatus status = RenameStatus::Ok;
};

struct RenameStep {
    std::string from;  // UTF-8 absolute paths
    std::string to;
};

struct RenamePlan {
    std::vector<RenameRecord> records;  // parallel to the items
    std::size_t okCount = 0;
    std::size_t conflictCount = 0;      // DuplicateInBatch + ExistsOnDisk + InvalidName
    // Executed only when conflictCount == 0: every Ok file moves to a temporary
    // name (phase 1), then from there to its final name (phase 2).
    std::vector<RenameStep> phase1;
    std::vector<RenameStep> phase2;
    bool Executable() const noexcept { return conflictCount == 0 && !phase1.empty(); }
};

// The rendered new stem of item `index` (sanitised; before conflict checks).
std::string RenderRenameStem(const std::vector<RenameToken>& tokens, const RenameItem& item, std::size_t index);

// `existingPaths`: every file currently in the affected folders (UTF-8, any
// case / separator); used for ExistsOnDisk. `tmpTag` makes the temporary names
// unique per run (e.g. a random number).
RenamePlan PlanBatchRename(const std::vector<RenameItem>& items, const std::vector<RenameToken>& tokens,
                           const std::vector<std::string>& existingPaths, std::uint64_t tmpTag = 0);

// Moves `from` to `to`; must fail (return false) when `to` exists.
using RenameMoveFn = std::function<bool(const std::string& from, const std::string& to)>;

struct RenameRecovery {
    std::string currentPath;
    std::string originalPath;
};

struct RenameExecution {
    bool ok = false;
    std::size_t completed = 0;      // files at their final name (== phase2.size() on success)
    std::size_t failedStep = 0;     // index into phase1 + phase2 of the failing step
    bool rolledBack = false;        // every completed step was undone
    std::string failedFrom;
    std::string failedTo;
    std::vector<RenameRecovery> unrecovered;
};

RenameExecution ExecuteRenamePlan(const RenamePlan& plan, const RenameMoveFn& move);

// Portable "move without replacing" (std::filesystem; checks the target first).
bool PortableMoveNoReplace(const std::string& from, const std::string& to);

}  // namespace yaiv::core
