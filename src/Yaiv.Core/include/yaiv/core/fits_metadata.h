// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 4 (decision Q12): zero-dependency FITS header reader for the info
// drawer's astronomy section.
//
// Reads 2880-byte header blocks of 80-character cards ("KEYWORD = value /
// comment") until END, without touching the data unit. Values: quoted strings
// ('' escapes a quote, trailing blanks dropped), logical T / F, integers and
// reals (also Fortran 'D' exponents). When the primary HDU holds no image
// (NAXIS = 0) the first extension header is read as well and its keys fill in
// what the primary header did not define. Block count, card count and string
// lengths are capped.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "yaiv/core/raw_preview_extractor.h"

namespace yaiv::core {

struct FitsCard {
    std::string keyword;  // upper case, trimmed ("CCD-TEMP", "DATE-OBS", ...)
    std::string value;    // string values unquoted; numbers / logicals as written
    std::string comment;
    bool isString = false;
};

struct FitsHeader {
    bool valid = false;  // starts with SIMPLE = T and END was found
    std::vector<FitsCard> cards;

    const FitsCard* Find(std::string_view keyword) const noexcept;
    std::optional<std::string> Text(std::string_view keyword) const;
    std::optional<double> Number(std::string_view keyword) const;
};

// Parses one 80-byte card. nullopt for blank / COMMENT / HISTORY / malformed cards.
std::optional<FitsCard> ParseFitsCard(std::string_view card);

// `maxBlocks` bounds the bytes read per header (36 cards per block).
FitsHeader ReadFitsHeader(IByteSource& source, std::uint32_t maxBlocks = 200);
FitsHeader ParseFitsHeader(const std::uint8_t* data, std::size_t size, std::uint32_t maxBlocks = 200);

// Display-ready summary of the common astrophotography keywords (empty = absent).
struct FitsSummary {
    std::string object;
    std::string telescope;
    std::string instrument;
    std::string exposure;      // "300 s"   (EXPTIME / EXPOSURE)
    std::string filter;
    std::string gain;
    std::string offset;
    std::string ccdTemperature;  // "-10.0 °C"
    std::string setTemperature;
    std::string dateObs;       // "2024-01-15 21:03:07" (T replaced, fraction kept)
    std::string bayerPattern;  // "RGGB"
    std::string bitpix;        // BITPIX as written: "8", "16", "32", "64", "-32", "-64"
    std::string dimensions;    // "6248 × 4176" or "6248 × 4176 × 3"
    std::string binning;       // "2 × 2"
    std::string focalLength;   // "800 mm"
    std::string rightAscension;  // "05h 35m 17.3s"
    std::string declination;     // "-05° 23′ 28″"
    int bitsPerSample = 0;     // |BITPIX|
    bool floatingPoint = false;
};

FitsSummary SummarizeFits(const FitsHeader& header);

// Right ascension in degrees -> "05h 35m 17.3s"; declination in degrees ->
// "-05° 23′ 28″". Sexagesimal text ("05 35 17.3", "05:35:17.3") is normalised.
std::string FormatRightAscension(double degrees);
std::string FormatDeclination(double degrees);
std::string FormatSexagesimal(std::string_view text, bool rightAscension);

}  // namespace yaiv::core
