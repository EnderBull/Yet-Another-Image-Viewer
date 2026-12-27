// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/phase11_decoders.h"

#if defined(YAIV_HAVE_OPENEXR)

#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfFrameBuffer.h>
#include <OpenEXR/ImfHeader.h>
#include <OpenEXR/ImfIO.h>
#include <OpenEXR/ImfInputPart.h>
#include <OpenEXR/ImfMultiPartInputFile.h>
#include <OpenEXR/ImfPartType.h>
#include <OpenEXR/ImfStandardAttributes.h>
#include <OpenEXR/ImfTiledInputPart.h>

#include <fstream>
#include <stdexcept>

#include "codecs/linear_scene.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {
namespace {

using core::DecodeResult;
using core::DecodeStatus;
namespace exr = OPENEXR_IMF_NAMESPACE;
using IMATH_NAMESPACE::Box2i;

class ExrStream final : public exr::IStream {
public:
    ExrStream(std::istream& file, std::streamoff length) : IStream("OpenEXR"), file_(file), length_(length) {}

    bool read(char* data, int n) override {
        if (!file_.read(data, n)) {
            throw std::runtime_error("cannot read EXR stream");
        }
        return file_.tellg() < length_;
    }
    std::uint64_t tellg() override {
        const auto p = file_.tellg();
        if (p < 0) {
            throw std::runtime_error("invalid EXR stream position");
        }
        return static_cast<std::uint64_t>(p);
    }
    void seekg(std::uint64_t offset) override {
        if (offset > static_cast<std::uint64_t>(length_) || !file_.seekg(static_cast<std::streamoff>(offset))) {
            throw std::runtime_error("cannot seek EXR stream");
        }
    }
    void clear() override { file_.clear(); }

private:
    std::istream& file_;
    std::streamoff length_;
};

struct Channels {
    std::array<std::string, 4> names;
    bool gray = false;
    bool alpha = false;
    int preference = 0;
};

Channels FindChannels(const exr::Header& header) {
    const auto& list = header.channels();
    const auto at = [&](const std::string& name) {
        const auto* channel = list.findChannel(name);
        return channel && channel->xSampling == 1 && channel->ySampling == 1 && channel->type != exr::UINT;
    };
    for (const auto prefix : {std::string_view("beauty."), std::string_view{}}) {
        const std::string layer(prefix);
        Channels channels{{layer + "R", layer + "G", layer + "B", layer + "A"}};
        if (at(channels.names[0]) && at(channels.names[1]) && at(channels.names[2])) {
            channels.alpha = at(channels.names[3]);
            channels.preference = prefix.empty() ? 2 : 3;
            return channels;
        }
    }
    if (at("Y") && !list.findChannel("RY") && !list.findChannel("BY")) {
        return {{"Y", "", "", "A"}, true, at("A"), 1};
    }
    return {};
}

bool Dimensions(const Box2i& box, std::uint32_t& w, std::uint32_t& h) {
    const auto width = static_cast<std::int64_t>(box.max.x) - box.min.x + 1;
    const auto height = static_cast<std::int64_t>(box.max.y) - box.min.y + 1;
    if (width <= 0 || height <= 0 || width > (1u << 27) / height) {
        return false;
    }
    w = static_cast<std::uint32_t>(width);
    h = static_cast<std::uint32_t>(height);
    return true;
}

class ExrBand {
public:
    explicit ExrBand(const Channels& channels) : channels_(channels) {}

    exr::FrameBuffer SetWindow(const Box2i& band) {
        box_ = band;
        std::uint32_t width = 0, height = 0;
        if (!Dimensions(band, width, height)) {
            throw std::runtime_error("invalid EXR band size");
        }
#ifdef YAIV_SHELL_EXTENDED
        if (static_cast<std::uint64_t>(width) * height > (4u << 20))
            throw std::runtime_error("EXR thumbnail band too large");
#endif
        width_ = width;
        rows_.resize(static_cast<std::size_t>(width) * height * 4);
        exr::FrameBuffer frame;
        for (unsigned c = 0; c < channels_.names.size(); ++c) {
            if ((c == 3 && !channels_.alpha) || channels_.names[c].empty()) {
                continue;
            }
            frame.insert(channels_.names[c], exr::Slice::Make(exr::FLOAT, rows_.data() + c, band,
                                                             4 * sizeof(float), width * 4ull * sizeof(float)));
        }
        return frame;
    }

    bool Add(SceneBins& scene, const Box2i& display, core::CancellationToken cancel) const {
        const auto x0 = std::max(box_.min.x, display.min.x);
        const auto y0 = std::max(box_.min.y, display.min.y);
        const auto x1 = std::min(box_.max.x, display.max.x);
        const auto y1 = std::min(box_.max.y, display.max.y);
        for (std::int64_t y = y0; y <= y1; ++y) {
            if (cancel.IsCancelled()) {
                return false;
            }
            for (std::int64_t x = x0; x <= x1; ++x) {
                const auto* in = rows_.data() + ((y - box_.min.y) * width_ + (x - box_.min.x)) * 4;
                auto* out = scene.At(static_cast<std::uint32_t>(x - display.min.x),
                                     static_cast<std::uint32_t>(y - display.min.y));
                for (unsigned c = 0; c < 3; ++c) {
                    out[c] += FiniteSceneSample(in[channels_.gray ? 0 : c]);
                }
                if (channels_.alpha) {
                    out[3] += std::clamp(FiniteSceneSample(in[3]), 0.0f, 1.0f);
                }
            }
        }
        return true;
    }

private:
    const Channels& channels_;
    Box2i box_;
    std::uint32_t width_ = 0;
    std::vector<float> rows_;
};

DecodeResult DecodePart(exr::MultiPartInputFile& file, int index, const Channels& channels,
                        const core::DecodeRequest& request) {
    const auto& header = file.header(index);
    auto display = header.displayWindow();
    const auto data = header.dataWindow();
    std::uint32_t sourceWidth = 0, sourceHeight = 0, dataWidth = 0, dataHeight = 0;
    if (!Dimensions(display, sourceWidth, sourceHeight) || !Dimensions(data, dataWidth, dataHeight)) {
        return Fail(DecodeStatus::OutOfMemory, "OpenEXR: unsupported image size");
    }
    std::optional<core::Matrix3> matrix;
    if (!channels.gray && exr::hasChromaticities(header)) {
        const auto& c = exr::chromaticities(header);
        matrix = ScenePrimariesToBt709({c.red.x, c.red.y, c.green.x, c.green.y,
                                      c.blue.x, c.blue.y, c.white.x, c.white.y});
        if (!matrix) {
            return Fail(DecodeStatus::Corrupt, "OpenEXR: invalid chromaticities");
        }
    }
    const auto channelCount = channels.alpha ? 4u : 3u;
    ExrBand band(channels);
    if (exr::isTiled(header.type())) {
        exr::TiledInputPart part(file, index);
        int level = 0;
        auto w = sourceWidth;
        auto h = sourceHeight;
        if (request.quality == core::QualityTier::Preview && display == data && part.levelMode() == exr::MIPMAP_LEVELS) {
            const auto [targetW, targetH] = core::FitWithin(w, h, request.maxWidth, request.maxHeight);
            while (level + 1 < part.numLevels() &&
                   part.levelWidth(level + 1) >= static_cast<int>(targetW) &&
                   part.levelHeight(level + 1) >= static_cast<int>(targetH)) {
                ++level;
            }
            if (level > 0) {
                display = part.dataWindowForLevel(level);
                if (!Dimensions(display, w, h)) {
                    return Fail(DecodeStatus::Corrupt, "OpenEXR: invalid mip level");
                }
            }
        }
        SceneBins scene(w, h, SceneBinStep(w, h, request), channelCount);
        const auto window = part.dataWindowForLevel(level, level);
        const auto xTiles = part.numXTiles(level);
        const auto yTiles = part.numYTiles(level);
        for (int y = 0; y < yTiles; ++y) {
            if (request.cancel.IsCancelled()) {
                return Fail(DecodeStatus::Cancelled, "cancelled");
            }
            const auto tile = part.dataWindowForTile(0, y, level, level);
            if (tile.max.y < display.min.y || tile.min.y > display.max.y) {
                continue;
            }
            const Box2i box{{window.min.x, tile.min.y}, {window.max.x, tile.max.y}};
            part.setFrameBuffer(band.SetWindow(box));
            part.readTiles(0, xTiles - 1, y, y, level, level);
            if (!band.Add(scene, display, request.cancel)) {
                return Fail(DecodeStatus::Cancelled, "cancelled");
            }
        }
        return scene.Finish("OpenEXR", sourceWidth, sourceHeight, channels.alpha, request, matrix);
    }
    SceneBins scene(sourceWidth, sourceHeight, SceneBinStep(sourceWidth, sourceHeight, request), channelCount);
    exr::InputPart part(file, index);
    const auto firstY = std::max(data.min.y, display.min.y);
    const auto lastY = std::min(data.max.y, display.max.y);
    constexpr int rowsPerBand = 64;
    for (std::int64_t y = firstY; y <= lastY; y += rowsPerBand) {
        if (request.cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        const auto start = static_cast<int>(y);
        const auto end = static_cast<int>(std::min<std::int64_t>(y + rowsPerBand - 1, lastY));
        const Box2i box{{data.min.x, start}, {data.max.x, end}};
        part.setFrameBuffer(band.SetWindow(box));
        part.readPixels(start, end);
        if (!band.Add(scene, display, request.cancel)) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
    }
    return scene.Finish("OpenEXR", sourceWidth, sourceHeight, channels.alpha, request, matrix);
}

}  // namespace

DecodeResult ExrDecoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    std::ifstream file(core::PathFromUtf8(path), std::ios::binary);
    if (!file) {
        return Fail(DecodeStatus::NotFound, "OpenEXR: cannot open file");
    }
    return DecodeExrStream(file, request);
}

DecodeResult DecodeExrStream(std::istream& file, const core::DecodeRequest& request) {
    file.seekg(0, std::ios::end);
    const auto length = static_cast<std::streamoff>(file.tellg());
    std::array<unsigned char, 4> magic{};
    if (length < 8 || !file.seekg(0).read(reinterpret_cast<char*>(magic.data()), magic.size()) ||
        magic != std::array<unsigned char, 4>{0x76, 0x2f, 0x31, 0x01}) {
        return Fail(DecodeStatus::Unsupported, "not an OpenEXR image");
    }
    file.seekg(0);
    try {
        ExrStream stream(file, length);
        const auto threads = core::ScopedDecodeThreadLimit::Cap(2);
        exr::MultiPartInputFile input(stream, static_cast<int>(threads > 1 ? threads : 0), false);
        Channels selected;
        int index = -1;
        for (int i = 0; i < input.parts(); ++i) {
            if (request.cancel.IsCancelled()) {
                return Fail(DecodeStatus::Cancelled, "cancelled");
            }
            const auto& header = input.header(i);
            if (exr::isDeepData(header.type())) {
                continue;
            }
            auto channels = FindChannels(header);
            if (channels.preference && header.hasName() && header.name() == "beauty") {
                channels.preference += 3;
            }
            if (channels.preference > selected.preference) {
                index = i;
                selected = std::move(channels);
            }
        }
        if (index < 0) {
            return Fail(DecodeStatus::Unsupported, "OpenEXR: no flat RGB or luminance image");
        }
        return DecodePart(input, index, selected, request);
    } catch (const std::bad_alloc&) {
        return Fail(DecodeStatus::OutOfMemory, "OpenEXR: out of memory");
    } catch (const std::exception&) {
        return Fail(DecodeStatus::Corrupt, "OpenEXR: cannot read image");
    }
}

}  // namespace yaiv::native::codecs

#endif
