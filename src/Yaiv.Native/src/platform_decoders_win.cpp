// SPDX-License-Identifier: GPL-3.0-or-later
// Windows decoder set. Phase 2 adds the two-stage RAW decoder (embedded
// preview + LibRaw / system WIC RAW codec); Phase 3A adds the Direct2D SVG
// rasteriser; Phase 3B registers the vcpkg static codecs (libjpeg-turbo +
// Ultra HDR, libpng, libtiff, libwebp, libjxl, libavif, libheif, cfitsio) and
// the zero-dependency PSD / PSB reader with a higher Priority() than WIC.
// Every codec is optional (YAIV_HAVE_*); WIC stays registered as the fallback
// for each extension it can handle (store HEIF / AV1 / JPEG XL extensions
// included), because a specialised decoder returns Unsupported on failure.
#include <memory>

#include "codecs/phase11_decoders.h"
#include "codecs/extended_decoder.h"
#include "codecs/psd_native_decoder.h"
#include "platform_decoders.h"
#include "raw/raw_decoder.h"
#include "svg/svg_decoder.h"
#include "vector/document_decoder.h"
#include "wic/wic_decoder.h"

#if defined(YAIV_HAVE_TURBOJPEG)
#include "codecs/jpeg_decoder.h"
#endif
#if defined(YAIV_HAVE_LIBPNG)
#include "codecs/png_decoder.h"
#endif
#if defined(YAIV_HAVE_LIBTIFF)
#include "codecs/tiff_decoder.h"
#endif
#if defined(YAIV_HAVE_LIBWEBP)
#include "codecs/webp_decoder.h"
#endif
#if defined(YAIV_HAVE_LIBJXL)
#include "codecs/jxl_decoder.h"
#endif
#if defined(YAIV_HAVE_LIBAVIF)
#include "codecs/avif_decoder.h"
#endif
#if defined(YAIV_HAVE_LIBHEIF)
#include "codecs/heif_decoder.h"
#endif
#if defined(YAIV_HAVE_CFITSIO)
#include "codecs/fits_decoder.h"
#endif

namespace yaiv::native {

void RegisterPlatformDecoders(core::DecoderRegistry& registry) {
    registry.Register(std::make_shared<wic::WicDecoder>());
    registry.Register(std::make_shared<raw::RawDecoder>());
    registry.Register(std::make_shared<codecs::ExtendedDecoder>());
#if defined(YAIV_HAVE_DIRECTXTEX)
    registry.Register(std::make_shared<codecs::TextureDecoder>());
#endif
    registry.Register(std::make_shared<svg::SvgDecoder>());
#ifdef YAIV_HAVE_VECTOR_DOCS
    registry.Register(std::make_shared<document::Decoder>());
#endif
    // Phase 3B ---------------------------------------------------------------
    registry.Register(std::make_shared<codecs::PsdNativeDecoder>());
    registry.Register(std::make_shared<codecs::RadianceDecoder>());
#if defined(YAIV_HAVE_OPENEXR)
    registry.Register(std::make_shared<codecs::ExrDecoder>());
#endif
#if defined(YAIV_HAVE_OPENJPEG)
    registry.Register(std::make_shared<codecs::Jpeg2000Decoder>());
#endif
#if defined(YAIV_HAVE_XISF)
    registry.Register(std::make_shared<codecs::XisfDecoder>());
#endif
#if defined(YAIV_HAVE_TURBOJPEG)
    registry.Register(std::make_shared<codecs::JpegDecoder>());
#endif
#if defined(YAIV_HAVE_LIBPNG)
    registry.Register(std::make_shared<codecs::PngDecoder>());
#endif
#if defined(YAIV_HAVE_LIBTIFF)
    registry.Register(std::make_shared<codecs::TiffDecoder>());
#endif
#if defined(YAIV_HAVE_LIBWEBP)
    registry.Register(std::make_shared<codecs::WebpDecoder>());
#endif
#if defined(YAIV_HAVE_LIBJXL)
    registry.Register(std::make_shared<codecs::JpegXlDecoder>());
#endif
#if defined(YAIV_HAVE_LIBAVIF)
    registry.Register(std::make_shared<codecs::AvifDecoder>());
#endif
#if defined(YAIV_HAVE_LIBHEIF)
    registry.Register(std::make_shared<codecs::HeifDecoder>());
#endif
#if defined(YAIV_HAVE_CFITSIO)
    registry.Register(std::make_shared<codecs::FitsDecoder>());
#endif
}

}  // namespace yaiv::native
