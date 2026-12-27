// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/phase11_decoders.h"

#if defined(YAIV_HAVE_XISF)

#include <libdeflate.h>
#include <lz4.h>
#include <pugixml.hpp>
#include <zstd.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>

#include <bit>
#include <charconv>
#include <climits>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>

#ifdef YAIV_XISF_PARALLEL
#include "codecs/xisf_inflate.h"
#endif
#include "codecs/astro_pixels.h"
#include "codecs/codec_common.h"
#include "yaiv/core/raw_preview_extractor.h"
#include "yaiv/core/histogram.h"

namespace yaiv::native::codecs {
namespace {

using core::DecodeResult;
using core::DecodeStatus;

constexpr std::size_t kMaxHeaderBytes = 16u << 20;
constexpr std::uint64_t kMaxPixels = 1u << 28;

std::string_view Next(std::string_view& text, char separator) {
    const std::size_t split = text.find(separator);
    const auto part = text.substr(0, split);
    text = split == text.npos ? std::string_view{} : text.substr(split + 1);
    return part;
}

std::uint64_t Unsigned(std::string_view text) {
    std::uint64_t result = 0;
    if (text.empty()) {
        return 0;
    }
    const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), result);
    return err == std::errc{} && end == text.data() + text.size() ? result : 0;
}

bool ReadEncoded(std::string_view encoding, const char* text, std::vector<std::uint8_t>& out) {
    const DWORD flags = encoding == "base64" ? CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT :
        encoding == "hex" ? CRYPT_STRING_HEXRAW : 0;
    DWORD bytes = 0;
    if (!flags || !*text || !CryptStringToBinaryA(text, 0, flags, nullptr, &bytes, nullptr, nullptr) || !bytes) {
        return false;
    }
    out.resize(bytes);
    return CryptStringToBinaryA(text, 0, flags, out.data(), &bytes, nullptr, nullptr) && bytes == out.size();
}

enum class Compression { None, Zlib, Lz4, Zstd, Unsupported };

bool Decompress(Compression codec, libdeflate_decompressor* deflate, std::span<const std::uint8_t> src,
                std::span<std::uint8_t> dst, bool subblock) {
    if (codec == Compression::Zlib) {
        if (libdeflate_zlib_decompress(deflate, src.data(), src.size(), dst.data(), dst.size(), nullptr) ==
            LIBDEFLATE_SUCCESS) {
            return true;
        }
    } else if (codec == Compression::Lz4 && src.size() <= INT_MAX && dst.size() <= INT_MAX) {
        if (LZ4_decompress_safe(reinterpret_cast<const char*>(src.data()), reinterpret_cast<char*>(dst.data()),
                                static_cast<int>(src.size()), static_cast<int>(dst.size())) ==
            static_cast<int>(dst.size())) {
            return true;
        }
    } else if (codec == Compression::Zstd && ZSTD_decompress(dst.data(), dst.size(), src.data(), src.size()) == dst.size()) {
        return true;
    }
    // XISF 1.0 revision 2 permits equal-length raw subblocks.
    if (subblock && src.size() == dst.size()) {
        std::memcpy(dst.data(), src.data(), src.size());
        return true;
    }
    return false;
}

DecodeStatus ReadAttachment(core::IByteSource& file, std::uint64_t offset, std::span<std::uint8_t> bytes,
                            core::CancellationToken cancel) {
    while (!bytes.empty()) {
        if (cancel.IsCancelled()) {
            return DecodeStatus::Cancelled;
        }
        const auto n = std::min<std::size_t>(bytes.size(), 16u << 20);
        if (!file.Read(offset, bytes.data(), n)) {
            return DecodeStatus::Corrupt;
        }
        bytes = bytes.subspan(n);
        offset += n;
    }
    return DecodeStatus::Ok;
}

template <class T>
float ScaleSample(T sample) noexcept {
    if constexpr (std::is_integral_v<T>) {
        return static_cast<float>(sample) * (1.0f / static_cast<float>(std::numeric_limits<T>::max()));
    } else {
        return static_cast<float>(sample);
    }
}

template <class T>
DecodeStatus ReadPlanarAttachment(core::IByteSource& file, std::uint64_t offset, core::FitsPlanes& planes,
                                  std::uint32_t factor, core::FitsRenderOptions& options) {
    const auto count = planes.PlaneSize() * planes.channels;
    const std::size_t rowBytes = static_cast<std::size_t>(planes.width) * sizeof(T);
    const std::size_t rowsPerRead = std::max<std::size_t>(1, (2u << 20) / rowBytes);
    const std::size_t capacity = rowsPerRead * planes.width;
    auto band = std::make_unique_for_overwrite<std::uint8_t[]>(capacity * sizeof(T));
    std::size_t first = 0;
    std::size_t last = 0;
    DecodeStatus status = DecodeStatus::Ok;
    const auto prepare = [&](std::size_t row, std::uint32_t width) {
        if (row + width > last) {
            first = row;
            last = std::min(first + capacity, count);
            if (!file.Read(offset + first * sizeof(T), band.get(), (last - first) * sizeof(T))) {
                status = DecodeStatus::Corrupt;
            }
        }
        return status == DecodeStatus::Ok;
    };
    if (!ReadAstroPixels(planes, factor, options, [&](std::size_t index) {
            T sample;
            std::memcpy(&sample, band.get() + (index - first) * sizeof(T), sizeof(T));
            return ScaleSample(sample);
        }, prepare)) {
        return status != DecodeStatus::Ok ? status : DecodeStatus::Cancelled;
    }
    return DecodeStatus::Ok;
}

template <class ReadRow, class ReadSample>
DecodeStatus ReadThumbnailGrid(core::FitsPlanes& planes, std::uint32_t step, core::CancellationToken cancel,
                               ReadRow readRow, ReadSample sample) {
    const auto width = planes.width;
    const auto height = planes.height;
    const auto plane = planes.PlaneSize();
    planes.width = width / step;
    planes.height = height / step;
    planes.data.resize(planes.PlaneSize() * planes.channels);
    auto* output = planes.data.data();
    for (std::uint32_t c = 0; c < planes.channels; ++c) {
        for (std::uint32_t y = 0; y < planes.height; ++y) {
            if (cancel.IsCancelled()) {
                return DecodeStatus::Cancelled;
            }
            const auto row = c * plane + static_cast<std::size_t>(y * step + step / 2) * width;
            if (!readRow(row)) {
                return DecodeStatus::Corrupt;
            }
            for (std::uint32_t x = 0; x < planes.width; ++x) {
                *output++ = sample(row, x * step + step / 2);
            }
        }
    }
    return DecodeStatus::Ok;
}

template <class T>
DecodeStatus ConvertSamples(const std::uint8_t* data, bool shuffled, bool bigEndian, bool interleaved,
                            core::FitsPlanes& planes, std::uint32_t factor, std::uint32_t step,
                            core::FitsRenderOptions& options) {
    const std::size_t plane = planes.PlaneSize();
    const std::size_t count = plane * planes.channels;
    const auto channels = planes.channels;
    const auto convert = [&](auto sample) {
        if (step > 1) {
            return ReadThumbnailGrid(planes, step, options.cancel, [](std::size_t) { return true; },
                                     [&](std::size_t row, std::uint32_t x) { return sample(row + x); });
        }
        return ReadAstroPixels(planes, factor, options, sample) ? DecodeStatus::Ok : DecodeStatus::Cancelled;
    };
    if (!bigEndian && !shuffled && !interleaved) {
        return convert([data](std::size_t index) {
            T value;
            std::memcpy(&value, data + index * sizeof(T), sizeof(T));
            return ScaleSample(value);
        });
    }
    if (shuffled && !bigEndian && !interleaved) {
        return convert([data, count](std::size_t index) {
            std::array<std::uint8_t, sizeof(T)> word;
            for (std::size_t byte = 0; byte < sizeof(T); ++byte) {
                word[byte] = data[byte * count + index];
            }
            return ScaleSample(std::bit_cast<T>(word));
        });
    }
    return convert([&](std::size_t index) {
        if (interleaved) {
            index = (index % plane) * channels + index / plane;
        }
        std::array<std::uint8_t, sizeof(T)> word;
        for (std::size_t byte = 0; byte < sizeof(T); ++byte) {
            const auto stored = bigEndian ? sizeof(T) - 1 - byte : byte;
            word[byte] = shuffled ? data[stored * count + index] : data[index * sizeof(T) + stored];
        }
        return ScaleSample(std::bit_cast<T>(word));
    });
}

DecodeResult DecodeImage(core::IByteSource& file, std::uint64_t headerEnd, pugi::xml_node node,
                         const core::DecodeRequest& request, bool shellThumbnail,
                         bool embeddedPreview = false) {
    const auto fileSize = file.Size();
    std::string_view geometry = node.attribute("geometry").as_string();
    const auto w = Unsigned(Next(geometry, ':'));
    const auto h = Unsigned(Next(geometry, ':'));
    const auto channels = Unsigned(geometry);
    const std::string_view color = node.attribute("colorSpace").as_string("Gray");
    const std::string_view storage = node.attribute("pixelStorage").as_string("Planar");
    if (!w || !h || !((channels == 1 && color == "Gray") || (channels == 3 && color == "RGB")) ||
        (storage != "Planar" && storage != "Normal")) {
        return Fail(DecodeStatus::Unsupported, "XISF: unsupported image geometry, color space, or layout");
    }
    if (w > kMaxPixels / h) {
        return Fail(DecodeStatus::OutOfMemory, "XISF: image too large");
    }
    const std::string_view format = node.attribute("sampleFormat").as_string(embeddedPreview ? "UInt8" : "");
    if (embeddedPreview && (format != "UInt8" || w * h > (4u << 20) || node.child("ColorFilterArray"))) {
        return Fail(DecodeStatus::Unsupported, "XISF: unsupported thumbnail");
    }
    const std::size_t sampleSize = format == "UInt8" ? 1 : format == "UInt16" ? 2 :
        (format == "UInt32" || format == "Float32") ? 4 : format == "Float64" ? 8 : 0;
    if (!sampleSize) {
        return Fail(DecodeStatus::Unsupported, "XISF: unsupported sample format");
    }
    const std::size_t uncompressed = w * h * channels * sampleSize;
    if (shellThumbnail && uncompressed > (512ull << 20)) {
        return Fail(DecodeStatus::OutOfMemory, "XISF: thumbnail pixel block too large");
    }
    std::string_view location = node.attribute("location").as_string();
    const auto kind = Next(location, ':');
    const bool attached = kind == "attachment";
    pugi::xml_node blockNode = node;
    std::vector<std::uint8_t> encoded;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    if (attached) {
        offset = Unsigned(Next(location, ':'));
        length = Unsigned(location);
        if (!length || offset < headerEnd || offset > fileSize || length > fileSize - offset ||
            length > kMaxCodecFileBytes) {
            return Fail(DecodeStatus::Corrupt, "XISF: invalid pixel block");
        }
    } else if (kind == "inline" || kind == "embedded") {
        if (kind == "embedded") {
            blockNode = node.child("Data");
            location = blockNode.attribute("encoding").as_string();
        }
        if (!ReadEncoded(location, blockNode.text().as_string(), encoded)) {
            return Fail(DecodeStatus::Corrupt, "XISF: invalid encoded pixel block");
        }
        length = encoded.size();
    } else {
        return Fail(DecodeStatus::Unsupported, "XISF: unsupported pixel block location");
    }
    const std::string_view order = blockNode.attribute("byteOrder").as_string(node.attribute("byteOrder").as_string("little"));
    if (order != "little" && order != "big") {
        return Fail(DecodeStatus::Unsupported, "XISF: unsupported byte order");
    }
    std::string_view compression = blockNode.attribute("compression").as_string(node.attribute("compression").as_string());
    auto algorithm = Next(compression, ':');
    const bool shuffled = algorithm.ends_with("+sh");
    if (shuffled) {
        algorithm.remove_suffix(3);
    }
    const Compression codec = algorithm.empty() ? Compression::None : algorithm == "zlib" ? Compression::Zlib :
        (algorithm == "lz4" || algorithm == "lz4hc") ? Compression::Lz4 :
        algorithm == "zstd" ? Compression::Zstd : Compression::Unsupported;
    if (codec == Compression::Unsupported) {
        return Fail(DecodeStatus::Unsupported, "XISF: unsupported compression");
    }
    if ((codec == Compression::None && (length != uncompressed || shuffled)) ||
        (codec != Compression::None &&
         (Unsigned(Next(compression, ':')) != uncompressed || (shuffled && Unsigned(compression) != sampleSize)))) {
        return Fail(DecodeStatus::Corrupt, "XISF: pixel block size does not match image geometry");
    }
    if (embeddedPreview && length > (16u << 20)) {
        return Fail(DecodeStatus::Unsupported, "XISF: oversized thumbnail");
    }
    if (shellThumbnail && !embeddedPreview) {
        // Use a display-ready thumbnail only if it covers the requested box.
        // Reuse the bounded image-block reader, with no nesting or second STF.
        if (const auto thumb = node.child("Thumbnail")) {
            std::string_view shape = thumb.attribute("geometry").as_string();
            const auto tw = Unsigned(Next(shape, ':'));
            const auto th = Unsigned(Next(shape, ':'));
            const auto [minW, minH] = core::FitWithin(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h),
                                                    request.maxWidth, request.maxHeight);
            if (tw >= minW && th >= minH && tw <= w && th <= h && Unsigned(shape) == channels &&
                std::max(tw * h, th * w) - std::min(tw * h, th * w) <= std::max(w, h)) {
                auto preview = DecodeImage(file, headerEnd, thumb, request, true, true);
                if (preview.status == DecodeStatus::Ok || preview.status == DecodeStatus::Cancelled) return preview;
            }
        }
    }
    const bool streamPlanar = !embeddedPreview && attached && codec == Compression::None && order == "little" && storage == "Planar";
    std::unique_ptr<std::uint8_t[]> pixels;
    if (!streamPlanar && codec == Compression::None) {
        pixels = std::make_unique_for_overwrite<std::uint8_t[]>(uncompressed);
    }
    const auto read = [&](std::size_t start, std::span<std::uint8_t> destination) {
        if (request.cancel.IsCancelled()) {
            return DecodeStatus::Cancelled;
        }
        if (attached) {
            return ReadAttachment(file, offset + start, destination, request.cancel);
        }
        std::memcpy(destination.data(), encoded.data() + start, destination.size());
        return DecodeStatus::Ok;
    };
    if (codec == Compression::None && !streamPlanar) {
        const auto status = read(0, {pixels.get(), uncompressed});
        if (status != DecodeStatus::Ok) {
            return Fail(status, "XISF: cannot read pixel block");
        }
    } else if (codec != Compression::None) {
        const std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)> deflate(
            codec == Compression::Zlib ? libdeflate_alloc_decompressor() : nullptr, &libdeflate_free_decompressor);
        if (codec == Compression::Zlib && !deflate) {
            return Fail(DecodeStatus::OutOfMemory, "XISF: cannot allocate zlib decoder");
        }
        std::size_t consumed = 0;
        std::size_t produced = 0;
        std::string_view blocks = blockNode.attribute("subblocks").as_string(node.attribute("subblocks").as_string());
        const bool haveSubblocks = !blocks.empty();
        do {
            auto entry = Next(blocks, ':');
            const auto in = haveSubblocks ? Unsigned(Next(entry, ',')) : length;
            const auto out = haveSubblocks ? Unsigned(entry) : uncompressed;
            if (!in || !out || in > length - consumed || out > uncompressed - produced) {
                return Fail(DecodeStatus::Corrupt, "XISF: invalid compression subblock");
            }
            if (shellThumbnail && in > (768ull << 20) - uncompressed) {
                return Fail(DecodeStatus::OutOfMemory, "XISF: thumbnail compression subblock too large");
            }
            auto block = std::make_unique_for_overwrite<std::uint8_t[]>(in);
            const auto status = read(consumed, {block.get(), in});
            if (status != DecodeStatus::Ok) {
                return Fail(status, "XISF: cannot read compressed pixels");
            }
#ifdef YAIV_XISF_PARALLEL
            if (shellThumbnail && !haveSubblocks && codec == Compression::Zlib &&
                TryInflateXisf({block.get(), in}, out, pixels)) {
                consumed = in;
                produced = out;
                break;
            }
#endif
            if (!pixels) pixels = std::make_unique_for_overwrite<std::uint8_t[]>(uncompressed);
            if (!Decompress(codec, deflate.get(), {block.get(), in}, {pixels.get() + produced, out}, haveSubblocks)) {
                return Fail(DecodeStatus::Corrupt, "XISF: cannot decompress pixels");
            }
            consumed += in;
            produced += out;
        } while (!blocks.empty());
        if (consumed != length || produced != uncompressed) {
            return Fail(DecodeStatus::Corrupt, "XISF: incomplete compression subblocks");
        }
    }
    if (embeddedPreview) {
        core::DecodedImage preview;
        const auto width = static_cast<std::uint32_t>(w);
        const auto height = static_cast<std::uint32_t>(h);
        preview.frame = core::FrameBuffer::Allocate(width, height, core::PixelFormat::Bgra8Premultiplied);
        if (!preview.frame.Valid()) return Fail(DecodeStatus::OutOfMemory, "XISF: thumbnail allocation failed");
        const auto planar = storage == "Planar";
        const auto stride = channels == 1 ? 0 : (planar ? w * h : 1);
        for (std::uint32_t y = 0; y < height; ++y) {
            if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
            auto* dst = reinterpret_cast<std::uint8_t*>(preview.frame.Row(y));
            for (std::uint32_t x = 0; x < width; ++x, dst += 4) {
                const auto pos = (y * w + x) * (planar ? 1 : channels);
                dst[0] = pixels[pos + 2 * stride];
                dst[1] = pixels[pos + stride];
                dst[2] = pixels[pos];
                dst[3] = 255;
            }
        }
        preview.formatName = "XISF";
        const auto status = FinishFrame(preview, 1, width, height, request);
        return {status, std::move(preview), {}};
    }
    core::FitsPlanes planes{static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h),
                           static_cast<std::uint32_t>(channels), {}};
    core::FitsRenderOptions options;
    options.linear = request.fitsLinear;
    options.bottomUp = false;
    options.maxWidth = request.maxWidth;
    options.maxHeight = request.maxHeight;
    options.cancel = request.cancel;
    const auto cfa = node.child("ColorFilterArray");
    if (channels == 1 && cfa.attribute("width").as_uint() == 2 && cfa.attribute("height").as_uint() == 2) {
        options.bayer = core::ParseBayerPattern(cfa.attribute("pattern").as_string());
    }
    options.fastPreview = request.quality == core::QualityTier::Preview &&
        (shellThumbnail || options.bayer != core::BayerPattern::None);
    const auto step = shellThumbnail && options.bayer == core::BayerPattern::None ?
        AstroThumbnailStep(planes.width, planes.height, request) : 1u;
    const auto factor = options.bayer == core::BayerPattern::None ? AstroPreviewFactor(planes.width, planes.height, request) : 1;
    const auto convert = [&]<class T>() {
        if (streamPlanar) {
            if (step > 1) {
                auto row = std::make_unique_for_overwrite<T[]>(planes.width);
                const auto rowBytes = static_cast<std::size_t>(planes.width) * sizeof(T);
                return ReadThumbnailGrid(planes, step, options.cancel, [&](std::size_t i) {
                    return file.ReadSparse(offset + i * sizeof(T), row.get(), rowBytes);
                }, [&](std::size_t, std::uint32_t x) { return ScaleSample(row[x]); });
            }
            return ReadPlanarAttachment<T>(file, offset, planes, factor, options);
        }
        return ConvertSamples<T>(pixels.get(), shuffled, order == "big", storage == "Normal" && channels > 1,
                                 planes, factor, step, options);
    };
    const auto converted = format == "UInt8" ? convert.operator()<std::uint8_t>() :
        format == "UInt16" ? convert.operator()<std::uint16_t>() :
        format == "UInt32" ? convert.operator()<std::uint32_t>() :
        format == "Float32" ? convert.operator()<float>() : convert.operator()<double>();
    if (converted != DecodeStatus::Ok) {
        return Fail(converted, "XISF: cannot read pixels");
    }
    pixels.reset();
    if (request.sourceLuminance) {
        *request.sourceLuminance = core::MeasureAstronomicalLuminance(planes, request.cancel);
        return {request.cancel.IsCancelled() ? DecodeStatus::Cancelled : DecodeStatus::Ok, {}, {}};
    }
    auto rendered = core::RenderFits(std::move(planes), options);
    if (rendered.status != core::FitsRenderStatus::Ok) {
        const auto status = rendered.status == core::FitsRenderStatus::Cancelled ? DecodeStatus::Cancelled :
            rendered.status == core::FitsRenderStatus::OutOfMemory ? DecodeStatus::OutOfMemory : DecodeStatus::Corrupt;
        return Fail(status, "XISF: cannot render pixels");
    }
    core::DecodedImage image;
    image.frame = std::move(rendered.frame);
    image.sourceWidth = static_cast<std::uint32_t>(w);
    image.sourceHeight = static_cast<std::uint32_t>(h);
    image.formatName = "XISF";
    image.flags = core::kImageFlagXisf;
    if (sampleSize > 1) {
        image.flags |= core::kImageFlagHighBitDepth;
    }
    if (image.frame.Width() < w || image.frame.Height() < h) {
        image.flags |= core::kImageFlagDownscaled;
    }
    if (!ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "XISF: out of memory");
    }
    return {DecodeStatus::Ok, std::move(image), {}};
}

DecodeResult DecodeSource(core::IByteSource& file, const core::DecodeRequest& request, bool shellThumbnail) {
    std::array<char, 16> signature{};
    if (file.Size() < signature.size() || !file.Read(0, signature.data(), signature.size()) ||
        std::string_view(signature.data(), 8) != "XISF0100") {
        return Fail(DecodeStatus::Unsupported, "not a monolithic XISF file");
    }
    static_assert(std::endian::native == std::endian::little);
    std::uint32_t headerSize;
    std::memcpy(&headerSize, signature.data() + 8, sizeof(headerSize));
    const std::size_t headerEnd = signature.size() + static_cast<std::size_t>(headerSize);
    if (!headerSize || headerSize > kMaxHeaderBytes || headerEnd > file.Size()) {
        return Fail(DecodeStatus::Corrupt, "XISF: invalid XML header length");
    }
    std::string header(headerSize, '\0');
    pugi::xml_document doc;
    if (!file.Read(signature.size(), header.data(), headerSize) ||
        !doc.load_buffer_inplace(header.data(), header.size(), pugi::parse_default, pugi::encoding_utf8) ||
        std::string_view(doc.document_element().name()) != "xisf") {
        return Fail(DecodeStatus::Corrupt, "XISF: invalid XML header");
    }
    auto result = Fail(DecodeStatus::Unsupported, "XISF: no supported main image");
    for (const auto& node : doc.document_element().children("Image")) {
        result = DecodeImage(file, headerEnd, node, request, shellThumbnail);
        if (result.status != DecodeStatus::Unsupported && result.status != DecodeStatus::Corrupt) {
            break;
        }
    }
    return result;
}

}  // namespace

DecodeResult XisfDecoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    core::FileByteSource file(path);
    if (!file.IsOpen()) {
        return Fail(DecodeStatus::NotFound, "XISF: cannot open file");
    }
    return DecodeSource(file, request, false);
}

DecodeResult DecodeXisfThumbnail(core::IByteSource& source, const core::DecodeRequest& request) {
    return DecodeSource(source, request, true);
}

}  // namespace yaiv::native::codecs

#endif
