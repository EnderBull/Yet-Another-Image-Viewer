// SPDX-License-Identifier: GPL-3.0-or-later
// WIC based decoder (Windows only).
//
// Pipeline:  file -> IWICBitmapDecoder -> frame
//            [-> IWICBitmapScaler (preview box; lets the JPEG codec use its
//                 fast DCT down-scaling through IWICBitmapSourceTransform)]
//            -> IWICFormatConverter (32bppPBGRA or 64bppPRGBAHalf)
//            -> CopyPixels in cancellable strips
//            -> EXIF orientation applied by Yaiv.Core (deterministic, unit tested)
//
// Phase 3A
//   - HDR sources (float / fixed-point JPEG XR & TIFF, PNG with a PQ / HLG
//     cICP chunk) are promoted to RGBA16F linear scRGB + YAIV_IMAGE_HDR (PQ /
//     HLG through Yaiv.Core's BT.2100 maths), with a robust content peak;
//   - ICO: any embedded size (DecodeRequest::subImageIndex), sizes listed
//     from the ICO directory (Yaiv.Core);
//   - animation: GIF frames + metadata through WIC, animated WebP through
//     Yaiv.Core's RIFF parser with every ANMF frame decoded as a still WebP.
#include "wic/wic_decoder.h"

#include <windows.h>
#include <propidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "wic/com_init.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/pixel_convert.h"
#include "yaiv/core/utf8.h"
#include "yaiv/core/webp_container.h"

namespace yaiv::native::wic {

using Microsoft::WRL::ComPtr;
using core::DecodeResult;
using core::DecodeStatus;

namespace {

constexpr UINT kFullStripRows = 1024;
constexpr UINT kSinglePassMaxEdge = 4096;

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > static_cast<std::size_t>(INT_MAX)) {
        return {};
    }
    const int length = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                             static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), wide.data(),
                          length);
    // Long path support for absolute paths (WIC opens the file via CreateFileW).
    if (wide.size() >= MAX_PATH && wide.rfind(L"\\\\?\\", 0) != 0) {
        if (wide.size() > 2 && wide[1] == L':') {
            wide.insert(0, L"\\\\?\\");
        } else if (wide.rfind(L"\\\\", 0) == 0) {
            wide.replace(0, 2, L"\\\\?\\UNC\\");
        }
    }
    return wide;
}

DecodeResult Fail(DecodeStatus status, const char* what, HRESULT hr = S_OK) {
    DecodeResult r;
    r.status = status;
    char buffer[160];
    std::snprintf(buffer, sizeof(buffer), "WIC: %s (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
    r.message = buffer;
    return r;
}

DecodeStatus MapHresult(HRESULT hr) {
    // if-chain instead of switch: HRESULT_FROM_WIN32 may be an inline function.
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) ||
        hr == HRESULT_FROM_WIN32(ERROR_INVALID_NAME) || hr == HRESULT_FROM_WIN32(ERROR_BAD_NETPATH)) {
        return DecodeStatus::NotFound;
    }
    if (hr == WINCODEC_ERR_COMPONENTNOTFOUND || hr == WINCODEC_ERR_UNKNOWNIMAGEFORMAT ||
        hr == WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT || hr == WINCODEC_ERR_UNSUPPORTEDOPERATION ||
        hr == WINCODEC_ERR_UNSUPPORTEDVERSION) {
        return DecodeStatus::Unsupported;
    }
    if (hr == WINCODEC_ERR_BADHEADER || hr == WINCODEC_ERR_BADIMAGE || hr == WINCODEC_ERR_BADSTREAMDATA ||
        hr == WINCODEC_ERR_STREAMREAD || hr == WINCODEC_ERR_STREAMNOTAVAILABLE || hr == WINCODEC_ERR_FRAMEMISSING ||
        hr == WINCODEC_ERR_IMAGESIZEOUTOFRANGE || hr == WINCODEC_ERR_BADMETADATAHEADER ||
        hr == HRESULT_FROM_WIN32(ERROR_HANDLE_EOF) || hr == HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) {
        return DecodeStatus::Corrupt;
    }
    if (hr == E_OUTOFMEMORY) {
        return DecodeStatus::OutOfMemory;
    }
    return DecodeStatus::Failed;
}

DecodeResult FailHr(const char* what, HRESULT hr) {
    return Fail(MapHresult(hr), what, hr);
}

int ReadExifOrientation(IWICBitmapFrameDecode* frame) {
    ComPtr<IWICMetadataQueryReader> reader;
    if (FAILED(frame->GetMetadataQueryReader(&reader)) || !reader) {
        return 1;
    }
    static constexpr const wchar_t* kQueries[] = {
        L"System.Photo.Orientation",  // metadata policy, format independent
        L"/app1/ifd/{ushort=274}",    // JPEG
        L"/ifd/{ushort=274}",         // TIFF
    };
    for (const wchar_t* query : kQueries) {
        PROPVARIANT value;
        ::PropVariantInit(&value);
        int orientation = 0;
        if (SUCCEEDED(reader->GetMetadataByName(query, &value))) {
            if (value.vt == VT_UI2) {
                orientation = value.uiVal;
            } else if (value.vt == VT_UI4) {
                orientation = static_cast<int>(value.ulVal);
            } else if (value.vt == VT_I2) {
                orientation = value.iVal;
            }
        }
        ::PropVariantClear(&value);
        if (orientation >= 1 && orientation <= 8) {
            return orientation;
        }
    }
    return 1;
}

const char* ContainerName(const GUID& c) {
    if (c == GUID_ContainerFormatJpeg) return "JPEG";
    if (c == GUID_ContainerFormatPng) return "PNG";
    if (c == GUID_ContainerFormatWebp) return "WebP";
    if (c == GUID_ContainerFormatBmp) return "BMP";
    if (c == GUID_ContainerFormatGif) return "GIF";
    if (c == GUID_ContainerFormatTiff) return "TIFF";
    if (c == GUID_ContainerFormatIco) return "ICO";
    if (c == GUID_ContainerFormatWmp) return "JPEG XR";
    return "WIC";
}

// ICO files contain several sizes: show the largest one (area, then bit depth).
UINT LargestFrameIndex(IWICImagingFactory* factory, IWICBitmapDecoder* decoder, UINT frameCount) {
    std::vector<core::SubImageInfo> sizes;
    for (UINT i = 0; i < frameCount; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        core::SubImageInfo info;
        info.index = i;
        if (SUCCEEDED(decoder->GetFrame(i, &frame)) && SUCCEEDED(frame->GetSize(&info.width, &info.height))) {
            WICPixelFormatGUID format{};
            ComPtr<IWICComponentInfo> component;
            ComPtr<IWICPixelFormatInfo> pixelInfo;
            if (SUCCEEDED(frame->GetPixelFormat(&format)) && SUCCEEDED(factory->CreateComponentInfo(format, &component)) &&
                SUCCEEDED(component.As(&pixelInfo))) {
                pixelInfo->GetBitsPerPixel(&info.bitsPerPixel);
            }
        }
        sizes.push_back(info);
    }
    return sizes.empty() ? 0u : sizes[core::PickLargestSubImage(sizes)].index;
}

struct SourceTraits {
    bool hasAlpha = false;
    bool floatingPoint = false;  // float / fixed-point: scRGB, may exceed 1.0
    UINT bitsPerChannel = 8;
};

SourceTraits ReadSourceTraits(IWICImagingFactory* factory, const WICPixelFormatGUID& format) {
    SourceTraits t;
    ComPtr<IWICComponentInfo> info;
    ComPtr<IWICPixelFormatInfo2> pixelInfo;
    if (FAILED(factory->CreateComponentInfo(format, &info)) || FAILED(info.As(&pixelInfo))) {
        return t;
    }
    BOOL transparency = FALSE;
    t.hasAlpha = SUCCEEDED(pixelInfo->SupportsTransparency(&transparency)) && transparency;
    WICPixelFormatNumericRepresentation numeric = WICPixelFormatNumericRepresentationUnspecified;
    if (SUCCEEDED(pixelInfo->GetNumericRepresentation(&numeric))) {
        t.floatingPoint = numeric == WICPixelFormatNumericRepresentationFloat ||
                          numeric == WICPixelFormatNumericRepresentationFixed;
    }
    UINT bpp = 0;
    UINT channels = 0;
    if (SUCCEEDED(pixelInfo->GetBitsPerPixel(&bpp)) && SUCCEEDED(pixelInfo->GetChannelCount(&channels)) && channels > 0) {
        t.bitsPerChannel = bpp / channels;
    }
    return t;
}

// Animated WebP detection without the codec: VP8X header flag (first 30 bytes).
bool WebPFileIsAnimated(std::string_view utf8Path) {
    std::ifstream file(core::PathFromUtf8(utf8Path), std::ios::binary);
    std::uint8_t head[30] = {};
    file.read(reinterpret_cast<char*>(head), sizeof(head));
    if (file.gcount() != static_cast<std::streamsize>(sizeof(head))) {
        return false;
    }
    return std::memcmp(head, "RIFF", 4) == 0 && std::memcmp(head + 8, "WEBPVP8X", 8) == 0 && (head[20] & 0x02) != 0;
}

HRESULT CopyAll(IWICBitmapSource* source, core::FrameBuffer& buffer, const core::DecodeRequest& request, bool singlePass,
                bool& cancelled) {
    cancelled = false;
    if (singlePass) {
        if (request.cancel.IsCancelled()) {
            cancelled = true;
            return S_OK;
        }
        return source->CopyPixels(nullptr, buffer.Stride(), static_cast<UINT>(buffer.SizeBytes()),
                                  reinterpret_cast<BYTE*>(buffer.Data()));
    }
    for (UINT y = 0; y < buffer.Height(); y += kFullStripRows) {
        if (request.cancel.IsCancelled()) {
            cancelled = true;
            return S_OK;
        }
        const UINT rows = std::min(kFullStripRows, buffer.Height() - y);
        const WICRect rect{0, static_cast<INT>(y), static_cast<INT>(buffer.Width()), static_cast<INT>(rows)};
        const HRESULT hr = source->CopyPixels(&rect, buffer.Stride(), buffer.Stride() * rows,
                                              reinterpret_cast<BYTE*>(buffer.Row(y)));
        if (FAILED(hr)) {
            return hr;
        }
    }
    return S_OK;
}

// Shared pipeline once a WIC decoder exists (file or memory stream).
// orientationOverride: 1..8 forces that orientation, 0 reads it from metadata.
// cicp: PNG HDR signalling probed from the file (nullptr when unknown).
DecodeResult DecodeWithDecoder(IWICImagingFactory* factoryRaw, IWICBitmapDecoder* decoderRaw,
                               const core::DecodeRequest& request, int orientationOverride,
                               const core::CicpInfo* cicp) {
    ComPtr<IWICImagingFactory> factory = factoryRaw;
    ComPtr<IWICBitmapDecoder> decoder = decoderRaw;
    HRESULT hr = S_OK;

    GUID container{};
    decoder->GetContainerFormat(&container);
    UINT frameCount = 0;
    hr = decoder->GetFrameCount(&frameCount);
    if (FAILED(hr) || frameCount == 0) {
        return Fail(DecodeStatus::Corrupt, "image has no frames", hr);
    }
    const bool isIco = container == GUID_ContainerFormatIco;
    UINT frameIndex = 0;
    if (isIco) {
        frameIndex = (request.subImageIndex >= 0 && static_cast<UINT>(request.subImageIndex) < frameCount)
                         ? static_cast<UINT>(request.subImageIndex)
                         : LargestFrameIndex(factory.Get(), decoder.Get(), frameCount);
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(frameIndex, &frame);
    if (FAILED(hr)) {
        return FailHr("GetFrame", hr);
    }
    UINT width = 0;
    UINT height = 0;
    hr = frame->GetSize(&width, &height);
    if (FAILED(hr) || width == 0 || height == 0) {
        return Fail(DecodeStatus::Corrupt, "invalid frame size", hr);
    }

    WICPixelFormatGUID framePixelFormat{};
    frame->GetPixelFormat(&framePixelFormat);
    const SourceTraits traits = ReadSourceTraits(factory.Get(), framePixelFormat);
    const bool pqOrHlg = cicp != nullptr && container == GUID_ContainerFormatPng && core::IsHdrCicp(*cicp);
    const bool hdrSource = traits.floatingPoint || pqOrHlg;
    // HDR sources always go through the half-float path; BGRA8 is derived from
    // it (tone mapped) only when promotion is disabled.
    const bool wantHalf = request.format == core::PixelFormat::Rgba16FloatPremultiplied || hdrSource;
    const bool toneMapToBgra = hdrSource && request.format == core::PixelFormat::Bgra8Premultiplied &&
                               !request.allowHdrPromotion;

    int orientation = 1;
    if (request.applyExifOrientation) {
        orientation = (orientationOverride >= 1 && orientationOverride <= 8) ? orientationOverride
                                                                            : ReadExifOrientation(frame.Get());
    }
    const bool swapAxes = core::OrientationSwapsAxes(orientation);
    const UINT displayWidth = swapAxes ? height : width;
    const UINT displayHeight = swapAxes ? width : height;

    ComPtr<IWICBitmapSource> source = frame;
    UINT outWidth = width;    // stored (pre-orientation) size of the buffer we copy
    UINT outHeight = height;
    bool downscaled = false;

    if (request.maxWidth != 0 && request.maxHeight != 0 &&
        (displayWidth > request.maxWidth || displayHeight > request.maxHeight)) {
        const double s = std::min(static_cast<double>(request.maxWidth) / displayWidth,
                                  static_cast<double>(request.maxHeight) / displayHeight);
        const UINT targetDisplayW = std::max<UINT>(1, static_cast<UINT>(std::lround(displayWidth * s)));
        const UINT targetDisplayH = std::max<UINT>(1, static_cast<UINT>(std::lround(displayHeight * s)));
        outWidth = swapAxes ? targetDisplayH : targetDisplayW;
        outHeight = swapAxes ? targetDisplayW : targetDisplayH;

        ComPtr<IWICBitmapScaler> scaler;
        hr = factory->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) {
            // Linear scaling avoids Fant's heavy multi-row software filter and lets
            // WIC's JPEG codec take its fast 1/2, 1/4, 1/8 DCT down-scaling path.
            const WICBitmapInterpolationMode mode =
                request.quality == core::QualityTier::Preview ? WICBitmapInterpolationModeLinear
                                                              : WICBitmapInterpolationModeFant;
            hr = scaler->Initialize(source.Get(), outWidth, outHeight, mode);
        }
        if (FAILED(hr)) {
            return FailHr("bitmap scaler", hr);
        }
        source = scaler;
        downscaled = true;
    }

    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }

    // PQ / HLG PNG: copy the raw 16-bit code values (no WIC gamma handling) and
    // linearise with BT.2100 maths; everything else lets WIC convert (integer
    // sRGB -> linear scRGB half for the HDR path).
    const WICPixelFormatGUID targetFormat = pqOrHlg ? GUID_WICPixelFormat64bppRGBA
                                                    : (wantHalf ? GUID_WICPixelFormat64bppPRGBAHalf
                                                                : GUID_WICPixelFormat32bppPBGRA);
    WICPixelFormatGUID sourceFormat{};
    source->GetPixelFormat(&sourceFormat);
    if (sourceFormat != targetFormat) {
        ComPtr<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(&converter);
        if (FAILED(hr)) {
            return FailHr("CreateFormatConverter", hr);
        }
        BOOL canConvert = FALSE;
        hr = converter->CanConvert(sourceFormat, targetFormat, &canConvert);
        if (FAILED(hr) || !canConvert) {
            return Fail(DecodeStatus::Unsupported, "pixel format conversion not available", hr);
        }
        hr = converter->Initialize(source.Get(), targetFormat, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeMedianCut);
        if (FAILED(hr)) {
            return FailHr("format converter", hr);
        }
        source = converter;
    }

    // 64bppRGBA and RGBA16F are both 8 bytes / pixel: PQ / HLG codes are copied
    // into the final buffer and converted in place.
    const core::PixelFormat bufferFormat =
        wantHalf ? core::PixelFormat::Rgba16FloatPremultiplied : core::PixelFormat::Bgra8Premultiplied;
    core::FrameBuffer buffer = core::FrameBuffer::Allocate(outWidth, outHeight, bufferFormat);
    if (!buffer.Valid()) {
        return Fail(DecodeStatus::OutOfMemory, "cannot allocate frame buffer");
    }

    // Single-pass CopyPixels for screen-sized previews avoids WIC's JPEG decoder
    // rewinding / re-decoding progressive scans across 256-row strips. Keep
    // cancellable strips only for huge unscaled full-resolution images.
    const bool singlePass =
        (request.quality == core::QualityTier::Preview) || (outWidth <= kSinglePassMaxEdge && outHeight <= kSinglePassMaxEdge);
    bool cancelled = false;
    hr = CopyAll(source.Get(), buffer, request, singlePass, cancelled);
    if (cancelled) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    if (FAILED(hr)) {
        return FailHr("CopyPixels", hr);
    }
    if (pqOrHlg) {
        const auto transfer = core::TransferFromCicp(cicp->transferCharacteristics);
        auto primaries = core::PrimariesFromCicp(cicp->colourPrimaries);
        if (primaries == core::ColorPrimaries::Unknown) {
            primaries = core::ColorPrimaries::Bt2020;  // HDR PNGs are BT.2020 in practice
        }
        if (!core::ConvertRgba16ToScRgb(reinterpret_cast<const std::uint16_t*>(buffer.Data()), buffer.Stride(), transfer,
                                        primaries, buffer)) {
            return Fail(DecodeStatus::Failed, "PQ/HLG conversion failed");
        }
    }

    if (orientation != 1) {
        core::FrameBuffer upright = core::ApplyExifOrientation(buffer, orientation);
        if (!upright.Valid()) {
            return Fail(DecodeStatus::OutOfMemory, "cannot allocate rotated buffer");
        }
        buffer = std::move(upright);
    }

    float peakNits = 0.0f;
    if (hdrSource) {
        peakNits = core::MeasureContentPeakNits(buffer);
    }
    if (toneMapToBgra) {
        core::ToBgra8Options options;
        options.hdrContent = true;
        options.contentPeakNits = peakNits;
        core::FrameBuffer sdr = core::ConvertToBgra8(buffer, options);
        if (!sdr.Valid()) {
            return Fail(DecodeStatus::OutOfMemory, "cannot allocate SDR buffer");
        }
        buffer = std::move(sdr);
    }

    DecodeResult result;
    result.status = DecodeStatus::Ok;
    result.image.frame = std::move(buffer);
    result.image.sourceWidth = displayWidth;
    result.image.sourceHeight = displayHeight;
    result.image.frameCount = frameCount;
    result.image.exifOrientation = orientation;
    result.image.formatName = ContainerName(container);
    std::uint32_t flags = core::kImageFlagNone;
    if (traits.hasAlpha) {
        flags |= core::kImageFlagHasAlpha;
    }
    if (downscaled) {
        flags |= core::kImageFlagDownscaled;
    }
    if (frameCount > 1 && (container == GUID_ContainerFormatGif || container == GUID_ContainerFormatWebp)) {
        flags |= core::kImageFlagAnimated;
    }
    if (hdrSource && !toneMapToBgra) {
        flags |= core::kImageFlagHdr;
        result.image.contentPeakNits = peakNits;
    }
    if (traits.bitsPerChannel > 8) {
        flags |= core::kImageFlagHighBitDepth;
    }
    if (isIco && frameCount > 1) {
        flags |= core::kImageFlagMultiSize;
    }
    result.image.flags = flags;
    return result;
}

ComPtr<IWICImagingFactory> CreateFactory(HRESULT& hr) {
    ComPtr<IWICImagingFactory> factory;
    hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    return factory;
}

// ---- animation ---------------------------------------------------------------------

std::optional<UINT> ReadUInt(IWICMetadataQueryReader* reader, const wchar_t* query) {
    PROPVARIANT value;
    ::PropVariantInit(&value);
    std::optional<UINT> result;
    if (SUCCEEDED(reader->GetMetadataByName(query, &value))) {
        switch (value.vt) {
            case VT_UI1: result = value.bVal; break;
            case VT_UI2: result = value.uiVal; break;
            case VT_UI4: result = value.ulVal; break;
            default: break;
        }
    }
    ::PropVariantClear(&value);
    return result;
}

bool ReadBytes(IWICMetadataQueryReader* reader, const wchar_t* query, std::vector<std::uint8_t>& out) {
    PROPVARIANT value;
    ::PropVariantInit(&value);
    bool ok = false;
    if (SUCCEEDED(reader->GetMetadataByName(query, &value)) && value.vt == (VT_UI1 | VT_VECTOR)) {
        out.assign(value.caub.pElems, value.caub.pElems + value.caub.cElems);
        ok = true;
    }
    ::PropVariantClear(&value);
    return ok;
}

core::AnimationDecodeResult AnimFail(DecodeStatus status, const char* what, HRESULT hr = S_OK) {
    core::AnimationDecodeResult r;
    r.status = status;
    char buffer[160];
    std::snprintf(buffer, sizeof(buffer), "WIC animation: %s (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
    r.message = buffer;
    return r;
}

core::AnimationDecodeResult DecodeGifAnimation(std::string_view utf8Path, const core::AnimationRequest& request) {
    ThreadComScope com;
    if (!com.Usable()) {
        return AnimFail(DecodeStatus::Failed, "CoInitializeEx failed");
    }
    const std::wstring path = Utf8ToWide(utf8Path);
    if (path.empty()) {
        return AnimFail(DecodeStatus::NotFound, "invalid UTF-8 path");
    }
    HRESULT hr = S_OK;
    ComPtr<IWICImagingFactory> factory = CreateFactory(hr);
    if (FAILED(hr) || !factory) {
        return AnimFail(DecodeStatus::Failed, "cannot create WIC factory", hr);
    }
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) {
        return AnimFail(MapHresult(hr), "CreateDecoderFromFilename", hr);
    }
    GUID container{};
    decoder->GetContainerFormat(&container);
    UINT frameCount = 0;
    if (container != GUID_ContainerFormatGif || FAILED(decoder->GetFrameCount(&frameCount)) || frameCount < 2) {
        return AnimFail(DecodeStatus::Unsupported, "not an animated GIF");
    }

    core::AnimationDecodeResult result;
    core::AnimationData& anim = result.animation;
    anim.formatName = "GIF";
    anim.hasAlpha = true;
    bool hasLoopExtension = false;
    UINT loopCount = 0;
    ComPtr<IWICMetadataQueryReader> global;
    if (SUCCEEDED(decoder->GetMetadataQueryReader(&global)) && global) {
        anim.canvasWidth = ReadUInt(global.Get(), L"/logscrdesc/Width").value_or(0);
        anim.canvasHeight = ReadUInt(global.Get(), L"/logscrdesc/Height").value_or(0);
        std::vector<std::uint8_t> app;
        std::vector<std::uint8_t> data;
        if (ReadBytes(global.Get(), L"/appext/application", app) && app.size() == 11 &&
            (std::memcmp(app.data(), "NETSCAPE2.0", 11) == 0 || std::memcmp(app.data(), "ANIMEXTS1.0", 11) == 0) &&
            ReadBytes(global.Get(), L"/appext/data", data) && data.size() >= 4 && data[0] > 0 && data[1] == 1) {
            hasLoopExtension = true;
            loopCount = static_cast<UINT>(data[2] | (data[3] << 8));
        }
    }
    anim.totalPlays = core::GifTotalPlays(hasLoopExtension, loopCount);

    std::uint64_t rawBytes = 0;
    UINT maxRight = 0;
    UINT maxBottom = 0;
    anim.frames.reserve(frameCount);
    for (UINT i = 0; i < frameCount; ++i) {
        if (request.cancel.IsCancelled()) {
            return AnimFail(DecodeStatus::Cancelled, "cancelled");
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(i, &frame);
        UINT w = 0;
        UINT h = 0;
        if (FAILED(hr) || FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) {
            if (i == 0) {
                return AnimFail(DecodeStatus::Corrupt, "GetFrame", hr);
            }
            break;  // truncated GIF: play what decoded
        }
        core::AnimationFrame f;
        ComPtr<IWICMetadataQueryReader> meta;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&meta)) && meta) {
            f.left = static_cast<std::int32_t>(ReadUInt(meta.Get(), L"/imgdesc/Left").value_or(0));
            f.top = static_cast<std::int32_t>(ReadUInt(meta.Get(), L"/imgdesc/Top").value_or(0));
            f.delayMs = ReadUInt(meta.Get(), L"/grctlext/Delay").value_or(0) * 10u;  // 1/100 s
            const UINT disposal = ReadUInt(meta.Get(), L"/grctlext/Disposal").value_or(0);
            f.disposal = disposal <= 3 ? static_cast<core::DisposalMethod>(disposal) : core::DisposalMethod::None;
        }
        rawBytes += static_cast<std::uint64_t>(w) * h * 4u;
        if (rawBytes > request.maxRawBytes) {
            return AnimFail(DecodeStatus::OutOfMemory, "animation exceeds the frame memory limit");
        }
        ComPtr<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(&converter);
        if (SUCCEEDED(hr)) {
            hr = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeMedianCut);
        }
        f.pixels = core::FrameBuffer::Allocate(w, h, core::PixelFormat::Bgra8Premultiplied);
        if (!f.pixels.Valid()) {
            return AnimFail(DecodeStatus::OutOfMemory, "cannot allocate frame");
        }
        if (SUCCEEDED(hr)) {
            hr = converter->CopyPixels(nullptr, f.pixels.Stride(), static_cast<UINT>(f.pixels.SizeBytes()),
                                       reinterpret_cast<BYTE*>(f.pixels.Data()));
        }
        if (FAILED(hr)) {
            if (i == 0) {
                return AnimFail(MapHresult(hr), "frame CopyPixels", hr);
            }
            break;
        }
        maxRight = std::max<UINT>(maxRight, static_cast<UINT>(std::max(f.left, 0)) + w);
        maxBottom = std::max<UINT>(maxBottom, static_cast<UINT>(std::max(f.top, 0)) + h);
        anim.frames.push_back(std::move(f));
    }
    if (anim.canvasWidth == 0 || anim.canvasHeight == 0) {
        anim.canvasWidth = maxRight;
        anim.canvasHeight = maxBottom;
    }
    if (anim.frames.size() < 2) {
        return AnimFail(DecodeStatus::Unsupported, "fewer than two decodable frames");
    }
    result.status = DecodeStatus::Ok;
    return result;
}

core::AnimationDecodeResult DecodeWebPAnimation(std::string_view utf8Path, const core::AnimationRequest& request) {
    std::optional<std::vector<std::uint8_t>> bytes = core::ReadFileBytes(utf8Path, 1ull << 31);
    if (!bytes) {
        return AnimFail(DecodeStatus::NotFound, "cannot read file");
    }
    const std::optional<core::WebPContainerInfo> info = core::ParseWebPContainer(bytes->data(), bytes->size());
    if (!info) {
        return AnimFail(DecodeStatus::Corrupt, "malformed WebP container");
    }
    if (!info->animated || info->frames.size() < 2) {
        return AnimFail(DecodeStatus::Unsupported, "not an animated WebP");
    }
    core::AnimationDecodeResult result;
    core::AnimationData& anim = result.animation;
    anim.formatName = "WebP";
    anim.canvasWidth = info->canvasWidth;
    anim.canvasHeight = info->canvasHeight;
    anim.totalPlays = core::WebPTotalPlays(info->loopCount);
    anim.hasAlpha = true;  // disposal to background exposes transparency even for opaque frames

    core::DecodeRequest still;
    still.format = core::PixelFormat::Bgra8Premultiplied;
    still.applyExifOrientation = false;
    still.allowHdrPromotion = false;
    still.cancel = request.cancel;
    std::uint64_t rawBytes = 0;
    anim.frames.reserve(info->frames.size());
    for (const core::WebPFrameInfo& fi : info->frames) {
        if (request.cancel.IsCancelled()) {
            return AnimFail(DecodeStatus::Cancelled, "cancelled");
        }
        rawBytes += static_cast<std::uint64_t>(fi.width) * fi.height * 4u;
        if (rawBytes > request.maxRawBytes) {
            return AnimFail(DecodeStatus::OutOfMemory, "animation exceeds the frame memory limit");
        }
        const std::vector<std::uint8_t> file = core::BuildStillWebP(bytes->data(), bytes->size(), fi);
        if (file.empty()) {
            return AnimFail(DecodeStatus::Corrupt, "ANMF frame without bitstream");
        }
        DecodeResult decoded = DecodeMemory(file.data(), file.size(), still, 1);
        if (decoded.status != DecodeStatus::Ok) {
            core::AnimationDecodeResult r;
            r.status = decoded.status;
            r.message = decoded.message;
            return r;
        }
        core::AnimationFrame f;
        f.pixels = std::move(decoded.image.frame);
        f.left = static_cast<std::int32_t>(fi.x);
        f.top = static_cast<std::int32_t>(fi.y);
        f.delayMs = fi.durationMs;
        f.disposal = fi.disposeToBackground ? core::DisposalMethod::RestoreBackground : core::DisposalMethod::None;
        f.blend = fi.blend ? core::BlendMode::AlphaOver : core::BlendMode::Replace;
        anim.frames.push_back(std::move(f));
    }
    result.status = DecodeStatus::Ok;
    return result;
}

// First frame of an animated WebP composited on the canvas, for codecs that
// cannot open animated files as stills.
DecodeResult DecodeAnimatedWebPAsStill(std::string_view utf8Path, const core::DecodeRequest& request) {
    core::AnimationRequest animRequest;
    animRequest.cancel = request.cancel;
    core::AnimationDecodeResult anim = DecodeWebPAnimation(utf8Path, animRequest);
    if (anim.status != DecodeStatus::Ok) {
        DecodeResult r;
        r.status = anim.status;
        r.message = anim.message;
        return r;
    }
    core::GifCompositor compositor(anim.animation, 0);
    const core::FrameBuffer* canvas = compositor.Compose(0);
    if (canvas == nullptr) {
        return Fail(DecodeStatus::OutOfMemory, "cannot composite WebP frame");
    }
    DecodeResult result;
    result.image.frame = core::FrameBuffer::Allocate(canvas->Width(), canvas->Height(), canvas->Format());
    if (!result.image.frame.Valid()) {
        return Fail(DecodeStatus::OutOfMemory, "cannot allocate frame buffer");
    }
    std::memcpy(result.image.frame.Data(), canvas->Data(), canvas->SizeBytes());
    result.status = DecodeStatus::Ok;
    result.image.sourceWidth = canvas->Width();
    result.image.sourceHeight = canvas->Height();
    result.image.frameCount = static_cast<std::uint32_t>(anim.animation.frames.size());
    result.image.formatName = "WebP";
    result.image.flags = core::kImageFlagAnimated | core::kImageFlagHasAlpha;
    return result;
}

}  // namespace

std::vector<std::string> WicDecoder::Extensions() const {
    // Phase 3B: also the fallback for HEIF / AVIF / JPEG XL when the store
    // codecs (HEIF / AV1 / JPEG XL Image Extensions) are installed.
    core::ExtensionFilter filter = core::ExtensionFilter::Phase1Defaults();
    filter.Merge(core::ExtensionFilter::ModernDefaults());
    return filter.Extensions();
}

DecodeResult WicDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    return DecodeFile(utf8Path, request);
}

std::vector<core::SubImageInfo> WicDecoder::ListSubImages(std::string_view utf8Path) {
    if (core::ExtractExtension(utf8Path) != "ico") {
        return {};
    }
    std::vector<core::SubImageInfo> list = core::ProbeIcoFile(utf8Path);
    return list.size() > 1 ? list : std::vector<core::SubImageInfo>{};
}

core::AnimationDecodeResult WicDecoder::DecodeAnimation(std::string_view utf8Path, const core::AnimationRequest& request) {
    const std::string ext = core::ExtractExtension(utf8Path);
    if (ext == "gif") {
        return DecodeGifAnimation(utf8Path, request);
    }
    if (ext == "webp") {
        return DecodeWebPAnimation(utf8Path, request);
    }
    return AnimFail(DecodeStatus::Unsupported, "format has no animation");
}

DecodeResult DecodeFile(std::string_view utf8Path, const core::DecodeRequest& request) {
    ThreadComScope com;
    if (!com.Usable()) {
        return Fail(DecodeStatus::Failed, "CoInitializeEx failed");
    }

    const std::wstring path = Utf8ToWide(utf8Path);
    if (path.empty()) {
        return Fail(DecodeStatus::NotFound, "invalid UTF-8 path");
    }

    HRESULT hr = S_OK;
    ComPtr<IWICImagingFactory> factory = CreateFactory(hr);
    if (FAILED(hr) || !factory) {
        return Fail(DecodeStatus::Failed, "cannot create WIC factory", hr);
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                            &decoder);
    if (FAILED(hr)) {
        DecodeResult failed = FailHr("CreateDecoderFromFilename", hr);
        if (failed.status != DecodeStatus::NotFound && core::ExtractExtension(utf8Path) == "webp" &&
            WebPFileIsAnimated(utf8Path)) {
            return DecodeAnimatedWebPAsStill(utf8Path, request);
        }
        return failed;
    }
    GUID container{};
    decoder->GetContainerFormat(&container);
    std::optional<core::PngInfo> png;
    if (container == GUID_ContainerFormatPng) {
        png = core::ProbePngFile(utf8Path);
    }
    DecodeResult result = DecodeWithDecoder(factory.Get(), decoder.Get(), request, 0,
                                            png && png->cicp ? &*png->cicp : nullptr);
    if (result.status == DecodeStatus::Ok && png && png->animationFrames > 0) {
        result.image.formatName = "APNG";
        result.image.frameCount = png->animationFrames;
        result.image.flags |= core::kImageFlagAnimated;
    }
    if (container == GUID_ContainerFormatWebp) {
        const bool animated = WebPFileIsAnimated(utf8Path);
        if (result.status == DecodeStatus::Ok && animated) {
            // The codec may expose an animated WebP as a single frame: the
            // container says it is animated, so the viewer starts playback.
            result.image.flags |= core::kImageFlagAnimated;
            result.image.frameCount = std::max<std::uint32_t>(result.image.frameCount, 2);
        } else if (result.status != DecodeStatus::Ok && result.status != DecodeStatus::Cancelled &&
                   result.status != DecodeStatus::NotFound && animated) {
            return DecodeAnimatedWebPAsStill(utf8Path, request);
        }
    }
    return result;
}

DecodeResult DecodeMemory(const void* data, std::size_t size, const core::DecodeRequest& request,
                          int orientationOverride) {
    if (data == nullptr || size == 0 || size > static_cast<std::size_t>(MAXDWORD)) {
        return Fail(DecodeStatus::Corrupt, "empty or oversized memory image");
    }
    ThreadComScope com;
    if (!com.Usable()) {
        return Fail(DecodeStatus::Failed, "CoInitializeEx failed");
    }
    HRESULT hr = S_OK;
    ComPtr<IWICImagingFactory> factory = CreateFactory(hr);
    if (FAILED(hr) || !factory) {
        return Fail(DecodeStatus::Failed, "cannot create WIC factory", hr);
    }
    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) {
        // WIC reads the caller's buffer in place: it must outlive the decoder,
        // which it does (everything below completes before we return).
        hr = stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(data)), static_cast<DWORD>(size));
    }
    if (FAILED(hr)) {
        return FailHr("IWICStream::InitializeFromMemory", hr);
    }
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) {
        return FailHr("CreateDecoderFromStream", hr);
    }
    return DecodeWithDecoder(factory.Get(), decoder.Get(), request, orientationOverride, nullptr);
}

}  // namespace yaiv::native::wic
