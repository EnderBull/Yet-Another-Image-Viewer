// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/gainmap.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <thread>
#include <system_error>

#include "yaiv/core/pixel_convert.h"

namespace yaiv::core {

namespace {

constexpr std::string_view kHdrgmNs = "http://ns.adobe.com/hdr-gain-map/1.0/";
constexpr std::string_view kContainerNs = "http://ns.google.com/photos/1.0/container/";
constexpr std::string_view kItemNs = "http://ns.google.com/photos/1.0/container/item/";
constexpr std::string_view kAppleAuxGainmap = "urn:com:apple:photo:2020:aux:hdrgainmap";
constexpr std::string_view kAppleGainmapNs = "http://ns.apple.com/HDRGainMap/1.0/";
// Gain map JPEGs searched after the primary EOI (Ultra HDR without MPF).
constexpr std::size_t kTrailerSearchBytes = 1u << 20;

bool IsSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool IsNameChar(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
           c == '.' || c == ':';
}

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && IsSpace(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && IsSpace(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

// Prefix bound to `uri` by an xmlns declaration, or `fallback`.
std::string NamespacePrefix(std::string_view xmp, std::string_view uri, std::string_view fallback) {
    std::size_t pos = 0;
    while ((pos = xmp.find("xmlns:", pos)) != std::string_view::npos) {
        pos += 6;
        const std::size_t eq = xmp.find('=', pos);
        if (eq == std::string_view::npos || eq + 1 >= xmp.size()) {
            break;
        }
        const std::string_view prefix = Trim(xmp.substr(pos, eq - pos));
        std::size_t q = eq + 1;
        while (q < xmp.size() && IsSpace(xmp[q])) {
            ++q;
        }
        if (q >= xmp.size() || (xmp[q] != '"' && xmp[q] != '\'')) {
            continue;
        }
        const char quote = xmp[q];
        const std::size_t end = xmp.find(quote, q + 1);
        if (end == std::string_view::npos) {
            break;
        }
        if (xmp.substr(q + 1, end - q - 1) == uri) {
            return std::string(prefix);
        }
        pos = end;
    }
    return std::string(fallback);
}

// Values of an XMP property written as an attribute (q:name="v"), a simple
// element (<q:name>v</q:name>) or an rdf:Seq / rdf:Bag of rdf:li values.
std::vector<std::string> XmpValues(std::string_view xmp, std::string_view qname) {
    std::vector<std::string> values;
    std::size_t from = 0;
    while (from < xmp.size()) {
        const std::size_t p = xmp.find(qname, from);
        if (p == std::string_view::npos) {
            break;
        }
        from = p + qname.size();
        const std::size_t after = p + qname.size();
        if (after >= xmp.size() || IsNameChar(xmp[after]) || p == 0) {
            continue;
        }
        const char prev = xmp[p - 1];
        if (prev == '<') {
            const std::size_t gt = xmp.find('>', after);
            if (gt == std::string_view::npos) {
                break;
            }
            if (xmp[gt - 1] == '/') {
                continue;  // <q:name/> carries attributes, not a value
            }
            const std::string close = "</" + std::string(qname);
            const std::size_t end = xmp.find(close, gt + 1);
            if (end == std::string_view::npos) {
                break;
            }
            const std::string_view content = xmp.substr(gt + 1, end - gt - 1);
            std::size_t li = 0;
            bool list = false;
            while ((li = content.find("<rdf:li", li)) != std::string_view::npos) {
                list = true;
                const std::size_t liGt = content.find('>', li);
                const std::size_t liEnd = content.find("</rdf:li>", li);
                if (liGt == std::string_view::npos || liEnd == std::string_view::npos || liEnd < liGt) {
                    break;
                }
                values.emplace_back(Trim(content.substr(liGt + 1, liEnd - liGt - 1)));
                li = liEnd + 9;
            }
            if (!list) {
                values.emplace_back(Trim(content));
            }
            return values;
        }
        if (IsSpace(prev)) {
            std::size_t q = after;
            while (q < xmp.size() && IsSpace(xmp[q])) {
                ++q;
            }
            if (q >= xmp.size() || xmp[q] != '=') {
                continue;
            }
            ++q;
            while (q < xmp.size() && IsSpace(xmp[q])) {
                ++q;
            }
            if (q >= xmp.size() || (xmp[q] != '"' && xmp[q] != '\'')) {
                continue;
            }
            const char quote = xmp[q];
            const std::size_t end = xmp.find(quote, q + 1);
            if (end == std::string_view::npos) {
                break;
            }
            values.emplace_back(Trim(xmp.substr(q + 1, end - q - 1)));
            return values;
        }
    }
    return values;
}

std::optional<float> ToFloat(std::string_view s) noexcept {
    s = Trim(s);
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
    }
    float v = 0.0f;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || ptr == s.data() || !std::isfinite(v)) {
        return std::nullopt;
    }
    return v;
}

// Fills `out` from 1 or 3 values; false when missing / malformed.
bool ReadChannels(std::string_view xmp, const std::string& qname, std::array<float, 3>& out) {
    const std::vector<std::string> v = XmpValues(xmp, qname);
    if (v.empty()) {
        return false;
    }
    std::array<float, 3> parsed{};
    const std::size_t n = v.size() >= 3 ? 3 : 1;
    for (std::size_t i = 0; i < n; ++i) {
        const std::optional<float> f = ToFloat(v[i]);
        if (!f) {
            return false;
        }
        parsed[i] = *f;
    }
    if (n == 1) {
        parsed[1] = parsed[2] = parsed[0];
    }
    out = parsed;
    return true;
}

std::optional<float> ReadScalar(std::string_view xmp, const std::string& qname) {
    const std::vector<std::string> v = XmpValues(xmp, qname);
    return v.empty() ? std::nullopt : ToFloat(v.front());
}

bool ReadBool(std::string_view xmp, const std::string& qname) {
    const std::vector<std::string> v = XmpValues(xmp, qname);
    return !v.empty() && (v.front() == "True" || v.front() == "true" || v.front() == "1");
}

class BeReader {
public:
    BeReader(const std::uint8_t* d, std::size_t n) noexcept : d_(d), n_(n) {}
    bool U8(std::uint8_t& v) noexcept {
        if (pos_ + 1 > n_) return false;
        v = d_[pos_++];
        return true;
    }
    bool U16(std::uint16_t& v) noexcept {
        if (pos_ + 2 > n_) return false;
        v = static_cast<std::uint16_t>((d_[pos_] << 8) | d_[pos_ + 1]);
        pos_ += 2;
        return true;
    }
    bool U32(std::uint32_t& v) noexcept {
        if (pos_ + 4 > n_) return false;
        v = (static_cast<std::uint32_t>(d_[pos_]) << 24) | (static_cast<std::uint32_t>(d_[pos_ + 1]) << 16) |
            (static_cast<std::uint32_t>(d_[pos_ + 2]) << 8) | static_cast<std::uint32_t>(d_[pos_ + 3]);
        pos_ += 4;
        return true;
    }
    bool S32(std::int32_t& v) noexcept {
        std::uint32_t u = 0;
        if (!U32(u)) return false;
        std::memcpy(&v, &u, sizeof(v));
        return true;
    }

private:
    const std::uint8_t* d_;
    std::size_t n_;
    std::size_t pos_ = 0;
};

bool Fraction(double numerator, std::uint32_t denominator, float& out) noexcept {
    if (denominator == 0) {
        return false;
    }
    out = static_cast<float>(numerator / denominator);
    return std::isfinite(out);
}

struct ContainerItem {
    std::string semantic;
    std::uint64_t length = 0;
    std::uint64_t padding = 0;
};

std::optional<std::string> AttributeIn(std::string_view tag, const std::string& qname) {
    const std::vector<std::string> v = XmpValues(tag, qname);
    if (v.empty()) {
        return std::nullopt;
    }
    return v.front();
}

std::uint64_t ToU64(const std::optional<std::string>& s) noexcept {
    if (!s) {
        return 0;
    }
    std::uint64_t v = 0;
    const std::string_view t = Trim(*s);
    const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
    return ec == std::errc() && ptr != t.data() ? v : 0;
}

std::vector<ContainerItem> ParseContainerItems(std::string_view xmp) {
    std::vector<ContainerItem> items;
    const std::string container = NamespacePrefix(xmp, kContainerNs, "Container");
    const std::string item = NamespacePrefix(xmp, kItemNs, "Item");
    const std::string open = "<" + container + ":Item";
    std::size_t pos = 0;
    while (items.size() < 64 && (pos = xmp.find(open, pos)) != std::string_view::npos) {
        const std::size_t end = xmp.find('>', pos);
        if (end == std::string_view::npos) {
            break;
        }
        // Prefix with a space so attribute lookup sees a separator.
        const std::string tag = " " + std::string(xmp.substr(pos + open.size(), end - pos - open.size()));
        ContainerItem it;
        it.semantic = AttributeIn(tag, item + ":Semantic").value_or("");
        it.length = ToU64(AttributeIn(tag, item + ":Length"));
        it.padding = ToU64(AttributeIn(tag, item + ":Padding"));
        items.push_back(std::move(it));
        pos = end;
    }
    return items;
}

std::optional<GainmapSource> TryCandidate(const std::uint8_t* data, std::size_t size, std::size_t offset,
                                          std::size_t length, const JpegMetadata& primary) {
    if (offset == 0 || offset >= size || length < 4 || length > size - offset || data[offset] != 0xFF ||
        data[offset + 1] != 0xD8) {
        return std::nullopt;
    }
    GainmapSource src;
    src.offset = offset;
    src.length = length;
    src.image = ParseJpegMetadata(data + offset, length);
    if (!src.image.valid) {
        return std::nullopt;
    }
    std::optional<GainmapMetadata> meta = ParseIso21496Metadata(src.image.iso21496.data(), src.image.iso21496.size());
    if (!meta) {
        meta = ParseHdrgmXmp(src.image.xmp);
    }
    if (!meta) {
        meta = ParseHdrgmXmp(primary.xmp);
    }
    if (!meta) {
        meta = ParseAppleGainmapXmp(src.image.xmp);
    }
    if (!meta || meta->baseIsHdr) {
        return std::nullopt;
    }
    src.metadata = *meta;
    return src;
}

float Bilerp(float a, float b, float c, float d, float fx, float fy) noexcept {
    const float top = a + (b - a) * fx;
    const float bottom = c + (d - c) * fx;
    return top + (bottom - top) * fy;
}

struct Axis {
    std::uint32_t i0;
    std::uint32_t i1;
    float f;
};

Axis MapAxis(std::uint32_t dst, std::uint32_t dstSize, std::uint32_t srcSize) noexcept {
    const double s = (dst + 0.5) * static_cast<double>(srcSize) / dstSize - 0.5;
    if (s <= 0.0) {
        return {0, 0, 0.0f};
    }
    const auto i0 = static_cast<std::uint32_t>(s);
    if (i0 >= srcSize - 1) {
        return {srcSize - 1, srcSize - 1, 0.0f};
    }
    return {i0, i0 + 1, static_cast<float>(s - i0)};
}

}  // namespace

// ---- metadata ------------------------------------------------------------------------

std::optional<GainmapMetadata> ParseHdrgmXmp(std::string_view xmp) {
    if (xmp.empty()) {
        return std::nullopt;
    }
    const std::string p = NamespacePrefix(xmp, kHdrgmNs, "hdrgm") + ":";
    if (XmpValues(xmp, p + "Version").empty()) {
        return std::nullopt;
    }
    GainmapMetadata m;
    m.flavor = GainmapFlavor::UltraHdrXmp;
    if (!ReadChannels(xmp, p + "GainMapMax", m.gainMapMax)) {
        return std::nullopt;
    }
    const std::optional<float> capMax = ReadScalar(xmp, p + "HDRCapacityMax");
    if (!capMax) {
        return std::nullopt;
    }
    m.hdrCapacityMax = *capMax;
    ReadChannels(xmp, p + "GainMapMin", m.gainMapMin);
    ReadChannels(xmp, p + "Gamma", m.gamma);
    ReadChannels(xmp, p + "OffsetSDR", m.offsetSdr);
    ReadChannels(xmp, p + "OffsetHDR", m.offsetHdr);
    m.hdrCapacityMin = ReadScalar(xmp, p + "HDRCapacityMin").value_or(0.0f);
    m.baseIsHdr = ReadBool(xmp, p + "BaseRenditionIsHDR");
    m.multiChannel = XmpValues(xmp, p + "GainMapMax").size() >= 3;
    for (float g : m.gamma) {
        if (!(g > 0.0f)) {
            return std::nullopt;
        }
    }
    return m;
}

std::optional<GainmapMetadata> ParseIso21496Metadata(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 5) {
        return std::nullopt;  // absent, or the primary image's version-only block
    }
    BeReader r(data, size);
    std::uint16_t minimumVersion = 0;
    std::uint16_t writerVersion = 0;
    std::uint8_t flags = 0;
    if (!r.U16(minimumVersion) || !r.U16(writerVersion) || !r.U8(flags) || minimumVersion != 0) {
        return std::nullopt;
    }
    GainmapMetadata m;
    m.flavor = GainmapFlavor::Iso21496;
    m.multiChannel = (flags & 0x80) != 0;
    m.useBaseColorSpace = (flags & 0x40) != 0;
    m.baseIsHdr = (flags & 0x04) != 0;
    const bool common = (flags & 0x08) != 0;
    const int channels = m.multiChannel ? 3 : 1;
    if (common) {
        std::uint32_t den = 0, baseN = 0, altN = 0;
        if (!r.U32(den) || !r.U32(baseN) || !r.U32(altN) || !Fraction(baseN, den, m.hdrCapacityMin) ||
            !Fraction(altN, den, m.hdrCapacityMax)) {
            return std::nullopt;
        }
        for (int c = 0; c < channels; ++c) {
            const auto ci = static_cast<std::size_t>(c);
            std::int32_t minN = 0, maxN = 0, baseOffN = 0, altOffN = 0;
            std::uint32_t gammaN = 0;
            if (!r.S32(minN) || !r.S32(maxN) || !r.U32(gammaN) || !r.S32(baseOffN) || !r.S32(altOffN) ||
                !Fraction(minN, den, m.gainMapMin[ci]) || !Fraction(maxN, den, m.gainMapMax[ci]) ||
                !Fraction(gammaN, den, m.gamma[ci]) || !Fraction(baseOffN, den, m.offsetSdr[ci]) ||
                !Fraction(altOffN, den, m.offsetHdr[ci])) {
                return std::nullopt;
            }
        }
    } else {
        std::uint32_t baseN = 0, baseD = 0, altN = 0, altD = 0;
        if (!r.U32(baseN) || !r.U32(baseD) || !r.U32(altN) || !r.U32(altD) ||
            !Fraction(baseN, baseD, m.hdrCapacityMin) || !Fraction(altN, altD, m.hdrCapacityMax)) {
            return std::nullopt;
        }
        for (int c = 0; c < channels; ++c) {
            const auto ci = static_cast<std::size_t>(c);
            std::int32_t minN = 0, maxN = 0, baseOffN = 0, altOffN = 0;
            std::uint32_t minD = 0, maxD = 0, gammaN = 0, gammaD = 0, baseOffD = 0, altOffD = 0;
            if (!r.S32(minN) || !r.U32(minD) || !r.S32(maxN) || !r.U32(maxD) || !r.U32(gammaN) || !r.U32(gammaD) ||
                !r.S32(baseOffN) || !r.U32(baseOffD) || !r.S32(altOffN) || !r.U32(altOffD) ||
                !Fraction(minN, minD, m.gainMapMin[ci]) || !Fraction(maxN, maxD, m.gainMapMax[ci]) ||
                !Fraction(gammaN, gammaD, m.gamma[ci]) || !Fraction(baseOffN, baseOffD, m.offsetSdr[ci]) ||
                !Fraction(altOffN, altOffD, m.offsetHdr[ci])) {
                return std::nullopt;
            }
        }
    }
    if (channels == 1) {
        for (std::size_t c = 1; c < 3; ++c) {
            m.gainMapMin[c] = m.gainMapMin[0];
            m.gainMapMax[c] = m.gainMapMax[0];
            m.gamma[c] = m.gamma[0];
            m.offsetSdr[c] = m.offsetSdr[0];
            m.offsetHdr[c] = m.offsetHdr[0];
        }
    }
    for (float g : m.gamma) {
        if (!(g > 0.0f)) {
            return std::nullopt;
        }
    }
    return m;
}

std::optional<GainmapMetadata> ParseAppleGainmapXmp(std::string_view xmp) {
    if (xmp.find(kAppleAuxGainmap) == std::string_view::npos &&
        xmp.find(kAppleGainmapNs) == std::string_view::npos) {
        return std::nullopt;
    }
    GainmapMetadata m;
    m.flavor = GainmapFlavor::Apple;
    m.offsetSdr = {0.0f, 0.0f, 0.0f};
    m.offsetHdr = {0.0f, 0.0f, 0.0f};
    const std::string p = NamespacePrefix(xmp, kAppleGainmapNs, "HDRGainMap") + ":";
    if (const std::optional<float> h = ReadScalar(xmp, p + "HDRGainMapHeadroom"); h && *h > 1.0f && *h < 64.0f) {
        m.appleHeadroom = *h;
    }
    m.gainMapMax = {std::log2(m.appleHeadroom), std::log2(m.appleHeadroom), std::log2(m.appleHeadroom)};
    m.hdrCapacityMax = std::log2(m.appleHeadroom);
    return m;
}

bool MayContainGainmap(const JpegMetadata& primary) {
    return primary.mpf.size() >= 2 || !primary.iso21496.empty() ||
           primary.xmp.find(kHdrgmNs) != std::string::npos || primary.xmp.find("hdrgm:") != std::string::npos ||
           primary.xmp.find(kContainerNs) != std::string::npos;
}

std::optional<GainmapSource> FindGainmap(const std::uint8_t* data, std::size_t size, const JpegMetadata& primary) {
    if (data == nullptr || !primary.valid || !MayContainGainmap(primary)) {
        return std::nullopt;
    }
    // 1. MPF secondary images.
    for (std::size_t i = 1; i < primary.mpf.size(); ++i) {
        const JpegMpfEntry& e = primary.mpf[i];
        if (std::optional<GainmapSource> s = TryCandidate(data, size, static_cast<std::size_t>(e.offset), e.size, primary)) {
            return s;
        }
    }
    const std::size_t primaryEnd = FindJpegStreamEnd(data, size, 0);
    if (primaryEnd == 0) {
        return std::nullopt;
    }
    // 2. GContainer directory: items follow the primary image in order.
    const std::vector<ContainerItem> items = ParseContainerItems(primary.xmp);
    if (!items.empty()) {
        std::uint64_t cursor = static_cast<std::uint64_t>(primaryEnd) + items.front().padding;
        for (std::size_t i = 1; i < items.size() && cursor < size; ++i) {
            const ContainerItem& it = items[i];
            if (it.semantic == "GainMap" && it.length > 0 && it.length <= size - cursor) {
                if (std::optional<GainmapSource> s = TryCandidate(data, size, static_cast<std::size_t>(cursor),
                                                                  static_cast<std::size_t>(it.length), primary)) {
                    return s;
                }
            }
            if (it.length > size || cursor > size - it.length) {
                break;
            }
            cursor += it.length + it.padding;
        }
    }
    // 3. First JPEG after the primary EOI.
    const std::size_t limit = std::min(size, primaryEnd + kTrailerSearchBytes);
    for (std::size_t p = primaryEnd; p + 3 <= limit; ++p) {
        if (data[p] == 0xFF && data[p + 1] == 0xD8 && data[p + 2] == 0xFF) {
            const std::size_t end = FindJpegStreamEnd(data, size, p);
            if (end > p) {
                return TryCandidate(data, size, p, end - p, primary);
            }
            break;
        }
    }
    return std::nullopt;
}

// ---- composition -------------------------------------------------------------------------

float GainmapMaxBoost(const GainmapMetadata& m) noexcept {
    if (m.flavor == GainmapFlavor::Apple) {
        return m.appleHeadroom;
    }
    const float mx = std::max({m.gainMapMax[0], m.gainMapMax[1], m.gainMapMax[2]});
    return std::exp2(mx);
}

PackResult ComposeGainmapHdr(const PixelView& base, const PackOptions& baseOptions, const GainmapImage& gm,
                             const GainmapMetadata& meta, const GainmapComposeOptions& options) {
    PackResult result;
    if (!base.Valid() || gm.data == nullptr || gm.width == 0 || gm.height == 0 ||
        (gm.bytesPerPixel == 2 ? (gm.sampleBits <= 8 || gm.sampleBits > 16)
                               : (gm.sampleBits != 8 || (gm.bytesPerPixel != 1 && gm.bytesPerPixel != 3 && gm.bytesPerPixel != 4))) ||
        gm.stride < static_cast<std::size_t>(gm.width) * gm.bytesPerPixel) {
        return result;
    }
    FrameBuffer frame = FrameBuffer::Allocate(base.width, base.height, PixelFormat::Rgba16FloatPremultiplied);
    if (!frame.Valid()) {
        return result;
    }
    const float weight = std::clamp(options.weight, 0.0f, 1.0f);
    const bool apple = meta.flavor == GainmapFlavor::Apple;
    // Preserve every gain code, including adjacent 10/12/16-bit highlights.
    const bool wide = gm.bytesPerPixel == 2;
    const auto maxCode = (1u << gm.sampleBits) - 1u;
    std::vector<float> wideLut(wide ? maxCode + 1 : 0);
    std::array<std::array<float, 256>, 3> lut{};
    for (std::size_t c = 0; c < (wide ? 1u : 3u); ++c) {
        auto* table = wide ? wideLut.data() : lut[c].data();
        const float invGamma = 1.0f / meta.gamma[c];
        for (std::size_t v = 0; v <= maxCode; ++v) {
            const float g = static_cast<float>(v) / static_cast<float>(maxCode);
            if (apple) {
                table[v] = 1.0f + (meta.appleHeadroom - 1.0f) * SrgbToLinear(g) * weight;
            } else {
                const float gg = invGamma == 1.0f ? g : std::pow(g, invGamma);
                const float logBoost = meta.gainMapMin[c] + (meta.gainMapMax[c] - meta.gainMapMin[c]) * gg;
                table[v] = std::exp2(logBoost * weight);
            }
        }
    }
    const std::array<float, 3> offSdr = apple ? std::array<float, 3>{0, 0, 0} : meta.offsetSdr;
    const std::array<float, 3> offHdr = apple ? std::array<float, 3>{0, 0, 0} : meta.offsetHdr;

    std::vector<Axis> xs(base.width);
    for (std::uint32_t x = 0; x < base.width; ++x) {
        xs[x] = MapAxis(x, base.width, gm.width);
    }
    const LinearRowReader reader(base, baseOptions);
    const std::uint32_t bpp = gm.bytesPerPixel;
    const float white = options.sdrWhiteScRgb > 0.0f ? options.sdrWhiteScRgb : 1.0f;
    // Preserve pixel order and the full precision path even for fitted previews.
    // Congested decoder pools can cap this at one thread.
    const unsigned workers = std::clamp(std::min({options.maxWorkers, 4u, std::thread::hardware_concurrency(),
        static_cast<unsigned>(static_cast<std::uint64_t>(base.width) * base.height / 1000000)}), 1u, 4u);
    std::array<bool, 4> hasAlpha{};
    std::array<std::vector<float>, 4> rows;
    for (unsigned i = 0; i < workers; ++i) rows[i].resize(static_cast<std::size_t>(base.width) * 4);
    auto compose = [&](unsigned index) {
        auto& row = rows[index];
        const auto boundary = [&](unsigned part) {
            return static_cast<std::uint32_t>(static_cast<std::uint64_t>(base.height) * part / workers);
        };
        for (std::uint32_t y = boundary(index); y < boundary(index + 1); ++y) {
            if (options.cancel.IsCancelled()) return;
            reader.ReadRow(y, row.data());
            const Axis ay = MapAxis(y, base.height, gm.height);
            const std::uint8_t* r0 = gm.data + static_cast<std::size_t>(ay.i0) * gm.stride;
            const std::uint8_t* r1 = gm.data + static_cast<std::size_t>(ay.i1) * gm.stride;
            auto* dst = reinterpret_cast<std::uint16_t*>(frame.Row(y));
            for (std::uint32_t x = 0; x < base.width; ++x) {
                const Axis& ax = xs[x];
                const float* px = &row[static_cast<std::size_t>(x) * 4];
                const float alpha = std::clamp(px[3], 0.0f, 1.0f);
                if (alpha < 1.0f) {
                    hasAlpha[index] = true;
                }
                float mono = 0;
                if (bpp <= 2) {
                    const auto sample = [&](const std::uint8_t* r, std::size_t i) {
                        if (!wide) return lut[0][r[i]];
                        const auto code = static_cast<unsigned>(r[2*i]) | (static_cast<unsigned>(r[2*i+1]) << 8);
                        return wideLut[std::min(code, maxCode)];
                    };
                    mono = Bilerp(sample(r0, ax.i0), sample(r0, ax.i1), sample(r1, ax.i0), sample(r1, ax.i1), ax.f, ay.f);
                }
                for (std::size_t c = 0; c < 3; ++c) {
                    const auto& t = lut[c];
                    const float boost = bpp <= 2 ? mono :
                        Bilerp(t[r0[ax.i0*bpp+c]], t[r0[ax.i1*bpp+c]], t[r1[ax.i0*bpp+c]], t[r1[ax.i1*bpp+c]], ax.f, ay.f);
                    const float sdr = px[c];
                    float hdr = (sdr + offSdr[c]) * boost - offHdr[c];
                    hdr = std::max(hdr, std::min(sdr, 0.0f));
                    if (!std::isfinite(hdr)) {
                        hdr = 0.0f;
                    }
                    dst[static_cast<std::size_t>(x) * 4 + c] = FloatToHalf(hdr * white * alpha);
                }
                dst[static_cast<std::size_t>(x) * 4 + 3] = FloatToHalf(alpha);
            }
        }
    };
    {
        std::array<std::jthread, 3> pool;
        for (unsigned i = 1; i < workers; ++i) {
            try { pool[i-1] = std::jthread(compose, i); }
            catch (const std::system_error&) { compose(i); }
        }
        compose(0);
    }
    if (options.cancel.IsCancelled()) return {};
    const bool transparent = std::any_of(hasAlpha.begin(), hasAlpha.end(), [](bool value) { return value; });
    result.contentPeakNits = MeasureContentPeakNits(frame);
    result.frame = std::move(frame);
    result.hasTransparency = transparent;
    return result;
}

}  // namespace yaiv::core
