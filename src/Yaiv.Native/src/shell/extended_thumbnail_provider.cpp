// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/stream_thumbnail_provider.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <istream>
#include "codecs/codec_common.h"
#include "codecs/phase11_decoders.h"
#include "codecs/extended_decoder.h"
#include "codecs/gzip_reader.h"
#include "raw/gpr.h"
#include "raw/libraw_preview.h"
#include "svg/svg_decoder.h"
#include "vector/document_decoder.h"

namespace yaiv::native::shell {
namespace {
using core::DecodeStatus;
constexpr auto kBufferLimit = 128ull << 20;
constexpr auto kSvgLimit = 16ull << 20;

#if defined(YAIV_HAVE_OPENEXR) && defined(YAIV_HAVE_OPENJPEG)
// Provide the same seekable interface as the viewer's file decoders. Read
// directly from the Shell stream, even when no local path is available.
class PreviewBuffer final : public std::streambuf {
public:
    explicit PreviewBuffer(core::IByteSource& source) : source_(source) {
        setg(buffer_.data(), buffer_.data(), buffer_.data());
    }

private:
    int_type underflow() override {
        if (gptr() != egptr()) return traits_type::to_int_type(*gptr());
        auto count = static_cast<std::size_t>(std::min<std::uint64_t>(buffer_.size(), source_.Size() - end_));
        if (!count || !source_.Read(end_, buffer_.data(), count)) return traits_type::eof();
        end_ += count;
        setg(buffer_.data(), buffer_.data(), buffer_.data() + count);
        return traits_type::to_int_type(*gptr());
    }

    pos_type seekoff(off_type delta, std::ios_base::seekdir from, std::ios_base::openmode) override {
        const auto size = static_cast<off_type>(source_.Size());
        const auto base = from == std::ios_base::cur ? end_ - (egptr() - gptr()) :
                          from == std::ios_base::end ? size : 0;
        if (delta < -base || delta > size - base) return pos_type(-1);
        const auto pos = base + delta;
        if (pos >= end_ - (egptr() - eback()) && pos <= end_) {
            setg(eback(), egptr() - (end_ - pos), egptr());
        } else {
            end_ = pos;
            setg(buffer_.data(), buffer_.data(), buffer_.data());
        }
        return pos_type(pos);
    }

    pos_type seekpos(pos_type pos, std::ios_base::openmode mode) override {
        return seekoff(static_cast<off_type>(pos), std::ios_base::beg, mode);
    }

    core::IByteSource& source_;
    off_type end_ = 0;
    std::array<char, 64 * 1024> buffer_;
};

core::DecodeResult DecodeScene(core::IByteSource& source, const core::DecodeRequest& request, std::string_view ext) {
    core::ScopedDecodeThreadLimit limit(1);
    PreviewBuffer buffer(source);
    std::istream stream(&buffer);
    auto result = ext == "hdr" ? codecs::DecodeRadianceStream(stream, request) :
                  ext == "exr" ? codecs::DecodeExrStream(stream, request) :
                                 codecs::DecodeJpeg2000Stream(stream, request);
    if (result.status == DecodeStatus::Ok && !codecs::ApplyFormatPolicy(result.image, request))
        return codecs::Fail(DecodeStatus::OutOfMemory, "thumbnail conversion failed");
    return result;
}
#endif

bool PreferWindowsDds(core::IByteSource& input, unsigned edge) {
    // Windows handles ordinary DXT5 quickly. Never route a cube or volume
    // through that path, even if the payload also uses BC3.
    std::array<std::uint8_t, 128> header{};
    if (!input.Read(0, header.data(), header.size()) || std::memcmp(header.data(), "DDS ", 4) ||
        std::memcmp(header.data() + 84, "DXT5", 4)) return false;
    const auto word = [&](std::size_t offset) {
        std::uint32_t value;
        std::memcpy(&value, header.data() + offset, sizeof(value));
        return value;
    };
    // For small textures no scaling is needed. Preserve partial alpha exactly.
    return word(112) == 0 && (word(12) > edge || word(16) > edge);
}

core::DecodeResult Decode(core::IByteSource& input, const core::DecodeRequest& request, std::string_view ext) {
    if (ext == "dds" || ext == "tga") return codecs::DecodeTexture(input, ext == "dds", request);
    if (ext == "svgz") {
        auto file = codecs::ReadGzip(input, kSvgLimit, request.cancel);
        if (file.status != DecodeStatus::Ok) return {file.status, {}, {}};
        return svg::RenderSvg(file.bytes, request);
    }

    const bool rawPreview = ext == "nrw" || ext == "sr2" || ext == "x3f" || ext == "dcr" || ext == "kdc";
    if (rawPreview) {
        const auto preview = core::ExtractRawPreview(input, ext, request.maxWidth, request.maxHeight);
        if (preview.status == core::RawPreviewStatus::Ok && !preview.jpeg.empty()) {
            auto image = codecs::DecodeJpegMemory(reinterpret_cast<const std::uint8_t*>(preview.jpeg.data()),
                                                   preview.jpeg.size(), request, preview.orientation);
            if (image.status == DecodeStatus::Ok || image.status == DecodeStatus::OutOfMemory) return image;
        }
    }
    if (input.Size() > kBufferLimit) return {DecodeStatus::Unsupported, {}, {}};
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(input.Size()));
    if (!input.Read(0, bytes.data(), bytes.size())) return {DecodeStatus::Failed, {}, {}};
#ifdef YAIV_HAVE_VECTOR_DOCS
    if (ext == "ai" || ext == "pdf" || ext == "eps" || ext == "emf" || ext == "wmf")
        return document::Render(bytes, ext, request);
#endif
    if (ext == "gpr") return raw::DecodeGpr(bytes, request);
    if (!rawPreview) return codecs::DecodePortableImage(bytes, ext, request);

    // Only unpack the camera thumbnail. No demosaic in the Shell process.
    auto camera = std::make_unique<LibRaw>();
    if (camera->open_buffer(bytes.data(), bytes.size()) != LIBRAW_SUCCESS)
        return {DecodeStatus::Unsupported, {}, {}};
    return raw::UnpackPreview(*camera, std::string(ext), request);
}

constexpr GUID ClassId(unsigned char suffix) {
    return {0x62cd719d, 0x78e5, 0x4feb, {0xb3, 0x29, 0xaa, 0xe0, 0xbc, 0x0b, 0xe1, suffix}};
}
constexpr ThumbnailFormat kFormats[] = {
    {ClassId(0x01), Decode, 1ull << 30, true, false, "nrw"},
    {ClassId(0x02), Decode, kBufferLimit, false, false, "gpr"},
    {ClassId(0x03), Decode, 1ull << 30, true, false, "sr2"},
    {ClassId(0x04), Decode, 1ull << 30, true, false, "x3f"},
    {ClassId(0x05), Decode, 1ull << 30, true, false, "dcr"},
    {ClassId(0x06), Decode, 1ull << 30, true, false, "kdc"},
    {ClassId(0x07), Decode, kBufferLimit, false, true, "tga"},
    {ClassId(0x08), Decode, 1ull << 30, false, true, "dds", PreferWindowsDds},
    {ClassId(0x09), Decode, kBufferLimit, false, true, "pcx"},
    {ClassId(0x0a), Decode, kBufferLimit, false, true, "qoi"},
    {ClassId(0x0b), Decode, kBufferLimit, false, true, "pbm"},
    {ClassId(0x0c), Decode, kBufferLimit, false, true, "pgm"},
    {ClassId(0x0d), Decode, kBufferLimit, false, true, "ppm"},
    {ClassId(0x0e), Decode, kBufferLimit, false, true, "pnm"},
    {ClassId(0x0f), Decode, kSvgLimit, false, true, "svgz"},
#ifdef YAIV_HAVE_VECTOR_DOCS
    {ClassId(0x10), Decode, kBufferLimit, false, true, "ai"},
    {ClassId(0x11), Decode, kBufferLimit, false, true, "pdf"},
    {ClassId(0x12), Decode, kBufferLimit, false, true, "eps"},
    {ClassId(0x13), Decode, kBufferLimit, false, true, "emf"},
    {ClassId(0x14), Decode, kBufferLimit, false, true, "wmf"},
#endif
#if defined(YAIV_HAVE_OPENEXR) && defined(YAIV_HAVE_OPENJPEG)
    {ClassId(0x15), DecodeScene, 1ull << 30, false, true, "exr"},
    {ClassId(0x16), DecodeScene, 1ull << 30, false, true, "jp2"},
    {ClassId(0x17), DecodeScene, 1ull << 30, false, false, "hdr"},
#endif
};
}  // namespace

std::span<const ThumbnailFormat> ThumbnailFormats() noexcept { return kFormats; }
}  // namespace yaiv::native::shell
