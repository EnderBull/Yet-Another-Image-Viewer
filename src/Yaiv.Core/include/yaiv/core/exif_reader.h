// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4 (decision Q12): zero-dependency EXIF reader for the info drawer.
//
// Parses TIFF-structured EXIF blocks (IFD0 -> Exif IFD / GPS IFD) through an
// IByteSource, so the IFDs of a multi-GB TIFF / RAW file are reached with a few
// small random reads instead of loading the file. The container walkers that
// locate the block (JPEG APP1, PNG eXIf, WebP EXIF, HEIF / AVIF Exif item,
// JPEG XL Exif box, CR3 CMT1/CMT2/CMT4, RAF embedded JPEG, PSD 0x0422, TIFF /
// DNG / NEF / CR2 / ARW / ORF / RW2 IFD0) live in image_metadata.cpp.
//
// Every offset / count read from the file is bounds checked against the block
// limit (overflow safe); IFD recursion, entry counts and string lengths are
// capped. Byte orders II / MM; magic 42 (TIFF), 0x4F52 / 0x5352 (Olympus ORF),
// 0x55 (Panasonic RW2).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "yaiv/core/raw_preview_extractor.h"

namespace yaiv::core {

struct ExifData {
    bool present = false;  // at least one IFD was parsed

    std::string make;
    std::string model;
    std::string lensMake;
    std::string lensModel;
    std::string software;
    std::string dateTimeOriginal;  // as stored, "YYYY:MM:DD HH:MM:SS" (DateTime as fallback)
    std::string offsetTimeOriginal;  // "+08:00" when present

    std::optional<double> exposureTime;   // seconds
    std::optional<double> fNumber;
    std::optional<double> focalLength;    // mm
    std::optional<double> focalLength35;  // mm (35 mm equivalent)
    std::optional<double> exposureBias;   // EV
    std::optional<std::uint32_t> iso;
    std::optional<std::uint16_t> exposureProgram;  // EXIF code
    std::optional<std::uint16_t> meteringMode;     // EXIF code
    std::optional<std::uint16_t> whiteBalance;     // 0 auto, 1 manual
    std::optional<std::uint16_t> flash;            // EXIF bit field
    int orientation = 0;                           // 1..8, 0 = none

    std::optional<double> gpsLatitude;   // signed degrees (S < 0)
    std::optional<double> gpsLongitude;  // signed degrees (W < 0)
    std::optional<double> gpsAltitude;   // metres (below sea level < 0)

    // Image-structure facts of IFD0 (meaningful for plain TIFF files only).
    std::uint16_t bitsPerSample = 0;
    std::uint16_t sampleFormat = 0;      // 3 = IEEE float
    std::uint64_t iccOffset = 0;         // absolute offset of the ICC profile (tag 34675), 0 = none
    std::uint32_t iccLength = 0;
};

// Which kind of IFD the first IFD of a block is. CR3 stores the Exif IFD (CMT2)
// and the GPS IFD (CMT4) as the first IFD of separate TIFF blocks.
enum class ExifIfdKind : std::uint8_t {
    Primary = 0,  // IFD0: follows the Exif / GPS pointers
    Exif = 1,
    Gps = 2,
};

// Parses the TIFF block at [tiffOffset, tiffOffset + tiffLength) of `source`
// (offsets inside the block are relative to tiffOffset) and merges the fields
// into `into` (fields already set are kept). Returns false when the block is
// not a TIFF structure.
bool ParseExifTiff(IByteSource& source, std::uint64_t tiffOffset, std::uint64_t tiffLength, ExifData& into,
                   ExifIfdKind firstIfd = ExifIfdKind::Primary);

// In-memory convenience; also accepts a leading "Exif\0\0".
ExifData ParseExifBlock(const std::uint8_t* data, std::size_t size);

// ---- display formatting (invariant, language neutral) ---------------------------

// Locale independent fixed notation with at most `maxDecimals` decimals and the
// trailing zeros removed: 2.50 -> "2.5", 3.0 -> "3", -0.0 -> "0".
std::string FormatTrimmedDecimal(double value, int maxDecimals);

// 1/250 s, 1/3 s, 0.8 s, 2.5 s, 15 s, 30 s
std::string FormatExposureTime(double seconds);
// f/2.8, f/8, f/1.4
std::string FormatFNumber(double fNumber);
// 35 mm, 4.3 mm
std::string FormatFocalLength(double millimetres);
// +0.3 EV, -1 EV, 0 EV
std::string FormatExposureBias(double ev);
// 31.230416° N / 121.473701° E
std::string FormatGpsCoordinate(double degrees, bool latitude);
// "2024:05:01 12:34:56" -> "2024-05-01 12:34:56" (other text returned trimmed)
std::string FormatExifDateTime(std::string_view exifDateTime);

// Stable language-neutral tokens for the enumerations (C# maps them to labels).
const char* ExifWhiteBalanceToken(std::uint16_t value) noexcept;    // "auto" / "manual"
const char* ExifMeteringToken(std::uint16_t value) noexcept;        // "average", "center", "spot", ...
const char* ExifExposureProgramToken(std::uint16_t value) noexcept; // "manual", "program", "aperture", ...
const char* ExifFlashToken(std::uint16_t value) noexcept;           // "fired" / "off"

}  // namespace yaiv::core
