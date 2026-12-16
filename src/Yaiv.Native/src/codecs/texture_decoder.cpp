// SPDX-License-Identifier: GPL-3.0-or-later
#include "extended_decoder.h"
#if defined(YAIV_HAVE_DIRECTXTEX)
#include "codec_common.h"
#include "yaiv/core/extension_filter.h"

#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <cstring>
#include "yaiv/core/raw_preview_extractor.h"

namespace yaiv::native::codecs {
namespace {

bool IsSceneTexture(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT: return true;
        default: return false;
    }
}

constexpr int kCrossBase = 65536;
using core::DecodeStatus;

// For standard DX10, BC and 32-bit legacy files read just the requested plane.
// Let DirectXTex interpret the original pixel format, including BGRA and sRGB.
// Packed legacy layouts that need conversion stay on its normal loader.
HRESULT LoadPlane(core::IByteSource& file, const std::array<std::uint8_t, 148>& header,
                  const DirectX::TexMetadata& meta, std::size_t item, std::size_t level,
                  DirectX::ScratchImage& source) {
    using namespace DirectX;
    const bool dx10 = !std::memcmp(header.data() + 84, "DX10", 4);
    const std::size_t prefix = dx10 ? 148 : 128;
    if (!dx10 && !IsCompressed(meta.format) &&
        (header[88] != 32 || BitsPerPixel(meta.format) != 32)) return S_FALSE;
    if (IsPlanar(meta.format) || IsVideo(meta.format)) return S_FALSE;
    // DDS arrays store a whole mip chain per item. Volumes store all
    // depth slices at a given mip before the next level.
    std::size_t chain = 0, offset = 0, pitch = 0, size = 0;
    for (std::size_t l = 0; l < meta.mipLevels; ++l) {
        std::size_t row = 0, bytes = 0;
        if (FAILED(ComputePitch(meta.format, std::max<std::size_t>(1, meta.width >> l),
                                std::max<std::size_t>(1, meta.height >> l), row, bytes)))
            return E_FAIL;
        if (l == level) {
            offset = chain;
            pitch = row;
            size = bytes;
        }
        chain += bytes * std::max<std::size_t>(1, meta.depth >> l);
    }
    if (file.Size() < prefix + chain * meta.arraySize) return E_FAIL;
    offset += prefix + item * (meta.depth > 1 ? size : chain);
    if (!size || offset > file.Size() || size > file.Size() - offset) return E_FAIL;
    std::vector<std::uint8_t> plane(prefix + size);
    std::memcpy(plane.data(), header.data(), prefix);
    auto put = [&](std::size_t i, std::uint32_t value) { std::memcpy(plane.data() + i, &value, 4); };
    put(8, IsCompressed(meta.format) ? 0x81007 : 0x100f);
    put(12, static_cast<std::uint32_t>(std::max<std::size_t>(1, meta.height >> level)));
    put(16, static_cast<std::uint32_t>(std::max<std::size_t>(1, meta.width >> level)));
    put(20, static_cast<std::uint32_t>(IsCompressed(meta.format) ? size : pitch));
    put(24, 0);
    put(28, 1);
    put(108, 0x1000);
    put(112, 0);
    if (dx10) {
        put(132, TEX_DIMENSION_TEXTURE2D);
        put(136, 0);
        put(140, 1);
    }
    if (!file.Read(offset, plane.data() + prefix, size)) return E_FAIL;
    return LoadFromDDSMemory(plane.data(), plane.size(), DDS_FLAGS_FORCE_RGB, nullptr, source);
}

core::DecodeResult CubeCross(TextureDecoder& decoder, std::string_view path, const core::DecodeRequest& request) {
    // DirectX left-handed cube orientation. Adjacent edges meet without flips.
    constexpr int x[] = {2, 0, 1, 1, 1, 3};
    constexpr int y[] = {1, 1, 0, 2, 1, 1};
    const int cube = request.subImageIndex - kCrossBase;
    if (cube >= 2048 / 6) return Fail(DecodeStatus::Unsupported, "invalid cube");
    auto part = request;
    // Show a bounded overview. The original face view is always available at 1:1.
    part.maxWidth = part.maxHeight = std::min({2048u,
        request.maxWidth ? std::max(1u, request.maxWidth / 4) : 2048u,
        request.maxHeight ? std::max(1u, request.maxHeight / 3) : 2048u});
    part.quality = core::QualityTier::Preview;
    core::DecodedImage out;
    for (int face = 0; face < 6; ++face) {
        if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
        part.subImageIndex = cube * 6 + face;
        auto decoded = decoder.Decode(path, part);
        if (decoded.status != DecodeStatus::Ok) return decoded;
        auto& image = decoded.image;
        const auto& src = image.frame;
        const auto w = src.Width(), h = src.Height();
        if (!(image.flags & core::kImageFlagDdsCube) || w != h || !w || w > 2048)
            return Fail(DecodeStatus::Unsupported, "invalid cube face");
        if (!face) {
            out.frame = core::FrameBuffer::Allocate(w * 4, h * 3, src.Format());
            if (!out.frame.Valid()) return Fail(DecodeStatus::OutOfMemory, "DDS cross");
            std::memset(out.frame.Data(), 0, out.frame.SizeBytes());
            out.formatName = "DDS";
            out.sourceWidth = w * 4;
            out.sourceHeight = h * 3;
            out.frameCount = image.frameCount;
            out.flags = (image.flags | core::kImageFlagHasAlpha) & ~core::kImageFlagDownscaled;
        }
        if (out.sourceWidth != w * 4 || src.Format() != out.frame.Format() || out.frameCount != image.frameCount)
            return Fail(DecodeStatus::Corrupt, "inconsistent cube");
        out.contentPeakNits = std::max(out.contentPeakNits, image.contentPeakNits);
        for (std::uint32_t row = 0; row < h; ++row)
            std::memcpy(out.frame.Row(y[face] * h + row) + x[face] * src.Stride(), src.Row(row), src.Stride());
    }
    return {DecodeStatus::Ok, std::move(out), {}};
}
}  // namespace

core::DecodeResult TextureDecoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    const bool dds = core::ExtractExtension(path) == "dds";
    if (dds && request.subImageIndex >= kCrossBase) return CubeCross(*this, path, request);
    core::FileByteSource file(path);
    if (!file.IsOpen()) return Fail(DecodeStatus::NotFound, "cannot read texture");
    return DecodeTexture(file, dds, request);
}

core::DecodeResult DecodeTexture(core::IByteSource& file, bool dds, const core::DecodeRequest& request) {
    using namespace DirectX;
    if (file.Size() > (1ull << 30)) return Fail(DecodeStatus::OutOfMemory, "texture exceeds file limit");
    std::array<std::uint8_t, 148> header{};
    const auto length = std::min<std::size_t>(file.Size(), header.size());
    if (length < (dds ? 128u : 18u) || !file.Read(0, header.data(), length))
        return Fail(DecodeStatus::Corrupt, "missing texture header");
    const auto flags = (header[17] & 15) ? TGA_FLAGS_ALLOW_ALL_ZERO_ALPHA : TGA_FLAGS_NONE;
    TexMetadata meta{};
    HRESULT hr = dds ? GetMetadataFromDDSMemory(header.data(), length, DDS_FLAGS_FORCE_RGB, meta)
                     : GetMetadataFromTGAMemory(header.data(), length, flags, meta);
    if (FAILED(hr)) return Fail(DecodeStatus::Unsupported, "unsupported texture header");
    // Validate every dimension before DirectXTex allocates arrays, faces or volume slices.
    if (!meta.width || !meta.height || meta.width > 65536 || meta.height > 65536 ||
        !meta.depth || meta.depth > 2048 || !meta.arraySize || meta.arraySize > 2048 ||
        !meta.mipLevels || meta.mipLevels > 17 ||
        meta.width * meta.height * meta.depth * meta.arraySize > (128ull << 20))
        return Fail(DecodeStatus::OutOfMemory, "texture dimensions exceed limit");
    if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
    ScratchImage source;
    const bool volume = meta.dimension == TEX_DIMENSION_TEXTURE3D;
    const auto count = volume ? meta.depth : meta.arraySize;
    const auto item = static_cast<std::size_t>(std::max(0, request.subImageIndex));
    if (item >= count || (meta.IsCubemap() && (volume || count % 6 || meta.width != meta.height)))
        return Fail(DecodeStatus::Unsupported, "invalid DDS subimage");
    // A coarser 3D mip would combine different slices.
    std::size_t level = 0;
    if (dds && !volume && request.quality == core::QualityTier::Preview && request.maxWidth && request.maxHeight) {
        while (level + 1 < meta.mipLevels &&
               ((meta.width >> (level + 1)) >= request.maxWidth ||
                (meta.height >> (level + 1)) >= request.maxHeight)) ++level;
    }
#ifdef YAIV_SHELL_EXTENDED
    const auto pixels = std::max<std::size_t>(1, meta.width >> level) * std::max<std::size_t>(1, meta.height >> level);
    if (pixels > (IsSceneTexture(meta.format) || BitsPerColor(meta.format) > 8 ? 8ull : 24ull) * 1024 * 1024)
        return Fail(DecodeStatus::OutOfMemory, "texture too large for Shell");
#endif
    hr = dds && (count > 1 || level > 0) ? LoadPlane(file, header, meta, item, level, source) : S_FALSE;
    const bool single = hr != S_FALSE;
    if (!single) {
#ifdef YAIV_SHELL_EXTENDED
        if (file.Size() > (128ull << 20) || meta.width * meta.height * count > (24ull << 20))
            return Fail(DecodeStatus::OutOfMemory, "texture too large for Shell");
#endif
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file.Size()));
        if (!file.Read(0, bytes.data(), bytes.size())) return Fail(DecodeStatus::Corrupt, "short texture");
        hr = dds ? LoadFromDDSMemory(bytes.data(), bytes.size(), DDS_FLAGS_FORCE_RGB, &meta, source)
                 : LoadFromTGAMemory(bytes.data(), bytes.size(), flags, &meta, source);
    }
    if (FAILED(hr)) return Fail(DecodeStatus::Corrupt, "invalid texture");
    const auto* selected = single ? source.GetImage(0, 0, 0)
                                  : source.GetImage(level, volume ? 0 : item, volume ? item : 0);
    if (!selected) return Fail(DecodeStatus::Corrupt, "missing texture face");
    auto image = *selected;
    if (IsTypeless(image.format)) {
        image.format = image.format == DXGI_FORMAT_BC6H_TYPELESS ? DXGI_FORMAT_BC6H_UF16
                                                                : MakeTypelessUNORM(image.format);
    }
    const bool hdr = IsSceneTexture(image.format);
    const bool high = hdr || BitsPerColor(image.format) > 8;
    const auto target = high ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    // Preserve the encoded bytes of sRGB textures. The shared packer linearises once.
    image.format = MakeLinear(image.format);
    ScratchImage converted;
    if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
    if (image.format != target) {
        hr = IsCompressed(image.format) ? Decompress(image, target, converted)
                                       : Convert(image, target, TEX_FILTER_FORCE_NON_WIC, 0.5f, converted);
        if (FAILED(hr)) return Fail(DecodeStatus::Unsupported, "unsupported texture pixel format");
        image = *converted.GetImage(0, 0, 0);
    }
    const core::PixelView view{image.pixels, image.rowPitch, static_cast<std::uint32_t>(image.width),
        static_cast<std::uint32_t>(image.height), high ? core::SampleType::F32 : core::SampleType::U8,
        core::ColorModel::Rgb, true, meta.IsPMAlpha()};
    core::DecodedImage result;
    result.formatName = dds ? "DDS" : "TGA";
    core::PackOptions options;
    options.floatIsEncoded = high && !hdr;
    auto status = PackInto(result, view, options, high, hdr);
    if (status != DecodeStatus::Ok) return Fail(status, "cannot pack texture");
    status = FinishFrame(result, 1, static_cast<std::uint32_t>(meta.width),
                         static_cast<std::uint32_t>(meta.height), request);
    if (status != DecodeStatus::Ok || !ApplyFormatPolicy(result, request))
        return Fail(DecodeStatus::OutOfMemory, "cannot resize texture");
    result.frameCount = static_cast<std::uint32_t>(count);
    if (meta.IsCubemap()) result.flags |= core::kImageFlagDdsCube;
    if (volume) result.flags |= core::kImageFlagDdsVolume;
    return {DecodeStatus::Ok, std::move(result), {}};
}

}  // namespace yaiv::native::codecs
#endif
