// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "yaiv/core/image_decoder.h"
#include "yaiv/core/pixel_pack.h"

namespace yaiv::native::shell {

struct ThumbnailSize {
    std::uint32_t width;
    std::uint32_t height;

    std::uint32_t Edge() const noexcept { return std::max(width, height); }
    std::uint64_t Pixels() const noexcept { return static_cast<std::uint64_t>(width) * height; }

    bool Valid() const noexcept {
        return width && height && width <= 40000 && height <= 40000 && Pixels() <= 120000000;
    }

    ThumbnailSize Fit(const core::DecodeRequest& request) const noexcept {
        const auto [w, h] = core::FitWithin(width, height, request.maxWidth, request.maxHeight);
        return {w, h};
    }
};

// Average each source pixel once into the box for its output pixel. TIFF can
// provide row segments from tiles. PNG can provide the whole row as it decodes.
class ThumbnailArea {
public:
    ThumbnailArea(ThumbnailSize source, ThumbnailSize target)
        : target_(target), xEdges_(Edges(source.width, target.width)),
          xBins_(Bins(xEdges_, source.width)), yBins_(Bins(Edges(source.height, target.height), source.height)),
          sums_(target.Pixels()) {}

    template <class Sample, unsigned Channels>
    void AddRow(const Sample* data, std::uint32_t y, std::uint32_t x, std::uint32_t count) noexcept {
        static_assert(Channels == 1 || Channels == 3);
        const auto end = x + count;
        auto* dest = sums_.data() + static_cast<std::size_t>(yBins_[y]) * target_.width;
        for (auto bin = xBins_[x]; x < end; ++bin) {
            const auto length = std::min(end, xEdges_[bin + 1]) - x;
            std::uint32_t red = 0, green = 0, blue = 0;
            for (std::uint32_t i = 0; i < length; ++i, data += Channels) {
                red += data[0];
                if constexpr (Channels == 3) {
                    green += data[1];
                    blue += data[2];
                }
            }
            auto& sum = dest[bin];
            sum.red += red;
            sum.green += Channels == 3 ? green : red;
            sum.blue += Channels == 3 ? blue : red;
            sum.count += length;
            x += length;
        }
    }

    core::FrameBuffer FinishBgra8(bool wide) const {
        auto frame = core::FrameBuffer::Allocate(target_.width, target_.height, core::PixelFormat::Bgra8Premultiplied);
        if (!frame.Valid()) return {};
        auto* pixels = reinterpret_cast<std::uint8_t*>(frame.Data());
        for (const auto& sum : sums_) {
            if (!sum.count) return {};
            const auto scale = wide ? 257u : 1u;
            *pixels++ = static_cast<std::uint8_t>(Quantize(sum.blue, static_cast<std::uint64_t>(sum.count) * scale));
            *pixels++ = static_cast<std::uint8_t>(Quantize(sum.green, static_cast<std::uint64_t>(sum.count) * scale));
            *pixels++ = static_cast<std::uint8_t>(Quantize(sum.red, static_cast<std::uint64_t>(sum.count) * scale));
            *pixels++ = 255;
        }
        return frame;
    }

    // Preserve 16-bit precision through the TIFF ICC conversion.
    std::vector<std::uint16_t> FinishRgb16(bool wide) const {
        std::vector<std::uint16_t> pixels(sums_.size() * 3);
        auto* dest = pixels.data();
        const auto factor = wide ? 1u : 257u;
        for (const auto& sum : sums_) {
            if (!sum.count) return {};
            *dest++ = static_cast<std::uint16_t>(Quantize(sum.red * factor, sum.count));
            *dest++ = static_cast<std::uint16_t>(Quantize(sum.green * factor, sum.count));
            *dest++ = static_cast<std::uint16_t>(Quantize(sum.blue * factor, sum.count));
        }
        return pixels;
    }

private:
    struct Sum {
        std::uint64_t red = 0, green = 0, blue = 0;
        std::uint32_t count = 0;
    };

    static std::vector<std::uint32_t> Edges(std::uint32_t from, std::uint32_t to) {
        std::vector<std::uint32_t> edges(to + 1);
        for (std::uint32_t i = 0; i <= to; ++i) edges[i] = i * from / to;
        return edges;
    }

    static std::vector<std::uint32_t> Bins(const std::vector<std::uint32_t>& edges, std::uint32_t length) {
        std::vector<std::uint32_t> bins(length);
        for (std::uint32_t i = 0; i < edges.size() - 1; ++i) {
            std::fill(bins.begin() + edges[i], bins.begin() + edges[i + 1], i);
        }
        return bins;
    }

    static std::uint64_t Quantize(std::uint64_t sum, std::uint64_t count) noexcept {
        return (sum + count / 2) / count;
    }

    ThumbnailSize target_;
    std::vector<std::uint32_t> xEdges_, xBins_, yBins_;
    std::vector<Sum> sums_;
};

inline core::DecodeResult MakeThumbnail(core::FrameBuffer frame) noexcept {
    core::DecodeResult result;
    if (frame.Valid()) {
        result.status = core::DecodeStatus::Ok;
        result.image.frame = std::move(frame);
    }
    return result;
}

}  // namespace yaiv::native::shell
