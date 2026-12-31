// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/heif_gainmap.h"

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yaiv::core {

namespace {

constexpr std::uint32_t FourCC(char a, char b, char c, char d) noexcept {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(a)) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 8) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(d));
}

constexpr std::uint32_t kMeta = FourCC('m', 'e', 't', 'a');
constexpr std::uint32_t kPitm = FourCC('p', 'i', 't', 'm');
constexpr std::uint32_t kIinf = FourCC('i', 'i', 'n', 'f');
constexpr std::uint32_t kInfe = FourCC('i', 'n', 'f', 'e');
constexpr std::uint32_t kIref = FourCC('i', 'r', 'e', 'f');
constexpr std::uint32_t kIprp = FourCC('i', 'p', 'r', 'p');
constexpr std::uint32_t kIpco = FourCC('i', 'p', 'c', 'o');
constexpr std::uint32_t kIpma = FourCC('i', 'p', 'm', 'a');
constexpr std::uint32_t kIloc = FourCC('i', 'l', 'o', 'c');
constexpr std::uint32_t kIdat = FourCC('i', 'd', 'a', 't');
constexpr std::uint32_t kAuxC = FourCC('a', 'u', 'x', 'C');
constexpr std::uint32_t kAuxl = FourCC('a', 'u', 'x', 'l');
constexpr std::uint32_t kCdsc = FourCC('c', 'd', 's', 'c');
constexpr std::uint32_t kDimg = FourCC('d', 'i', 'm', 'g');
constexpr std::uint32_t kTmap = FourCC('t', 'm', 'a', 'p');
constexpr std::uint32_t kMime = FourCC('m', 'i', 'm', 'e');

// Metadata items (tmap body, XMP packet) are tiny; refuse anything larger.
constexpr std::size_t kMaxMetadataBytes = 4u << 20;

std::uint16_t U16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

std::uint32_t U32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::uint64_t U64(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint64_t>(U32(p)) << 32) | U32(p + 4);
}

std::string CString(const std::uint8_t* p, std::size_t maxLen) {
    std::size_t n = 0;
    while (n < maxLen && p[n] != 0) {
        ++n;
    }
    return std::string(reinterpret_cast<const char*>(p), n);
}

struct Box {
    std::uint32_t type = 0;
    std::size_t payload = 0;  // absolute offset of the payload
    std::size_t end = 0;      // absolute offset just past the box
    std::size_t payloadSize() const noexcept { return end > payload ? end - payload : 0; }
};

// Iterates the boxes in [pos, end). Stops (returns false) at the end or at a
// malformed header.
bool NextBox(const std::uint8_t* data, std::size_t end, std::size_t& pos, Box& out) noexcept {
    if (pos > end || end - pos < 8) {
        return false;
    }
    std::uint64_t size = U32(data + pos);
    const std::uint32_t type = U32(data + pos + 4);
    std::size_t header = 8;
    if (size == 1) {
        if (end - pos < 16) {
            return false;
        }
        size = U64(data + pos + 8);
        header = 16;
    } else if (size == 0) {
        size = end - pos;
    }
    if (size < header || size > end - pos) {
        return false;
    }
    out.type = type;
    out.payload = pos + header;
    out.end = pos + static_cast<std::size_t>(size);
    pos = out.end;
    return true;
}

struct Cursor {
    const std::uint8_t* p = nullptr;
    std::size_t size = 0;
    std::size_t pos = 0;

    bool Has(std::size_t n) const noexcept { return pos <= size && n <= size - pos; }
    bool U8(std::uint8_t& v) noexcept {
        if (!Has(1)) return false;
        v = p[pos++];
        return true;
    }
    bool U16(std::uint16_t& v) noexcept {
        if (!Has(2)) return false;
        v = yaiv::core::U16(p + pos);
        pos += 2;
        return true;
    }
    bool U32(std::uint32_t& v) noexcept {
        if (!Has(4)) return false;
        v = yaiv::core::U32(p + pos);
        pos += 4;
        return true;
    }
    bool Var(unsigned bytes, std::uint64_t& v) noexcept {
        if (bytes > 8 || !Has(bytes)) {
            return false;
        }
        v = 0;
        for (unsigned i = 0; i < bytes; ++i) {
            v = (v << 8) | p[pos + i];
        }
        pos += bytes;
        return true;
    }
};

struct Extent {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};

struct Item {
    std::uint32_t id = 0;
    std::uint32_t type = 0;       // infe item_type
    std::string contentType;      // infe item_name (mime items: content type)
    std::uint32_t construction = 0;
    std::uint64_t baseOffset = 0;
    std::vector<Extent> extents;
};

struct Prop {
    std::uint32_t type = 0;
    std::string auxType;  // auxC URN
};

// iinf -> item IDs, item types and mime content types.
void ParseIinf(const std::uint8_t* data, const Box& box, std::map<std::uint32_t, Item>& items) {
    const std::size_t size = box.payloadSize();
    if (size < 6) {
        return;
    }
    const std::uint8_t* p = data + box.payload;
    const std::uint8_t version = p[0];
    std::size_t pos = 4;
    if (version == 0) {
        pos += 2;
    } else {
        pos += 4;
    }
    if (pos > size) {
        return;
    }
    std::size_t abs = box.payload + pos;
    Box entry;
    while (NextBox(data, box.end, abs, entry)) {
        if (entry.type != kInfe) {
            continue;
        }
        const std::size_t len = entry.payloadSize();
        if (len < 12) {
            continue;
        }
        const std::uint8_t* q = data + entry.payload;
        Item item;
        if (q[0] == 2) {
            item.id = U16(q + 4);
            item.type = U32(q + 8);
        } else if (q[0] == 3) {
            if (len < 14) {
                continue;
            }
            item.id = U32(q + 4);
            item.type = U32(q + 10);
        } else {
            continue;
        }
        if (item.type == kMime) {
            // infe v2/v3 stores a NUL-terminated item_name before content_type.
            // Real Apple HEICs use an empty name. Some writers omit the name.
            const std::size_t start = q[0] == 2 ? 12 : 14;
            const auto name = CString(q + start, len - start);
            const auto mime = start + name.size() + 1;
            item.contentType = mime < len ? CString(q + mime, len - mime) : name;
        }
        Item& dst = items[item.id];
        dst.id = item.id;
        if (item.type != 0) {
            dst.type = item.type;
        }
        if (!item.contentType.empty()) {
            dst.contentType = std::move(item.contentType);
        }
    }
}

// iref -> auxl (aux item -> parent items), cdsc (metadata item -> described
// items), dimg (derived item -> input items).
void ParseIref(const std::uint8_t* data, const Box& box,
               std::map<std::uint32_t, std::vector<std::uint32_t>>& auxParents,
               std::map<std::uint32_t, std::vector<std::uint32_t>>& describes,
               std::map<std::uint32_t, std::vector<std::uint32_t>>& derivedInputs) {
    const std::size_t size = box.payloadSize();
    if (size < 4) {
        return;
    }
    const std::uint8_t version = data[box.payload];
    std::size_t abs = box.payload + 4;
    Box ref;
    while (NextBox(data, box.end, abs, ref)) {
        const std::uint8_t* q = data + ref.payload;
        const std::size_t len = ref.payloadSize();
        Cursor c{q, len, 0};
        std::uint32_t from = 0;
        std::uint16_t count = 0;
        bool ok = false;
        if (version == 0) {
            std::uint16_t from16 = 0;
            ok = c.U16(from16) && c.U16(count);
            from = from16;
        } else {
            ok = c.U32(from) && c.U16(count);
        }
        if (!ok) {
            continue;
        }
        std::vector<std::uint32_t> tos;
        tos.reserve(std::min<std::uint16_t>(count, 64));
        for (std::uint16_t i = 0; i < count; ++i) {
            std::uint32_t to = 0;
            if (version == 0) {
                std::uint16_t v = 0;
                if (!c.U16(v)) {
                    ok = false;
                    break;
                }
                to = v;
            } else if (!c.U32(to)) {
                ok = false;
                break;
            }
            tos.push_back(to);
        }
        if (!ok) {
            continue;
        }
        std::map<std::uint32_t, std::vector<std::uint32_t>>* target = nullptr;
        if (ref.type == kAuxl) {
            target = &auxParents;
        } else if (ref.type == kCdsc) {
            target = &describes;
        } else if (ref.type == kDimg) {
            target = &derivedInputs;
        }
        if (target != nullptr) {
            (*target)[from] = std::move(tos);
        }
    }
}

// iprp -> property list (ipco) and item-property associations (ipma).
void ParseIprp(const std::uint8_t* data, const Box& box, std::vector<Prop>& props,
               std::map<std::uint32_t, std::vector<std::uint32_t>>& itemProps) {
    std::size_t abs = box.payload;
    Box child;
    while (NextBox(data, box.end, abs, child)) {
        if (child.type == kIpco) {
            std::size_t propAbs = child.payload;
            Box propBox;
            while (NextBox(data, child.end, propAbs, propBox)) {
                Prop prop;
                prop.type = propBox.type;
                if (prop.type == kAuxC && propBox.payloadSize() >= 4) {
                    prop.auxType = CString(data + propBox.payload + 4, propBox.payloadSize() - 4);
                }
                props.push_back(std::move(prop));
            }
        } else if (child.type == kIpma) {
            const std::size_t len = child.payloadSize();
            if (len < 8) {
                continue;
            }
            const std::uint8_t* q = data + child.payload;
            const std::uint8_t version = q[0];
            const bool wide = (q[3] & 1) != 0;
            Cursor c{q, len, 4};
            std::uint32_t entries = 0;
            if (!c.U32(entries)) {
                continue;
            }
            for (std::uint32_t i = 0; i < entries; ++i) {
                std::uint32_t id = 0;
                std::uint8_t assocCount = 0;
                if (version < 1) {
                    std::uint16_t v = 0;
                    if (!c.U16(v)) break;
                    id = v;
                } else if (!c.U32(id)) {
                    break;
                }
                if (!c.U8(assocCount)) {
                    break;
                }
                std::vector<std::uint32_t>& list = itemProps[id];
                for (std::uint8_t j = 0; j < assocCount; ++j) {
                    std::uint32_t index = 0;
                    if (wide) {
                        std::uint16_t v = 0;
                        if (!c.U16(v)) break;
                        index = v & 0x7fffu;
                    } else {
                        std::uint8_t v = 0;
                        if (!c.U8(v)) break;
                        index = v & 0x7fu;
                    }
                    if (index != 0) {
                        list.push_back(index);
                    }
                }
            }
        }
    }
}

// iloc -> construction method, base offset and extents per item.
void ParseIloc(const std::uint8_t* data, const Box& box, std::map<std::uint32_t, Item>& items) {
    const std::size_t size = box.payloadSize();
    if (size < 8) {
        return;
    }
    const std::uint8_t* p = data + box.payload;
    const std::uint8_t version = p[0];
    const unsigned offsetSize = (p[4] >> 4) & 0x0f;
    const unsigned lengthSize = p[4] & 0x0f;
    const unsigned baseSize = (p[5] >> 4) & 0x0f;
    const unsigned indexSize = (version == 1 || version == 2) ? (p[5] & 0x0f) : 0;
    if (offsetSize > 8 || lengthSize > 8 || baseSize > 8 || indexSize > 8) {
        return;
    }
    Cursor c{p, size, 6};
    std::uint32_t count = 0;
    if (version < 2) {
        std::uint16_t v = 0;
        if (!c.U16(v)) return;
        count = v;
    } else if (!c.U32(count)) {
        return;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t id = 0;
        if (version < 2) {
            std::uint16_t v = 0;
            if (!c.U16(v)) return;
            id = v;
        } else if (!c.U32(id)) {
            return;
        }
        std::uint32_t construction = 0;
        if (version == 1 || version == 2) {
            std::uint16_t v = 0;
            if (!c.U16(v)) return;
            construction = v & 0x0f;
        }
        std::uint16_t dataRef = 0;
        if (!c.U16(dataRef)) return;
        std::uint64_t base = 0;
        if (!c.Var(baseSize, base)) return;
        std::uint16_t extentCount = 0;
        if (!c.U16(extentCount)) return;
        if (extentCount > 4096 || dataRef != 0 || lengthSize == 0) return;
        std::vector<Extent> extents;
        extents.reserve(std::min<std::uint16_t>(extentCount, 64));
        for (std::uint16_t e = 0; e < extentCount; ++e) {
            std::uint64_t index = 0;
            std::uint64_t offset = 0;
            std::uint64_t length = 0;
            if (version == 1 || version == 2) {
                if (!c.Var(indexSize, index)) return;
            }
            if (!c.Var(offsetSize, offset) || !c.Var(lengthSize, length)) return;
            extents.push_back({offset, length});
        }
        Item& item = items[id];
        item.id = id;
        item.construction = construction;
        item.baseOffset = base;
        item.extents = std::move(extents);
    }
}

// Reads an item's body. Construction 0 lives in the file, 1 in the meta 'idat'
// box; construction 2 (extents inside another item) is not used for metadata.
bool ReadItemBytes(const Item& item, const std::uint8_t* data, std::size_t size, const std::uint8_t* idat,
                   std::size_t idatSize, std::vector<std::uint8_t>& out) {
    out.clear();
    if (item.extents.empty() || item.construction > 1) {
        return false;
    }
    const std::uint8_t* source = item.construction == 0 ? data : idat;
    const std::uint64_t sourceSize = item.construction == 0 ? size : idatSize;
    if (item.baseOffset > sourceSize) {
        return false;
    }
    for (const Extent& extent : item.extents) {
        if (extent.offset > sourceSize - item.baseOffset) {
            return false;
        }
        const std::uint64_t start = item.baseOffset + extent.offset;
        if (extent.length > sourceSize - start || extent.length > kMaxMetadataBytes ||
            out.size() > kMaxMetadataBytes - extent.length) {
            return false;
        }
        out.insert(out.end(), source + start, source + start + static_cast<std::size_t>(extent.length));
    }
    return !out.empty();
}

}  // namespace

std::optional<HeifGainmapInfo> FindHeifGainmap(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 16) {
        return std::nullopt;
    }
    Box meta;
    bool foundMeta = false;
    {
        std::size_t pos = 0;
        Box box;
        while (NextBox(data, size, pos, box)) {
            if (box.type == kMeta) {
                meta = box;
                foundMeta = true;
                break;
            }
        }
    }
    if (!foundMeta || meta.payloadSize() < 8) {
        return std::nullopt;
    }

    std::uint32_t primaryId = 0;
    std::map<std::uint32_t, Item> items;
    std::map<std::uint32_t, std::vector<std::uint32_t>> auxParents;
    std::map<std::uint32_t, std::vector<std::uint32_t>> describes;
    std::map<std::uint32_t, std::vector<std::uint32_t>> derivedInputs;
    std::vector<Prop> props;
    std::map<std::uint32_t, std::vector<std::uint32_t>> itemProps;
    const std::uint8_t* idat = nullptr;
    std::size_t idatSize = 0;

    std::size_t pos = meta.payload + 4;  // meta is a FullBox (version / flags)
    Box box;
    while (NextBox(data, meta.end, pos, box)) {
        switch (box.type) {
            case kPitm:
                if (box.payloadSize() >= 6) {
                    const std::uint8_t* q = data + box.payload;
                    if (q[0] == 0) {
                        primaryId = U16(q + 4);
                    } else if (box.payloadSize() >= 8) {
                        primaryId = U32(q + 4);
                    }
                }
                break;
            case kIinf:
                ParseIinf(data, box, items);
                break;
            case kIref:
                ParseIref(data, box, auxParents, describes, derivedInputs);
                break;
            case kIprp:
                ParseIprp(data, box, props, itemProps);
                break;
            case kIloc:
                ParseIloc(data, box, items);
                break;
            case kIdat:
                idat = data + box.payload;
                idatSize = box.payloadSize();
                break;
            default:
                break;
        }
    }

    auto auxTypeOf = [&](std::uint32_t id) -> std::string_view {
        const auto it = itemProps.find(id);
        if (it == itemProps.end()) {
            return {};
        }
        for (const std::uint32_t index : it->second) {
            if (index >= 1 && index <= props.size() && props[index - 1].type == kAuxC) {
                return props[index - 1].auxType;
            }
        }
        return {};
    };

    // Candidate gain map pictures: auxiliary images typed ...aux:hdrgainmap.
    std::vector<std::uint32_t> gainmapIds;
    for (const auto& [id, item] : items) {
        (void)item;
        if (auxTypeOf(id).find("hdrgainmap") != std::string_view::npos) {
            gainmapIds.push_back(id);
        }
    }
    std::erase_if(gainmapIds, [&](std::uint32_t id) {
        const auto it = auxParents.find(id);
        return it == auxParents.end() || primaryId == 0 ||
               std::find(it->second.begin(), it->second.end(), primaryId) == it->second.end();
    });

    // 1. ISO 21496-1: 'tmap' derived image item (version byte 0 + metadata).
    for (const auto& [id, item] : items) {
        if (item.type != kTmap) {
            continue;
        }
        std::vector<std::uint8_t> payload;
        if (!ReadItemBytes(item, data, size, idat, idatSize, payload)) {
            continue;
        }
        if (payload.size() < 2 || payload[0] != 0) {
            continue;
        }
        std::optional<GainmapMetadata> metadata = ParseIso21496Metadata(payload.data() + 1, payload.size() - 1);
        if (!metadata || metadata->baseIsHdr) {
            continue;
        }
        std::uint32_t gainId = 0;
        const auto dimg = derivedInputs.find(id);
        if (dimg != derivedInputs.end()) {
            if (!primaryId || dimg->second.size() != 2 || dimg->second[0] != primaryId ||
                dimg->second[1] == primaryId || !items.contains(dimg->second[1])) continue;
            gainId = dimg->second[1];
        } else if (gainmapIds.size() == 1) {
            gainId = gainmapIds.front();
        }
        if (gainId == 0) {
            continue;
        }
        HeifGainmapInfo info;
        info.source = HeifGainmapSource::IsoTmap;
        info.gainmapItemId = gainId;
        info.metadata = *metadata;
        return info;
    }

    // 2. Apple pre-ISO layout: aux:hdrgainmap picture + HDRGainMapHeadroom XMP.
    if (!gainmapIds.empty()) {
        const std::uint32_t gainId = gainmapIds.front();
        std::optional<HeifGainmapInfo> fallback;
        for (const auto& [id, item] : items) {
            if (item.type != kMime || item.contentType.find("rdf+xml") == std::string::npos) {
                continue;
            }
            std::vector<std::uint8_t> payload;
            if (!ReadItemBytes(item, data, size, idat, idatSize, payload)) {
                continue;
            }
            const std::string_view xmp(reinterpret_cast<const char*>(payload.data()), payload.size());
            std::optional<GainmapMetadata> metadata = ParseAppleGainmapXmp(xmp);
            if (!metadata) {
                continue;
            }
            HeifGainmapInfo info;
            info.source = HeifGainmapSource::AppleXmp;
            info.gainmapItemId = gainId;
            info.metadata = *metadata;
            const auto cdsc = describes.find(id);
            if (cdsc != describes.end() &&
                std::find(cdsc->second.begin(), cdsc->second.end(), gainId) != cdsc->second.end()) {
                return info;  // XMP describing the gain map item itself
            }
            if (!fallback && cdsc == describes.end()) {
                fallback = std::move(info);
            }
        }
        if (fallback) {
            return fallback;
        }
    }
    return std::nullopt;
}

}  // namespace yaiv::core
