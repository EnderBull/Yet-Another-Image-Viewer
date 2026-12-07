// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/gainmap_encode.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

namespace yaiv::core {

namespace {

constexpr std::size_t kMaxSegmentBody = 65533;
constexpr char kXmpId[] = "http://ns.adobe.com/xap/1.0/";      // + NUL
constexpr char kIsoId[] = "urn:iso:std:iso:ts:21496:-1";       // + NUL
constexpr char kExifId[] = "Exif";                              // + NUL NUL
constexpr std::uint32_t kIsoDenominator = 10'000'000u;
constexpr std::size_t kMpfBodySize = 4 + 82;

std::string FormatFloat(float v) {
    if (!std::isfinite(v)) {
        v = 0.0f;
    }
    std::array<char, 48> buf{};
    const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
    if (ec != std::errc()) {
        return "0";
    }
    return std::string(buf.data(), ptr);
}

void Be16(std::vector<std::uint8_t>& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<std::uint8_t>(v & 0xFF));
}

void Be32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    Be16(b, v >> 16);
    Be16(b, v & 0xFFFF);
}

void PutString(std::vector<std::uint8_t>& b, std::string_view s, bool nul) {
    b.insert(b.end(), s.begin(), s.end());
    if (nul) {
        b.push_back(0);
    }
}

std::int32_t ToFixedSigned(float v) noexcept {
    const double scaled = std::round(static_cast<double>(v) * kIsoDenominator);
    return static_cast<std::int32_t>(std::clamp(scaled, static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                                                static_cast<double>(std::numeric_limits<std::int32_t>::max())));
}

std::uint32_t ToFixedUnsigned(float v) noexcept {
    const double scaled = std::round(static_cast<double>(v) * kIsoDenominator);
    return static_cast<std::uint32_t>(
        std::clamp(scaled, 0.0, static_cast<double>(std::numeric_limits<std::uint32_t>::max())));
}

void PutSigned(std::vector<std::uint8_t>& b, std::int32_t v) {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    Be32(b, u);
}

std::vector<std::uint8_t> XmpBody(const std::string& xmp) {
    std::vector<std::uint8_t> b;
    PutString(b, kXmpId, true);
    PutString(b, xmp, false);
    return b;
}

std::vector<std::uint8_t> IsoBody(const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> b;
    PutString(b, kIsoId, true);
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}

// MPF APP2 body for two images; offsets relative to the MPF TIFF header.
std::vector<std::uint8_t> MpfBody(std::uint32_t primarySize, std::uint32_t gainmapSize, std::uint32_t gainmapOffset) {
    std::vector<std::uint8_t> b;
    PutString(b, "MPF", true);
    b.insert(b.end(), {'M', 'M', 0x00, 0x2A});
    Be32(b, 8);           // first IFD
    Be16(b, 3);           // entry count
    Be16(b, 0xB000);      // MPFVersion
    Be16(b, 7);
    Be32(b, 4);
    b.insert(b.end(), {'0', '1', '0', '0'});
    Be16(b, 0xB001);      // NumberOfImages
    Be16(b, 4);
    Be32(b, 1);
    Be32(b, 2);
    Be16(b, 0xB002);      // MPEntry
    Be16(b, 7);
    Be32(b, 32);
    Be32(b, 50);          // 8 + 2 + 3 * 12 + 4
    Be32(b, 0);           // next IFD
    Be32(b, 0x030000);    // primary: baseline MP primary image, JPEG
    Be32(b, primarySize);
    Be32(b, 0);
    Be16(b, 0);
    Be16(b, 0);
    Be32(b, 0x000000);    // gain map
    Be32(b, gainmapSize);
    Be32(b, gainmapOffset);
    Be16(b, 0);
    Be16(b, 0);
    return b;
}

}  // namespace

GainmapEncodeResult ComputeGainmap(const FloatImage& hdr, const std::uint8_t* sdr, std::size_t sdrStride,
                                   std::uint32_t sdrChannels, const GainmapEncodeOptions& options) {
    GainmapEncodeResult result;
    if (!hdr.Valid() || sdr == nullptr || (sdrChannels != 3 && sdrChannels != 4) ||
        sdrStride < static_cast<std::size_t>(hdr.width) * sdrChannels) {
        return result;
    }
    const std::uint32_t ds = std::clamp<std::uint32_t>(options.downscale, 1, 16);
    const std::uint32_t ch = options.multiChannel ? 3u : 1u;
    const std::uint32_t gw = (hdr.width + ds - 1) / ds;
    const std::uint32_t gh = (hdr.height + ds - 1) / ds;
    const float white = options.sdrWhiteScRgb > 0.0f ? options.sdrWhiteScRgb : 1.0f;
    const float offS = std::max(options.offsetSdr, 1e-6f);
    const float offH = std::max(options.offsetHdr, 1e-6f);
    const float gamma = options.gamma > 0.0f && std::isfinite(options.gamma) ? options.gamma : 1.0f;

    std::array<float, 256> lut{};
    for (std::size_t i = 0; i < 256; ++i) {
        lut[i] = SrgbToLinear(static_cast<float>(i) / 255.0f);
    }

    // Area-averaged log2 boost per gain map pixel.
    std::vector<double> acc(static_cast<std::size_t>(gw) * gh * ch, 0.0);
    std::vector<std::uint32_t> count(static_cast<std::size_t>(gw) * gh, 0);
    for (std::uint32_t y = 0; y < hdr.height; ++y) {
        const float* h = hdr.Row(y);
        const std::uint8_t* s = sdr + static_cast<std::size_t>(y) * sdrStride;
        const std::size_t gy = y / ds;
        for (std::uint32_t x = 0; x < hdr.width; ++x) {
            const float* hp = h + static_cast<std::size_t>(x) * 4u;
            const std::uint8_t* sp = s + static_cast<std::size_t>(x) * sdrChannels;
            const float hr[3] = {std::max(hp[0], 0.0f) / white, std::max(hp[1], 0.0f) / white,
                                 std::max(hp[2], 0.0f) / white};
            const float sr[3] = {lut[sp[0]], lut[sp[1]], lut[sp[2]]};
            const std::size_t gi = gy * gw + x / ds;
            ++count[gi];
            if (ch == 1) {
                const float yh = LuminanceBt709(hr[0], hr[1], hr[2]);
                const float ys = LuminanceBt709(sr[0], sr[1], sr[2]);
                const float boost = (yh + offH) / (ys + offS);
                acc[gi] += std::isfinite(boost) && boost > 0.0f ? std::log2(boost) : 0.0;
            } else {
                for (std::size_t c = 0; c < 3; ++c) {
                    const float boost = (hr[c] + offH) / (sr[c] + offS);
                    acc[gi * 3 + c] += std::isfinite(boost) && boost > 0.0f ? std::log2(boost) : 0.0;
                }
            }
        }
    }
    // Per-channel log2 range (a single channel uses entry 0).
    std::vector<float> logs(acc.size());
    std::array<float, 3> gmin{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                              std::numeric_limits<float>::max()};
    std::array<float, 3> gmax{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                              std::numeric_limits<float>::lowest()};
    for (std::size_t i = 0; i < count.size(); ++i) {
        for (std::size_t c = 0; c < ch; ++c) {
            const float v = count[i] > 0 ? static_cast<float>(acc[i * ch + c] / count[i]) : 0.0f;
            logs[i * ch + c] = v;
            gmin[c] = std::min(gmin[c], v);
            gmax[c] = std::max(gmax[c], v);
        }
    }
    for (std::size_t c = 0; c < 3; ++c) {
        if (c >= ch) {
            gmin[c] = gmin[0];
            gmax[c] = gmax[0];
        }
        if (!(gmax[c] - gmin[c] > 1e-3f)) {
            gmax[c] = gmin[c] + 1e-3f;
        }
    }
    try {
        result.pixels.resize(logs.size());
    } catch (const std::bad_alloc&) {
        return result;
    }
    for (std::size_t i = 0; i < logs.size(); ++i) {
        const std::size_t c = i % ch;
        float v = std::clamp((logs[i] - gmin[c]) / (gmax[c] - gmin[c]), 0.0f, 1.0f);
        if (gamma != 1.0f) {
            v = std::pow(v, gamma);
        }
        result.pixels[i] = static_cast<std::uint8_t>(std::lround(v * 255.0f));
    }
    GainmapMetadata& m = result.metadata;
    m.flavor = GainmapFlavor::UltraHdrXmp;
    m.gainMapMin = gmin;
    m.gainMapMax = gmax;
    m.gamma = {gamma, gamma, gamma};
    m.offsetSdr = {offS, offS, offS};
    m.offsetHdr = {offH, offH, offH};
    m.hdrCapacityMin = std::max(0.0f, std::min({gmin[0], gmin[1], gmin[2]}));
    m.hdrCapacityMax = std::max(std::max({gmax[0], gmax[1], gmax[2]}), m.hdrCapacityMin + 1e-3f);
    m.baseIsHdr = false;
    m.multiChannel = ch == 3;
    m.useBaseColorSpace = true;
    result.width = gw;
    result.height = gh;
    result.channels = ch;
    result.ok = true;
    return result;
}

std::string BuildGainmapXmp(const GainmapMetadata& m) {
    std::string x;
    x += R"(<x:xmpmeta xmlns:x="adobe:ns:meta/" x:xmptk="Yaiv">)";
    x += R"(<rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">)";
    x += R"(<rdf:Description rdf:about="" xmlns:hdrgm="http://ns.adobe.com/hdr-gain-map/1.0/")";
    x += R"( hdrgm:Version="1.0")";
    const auto attr = [&](const char* name, float v) {
        x += " hdrgm:";
        x += name;
        x += "=\"";
        x += FormatFloat(v);
        x += "\"";
    };
    if (!m.multiChannel) {
        attr("GainMapMin", m.gainMapMin[0]);
        attr("GainMapMax", m.gainMapMax[0]);
        attr("Gamma", m.gamma[0]);
        attr("OffsetSDR", m.offsetSdr[0]);
        attr("OffsetHDR", m.offsetHdr[0]);
    }
    attr("HDRCapacityMin", m.hdrCapacityMin);
    attr("HDRCapacityMax", m.hdrCapacityMax);
    x += R"( hdrgm:BaseRenditionIsHDR="False")";
    if (!m.multiChannel) {
        x += "/>";
    } else {
        x += ">";
        const auto seq = [&](const char* name, const std::array<float, 3>& v) {
            x += "<hdrgm:";
            x += name;
            x += "><rdf:Seq>";
            for (float f : v) {
                x += "<rdf:li>" + FormatFloat(f) + "</rdf:li>";
            }
            x += "</rdf:Seq></hdrgm:";
            x += name;
            x += ">";
        };
        seq("GainMapMin", m.gainMapMin);
        seq("GainMapMax", m.gainMapMax);
        seq("Gamma", m.gamma);
        seq("OffsetSDR", m.offsetSdr);
        seq("OffsetHDR", m.offsetHdr);
        x += "</rdf:Description>";
    }
    x += "</rdf:RDF></x:xmpmeta>";
    return x;
}

std::string BuildPrimaryXmp(std::size_t gainmapLength) {
    std::string x;
    x += R"(<x:xmpmeta xmlns:x="adobe:ns:meta/" x:xmptk="Yaiv">)";
    x += R"(<rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">)";
    x += R"(<rdf:Description rdf:about="" xmlns:Container="http://ns.google.com/photos/1.0/container/")";
    x += R"( xmlns:Item="http://ns.google.com/photos/1.0/container/item/")";
    x += R"( xmlns:hdrgm="http://ns.adobe.com/hdr-gain-map/1.0/" hdrgm:Version="1.0">)";
    x += "<Container:Directory><rdf:Seq>";
    x += R"(<rdf:li rdf:parseType="Resource"><Container:Item Item:Semantic="Primary" Item:Mime="image/jpeg"/></rdf:li>)";
    x += R"(<rdf:li rdf:parseType="Resource"><Container:Item Item:Semantic="GainMap" Item:Mime="image/jpeg" Item:Length=")";
    x += std::to_string(gainmapLength);
    x += R"("/></rdf:li>)";
    x += "</rdf:Seq></Container:Directory></rdf:Description></rdf:RDF></x:xmpmeta>";
    return x;
}

std::vector<std::uint8_t> BuildIso21496Payload(const GainmapMetadata& m) {
    std::vector<std::uint8_t> b;
    Be16(b, 0);  // minimum_version
    Be16(b, 0);  // writer_version
    std::uint8_t flags = 0x08;  // common denominator
    if (m.multiChannel) {
        flags |= 0x80;
    }
    if (m.useBaseColorSpace) {
        flags |= 0x40;
    }
    if (m.baseIsHdr) {
        flags |= 0x04;
    }
    b.push_back(flags);
    Be32(b, kIsoDenominator);
    Be32(b, ToFixedUnsigned(m.hdrCapacityMin));
    Be32(b, ToFixedUnsigned(m.hdrCapacityMax));
    const std::size_t channels = m.multiChannel ? 3 : 1;
    for (std::size_t c = 0; c < channels; ++c) {
        PutSigned(b, ToFixedSigned(m.gainMapMin[c]));
        PutSigned(b, ToFixedSigned(m.gainMapMax[c]));
        Be32(b, ToFixedUnsigned(m.gamma[c]));
        PutSigned(b, ToFixedSigned(m.offsetSdr[c]));
        PutSigned(b, ToFixedSigned(m.offsetHdr[c]));
    }
    return b;
}

std::vector<std::uint8_t> InsertJpegSegments(const std::vector<std::uint8_t>& jpeg,
                                             const std::vector<JpegSegment>& segments) {
    if (jpeg.size() < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) {
        return {};
    }
    std::size_t pos = 2;
    // Drop the encoder's own APP0 (JFIF) / APP1 segments.
    while (pos + 4 <= jpeg.size() && jpeg[pos] == 0xFF && (jpeg[pos + 1] == 0xE0 || jpeg[pos + 1] == 0xE1)) {
        const std::size_t len = (static_cast<std::size_t>(jpeg[pos + 2]) << 8) | jpeg[pos + 3];
        if (len < 2 || pos + 2 + len > jpeg.size()) {
            return {};
        }
        pos += 2 + len;
    }
    std::vector<std::uint8_t> out;
    std::size_t total = jpeg.size() - pos + 2;
    for (const JpegSegment& s : segments) {
        if (s.body.size() > kMaxSegmentBody) {
            return {};
        }
        total += s.body.size() + 4;
    }
    out.reserve(total);
    out.push_back(0xFF);
    out.push_back(0xD8);
    for (const JpegSegment& s : segments) {
        out.push_back(0xFF);
        out.push_back(s.marker);
        Be16(out, static_cast<std::uint32_t>(s.body.size() + 2));
        out.insert(out.end(), s.body.begin(), s.body.end());
    }
    out.insert(out.end(), jpeg.begin() + static_cast<std::ptrdiff_t>(pos), jpeg.end());
    return out;
}

std::vector<std::uint8_t> ExifSegmentBody(const std::vector<std::uint8_t>& tiff) {
    std::vector<std::uint8_t> b;
    if (tiff.empty()) {
        return b;
    }
    PutString(b, kExifId, true);
    b.push_back(0);
    b.insert(b.end(), tiff.begin(), tiff.end());
    return b;
}

std::vector<std::uint8_t> AssembleUltraHdrJpeg(const std::vector<std::uint8_t>& primaryJpeg,
                                               const std::vector<std::uint8_t>& gainmapJpeg,
                                               const GainmapMetadata& metadata,
                                               const std::vector<std::uint8_t>& exifTiff) {
    const std::vector<std::uint8_t> gainmap =
        InsertJpegSegments(gainmapJpeg, {JpegSegment{0xE1, XmpBody(BuildGainmapXmp(metadata))},
                                         JpegSegment{0xE2, IsoBody(BuildIso21496Payload(metadata))}});
    if (gainmap.empty() || gainmap.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {};
    }
    std::vector<JpegSegment> segments;
    const std::vector<std::uint8_t> exif = ExifSegmentBody(exifTiff);
    if (!exif.empty() && exif.size() <= kMaxSegmentBody) {
        segments.push_back({0xE1, exif});
    }
    segments.push_back({0xE1, XmpBody(BuildPrimaryXmp(gainmap.size()))});
    segments.push_back({0xE2, IsoBody({0, 0, 0, 0})});
    segments.push_back({0xE2, MpfBody(0, 0, 0)});
    std::size_t mpfSegment = 2;  // after SOI
    for (std::size_t i = 0; i + 1 < segments.size(); ++i) {
        mpfSegment += 4 + segments[i].body.size();
    }
    std::vector<std::uint8_t> primary = InsertJpegSegments(primaryJpeg, segments);
    if (primary.empty() || primary.size() + gainmap.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {};
    }
    // Patch the MPF directory now that every size is known.
    const std::size_t tiffStart = mpfSegment + 4 + 4;  // marker + length, "MPF\0"
    const auto primarySize = static_cast<std::uint32_t>(primary.size());
    const std::vector<std::uint8_t> mpf = MpfBody(primarySize, static_cast<std::uint32_t>(gainmap.size()),
                                                  static_cast<std::uint32_t>(primary.size() - tiffStart));
    if (mpf.size() != kMpfBodySize || mpfSegment + 4 + mpf.size() > primary.size()) {
        return {};
    }
    std::copy(mpf.begin(), mpf.end(), primary.begin() + static_cast<std::ptrdiff_t>(mpfSegment + 4));
    primary.insert(primary.end(), gainmap.begin(), gainmap.end());
    return primary;
}

}  // namespace yaiv::core
