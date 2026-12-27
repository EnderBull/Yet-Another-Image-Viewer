// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/phase11_decoders.h"

#if defined(YAIV_HAVE_OPENJPEG)

#include <openjpeg.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <memory>

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {
namespace {

using core::DecodeResult;
using core::DecodeStatus;

struct Input {
    std::istream& file;
    std::uint64_t size;
    core::CancellationToken cancel;
};

OPJ_SIZE_T Read(void* dst, OPJ_SIZE_T length, void* opaque) {
    auto& input = *static_cast<Input*>(opaque);
    if (input.cancel.IsCancelled()) {
        return static_cast<OPJ_SIZE_T>(-1);
    }
    input.file.read(static_cast<char*>(dst), static_cast<std::streamsize>(length));
    const auto read = input.file.gcount();
    return read > 0 ? static_cast<OPJ_SIZE_T>(read) : static_cast<OPJ_SIZE_T>(-1);
}

OPJ_BOOL Seek(OPJ_OFF_T position, void* opaque) {
    auto& input = *static_cast<Input*>(opaque);
    if (input.cancel.IsCancelled() || position < 0 || static_cast<std::uint64_t>(position) > input.size) {
        return OPJ_FALSE;
    }
    input.file.clear();
    return input.file.seekg(position) ? OPJ_TRUE : OPJ_FALSE;
}

OPJ_OFF_T Skip(OPJ_OFF_T length, void* opaque) {
    auto& input = *static_cast<Input*>(opaque);
    const auto position = static_cast<OPJ_OFF_T>(input.file.tellg());
    if (position < 0 || length < -position || (length > 0 && static_cast<std::uint64_t>(length) >
        input.size - static_cast<std::uint64_t>(position))) {
        return -1;
    }
    return Seek(position + length, opaque) ? length : -1;
}

unsigned Reduction(opj_codec_t* codec, std::uint32_t w, std::uint32_t h, unsigned components,
                   const core::DecodeRequest& request) {
    if (request.quality != core::QualityTier::Preview) {
        return 0;
    }
    const auto [targetW, targetH] = core::FitWithin(w, h, request.maxWidth, request.maxHeight);
    if (w / targetW < 2 || h / targetH < 2) {
        return 0;
    }
    auto* info = opj_get_cstr_info(codec);
    if (!info) {
        return 0;
    }
    unsigned levels = 0;
    if (info->nbcomps == components && components > 0 && info->m_default_tile_info.tccp_info) {
        levels = info->m_default_tile_info.tccp_info[0].numresolutions;
        for (unsigned c = 1; c < components; ++c) {
            levels = std::min(levels, info->m_default_tile_info.tccp_info[c].numresolutions);
        }
    }
    opj_destroy_cstr_info(&info);
    unsigned reduce = 0;
    while (reduce + 1 < levels && w / 2 >= targetW && h / 2 >= targetH) {
        w /= 2;
        h /= 2;
        ++reduce;
    }
    return reduce;
}

// OpenJPEG returns the component planes before the application's color conversion.
// Component offsets are in that component's grid, including the image origin.
struct Component {
    const opj_image_comp_t& pixels;
    const opj_image_comp_t& base;
    std::uint64_t offsetX;
    std::uint64_t offsetY;
    std::uint64_t firstX;
    std::uint64_t firstY;
    bool sameGrid;
    float inverse;
    float shift;
    float center;

    Component(const opj_image_comp_t& c, const opj_image_comp_t& reference)
        : pixels(c), base(reference),
          offsetX((static_cast<std::uint64_t>(base.x0) * base.dx) >> c.factor),
          offsetY((static_cast<std::uint64_t>(base.y0) * base.dy) >> c.factor),
          firstX(c.x0 >> c.factor), firstY(c.y0 >> c.factor),
          sameGrid(c.w == base.w && c.h == base.h && c.dx == base.dx && c.dy == base.dy &&
                   c.x0 == base.x0 && c.y0 == base.y0),
          inverse(1.0f / static_cast<float>((std::uint32_t{1} << c.prec) - 1)),
          shift(c.sgnd ? static_cast<float>(std::uint32_t{1} << (c.prec - 1)) : 0.0f),
          center(static_cast<float>(std::uint32_t{1} << (c.prec - 1)) * inverse) {}

    float At(std::uint32_t x, std::uint32_t y) const noexcept {
        std::uint64_t cx = x, cy = y;
        if (!sameGrid) {
            const auto sx = (offsetX + static_cast<std::uint64_t>(x) * base.dx) / pixels.dx;
            const auto sy = (offsetY + static_cast<std::uint64_t>(y) * base.dy) / pixels.dy;
            cx = sx > firstX ? std::min<std::uint64_t>(pixels.w - 1, sx - firstX) : 0;
            cy = sy > firstY ? std::min<std::uint64_t>(pixels.h - 1, sy - firstY) : 0;
        }
        return (static_cast<float>(pixels.data[cy * pixels.w + cx]) + shift) * inverse;
    }
};

template <class T>
DecodeResult Render(const opj_image_t& source, unsigned colors, int alphaIndex, bool ycc, std::uint32_t originalW,
                    std::uint32_t originalH, const core::DecodeRequest& request) {
    const auto& base = source.comps[0];
    const auto w = base.w;
    const auto h = base.h;
    const bool alpha = alphaIndex >= 0;
    const auto channels = colors + (alpha ? 1 : 0);
    const bool premultiplied = alpha && source.comps[alphaIndex].alpha == 2;
    constexpr auto type = sizeof(T) == 1 ? core::SampleType::U8 : core::SampleType::U16;
    constexpr float full = sizeof(T) == 1 ? 255.0f : 65535.0f;
    const auto pack = [](float value) { return static_cast<T>(std::clamp(value, 0.0f, 1.0f) * full + 0.5f); };
    std::vector<Component> components;
    components.reserve(source.numcomps);
    for (unsigned c = 0; c < source.numcomps; ++c) {
        components.emplace_back(source.comps[c], base);
    }
    std::vector<T> pixels(static_cast<std::size_t>(w) * h * channels);
    auto* pixel = pixels.data();
    const bool copy8 = sizeof(T) == 1 && !ycc && !alpha &&
        std::all_of(source.comps, source.comps + colors, [&](const auto& c) {
            return c.prec == 8 && !c.sgnd && c.w == w && c.h == h && c.dx == base.dx && c.dy == base.dy &&
                c.x0 == base.x0 && c.y0 == base.y0;
        });
    for (std::uint32_t y = 0; y < h; ++y) {
        if (request.cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        for (std::uint32_t x = 0; x < w; ++x, pixel += channels) {
            if (copy8) {
                for (unsigned c = 0; c < colors; ++c) {
                    pixel[c] = static_cast<T>(std::clamp(source.comps[c].data[static_cast<std::size_t>(y) * w + x], 0, 255));
                }
            } else if (ycc) {
                const float luma = components[0].At(x, y);
                const float cb = components[1].At(x, y) - components[1].center;
                const float cr = components[2].At(x, y) - components[2].center;
                pixel[0] = pack(luma + 1.402f * cr);
                pixel[1] = pack(luma - 0.344136f * cb - 0.714136f * cr);
                pixel[2] = pack(luma + 1.772f * cb);
            } else {
                for (unsigned c = 0; c < colors; ++c) {
                    pixel[c] = pack(components[c].At(x, y));
                }
            }
            if (alpha) {
                pixel[colors] = pack(components[alphaIndex].At(x, y));
            }
        }
    }
    const auto model = colors == 1 ? core::ColorModel::Gray : colors == 4 ? core::ColorModel::Cmyk : core::ColorModel::Rgb;
    color::ConvertRequest convert;
    convert.view = {pixels.data(), static_cast<std::size_t>(w) * channels * sizeof(T), w, h, type, model,
                    alpha, premultiplied};
    if (source.icc_profile_buf && source.icc_profile_len) {
        convert.icc = {source.icc_profile_buf, source.icc_profile_len};
    }
    convert.allowWideGamut = request.allowHdrPromotion;
    convert.cancel = request.cancel;
    core::DecodedImage image;
    image.formatName = "JPEG 2000";
    auto status = color::ConvertToImage(image, convert);
    if (status == DecodeStatus::Ok) {
        status = FinishFrame(image, 1, originalW, originalH, request);
    }
    return status == DecodeStatus::Ok ? DecodeResult{status, std::move(image), {}} :
                                        Fail(status, "JPEG 2000: cannot render frame");
}

}  // namespace

DecodeResult Jpeg2000Decoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    const auto filesystemPath = core::PathFromUtf8(path);
    std::ifstream file(filesystemPath, std::ios::binary);
    if (!file) {
        return Fail(DecodeStatus::NotFound, "JPEG 2000: cannot open file");
    }
    return DecodeJpeg2000Stream(file, request);
}

DecodeResult DecodeJpeg2000Stream(std::istream& file, const core::DecodeRequest& request) {
    file.seekg(0, std::ios::end);
    const auto end = static_cast<std::streamoff>(file.tellg());
    std::array<std::uint8_t, 12> magic{};
    if (end < static_cast<std::streamoff>(magic.size()) ||
        !file.seekg(0).read(reinterpret_cast<char*>(magic.data()), magic.size())) {
        return Fail(DecodeStatus::Corrupt, "JPEG 2000: missing signature");
    }
    constexpr std::array<std::uint8_t, 12> jp2{0, 0, 0, 12, 'j', 'P', ' ', ' ', 13, 10, 135, 10};
    const bool boxed = magic == jp2;
    if (!boxed && !(magic[0] == 255 && magic[1] == 79 && magic[2] == 255 && magic[3] == 81)) {
        return Fail(DecodeStatus::Unsupported, "not a JPEG 2000 image");
    }
    Input input{file, static_cast<std::uint64_t>(end), request.cancel};
    const auto error = [&](const char* message) {
        return request.cancel.IsCancelled() ? Fail(DecodeStatus::Cancelled, "cancelled") : Fail(DecodeStatus::Corrupt, message);
    };
    unsigned reduce = 0;
    // Tile-specific coding styles can expose fewer resolutions than the main
    // header. Retry such files at full resolution.
    for (bool allowReduction : {true, false}) {
        if (!Seek(0, &input)) {
            return error("JPEG 2000: cannot rewind stream");
        }
        std::unique_ptr<opj_stream_t, decltype(&opj_stream_destroy)> stream(
            opj_stream_create(64u << 10, OPJ_TRUE), &opj_stream_destroy);
        std::unique_ptr<opj_codec_t, decltype(&opj_destroy_codec)> codec(opj_create_decompress(boxed ? OPJ_CODEC_JP2 : OPJ_CODEC_J2K),
                                                                        &opj_destroy_codec);
        if (!stream || !codec) {
            return Fail(DecodeStatus::OutOfMemory, "JPEG 2000: cannot allocate codec");
        }
        opj_stream_set_user_data(stream.get(), &input, nullptr);
        opj_stream_set_user_data_length(stream.get(), input.size);
        opj_stream_set_read_function(stream.get(), Read);
        opj_stream_set_skip_function(stream.get(), Skip);
        opj_stream_set_seek_function(stream.get(), Seek);
        opj_dparameters_t params{};
        opj_set_default_decoder_parameters(&params);
        if (!opj_setup_decoder(codec.get(), &params)) {
            return error("JPEG 2000: cannot initialise decoder");
        }
        opj_codec_set_threads(codec.get(), static_cast<int>(core::ScopedDecodeThreadLimit::Cap(2)));
        opj_image_t* raw = nullptr;
        const bool header = opj_read_header(stream.get(), codec.get(), &raw) != 0;
        std::unique_ptr<opj_image_t, decltype(&opj_image_destroy)> image(raw, &opj_image_destroy);
        if (!header || !image || image->x1 <= image->x0 || image->y1 <= image->y0 || !image->numcomps ||
            image->numcomps > 5) {
            return error("JPEG 2000: unsupported or invalid image header");
        }
        const auto w = image->x1 - image->x0;
        const auto h = image->y1 - image->y0;
        if (static_cast<std::uint64_t>(w) * h > (1u << 27)) {
            return Fail(DecodeStatus::OutOfMemory, "JPEG 2000: image too large");
        }
        reduce = allowReduction ? Reduction(codec.get(), w, h, image->numcomps, request) : 0;
#ifdef YAIV_SHELL_EXTENDED
        // Bound the component buffers, including a full-resolution retry.
        const auto scale = std::uint64_t{1} << reduce;
        if (((w + scale - 1) / scale) * ((h + scale - 1) / scale) * image->numcomps > (32ull << 20))
            return Fail(DecodeStatus::OutOfMemory, "JPEG 2000: thumbnail too large");
#endif
        if ((reduce && !opj_set_decoded_resolution_factor(codec.get(), reduce)) ||
            !opj_decode(codec.get(), stream.get(), image.get()) || !opj_end_decompress(codec.get(), stream.get())) {
            if (reduce && !request.cancel.IsCancelled()) {
                continue;
            }
            return error("JPEG 2000: cannot decode image");
        }
        const unsigned colors = image->color_space == OPJ_CLRSPC_CMYK ? 4 :
            (image->color_space == OPJ_CLRSPC_GRAY || image->numcomps <= 2) ? 1 : 3;
        if (image->numcomps < colors || image->numcomps > colors + 1 || image->color_space == OPJ_CLRSPC_EYCC) {
            return Fail(DecodeStatus::Unsupported, "JPEG 2000: unsupported color layout");
        }
        int alpha = -1;
        if (image->numcomps > colors && image->comps[colors].alpha) {
            alpha = static_cast<int>(colors);
        }
        bool high = false;
        for (unsigned c = 0; c < image->numcomps; ++c) {
            const auto& component = image->comps[c];
            if (!component.data || !component.w || !component.h || !component.dx || !component.dy ||
                !component.prec || component.prec > 31 || component.factor > 31 ||
                (c < colors && component.alpha)) {
                return error("JPEG 2000: unsupported or invalid components");
            }
            high |= component.prec > 8;
        }
        const bool ycc = image->color_space == OPJ_CLRSPC_SYCC ||
            ((image->color_space == OPJ_CLRSPC_UNSPECIFIED || image->color_space == OPJ_CLRSPC_UNKNOWN) && colors == 3 &&
             (image->comps[0].dx < image->comps[1].dx || image->comps[0].dy < image->comps[1].dy));
        if (ycc && colors != 3) {
            return error("JPEG 2000: invalid YCbCr layout");
        }
        return high ? Render<std::uint16_t>(*image, colors, alpha, ycc, w, h, request) :
                      Render<std::uint8_t>(*image, colors, alpha, ycc, w, h, request);
    }
    return error("JPEG 2000: cannot decode image");
}

}  // namespace yaiv::native::codecs

#endif
