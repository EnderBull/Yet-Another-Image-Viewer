// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/phase11_decoders.h"

#include <cstring>
#include <fstream>
#include <sstream>

#include "codecs/linear_scene.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {
namespace {

using core::DecodeResult;
using core::DecodeStatus;
using Rgbe = std::array<std::uint8_t, 4>;

bool ReadLine(std::istream& file, std::string& line) {
    line.clear();
    char c;
    while (line.size() < 8192 && file.get(c)) {
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return true;
        }
        line += c;
    }
    return false;
}

class PixelStream {
public:
    explicit PixelStream(std::streambuf& input) : input_(input) {}

    const std::uint8_t* Read(std::size_t count) {
        if (count > end_ - at_) {
            const auto pending = end_ - at_;
            std::memmove(buffer_.data(), buffer_.data() + at_, pending);
            end_ = pending + static_cast<std::size_t>(input_.sgetn(reinterpret_cast<char*>(buffer_.data() + pending),
                                                                 buffer_.size() - pending));
            at_ = 0;
            if (count > end_) {
                return nullptr;
            }
        }
        const auto* bytes = buffer_.data() + at_;
        at_ += count;
        return bytes;
    }

private:
    std::streambuf& input_;
    std::array<std::uint8_t, 64u << 10> buffer_;
    std::size_t at_ = 0;
    std::size_t end_ = 0;
};

bool ReadScanline(PixelStream& file, std::vector<Rgbe>& row) {
    const auto* p = file.Read(4);
    if (!p) {
        return false;
    }
    const auto n = row.size();
    if (n >= 8 && n <= 32767 && p[0] == 2 && p[1] == 2 && p[2] < 128) {
        if (static_cast<std::size_t>((p[2] << 8) | p[3]) != n) {
            return false;
        }
        for (std::size_t c = 0; c < 4; ++c) {
            for (std::size_t at = 0; at < n;) {
                const auto* packet = file.Read(1);
                if (!packet || *packet == 0) {
                    return false;
                }
                const auto code = *packet;
                const bool repeat = code > 128;
                const auto count = static_cast<std::size_t>(repeat ? code - 128 : code);
                const auto* values = file.Read(repeat ? 1 : count);
                if (count > n - at || !values) {
                    return false;
                }
                for (std::size_t i = 0; i < count; ++i) {
                    row[at++][c] = values[repeat ? 0 : i];
                }
            }
        }
        return true;
    }
    // Legacy run markers encode the repeat length in successive low-to-high bytes.
    unsigned shift = 0;
    for (std::size_t at = 0;;) {
        if (p[0] == 1 && p[1] == 1 && p[2] == 1) {
            if (at == 0 || shift >= 32) {
                return false;
            }
            const auto count = static_cast<std::size_t>(p[3]) << shift;
            if (count > n - at) {
                return false;
            }
            std::fill_n(row.begin() + at, count, row[at - 1]);
            at += count;
            shift += 8;
        } else {
            std::memcpy(row[at++].data(), p, 4);
            shift = 0;
        }
        if (at == n || !(p = file.Read(4))) {
            return at == n;
        }
    }
}

bool Axis(std::string_view value) {
    return value.size() == 2 && (value[0] == '+' || value[0] == '-') && (value[1] == 'X' || value[1] == 'Y');
}

std::uint32_t Upright(std::string_view axis, std::uint32_t index, std::uint32_t length) {
    const bool positive = axis[0] == '+';
    return positive == (axis[1] == 'X') ? index : length - index - 1;
}

}  // namespace

DecodeResult RadianceDecoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    std::ifstream file(core::PathFromUtf8(path), std::ios::binary);
    if (!file) {
        return Fail(DecodeStatus::NotFound, "Radiance HDR: cannot open file");
    }
    return DecodeRadianceStream(file, request);
}

DecodeResult DecodeRadianceStream(std::istream& file, const core::DecodeRequest& request) {
    std::string line;
    if (!ReadLine(file, line) || (line != "#?RADIANCE" && line != "#?RGBE")) {
        return Fail(DecodeStatus::Unsupported, "not a Radiance picture");
    }
    std::string format;
    double exposure = 1;
    std::array<double, 3> colorCorrection{1, 1, 1};
    std::array<float, 8> primaries{0.640f, 0.330f, 0.290f, 0.600f, 0.150f, 0.060f, 1.0f / 3, 1.0f / 3};
    std::size_t headerBytes = 0;
    for (;;) {
        if (!ReadLine(file, line) || (headerBytes += line.size() + 1) > (1u << 20)) {
            return Fail(DecodeStatus::Corrupt, "Radiance HDR: invalid header");
        }
        if (line.empty()) {
            break;
        }
        if (line.starts_with("FORMAT=")) {
            format = line.substr(7);
        } else if (line.starts_with("EXPOSURE=")) {
            double factor = 0;
            std::istringstream value(line.substr(9));
            value.imbue(std::locale::classic());
            if (value >> factor && std::isfinite(factor) && factor > 0) {
                exposure *= factor;
            }
        } else if (line.starts_with("COLORCORR=")) {
            std::istringstream value(line.substr(10));
            value.imbue(std::locale::classic());
            for (auto& correction : colorCorrection) {
                double factor = 0;
                if (!(value >> factor) || !(factor > 0) || !std::isfinite(correction *= factor)) {
                    return Fail(DecodeStatus::Corrupt, "Radiance HDR: invalid color correction");
                }
            }
        } else if (line.starts_with("PRIMARIES=")) {
            std::istringstream value(line.substr(10));
            value.imbue(std::locale::classic());
            for (auto& v : primaries) {
                if (!(value >> v)) {
                    return Fail(DecodeStatus::Corrupt, "Radiance HDR: invalid primaries");
                }
            }
        }
    }
    const bool xyze = format == "32-bit_rle_xyze";
    if (!xyze && format != "32-bit_rle_rgbe") {
        return Fail(DecodeStatus::Unsupported, "Radiance HDR: unsupported pixel format");
    }
    if (!ReadLine(file, line)) {
        return Fail(DecodeStatus::Corrupt, "Radiance HDR: missing resolution");
    }
    std::string major, minor;
    std::uint32_t lines = 0, length = 0;
    std::istringstream res(line);
    if (!(res >> major >> lines >> minor >> length) || !Axis(major) || !Axis(minor) ||
        major[1] == minor[1] || !lines || !length || static_cast<std::uint64_t>(lines) * length > (1u << 27)) {
        return Fail(DecodeStatus::Corrupt, "Radiance HDR: unsupported resolution");
    }
#ifdef YAIV_SHELL_EXTENDED
    if (length > (1u << 20) || lines > (1u << 20))
        return Fail(DecodeStatus::OutOfMemory, "Radiance HDR: thumbnail too large");
#endif
    const bool vertical = major[1] == 'Y';
    const auto w = vertical ? length : lines;
    const auto h = vertical ? lines : length;
    const auto step = SceneBinStep(w, h, request);
    const auto matrix = xyze ? std::optional{ kXyzToBt709 } : ScenePrimariesToBt709(primaries);
    if (!matrix) {
        return Fail(DecodeStatus::Corrupt, "Radiance HDR: invalid primaries");
    }
    if (!std::isfinite(exposure) || !(exposure > 0)) {
        return Fail(DecodeStatus::Corrupt, "Radiance HDR: invalid exposure");
    }
    std::array<std::array<double, 3>, 256> scales{};
    for (std::size_t e = 1; e < scales.size(); ++e) {
        const double multiplier = std::ldexp(1.0 / exposure, static_cast<int>(e) - 136);
        for (std::size_t c = 0; c < 3; ++c) {
            scales[e][c] = xyze ? multiplier : multiplier / colorCorrection[c];
        }
    }
    SceneBins bins(w, h, step, 3);
    std::vector<Rgbe> scanline(length);
    PixelStream pixels(*file.rdbuf());
    for (std::uint32_t j = 0; j < lines; ++j) {
        if (request.cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        if (!ReadScanline(pixels, scanline)) {
            return Fail(DecodeStatus::Corrupt, "Radiance HDR: truncated scanline");
        }
        const auto a = Upright(major, j, lines);
        for (std::uint32_t i = 0; i < length; ++i) {
            const auto& p = scanline[i];
            const auto b = Upright(minor, i, length);
            auto* out = bins.At(vertical ? b : a, vertical ? a : b);
            for (std::size_t c = 0; c < 3; ++c) {
                out[c] += static_cast<float>(std::min(65504.0, (p[c] + 0.5) * scales[p[3]][c]));
            }
        }
    }
    return bins.Finish("Radiance HDR", w, h, false, request, matrix);
}

}  // namespace yaiv::native::codecs
