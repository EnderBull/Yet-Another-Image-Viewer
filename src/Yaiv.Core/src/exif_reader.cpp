// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/exif_reader.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <span>
#include <vector>

namespace yaiv::core {
namespace {

constexpr std::uint32_t kMaxIfdEntries = 1024;
constexpr int kMaxIfdDepth = 4;
constexpr std::size_t kMaxStringBytes = 256;

constexpr std::uint16_t kTagBitsPerSample = 0x0102;
constexpr std::uint16_t kTagMake = 0x010F;
constexpr std::uint16_t kTagModel = 0x0110;
constexpr std::uint16_t kTagOrientation = 0x0112;
constexpr std::uint16_t kTagSoftware = 0x0131;
constexpr std::uint16_t kTagDateTime = 0x0132;
constexpr std::uint16_t kTagSampleFormat = 0x0153;
constexpr std::uint16_t kTagExifIfd = 0x8769;
constexpr std::uint16_t kTagGpsIfd = 0x8825;
constexpr std::uint16_t kTagIccProfile = 0x8773;

constexpr std::uint16_t kTagExposureTime = 0x829A;
constexpr std::uint16_t kTagFNumber = 0x829D;
constexpr std::uint16_t kTagExposureProgram = 0x8822;
constexpr std::uint16_t kTagIso = 0x8827;
constexpr std::uint16_t kTagIsoSpeed = 0x8833;
constexpr std::uint16_t kTagDateTimeOriginal = 0x9003;
constexpr std::uint16_t kTagOffsetTimeOriginal = 0x9011;
constexpr std::uint16_t kTagExposureBias = 0x9204;
constexpr std::uint16_t kTagMeteringMode = 0x9207;
constexpr std::uint16_t kTagFlash = 0x9209;
constexpr std::uint16_t kTagFocalLength = 0x920A;
constexpr std::uint16_t kTagWhiteBalance = 0xA403;
constexpr std::uint16_t kTagFocalLength35 = 0xA405;
constexpr std::uint16_t kTagLensMake = 0xA433;
constexpr std::uint16_t kTagLensModel = 0xA434;

constexpr std::uint16_t kTagGpsLatitudeRef = 1;
constexpr std::uint16_t kTagGpsLatitude = 2;
constexpr std::uint16_t kTagGpsLongitudeRef = 3;
constexpr std::uint16_t kTagGpsLongitude = 4;
constexpr std::uint16_t kTagGpsAltitudeRef = 5;
constexpr std::uint16_t kTagGpsAltitude = 6;

std::uint32_t TypeSize(std::uint16_t type) noexcept {
    switch (type) {
        case 1: case 2: case 6: case 7: return 1;   // BYTE ASCII SBYTE UNDEFINED
        case 3: case 8: return 2;                   // SHORT SSHORT
        case 4: case 9: case 11: case 13: return 4; // LONG SLONG FLOAT IFD
        case 5: case 10: case 12: return 8;         // RATIONAL SRATIONAL DOUBLE
        default: return 0;
    }
}

struct Entry {
    std::uint16_t tag = 0;
    std::uint16_t type = 0;
    std::uint32_t count = 0;
    std::uint64_t dataRel = 0;  // relative to the block start
    std::uint64_t total = 0;    // bytes
};

class TiffBlock {
public:
    TiffBlock(IByteSource& source, std::uint64_t base, std::uint64_t length) : source_(source), base_(base), length_(length) {}

    bool Init() {
        std::array<std::uint8_t, 8> h{};
        if (length_ < 8 || !Read(0, h.data(), h.size())) {
            return false;
        }
        if (h[0] == 'I' && h[1] == 'I') {
            little_ = true;
        } else if (h[0] == 'M' && h[1] == 'M') {
            little_ = false;
        } else {
            return false;
        }
        const std::uint16_t magic = little_ ? static_cast<std::uint16_t>(h[2] | (h[3] << 8))
                                            : static_cast<std::uint16_t>((h[2] << 8) | h[3]);
        if (magic != 42 && magic != 0x4F52 && magic != 0x5352 && magic != 0x55) {
            return false;
        }
        firstIfd_ = U32At(h.data() + 4);
        return true;
    }

    std::uint64_t FirstIfd() const noexcept { return firstIfd_; }
    std::uint64_t Base() const noexcept { return base_; }

    bool Read(std::uint64_t rel, void* dst, std::size_t n) {
        if (rel > length_ || n > length_ - rel) {
            return false;
        }
        return source_.Read(base_ + rel, dst, n);
    }

    std::optional<std::uint16_t> U16(std::uint64_t rel) {
        std::uint8_t b[2];
        if (!Read(rel, b, 2)) {
            return std::nullopt;
        }
        return little_ ? static_cast<std::uint16_t>(b[0] | (b[1] << 8)) : static_cast<std::uint16_t>((b[0] << 8) | b[1]);
    }

    std::optional<std::uint32_t> U32(std::uint64_t rel) {
        std::uint8_t b[4];
        if (!Read(rel, b, 4)) {
            return std::nullopt;
        }
        return U32At(b);
    }

    std::uint32_t U32At(const std::uint8_t* b) const noexcept {
        return little_ ? (static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8) |
                          (static_cast<std::uint32_t>(b[2]) << 16) | (static_cast<std::uint32_t>(b[3]) << 24))
                       : ((static_cast<std::uint32_t>(b[0]) << 24) | (static_cast<std::uint32_t>(b[1]) << 16) |
                          (static_cast<std::uint32_t>(b[2]) << 8) | static_cast<std::uint32_t>(b[3]));
    }

    std::uint16_t U16At(const std::uint8_t* b) const noexcept {
        return little_ ? static_cast<std::uint16_t>(b[0] | (b[1] << 8)) : static_cast<std::uint16_t>((b[0] << 8) | b[1]);
    }

    // Reads the 12-byte IFD entry at `rel`.
    std::optional<Entry> ReadEntry(std::uint64_t rel) {
        std::uint8_t b[12];
        if (!Read(rel, b, sizeof b)) {
            return std::nullopt;
        }
        Entry e;
        e.tag = U16At(b);
        e.type = U16At(b + 2);
        e.count = U32At(b + 4);
        const std::uint32_t size = TypeSize(e.type);
        if (size == 0 || e.count == 0 || e.count > (1u << 24)) {
            return e;  // unknown type / absurd count: total stays 0 (ignored)
        }
        e.total = static_cast<std::uint64_t>(size) * e.count;
        e.dataRel = e.total <= 4 ? rel + 8 : U32At(b + 8);
        if (e.dataRel > length_ || e.total > length_ - e.dataRel) {
            e.total = 0;  // out of the block
        }
        return e;
    }

    std::optional<double> Number(const Entry& e, std::uint32_t index = 0) {
        if (e.total == 0 || index >= e.count) {
            return std::nullopt;
        }
        const std::uint32_t size = TypeSize(e.type);
        const std::uint64_t rel = e.dataRel + static_cast<std::uint64_t>(index) * size;
        std::uint8_t b[8];
        if (!Read(rel, b, size)) {
            return std::nullopt;
        }
        switch (e.type) {
            case 1: case 7: return static_cast<double>(b[0]);
            case 6: return static_cast<double>(static_cast<std::int8_t>(b[0]));
            case 3: return static_cast<double>(U16At(b));
            case 8: return static_cast<double>(static_cast<std::int16_t>(U16At(b)));
            case 4: case 13: return static_cast<double>(U32At(b));
            case 9: return static_cast<double>(static_cast<std::int32_t>(U32At(b)));
            case 5: {
                const std::uint32_t n = U32At(b);
                const std::uint32_t d = U32At(b + 4);
                if (d == 0) {
                    return std::nullopt;
                }
                return static_cast<double>(n) / static_cast<double>(d);
            }
            case 10: {
                const auto n = static_cast<std::int32_t>(U32At(b));
                const auto d = static_cast<std::int32_t>(U32At(b + 4));
                if (d == 0) {
                    return std::nullopt;
                }
                return static_cast<double>(n) / static_cast<double>(d);
            }
            case 11: {
                const std::uint32_t bits = U32At(b);
                float f;
                std::memcpy(&f, &bits, sizeof f);
                return std::isfinite(f) ? std::optional<double>(f) : std::nullopt;
            }
            case 12: {
                const std::uint64_t lo = U32At(little_ ? b : b + 4);
                const std::uint64_t hi = U32At(little_ ? b + 4 : b);
                const std::uint64_t bits = lo | (hi << 32);
                double d;
                std::memcpy(&d, &bits, sizeof d);
                return std::isfinite(d) ? std::optional<double>(d) : std::nullopt;
            }
            default: return std::nullopt;
        }
    }

    std::string String(const Entry& e) {
        if (e.total == 0 || (e.type != 2 && e.type != 7 && e.type != 1)) {
            return {};
        }
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(e.total, kMaxStringBytes));
        std::string s(n, '\0');
        if (!Read(e.dataRel, s.data(), n)) {
            return {};
        }
        const std::size_t nul = s.find('\0');
        if (nul != std::string::npos) {
            s.resize(nul);
        }
        // Drop control characters, keep UTF-8 bytes as they are.
        std::erase_if(s, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
        const auto first = s.find_first_not_of(' ');
        if (first == std::string::npos) {
            return {};
        }
        const auto last = s.find_last_not_of(' ');
        return s.substr(first, last - first + 1);
    }

private:
    IByteSource& source_;
    std::uint64_t base_;
    std::uint64_t length_;
    bool little_ = true;
    std::uint64_t firstIfd_ = 0;
};

void SetString(std::string& field, std::string value) {
    if (field.empty() && !value.empty()) {
        field = std::move(value);
    }
}

template <typename T>
void SetOptional(std::optional<T>& field, std::optional<T> value) {
    if (!field && value) {
        field = value;
    }
}

std::optional<double> Positive(std::optional<double> v, double maxValue) {
    if (v && *v > 0.0 && *v < maxValue) {
        return v;
    }
    return std::nullopt;
}

std::optional<std::uint16_t> AsU16(std::optional<double> v) {
    if (v && *v >= 0.0 && *v <= 65535.0) {
        return static_cast<std::uint16_t>(*v);
    }
    return std::nullopt;
}

std::optional<double> GpsDegrees(TiffBlock& t, const Entry& e) {
    if (e.count < 1) {
        return std::nullopt;
    }
    const auto d = t.Number(e, 0);
    if (!d) {
        return std::nullopt;
    }
    double value = *d;
    if (e.count >= 2) {
        if (const auto m = t.Number(e, 1)) {
            value += *m / 60.0;
        }
    }
    if (e.count >= 3) {
        if (const auto s = t.Number(e, 2)) {
            value += *s / 3600.0;
        }
    }
    return std::isfinite(value) ? std::optional<double>(value) : std::nullopt;
}

class IfdWalker {
public:
    IfdWalker(TiffBlock& tiff, ExifData& out) : t_(tiff), out_(out) {}

    void Walk(std::uint64_t rel, ExifIfdKind kind, int depth) {
        if (depth > kMaxIfdDepth || rel == 0 || std::find(visited_.begin(), visited_.end(), rel) != visited_.end()) {
            return;
        }
        visited_.push_back(rel);
        const auto count = t_.U16(rel);
        if (!count) {
            return;
        }
        out_.present = true;
        const std::uint32_t n = std::min<std::uint32_t>(*count, kMaxIfdEntries);
        std::uint64_t exifPointer = 0;
        std::uint64_t gpsPointer = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto entry = t_.ReadEntry(rel + 2 + static_cast<std::uint64_t>(i) * 12);
            if (!entry) {
                break;  // the IFD runs past the block
            }
            const Entry& e = *entry;
            if (kind == ExifIfdKind::Gps) {
                HandleGps(e);
                continue;
            }
            if (kind == ExifIfdKind::Primary) {
                switch (e.tag) {
                    case kTagExifIfd:
                        if (const auto v = t_.Number(e)) {
                            exifPointer = static_cast<std::uint64_t>(*v);
                        }
                        continue;
                    case kTagGpsIfd:
                        if (const auto v = t_.Number(e)) {
                            gpsPointer = static_cast<std::uint64_t>(*v);
                        }
                        continue;
                    default: break;
                }
            }
            HandleTag(e, kind);
        }
        if (gpsLat_ && gpsLatRef_ != 0) {
            SetOptional(out_.gpsLatitude, std::optional<double>(gpsLatRef_ == 'S' ? -*gpsLat_ : *gpsLat_));
        }
        if (gpsLon_ && gpsLonRef_ != 0) {
            SetOptional(out_.gpsLongitude, std::optional<double>(gpsLonRef_ == 'W' ? -*gpsLon_ : *gpsLon_));
        }
        if (gpsAlt_) {
            SetOptional(out_.gpsAltitude, std::optional<double>(gpsAltRef_ == 1 ? -*gpsAlt_ : *gpsAlt_));
        }
        if (exifPointer != 0) {
            Walk(exifPointer, ExifIfdKind::Exif, depth + 1);
        }
        if (gpsPointer != 0) {
            Walk(gpsPointer, ExifIfdKind::Gps, depth + 1);
        }
    }

private:
    void HandleTag(const Entry& e, ExifIfdKind kind) {
        switch (e.tag) {
            case kTagMake: SetString(out_.make, t_.String(e)); break;
            case kTagModel: SetString(out_.model, t_.String(e)); break;
            case kTagSoftware: SetString(out_.software, t_.String(e)); break;
            case kTagDateTime:
                if (dateTime_.empty()) {
                    dateTime_ = t_.String(e);
                }
                break;
            case kTagOrientation:
                if (out_.orientation == 0) {
                    const auto v = t_.Number(e);
                    if (v && *v >= 1.0 && *v <= 8.0) {
                        out_.orientation = static_cast<int>(*v);
                    }
                }
                break;
            case kTagBitsPerSample:
                if (kind == ExifIfdKind::Primary && out_.bitsPerSample == 0) {
                    if (const auto v = AsU16(t_.Number(e))) {
                        out_.bitsPerSample = *v;
                    }
                }
                break;
            case kTagSampleFormat:
                if (kind == ExifIfdKind::Primary && out_.sampleFormat == 0) {
                    if (const auto v = AsU16(t_.Number(e))) {
                        out_.sampleFormat = *v;
                    }
                }
                break;
            case kTagIccProfile:
                if (kind == ExifIfdKind::Primary && out_.iccOffset == 0 && e.total > 128 && e.total < (64u << 20)) {
                    out_.iccOffset = t_.Base() + e.dataRel;
                    out_.iccLength = static_cast<std::uint32_t>(e.total);
                }
                break;
            case kTagExposureTime: SetOptional(out_.exposureTime, Positive(t_.Number(e), 1e6)); break;
            case kTagFNumber: SetOptional(out_.fNumber, Positive(t_.Number(e), 1000.0)); break;
            case kTagFocalLength: SetOptional(out_.focalLength, Positive(t_.Number(e), 1e5)); break;
            case kTagFocalLength35: SetOptional(out_.focalLength35, Positive(t_.Number(e), 1e5)); break;
            case kTagExposureBias: {
                const auto v = t_.Number(e);
                if (v && std::fabs(*v) <= 100.0) {
                    SetOptional(out_.exposureBias, v);
                }
                break;
            }
            case kTagIso: {
                const auto v = Positive(t_.Number(e), 1e7);
                if (v) {
                    SetOptional(out_.iso, std::optional<std::uint32_t>(static_cast<std::uint32_t>(*v)));
                }
                break;
            }
            case kTagIsoSpeed: {
                const auto v = Positive(t_.Number(e), 1e9);
                if (v) {
                    SetOptional(out_.iso, std::optional<std::uint32_t>(static_cast<std::uint32_t>(*v)));
                }
                break;
            }
            case kTagExposureProgram: SetOptional(out_.exposureProgram, AsU16(t_.Number(e))); break;
            case kTagMeteringMode: SetOptional(out_.meteringMode, AsU16(t_.Number(e))); break;
            case kTagWhiteBalance: SetOptional(out_.whiteBalance, AsU16(t_.Number(e))); break;
            case kTagFlash: SetOptional(out_.flash, AsU16(t_.Number(e))); break;
            case kTagDateTimeOriginal: SetString(out_.dateTimeOriginal, t_.String(e)); break;
            case kTagOffsetTimeOriginal: SetString(out_.offsetTimeOriginal, t_.String(e)); break;
            case kTagLensMake: SetString(out_.lensMake, t_.String(e)); break;
            case kTagLensModel: SetString(out_.lensModel, t_.String(e)); break;
            default: break;
        }
    }

    void HandleGps(const Entry& e) {
        switch (e.tag) {
            case kTagGpsLatitudeRef: {
                const std::string s = t_.String(e);
                gpsLatRef_ = s.empty() ? 0 : s[0];
                break;
            }
            case kTagGpsLongitudeRef: {
                const std::string s = t_.String(e);
                gpsLonRef_ = s.empty() ? 0 : s[0];
                break;
            }
            case kTagGpsLatitude: {
                const auto v = GpsDegrees(t_, e);
                if (v && *v >= 0.0 && *v <= 90.0) {
                    gpsLat_ = v;
                }
                break;
            }
            case kTagGpsLongitude: {
                const auto v = GpsDegrees(t_, e);
                if (v && *v >= 0.0 && *v <= 180.0) {
                    gpsLon_ = v;
                }
                break;
            }
            case kTagGpsAltitudeRef:
                if (const auto v = t_.Number(e)) {
                    gpsAltRef_ = static_cast<int>(*v);
                }
                break;
            case kTagGpsAltitude: {
                const auto v = t_.Number(e);
                if (v && std::fabs(*v) < 1e6) {
                    gpsAlt_ = v;
                }
                break;
            }
            default: break;
        }
    }

public:
    std::string TakePendingDateTime() { return std::move(dateTime_); }

private:
    TiffBlock& t_;
    ExifData& out_;
    std::vector<std::uint64_t> visited_;
    std::string dateTime_;
    std::optional<double> gpsLat_;
    std::optional<double> gpsLon_;
    std::optional<double> gpsAlt_;
    char gpsLatRef_ = 0;
    char gpsLonRef_ = 0;
    int gpsAltRef_ = 0;
};

std::string Trimmed(double value, int maxDecimals) {
    return FormatTrimmedDecimal(value, maxDecimals);
}

}  // namespace

std::string FormatTrimmedDecimal(double value, int maxDecimals) {
    if (!std::isfinite(value) || maxDecimals < 0 || maxDecimals > 12) {
        return {};
    }
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, value, std::chars_format::fixed, maxDecimals);
    if (r.ec != std::errc()) {
        return {};
    }
    std::string s(buf, r.ptr);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') {
            s.pop_back();
        }
        if (!s.empty() && s.back() == '.') {
            s.pop_back();
        }
    }
    if (s == "-0") {
        s = "0";
    }
    return s;
}

bool ParseExifTiff(IByteSource& source, std::uint64_t tiffOffset, std::uint64_t tiffLength, ExifData& into,
                   ExifIfdKind firstIfd) {
    if (tiffOffset > source.Size()) {
        return false;
    }
    const std::uint64_t length = std::min(tiffLength, source.Size() - tiffOffset);
    TiffBlock tiff(source, tiffOffset, length);
    if (!tiff.Init()) {
        return false;
    }
    IfdWalker walker(tiff, into);
    walker.Walk(tiff.FirstIfd(), firstIfd, 0);
    // DateTime (IFD0) only when no DateTimeOriginal was found anywhere.
    std::string fallback = walker.TakePendingDateTime();
    if (into.dateTimeOriginal.empty() && !fallback.empty()) {
        into.dateTimeOriginal = std::move(fallback);
    }
    return true;
}

ExifData ParseExifBlock(const std::uint8_t* data, std::size_t size) {
    ExifData out;
    if (data == nullptr) {
        return out;
    }
    if (size >= 6 && std::memcmp(data, "Exif\0\0", 6) == 0) {
        data += 6;
        size -= 6;
    }
    MemoryByteSource source(std::as_bytes(std::span<const std::uint8_t>(data, size)));
    ParseExifTiff(source, 0, size, out);
    return out;
}

std::string FormatExposureTime(double seconds) {
    if (!(seconds > 0.0) || !std::isfinite(seconds)) {
        return {};
    }
    if (seconds >= 0.95) {
        if (std::fabs(seconds - std::round(seconds)) < 0.05) {
            return Trimmed(std::round(seconds), 0) + " s";
        }
        return Trimmed(seconds, 1) + " s";
    }
    const double inverse = 1.0 / seconds;
    if (inverse >= 1.5) {
        return "1/" + Trimmed(std::round(inverse), 0) + " s";
    }
    return Trimmed(seconds, 1) + " s";
}

std::string FormatFNumber(double fNumber) {
    if (!(fNumber > 0.0) || !std::isfinite(fNumber)) {
        return {};
    }
    return "f/" + Trimmed(fNumber, 1);
}

std::string FormatFocalLength(double millimetres) {
    if (!(millimetres > 0.0) || !std::isfinite(millimetres)) {
        return {};
    }
    return Trimmed(millimetres, 1) + " mm";
}

std::string FormatExposureBias(double ev) {
    if (!std::isfinite(ev)) {
        return {};
    }
    const std::string magnitude = Trimmed(std::fabs(ev), 1);
    if (magnitude == "0") {
        return "0 EV";
    }
    return (ev < 0.0 ? "-" : "+") + magnitude + " EV";
}

std::string FormatGpsCoordinate(double degrees, bool latitude) {
    if (!std::isfinite(degrees)) {
        return {};
    }
    const char* hemisphere = latitude ? (degrees < 0.0 ? "S" : "N") : (degrees < 0.0 ? "W" : "E");
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, std::fabs(degrees), std::chars_format::fixed, 6);
    if (r.ec != std::errc()) {
        return {};
    }
    return std::string(buf, r.ptr) + "\xC2\xB0 " + hemisphere;  // "°"
}

std::string FormatExifDateTime(std::string_view text) {
    std::string s(text);
    const auto first = s.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    s = s.substr(first, s.find_last_not_of(' ') - first + 1);
    auto digit = [&](std::size_t i) { return i < s.size() && s[i] >= '0' && s[i] <= '9'; };
    if (s.size() >= 10 && digit(0) && digit(1) && digit(2) && digit(3) && s[4] == ':' && digit(5) && digit(6) &&
        s[7] == ':' && digit(8) && digit(9)) {
        s[4] = '-';
        s[7] = '-';
    }
    return s;
}

const char* ExifWhiteBalanceToken(std::uint16_t value) noexcept {
    return value == 1 ? "manual" : (value == 0 ? "auto" : "");
}

const char* ExifMeteringToken(std::uint16_t value) noexcept {
    switch (value) {
        case 1: return "average";
        case 2: return "center";
        case 3: return "spot";
        case 4: return "multi-spot";
        case 5: return "pattern";
        case 6: return "partial";
        case 255: return "other";
        default: return "";
    }
}

const char* ExifExposureProgramToken(std::uint16_t value) noexcept {
    switch (value) {
        case 1: return "manual";
        case 2: return "program";
        case 3: return "aperture";
        case 4: return "shutter";
        case 5: return "creative";
        case 6: return "action";
        case 7: return "portrait";
        case 8: return "landscape";
        default: return "";
    }
}

const char* ExifFlashToken(std::uint16_t value) noexcept {
    return (value & 1u) != 0 ? "fired" : "off";
}

}  // namespace yaiv::core
