// SPDX-License-Identifier: GPL-3.0-or-later
// HEIF / HEIC HDR gain map detection: ISO 21496-1 'tmap' derived items
// (iPhone 16 / iOS 18+ layout), Apple XMP fallback (pre-ISO) and robustness.
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "test_harness.h"
#include "yaiv/core/heif_gainmap.h"

using namespace yaiv::core;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t CC(char a, char b, char c, char d) noexcept {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(a)) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 8) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(d));
}

void Put16(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}
void Put32(Bytes& b, std::uint32_t v) {
    Put16(b, v >> 16);
    Put16(b, v & 0xffff);
}
void Append(Bytes& a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); }

Bytes Box(std::uint32_t type, const Bytes& body) {
    Bytes b;
    Put32(b, static_cast<std::uint32_t>(body.size() + 8));
    Put32(b, type);
    Append(b, body);
    return b;
}

Bytes FullBox(std::uint32_t type, std::uint8_t version, std::uint32_t flags, const Bytes& body) {
    Bytes b;
    Put32(b, static_cast<std::uint32_t>(body.size() + 12));
    Put32(b, type);
    b.push_back(version);
    b.push_back(static_cast<std::uint8_t>(flags >> 16));
    b.push_back(static_cast<std::uint8_t>(flags >> 8));
    b.push_back(static_cast<std::uint8_t>(flags));
    Append(b, body);
    return b;
}

Bytes Ascii(const std::string& s) { return Bytes(s.begin(), s.end()); }

// Synthesises a minimal HEIF container: meta (pitm / iinf / iref / iprp /
// idat / iloc) plus an mdat box for items stored at file offsets.
class HeifBuilder {
public:
    HeifBuilder& Primary(std::uint32_t id) {
        primary_ = id;
        return *this;
    }
    HeifBuilder& Item(std::uint32_t id, std::uint32_t type, const std::string& contentType = {}) {
        items_.emplace_back(id, type);
        if (!contentType.empty()) {
            contentTypes_[id] = contentType;
        }
        return *this;
    }
    HeifBuilder& AuxProp(const std::string& urn) {
        props_.push_back(urn);
        return *this;
    }
    HeifBuilder& Associate(std::uint32_t itemId, std::uint32_t propIndex) {
        associations_[itemId].push_back(propIndex);
        return *this;
    }
    HeifBuilder& Ref(std::uint32_t type, std::uint32_t from, const std::vector<std::uint32_t>& tos) {
        refs_.emplace_back(type, from, tos);
        return *this;
    }
    HeifBuilder& IdatItem(std::uint32_t id, const Bytes& payload) {
        idatItems_[id] = payload;
        return *this;
    }
    HeifBuilder& FileItem(std::uint32_t id, const Bytes& payload) {
        fileItems_[id] = payload;
        return *this;
    }

    Bytes Build() const {
        Bytes idat;
        std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> idatLoc;
        for (const auto& [id, payload] : idatItems_) {
            idatLoc[id] = {static_cast<std::uint32_t>(idat.size()),
                           static_cast<std::uint32_t>(payload.size())};
            Append(idat, payload);
        }
        std::map<std::uint32_t, std::uint32_t> fileRel;
        Bytes mdat;
        for (const auto& [id, payload] : fileItems_) {
            fileRel[id] = static_cast<std::uint32_t>(mdat.size());
            Append(mdat, payload);
        }
        Bytes meta = BuildMeta(0, idat, idatLoc, fileRel);
        const auto mdatBase = static_cast<std::uint32_t>(meta.size() + 8);
        meta = BuildMeta(mdatBase, idat, idatLoc, fileRel);
        Bytes file = meta;
        Append(file, Box(CC('m', 'd', 'a', 't'), mdat));
        return file;
    }

private:
    Bytes BuildMeta(std::uint32_t mdatBase, const Bytes& idat,
                    const std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>>& idatLoc,
                    const std::map<std::uint32_t, std::uint32_t>& fileRel) const {
        Bytes body;

        Bytes pitmBody;
        Put16(pitmBody, primary_);
        Append(body, FullBox(CC('p', 'i', 't', 'm'), 0, 0, pitmBody));

        Bytes iinfBody;
        Put16(iinfBody, static_cast<std::uint32_t>(items_.size()));
        for (const auto& [id, type] : items_) {
            Bytes infeBody;
            Put16(infeBody, id);
            Put16(infeBody, 0);
            Put32(infeBody, type);
            const auto ct = contentTypes_.find(id);
            if (ct != contentTypes_.end()) {
                infeBody.push_back(0); // empty item_name precedes the MIME type
                Append(infeBody, Ascii(ct->second));
            }
            infeBody.push_back(0);
            Append(iinfBody, FullBox(CC('i', 'n', 'f', 'e'), 2, 0, infeBody));
        }
        Append(body, FullBox(CC('i', 'i', 'n', 'f'), 0, 0, iinfBody));

        if (!refs_.empty()) {
            Bytes irefBody;
            for (const auto& [type, from, tos] : refs_) {
                Bytes r;
                Put16(r, from);
                Put16(r, static_cast<std::uint32_t>(tos.size()));
                for (const std::uint32_t to : tos) {
                    Put16(r, to);
                }
                Append(irefBody, Box(type, r));
            }
            Append(body, FullBox(CC('i', 'r', 'e', 'f'), 0, 0, irefBody));
        }

        if (!props_.empty() || !associations_.empty()) {
            Bytes ipcoBody;
            for (const auto& urn : props_) {
                Bytes aux;
                Append(aux, Ascii(urn));
                aux.push_back(0);
                Append(ipcoBody, FullBox(CC('a', 'u', 'x', 'C'), 0, 0, aux));
            }
            Bytes ipmaBody;
            Put32(ipmaBody, static_cast<std::uint32_t>(associations_.size()));
            for (const auto& [itemId, list] : associations_) {
                Put16(ipmaBody, itemId);
                ipmaBody.push_back(static_cast<std::uint8_t>(list.size()));
                for (const std::uint32_t index : list) {
                    ipmaBody.push_back(static_cast<std::uint8_t>(index & 0x7f));
                }
            }
            Bytes iprpBody;
            Append(iprpBody, Box(CC('i', 'p', 'c', 'o'), ipcoBody));
            Append(iprpBody, FullBox(CC('i', 'p', 'm', 'a'), 0, 0, ipmaBody));
            Append(body, Box(CC('i', 'p', 'r', 'p'), iprpBody));
        }

        if (!idat.empty()) {
            Append(body, Box(CC('i', 'd', 'a', 't'), idat));
        }

        Bytes ilocBody;
        ilocBody.push_back(0x44);  // offset_size 4, length_size 4
        ilocBody.push_back(0x00);  // base_offset_size 0, index_size 0
        Put16(ilocBody, static_cast<std::uint32_t>(items_.size()));
        for (const auto& [id, type] : items_) {
            (void)type;
            const auto i = idatLoc.find(id);
            const auto f = fileRel.find(id);
            if (i == idatLoc.end() && f == fileRel.end()) {
                continue;
            }
            const bool inIdat = i != idatLoc.end();
            Put16(ilocBody, id);
            Put16(ilocBody, inIdat ? 1 : 0);  // construction method
            Put16(ilocBody, 0);               // data reference index
            Put16(ilocBody, 1);               // extent count
            Put32(ilocBody, inIdat ? i->second.first : mdatBase + f->second);
            Put32(ilocBody, inIdat ? i->second.second : static_cast<std::uint32_t>(fileItems_.at(id).size()));
        }
        Append(body, FullBox(CC('i', 'l', 'o', 'c'), 1, 0, ilocBody));

        return FullBox(CC('m', 'e', 't', 'a'), 0, 0, body);
    }

    std::uint32_t primary_ = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> items_;
    std::map<std::uint32_t, std::string> contentTypes_;
    std::vector<std::string> props_;
    std::map<std::uint32_t, std::vector<std::uint32_t>> associations_;
    std::vector<std::tuple<std::uint32_t, std::uint32_t, std::vector<std::uint32_t>>> refs_;
    std::map<std::uint32_t, Bytes> idatItems_;
    std::map<std::uint32_t, Bytes> fileItems_;
};

// 62-byte 'tmap' item body of an iPhone 16 Pro HDR HEIC: version 0 followed by
// the ISO 21496-1 gain map metadata (single channel, per-field denominators).
const char* kTmapHex =
    "00000000004000000000000f42400015f9a3000f4240fffac9cf000f42400015f9a3000f4240"
    "000d656a000f42400000000a000f42400000000a000f4240";

Bytes FromHex(const char* hex) {
    Bytes out;
    for (const char* p = hex; p[0] != 0 && p[1] != 0; p += 2) {
        auto nibble = [](char c) -> std::uint8_t {
            return c >= '0' && c <= '9' ? static_cast<std::uint8_t>(c - '0') : static_cast<std::uint8_t>(c - 'a' + 10);
        };
        out.push_back(static_cast<std::uint8_t>((nibble(p[0]) << 4) | nibble(p[1])));
    }
    return out;
}

const std::string kXmpGainmap =
    "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
    "<rdf:Description rdf:about=\"\" xmlns:HDRGainMap=\"http://ns.apple.com/HDRGainMap/1.0/\">"
    "<HDRGainMap:HDRGainMapVersion>131072</HDRGainMap:HDRGainMapVersion>"
    "<HDRGainMap:HDRGainMapHeadroom>2.713515</HDRGainMap:HDRGainMapHeadroom>"
    "</rdf:Description></rdf:RDF></x:xmpmeta>";

const std::string kXmpOther =
    "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
    "<rdf:Description rdf:about=\"\" xmlns:HDRGainMap=\"http://ns.apple.com/HDRGainMap/1.0/\">"
    "<HDRGainMap:HDRGainMapHeadroom>4.0</HDRGainMap:HDRGainMapHeadroom>"
    "</rdf:Description></rdf:RDF></x:xmpmeta>";

// iPhone 16 / iOS 18 layout: base 49, gain map 62 (aux:hdrgainmap), tmap 100
// (dimg -> 49, 62), XMP 98 (cdsc -> 62).
HeifBuilder IPhoneLayout(bool includeTmap, bool storeAtFileOffsets) {
    HeifBuilder b;
    b.Primary(49);
    b.Item(49, CC('h', 'v', 'c', '1'));
    b.Item(62, CC('h', 'v', 'c', '1'));
    if (includeTmap) {
        b.Item(100, CC('t', 'm', 'a', 'p'));
    }
    b.Item(98, CC('m', 'i', 'm', 'e'), "application/rdf+xml");
    b.AuxProp("urn:com:apple:photo:2020:aux:hdrgainmap");
    b.Associate(62, 1);
    b.Ref(CC('a', 'u', 'x', 'l'), 62, {49});
    if (includeTmap) {
        b.Ref(CC('d', 'i', 'm', 'g'), 100, {49, 62});
    }
    b.Ref(CC('c', 'd', 's', 'c'), 98, {62});
    const Bytes tmap = FromHex(kTmapHex);
    const Bytes xmp = Ascii(kXmpGainmap);
    if (storeAtFileOffsets) {
        if (includeTmap) {
            b.FileItem(100, tmap);
        }
        b.FileItem(98, xmp);
    } else {
        if (includeTmap) {
            b.IdatItem(100, tmap);
        }
        b.IdatItem(98, xmp);
    }
    return b;
}

}  // namespace

TEST_CASE("heif: ISO 21496-1 tmap payload of an iPhone HDR HEIC") {
    const Bytes file = IPhoneLayout(true, false).Build();
    const auto info = FindHeifGainmap(file.data(), file.size());
    CHECK(info.has_value());
    if (!info) {
        return;
    }
    CHECK(info->source == HeifGainmapSource::IsoTmap);
    CHECK_EQ(info->gainmapItemId, 62u);
    CHECK(info->metadata.flavor == GainmapFlavor::Iso21496);
    CHECK_NEAR(info->metadata.hdrCapacityMin, 0.0, 1e-6);
    CHECK_NEAR(info->metadata.hdrCapacityMax, 1.440163, 1e-4);
    CHECK_NEAR(std::exp2(info->metadata.hdrCapacityMax), 2.713515, 1e-3);
    CHECK_NEAR(info->metadata.gainMapMin[0], -0.341553, 1e-4);
    CHECK_NEAR(info->metadata.gainMapMax[0], 1.440163, 1e-4);
    CHECK_NEAR(info->metadata.gamma[0], 0.87793, 1e-4);
    CHECK_NEAR(info->metadata.offsetSdr[0], 1e-5, 1e-8);
    CHECK_NEAR(info->metadata.offsetHdr[0], 1e-5, 1e-8);
    // Single-channel metadata is replicated to all three channels.
    CHECK_NEAR(info->metadata.gainMapMax[2], info->metadata.gainMapMax[0], 1e-9);
    CHECK(info->metadata.useBaseColorSpace);
    CHECK(!info->metadata.multiChannel);
    CHECK(!info->metadata.baseIsHdr);
}

TEST_CASE("heif: items stored at file offsets (construction method 0)") {
    const Bytes file = IPhoneLayout(true, true).Build();
    const auto info = FindHeifGainmap(file.data(), file.size());
    CHECK(info.has_value());
    if (!info) {
        return;
    }
    CHECK(info->source == HeifGainmapSource::IsoTmap);
    CHECK_EQ(info->gainmapItemId, 62u);
    CHECK_NEAR(info->metadata.hdrCapacityMax, 1.440163, 1e-4);
}

TEST_CASE("heif: Apple XMP fallback without a tmap item") {
    const Bytes file = IPhoneLayout(false, false).Build();
    const auto info = FindHeifGainmap(file.data(), file.size());
    CHECK(info.has_value());
    if (!info) {
        return;
    }
    CHECK(info->source == HeifGainmapSource::AppleXmp);
    CHECK_EQ(info->gainmapItemId, 62u);
    CHECK(info->metadata.flavor == GainmapFlavor::Apple);
    CHECK_NEAR(info->metadata.appleHeadroom, 2.713515, 1e-4);
    CHECK_NEAR(info->metadata.gainMapMax[0], std::log2(2.713515), 1e-4);
}

TEST_CASE("heif: invalid tmap payload falls back to Apple XMP") {
    HeifBuilder b;
    b.Primary(49);
    b.Item(49, CC('h', 'v', 'c', '1'));
    b.Item(62, CC('h', 'v', 'c', '1'));
    b.Item(100, CC('t', 'm', 'a', 'p'));
    b.Item(98, CC('m', 'i', 'm', 'e'), "application/rdf+xml");
    b.AuxProp("urn:com:apple:photo:2020:aux:hdrgainmap");
    b.Associate(62, 1);
    b.Ref(CC('a', 'u', 'x', 'l'), 62, {49});
    b.Ref(CC('d', 'i', 'm', 'g'), 100, {49, 62});
    b.Ref(CC('c', 'd', 's', 'c'), 98, {62});
    Bytes broken = FromHex(kTmapHex);
    broken[0] = 1;  // unknown ToneMapImage version -> not usable
    b.IdatItem(100, broken);
    b.IdatItem(98, Ascii(kXmpGainmap));
    const Bytes file = b.Build();
    const auto info = FindHeifGainmap(file.data(), file.size());
    CHECK(info.has_value());
    if (info) {
        CHECK(info->source == HeifGainmapSource::AppleXmp);
        CHECK_EQ(info->gainmapItemId, 62u);
        CHECK_NEAR(info->metadata.appleHeadroom, 2.713515, 1e-4);
    }
}

TEST_CASE("heif: non-gainmap auxiliary image (matte only) is ignored") {
    HeifBuilder b;
    b.Primary(49);
    b.Item(49, CC('h', 'v', 'c', '1'));
    b.Item(63, CC('h', 'v', 'c', '1'));
    b.AuxProp("urn:com:apple:photo:2020:aux:semanticskymatte");
    b.Associate(63, 1);
    b.Ref(CC('a', 'u', 'x', 'l'), 63, {49});
    const Bytes file = b.Build();
    CHECK(!FindHeifGainmap(file.data(), file.size()).has_value());
}

TEST_CASE("heif: XMP describing the gain map item wins over another packet") {
    HeifBuilder b;
    b.Primary(49);
    b.Item(49, CC('h', 'v', 'c', '1'));
    b.Item(62, CC('h', 'v', 'c', '1'));
    b.Item(90, CC('m', 'i', 'm', 'e'), "application/rdf+xml");
    b.Item(98, CC('m', 'i', 'm', 'e'), "application/rdf+xml");
    b.AuxProp("urn:com:apple:photo:2020:aux:hdrgainmap");
    b.Associate(62, 1);
    b.Ref(CC('a', 'u', 'x', 'l'), 62, {49});
    b.Ref(CC('c', 'd', 's', 'c'), 90, {49});  // describes the primary
    b.Ref(CC('c', 'd', 's', 'c'), 98, {62});  // describes the gain map
    b.IdatItem(90, Ascii(kXmpOther));
    b.IdatItem(98, Ascii(kXmpGainmap));
    const Bytes file = b.Build();
    const auto info = FindHeifGainmap(file.data(), file.size());
    CHECK(info.has_value());
    if (info) {
        CHECK(info->source == HeifGainmapSource::AppleXmp);
        CHECK_NEAR(info->metadata.appleHeadroom, 2.713515, 1e-4);
    }
}

TEST_CASE("heif: gain map belonging to another primary must not be used") {
    auto b = IPhoneLayout(true, false);
    b.Primary(55);
    const auto file = b.Build();
    CHECK(!FindHeifGainmap(file.data(), file.size()));
}

TEST_CASE("heif: plain SDR HEIC without any gain map") {
    HeifBuilder b;
    b.Primary(49);
    b.Item(49, CC('h', 'v', 'c', '1'));
    const Bytes file = b.Build();
    CHECK(!FindHeifGainmap(file.data(), file.size()).has_value());
}

TEST_CASE("heif: garbage and truncated containers are rejected safely") {
    CHECK(!FindHeifGainmap(nullptr, 0).has_value());
    const Bytes junk = {'h', 'e', 'i', 'c', 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    CHECK(!FindHeifGainmap(junk.data(), junk.size()).has_value());

    const Bytes file = IPhoneLayout(true, false).Build();
    const std::size_t metaEnd = (static_cast<std::size_t>(file[0]) << 24) | (static_cast<std::size_t>(file[1]) << 16) |
                                (static_cast<std::size_t>(file[2]) << 8) | file[3];
    for (const std::size_t cut : {std::size_t{0}, std::size_t{8}, file.size() / 2, metaEnd - 1}) {
        CHECK(cut < metaEnd);
        CHECK(!FindHeifGainmap(file.data(), cut).has_value());
    }
    // Truncating only the trailing mdat payload leaves the intact meta box readable.
    CHECK(FindHeifGainmap(file.data(), file.size() - 1).has_value());
    // A meta box whose size field claims more than the buffer holds.
    Bytes bad = file;
    bad[3] = 0x7f;
    CHECK(!FindHeifGainmap(bad.data(), bad.size()).has_value());
}

YAIV_TEST_MAIN()
