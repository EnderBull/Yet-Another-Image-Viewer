// SPDX-License-Identifier: GPL-3.0-or-later
#include "extended_decoder.h"
#if defined(YAIV_HAVE_DIRECTXTEX)
#include "codec_common.h"
#include "yaiv/core/extension_filter.h"

#include <DirectXTex.h>
#include <algorithm>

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

}  // namespace

core::DecodeResult TextureDecoder::Decode(std::string_view path, const core::DecodeRequest& request) {
    using namespace DirectX;
    using core::DecodeStatus;
    const bool dds = core::ExtractExtension(path) == "dds";
    auto file = ReadAll(path, 1ull << 30);
    if (file.status != DecodeStatus::Ok) return Fail(file.status, "cannot read texture");
    const auto* bytes = file.bytes.data();
    const auto length = file.bytes.size();
    if (length < (dds ? 128u : 18u)) return Fail(DecodeStatus::Corrupt, "missing texture header");
    const auto flags = (bytes[17] & 15) ? TGA_FLAGS_ALLOW_ALL_ZERO_ALPHA : TGA_FLAGS_NONE;
    TexMetadata meta{};
    HRESULT hr = dds ? GetMetadataFromDDSMemory(bytes, length, DDS_FLAGS_FORCE_RGB, meta)
                     : GetMetadataFromTGAMemory(bytes, length, flags, meta);
    if (FAILED(hr)) return Fail(DecodeStatus::Unsupported, "unsupported texture header");
    // Validate every dimension before DirectXTex allocates arrays, faces or volume slices.
    if (!meta.width || !meta.height || meta.width > 65536 || meta.height > 65536 ||
        !meta.depth || meta.depth > 2048 || !meta.arraySize || meta.arraySize > 2048 ||
        !meta.mipLevels || meta.mipLevels > 17 ||
        meta.width * meta.height * meta.depth * meta.arraySize > (128ull << 20))
        return Fail(DecodeStatus::OutOfMemory, "texture dimensions exceed limit");
    if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
    ScratchImage source;
    hr = dds ? LoadFromDDSMemory(bytes, length, DDS_FLAGS_FORCE_RGB, &meta, source)
             : LoadFromTGAMemory(bytes, length, flags, &meta, source);
    if (FAILED(hr)) return Fail(DecodeStatus::Corrupt, "invalid texture");
    file.bytes = {};
    // Show the primary face/slice. Use the smallest mip that still fills the preview.
    std::size_t level = 0;
    if (request.quality == core::QualityTier::Preview && request.maxWidth && request.maxHeight) {
        while (level + 1 < meta.mipLevels &&
               ((meta.width >> (level + 1)) >= request.maxWidth ||
                (meta.height >> (level + 1)) >= request.maxHeight)) ++level;
    }
    const auto* selected = source.GetImage(level, 0, 0);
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
    return {DecodeStatus::Ok, std::move(result), {}};
}

}  // namespace yaiv::native::codecs
#endif
