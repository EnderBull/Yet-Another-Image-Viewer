// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/icc_profile.h"

#include <array>
#include <cmath>
#include <cstring>
#include <optional>

namespace yaiv::core {

namespace {

constexpr std::uint32_t Sig(char a, char b, char c, char d) noexcept {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(a)) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 8) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(d));
}

std::uint32_t Be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::uint16_t Be16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

double S15Fixed16(const std::uint8_t* p) noexcept {
    return static_cast<double>(static_cast<std::int32_t>(Be32(p))) / 65536.0;
}

struct Tag {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
};

using Xyz = std::array<double, 3>;

struct Profile {
    const std::uint8_t* data;
    std::size_t size;
    std::uint32_t tagCount;

    std::optional<Tag> Find(std::uint32_t sig) const noexcept {
        for (std::uint32_t i = 0; i < tagCount; ++i) {
            const std::uint8_t* e = data + 132 + static_cast<std::size_t>(i) * 12;
            if (Be32(e) != sig) {
                continue;
            }
            const std::uint32_t off = Be32(e + 4);
            const std::uint32_t len = Be32(e + 8);
            if (off > size || len > size - off || len < 8) {
                return std::nullopt;
            }
            return Tag{data + off, len};
        }
        return std::nullopt;
    }

    std::optional<Xyz> ReadXyz(std::uint32_t sig) const noexcept {
        const std::optional<Tag> t = Find(sig);
        if (!t || t->size < 20 || Be32(t->data) != Sig('X', 'Y', 'Z', ' ')) {
            return std::nullopt;
        }
        return Xyz{S15Fixed16(t->data + 8), S15Fixed16(t->data + 12), S15Fixed16(t->data + 16)};
    }
};

// Evaluates a 'curv' / 'para' tone curve at x in [0,1].
class Curve {
public:
    static std::optional<Curve> Read(const Tag& t) noexcept {
        Curve c;
        const std::uint32_t type = Be32(t.data);
        if (type == Sig('c', 'u', 'r', 'v') && t.size >= 12) {
            const std::uint32_t n = Be32(t.data + 8);
            if (n > (t.size - 12) / 2) {
                return std::nullopt;
            }
            c.kind_ = Kind::Table;
            c.count_ = n;
            c.table_ = t.data + 12;
            if (n == 1) {
                c.kind_ = Kind::Gamma;
                c.p_[0] = Be16(t.data + 12) / 256.0;
            } else if (n == 0) {
                c.kind_ = Kind::Gamma;
                c.p_[0] = 1.0;
            }
            return c;
        }
        if (type == Sig('p', 'a', 'r', 'a') && t.size >= 16) {
            static constexpr int kParams[] = {1, 3, 4, 5, 7};
            const std::uint16_t fn = Be16(t.data + 8);
            if (fn > 4 || t.size < 12 + 4u * static_cast<std::size_t>(kParams[fn])) {
                return std::nullopt;
            }
            c.kind_ = Kind::Parametric;
            c.function_ = fn;
            for (int i = 0; i < kParams[fn]; ++i) {
                c.p_[static_cast<std::size_t>(i)] = S15Fixed16(t.data + 12 + 4 * i);
            }
            return c;
        }
        return std::nullopt;
    }

    double Eval(double x) const noexcept {
        switch (kind_) {
            case Kind::Gamma: return std::pow(x, p_[0]);
            case Kind::Table: {
                const double pos = x * static_cast<double>(count_ - 1);
                const auto i = static_cast<std::uint32_t>(pos);
                if (i + 1 >= count_) {
                    return Be16(table_ + 2 * (count_ - 1)) / 65535.0;
                }
                const double f = pos - i;
                return (Be16(table_ + 2 * i) * (1.0 - f) + Be16(table_ + 2 * (i + 1)) * f) / 65535.0;
            }
            case Kind::Parametric:
            default: {
                const double g = p_[0], a = p_[1], b = p_[2], c = p_[3], d = p_[4], e = p_[5], f = p_[6];
                const auto pw = [g](double v) { return v > 0.0 ? std::pow(v, g) : 0.0; };
                switch (function_) {
                    case 0: return pw(x);
                    case 1: return a != 0.0 && x >= -b / a ? pw(a * x + b) : 0.0;
                    case 2: return (a != 0.0 && x >= -b / a ? pw(a * x + b) : 0.0) + c;
                    case 3: return x >= d ? pw(a * x + b) : c * x;
                    case 4:
                    default: return x >= d ? pw(a * x + b) + e : c * x + f;
                }
            }
        }
    }

private:
    enum class Kind { Gamma, Table, Parametric };
    Kind kind_ = Kind::Gamma;
    std::uint16_t function_ = 0;
    std::uint32_t count_ = 0;
    const std::uint8_t* table_ = nullptr;
    std::array<double, 7> p_{};
};

TransferFunction Classify(const Curve& c) noexcept {
    static constexpr double kX[] = {0.02, 0.1, 0.2, 0.35, 0.5, 0.65, 0.8, 0.95};
    bool srgb = true;
    bool linear = true;
    for (double x : kX) {
        const double v = c.Eval(x);
        if (!std::isfinite(v)) {
            return TransferFunction::Unknown;
        }
        srgb = srgb && std::fabs(v - SrgbToLinear(static_cast<float>(x))) < 0.01;
        linear = linear && std::fabs(v - x) < 0.003;
    }
    return srgb ? TransferFunction::Srgb : linear ? TransferFunction::Linear : TransferFunction::Unknown;
}

bool Near(const Xyz& a, const Xyz& b) noexcept {
    for (std::size_t i = 0; i < 3; ++i) {
        if (std::fabs(a[i] - b[i]) > 0.004) {
            return false;
        }
    }
    return true;
}

ColorPrimaries MatchPrimaries(const Xyz& r, const Xyz& g, const Xyz& b) noexcept {
    struct Ref {
        ColorPrimaries p;
        Xyz r, g, b;
    };
    static constexpr Ref kRefs[] = {
        {ColorPrimaries::Bt709, {0.4360, 0.2225, 0.0139}, {0.3851, 0.7169, 0.0971}, {0.1430, 0.0606, 0.7139}},
        {ColorPrimaries::DisplayP3, {0.5151, 0.2412, -0.0011}, {0.2920, 0.6922, 0.0419}, {0.1571, 0.0666, 0.7841}},
        {ColorPrimaries::Bt2020, {0.6735, 0.2790, -0.0019}, {0.1657, 0.6753, 0.0300}, {0.1250, 0.0456, 0.7969}},
    };
    for (const Ref& ref : kRefs) {
        if (Near(r, ref.r) && Near(g, ref.g) && Near(b, ref.b)) {
            return ref.p;
        }
    }
    return ColorPrimaries::Unknown;
}

}  // namespace

IccSummary ParseIccProfile(const std::uint8_t* data, std::size_t size) noexcept {
    IccSummary s;
    if (data == nullptr || size < 132 || Be32(data + 36) != Sig('a', 'c', 's', 'p')) {
        return s;
    }
    const std::uint32_t declared = Be32(data);
    if (declared < 132 || declared > size) {
        return s;
    }
    size = declared;
    const std::uint32_t tagCount = Be32(data + 128);
    if (tagCount > 1024 || 132 + static_cast<std::size_t>(tagCount) * 12 > size) {
        return s;
    }
    s.valid = true;
    switch (Be32(data + 16)) {
        case Sig('R', 'G', 'B', ' '): s.colorSpace = IccColorSpace::Rgb; break;
        case Sig('G', 'R', 'A', 'Y'): s.colorSpace = IccColorSpace::Gray; break;
        case Sig('C', 'M', 'Y', 'K'): s.colorSpace = IccColorSpace::Cmyk; break;
        case Sig('L', 'a', 'b', ' '): s.colorSpace = IccColorSpace::Lab; break;
        default: s.colorSpace = IccColorSpace::Other; break;
    }
    const Profile p{data, size, tagCount};
    if (s.colorSpace == IccColorSpace::Gray) {
        const std::optional<Tag> k = p.Find(Sig('k', 'T', 'R', 'C'));
        const std::optional<Curve> c = k ? Curve::Read(*k) : std::nullopt;
        if (c) {
            s.matrixShaper = true;
            s.transfer = Classify(*c);
        }
        return s;
    }
    if (s.colorSpace != IccColorSpace::Rgb) {
        return s;
    }
    const std::optional<Xyz> r = p.ReadXyz(Sig('r', 'X', 'Y', 'Z'));
    const std::optional<Xyz> g = p.ReadXyz(Sig('g', 'X', 'Y', 'Z'));
    const std::optional<Xyz> b = p.ReadXyz(Sig('b', 'X', 'Y', 'Z'));
    const std::optional<Tag> rt = p.Find(Sig('r', 'T', 'R', 'C'));
    const std::optional<Tag> gt = p.Find(Sig('g', 'T', 'R', 'C'));
    const std::optional<Tag> bt = p.Find(Sig('b', 'T', 'R', 'C'));
    if (!r || !g || !b || !rt || !gt || !bt) {
        return s;
    }
    const std::optional<Curve> rc = Curve::Read(*rt);
    const std::optional<Curve> gc = Curve::Read(*gt);
    const std::optional<Curve> bc = Curve::Read(*bt);
    if (!rc || !gc || !bc) {
        return s;
    }
    s.matrixShaper = true;
    s.primaries = MatchPrimaries(*r, *g, *b);
    const TransferFunction tr = Classify(*rc);
    s.transfer = tr == Classify(*gc) && tr == Classify(*bc) ? tr : TransferFunction::Unknown;
    // A2B (LUT) tags take precedence over the matrix in CMMs: not equivalent.
    if (p.Find(Sig('A', '2', 'B', '0'))) {
        s.matrixShaper = false;
    }
    return s;
}

bool IccIsBuiltinEquivalent(const IccSummary& s) noexcept {
    if (!s.valid || !s.matrixShaper ||
        (s.transfer != TransferFunction::Srgb && s.transfer != TransferFunction::Linear)) {
        return false;
    }
    if (s.colorSpace == IccColorSpace::Gray) {
        return true;
    }
    return s.colorSpace == IccColorSpace::Rgb && s.primaries != ColorPrimaries::Unknown;
}

std::optional<IccMatrixShaper> ExtractIccMatrixShaper(const std::uint8_t* data, std::size_t size,
                                                      std::size_t lutSize) noexcept {
    if (data == nullptr || size < 132 || lutSize < 2 || lutSize > 65536 ||
        Be32(data + 36) != Sig('a', 'c', 's', 'p') || Be32(data + 16) != Sig('R', 'G', 'B', ' ')) {
        return std::nullopt;
    }
    const std::uint32_t declared = Be32(data);
    if (declared < 132 || declared > size) {
        return std::nullopt;
    }
    size = declared;
    const std::uint32_t tagCount = Be32(data + 128);
    if (tagCount > 1024 || 132 + static_cast<std::size_t>(tagCount) * 12 > size) {
        return std::nullopt;
    }
    const Profile p{data, size, tagCount};
    // CLUT tags (A2B0) take precedence over matrix-shaper tags in CMMs.
    if (p.Find(Sig('A', '2', 'B', '0'))) {
        return std::nullopt;
    }
    const std::optional<Xyz> r = p.ReadXyz(Sig('r', 'X', 'Y', 'Z'));
    const std::optional<Xyz> g = p.ReadXyz(Sig('g', 'X', 'Y', 'Z'));
    const std::optional<Xyz> b = p.ReadXyz(Sig('b', 'X', 'Y', 'Z'));
    const std::optional<Tag> rt = p.Find(Sig('r', 'T', 'R', 'C'));
    const std::optional<Tag> gt = p.Find(Sig('g', 'T', 'R', 'C'));
    const std::optional<Tag> bt = p.Find(Sig('b', 'T', 'R', 'C'));
    if (!r || !g || !b || !rt || !gt || !bt) {
        return std::nullopt;
    }
    const std::optional<Curve> rc = Curve::Read(*rt);
    const std::optional<Curve> gc = Curve::Read(*gt);
    const std::optional<Curve> bc = Curve::Read(*bt);
    if (!rc || !gc || !bc) {
        return std::nullopt;
    }
    // Non-zero black points need lcms2 black-point compensation.
    if (rc->Eval(0.0) > 0.01 || gc->Eval(0.0) > 0.01 || bc->Eval(0.0) > 0.01) {
        return std::nullopt;
    }

    // CIE XYZ (D50 PCS) -> linear BT.709 / sRGB (D65, Bradford adapted).
    static constexpr double kD50ToBt709[3][3] = {
        {3.1338561, -1.6168667, -0.4906146},
        {-0.9787684, 1.9161415, 0.0334540},
        {0.0719453, -0.2289914, 1.4052427},
    };
    const Xyz cols[3] = {*r, *g, *b};
    IccMatrixShaper out;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            const double v = kD50ToBt709[row][0] * cols[col][0] + kD50ToBt709[row][1] * cols[col][1] +
                             kD50ToBt709[row][2] * cols[col][2];
            if (!std::isfinite(v) || std::fabs(v) > 8.0) {
                return std::nullopt;
            }
            out.toBt709[static_cast<std::size_t>(row * 3 + col)] = static_cast<float>(v);
        }
    }

    try {
        const auto buildLut = [lutSize](const Curve& curve) {
            std::vector<float> lut(lutSize);
            const double inv = 1.0 / static_cast<double>(lutSize - 1);
            for (std::size_t i = 0; i < lutSize; ++i) {
                const double v = curve.Eval(static_cast<double>(i) * inv);
                lut[i] = std::isfinite(v) ? static_cast<float>(v) : 0.0f;
            }
            return lut;
        };
        const bool sameRG = rt->size == gt->size && (rt->data == gt->data || std::memcmp(rt->data, gt->data, rt->size) == 0);
        const bool sameRB = rt->size == bt->size && (rt->data == bt->data || std::memcmp(rt->data, bt->data, rt->size) == 0);
        const bool sameGB = gt->size == bt->size && (gt->data == bt->data || std::memcmp(gt->data, bt->data, gt->size) == 0);
        out.trcLut[0] = buildLut(*rc);
        out.trcLut[1] = sameRG ? out.trcLut[0] : buildLut(*gc);
        out.trcLut[2] = sameRB ? out.trcLut[0] : sameGB ? out.trcLut[1] : buildLut(*bc);
    } catch (...) {
        return std::nullopt;
    }
    return out;
}

namespace {

std::uint32_t DescBe32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

void AppendUtf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string TidyDescription(std::string s) {
    constexpr std::size_t kMax = 128;
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u == 0) {
            break;
        }
        out.push_back(u < 0x20 || u == 0x7F ? ' ' : c);
    }
    const auto first = out.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    out = out.substr(first, out.find_last_not_of(' ') - first + 1);
    if (out.size() > kMax) {
        std::size_t cut = kMax;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) {
            --cut;  // never split a UTF-8 sequence
        }
        out.resize(cut);
    }
    return out;
}

}  // namespace

std::string IccProfileDescription(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 132) {
        return {};
    }
    const std::uint32_t tagCount = DescBe32(data + 128);
    if (tagCount > 1024 || 132 + static_cast<std::size_t>(tagCount) * 12 > size) {
        return {};
    }
    for (std::uint32_t t = 0; t < tagCount; ++t) {
        const std::uint8_t* entry = data + 132 + static_cast<std::size_t>(t) * 12;
        if (std::memcmp(entry, "desc", 4) != 0) {
            continue;
        }
        const std::size_t offset = DescBe32(entry + 4);
        const std::size_t length = DescBe32(entry + 8);
        if (offset >= size || length > size - offset || length < 12) {
            return {};
        }
        const std::uint8_t* tag = data + offset;
        if (std::memcmp(tag, "desc", 4) == 0) {
            const std::size_t count = DescBe32(tag + 8);
            if (count == 0 || count > length - 12) {
                return {};
            }
            return TidyDescription(std::string(reinterpret_cast<const char*>(tag + 12), count));
        }
        if (std::memcmp(tag, "mluc", 4) == 0 && length >= 16) {
            const std::uint32_t records = DescBe32(tag + 8);
            const std::uint32_t recordSize = DescBe32(tag + 12);
            if (records == 0 || records > 256 || recordSize < 12 ||
                16 + static_cast<std::size_t>(records) * recordSize > length) {
                return {};
            }
            std::size_t chosen = 0;
            for (std::uint32_t r = 0; r < records; ++r) {
                const std::uint8_t* rec = tag + 16 + static_cast<std::size_t>(r) * recordSize;
                if (rec[0] == 'e' && rec[1] == 'n') {
                    chosen = r;
                    break;
                }
            }
            const std::uint8_t* rec = tag + 16 + chosen * recordSize;
            const std::size_t strLen = DescBe32(rec + 4);
            const std::size_t strOff = DescBe32(rec + 8);
            if (strOff > length || strLen > length - strOff || strLen > 4096) {
                return {};
            }
            std::string out;
            const std::uint8_t* u = tag + strOff;
            for (std::size_t i = 0; i + 1 < strLen; i += 2) {
                char32_t cp = static_cast<char32_t>((u[i] << 8) | u[i + 1]);
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < strLen) {
                    const char32_t lo = static_cast<char32_t>((u[i + 2] << 8) | u[i + 3]);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        i += 2;
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                    cp = 0xFFFD;
                }
                if (cp == 0) {
                    break;
                }
                AppendUtf8(out, cp);
            }
            return TidyDescription(std::move(out));
        }
        return {};
    }
    return {};
}

}  // namespace yaiv::core
