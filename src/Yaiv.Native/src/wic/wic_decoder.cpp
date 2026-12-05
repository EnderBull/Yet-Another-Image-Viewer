// SPDX-License-Identifier: GPL-3.0-or-later
// WIC based decoder (Windows only).
//
// Pipeline:  file -> IWICBitmapDecoder -> frame
//            [-> IWICBitmapScaler (preview box; lets the JPEG codec use its
//                 fast DCT down-scaling through IWICBitmapSourceTransform)]
//            -> IWICFormatConverter (32bppPBGRA or 64bppPRGBAHalf)
//            -> CopyPixels in cancellable strips
//            -> EXIF orientation applied by Yaiv.Core (deterministic, unit tested)
#include "wic/wic_decoder.h"

#include <windows.h>
#include <propidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "wic/com_init.h"
#include "yaiv/core/extension_filter.h"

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

bool PixelFormatHasAlpha(IWICImagingFactory* factory, const WICPixelFormatGUID& format) {
    ComPtr<IWICComponentInfo> info;
    if (FAILED(factory->CreateComponentInfo(format, &info))) {
        return false;
    }
    ComPtr<IWICPixelFormatInfo2> pixelInfo;
    if (FAILED(info.As(&pixelInfo))) {
        return false;
    }
    BOOL transparency = FALSE;
    return SUCCEEDED(pixelInfo->SupportsTransparency(&transparency)) && transparency;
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

// ICO files contain several sizes: show the largest one.
UINT LargestFrameIndex(IWICBitmapDecoder* decoder, UINT frameCount) {
    UINT best = 0;
    unsigned long long bestArea = 0;
    for (UINT i = 0; i < frameCount; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT w = 0;
        UINT h = 0;
        if (SUCCEEDED(decoder->GetFrame(i, &frame)) && SUCCEEDED(frame->GetSize(&w, &h))) {
            const unsigned long long area = static_cast<unsigned long long>(w) * h;
            if (area > bestArea) {
                bestArea = area;
                best = i;
            }
        }
    }
    return best;
}

// Shared pipeline once a WIC decoder exists (file or memory stream).
// orientationOverride: 1..8 forces that orientation, 0 reads it from metadata.
DecodeResult DecodeWithDecoder(IWICImagingFactory* factoryRaw, IWICBitmapDecoder* decoderRaw,
                               const core::DecodeRequest& request, int orientationOverride) {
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
    const UINT frameIndex = container == GUID_ContainerFormatIco ? LargestFrameIndex(decoder.Get(), frameCount) : 0;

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
    const bool hasAlpha = PixelFormatHasAlpha(factory.Get(), framePixelFormat);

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

    const bool wantHalf = request.format == core::PixelFormat::Rgba16FloatPremultiplied;
    const WICPixelFormatGUID targetFormat = wantHalf ? GUID_WICPixelFormat64bppPRGBAHalf : GUID_WICPixelFormat32bppPBGRA;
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

    core::FrameBuffer buffer = core::FrameBuffer::Allocate(outWidth, outHeight, request.format);
    if (!buffer.Valid()) {
        return Fail(DecodeStatus::OutOfMemory, "cannot allocate frame buffer");
    }

    // Single-pass CopyPixels for screen-sized previews avoids WIC's JPEG decoder
    // rewinding / re-decoding progressive scans across 256-row strips. Keep
    // cancellable strips only for huge unscaled full-resolution images.
    const bool singlePass =
        (request.quality == core::QualityTier::Preview) || (outWidth <= kSinglePassMaxEdge && outHeight <= kSinglePassMaxEdge);
    if (singlePass) {
        if (request.cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        hr = source->CopyPixels(nullptr, buffer.Stride(), static_cast<UINT>(buffer.SizeBytes()),
                                reinterpret_cast<BYTE*>(buffer.Data()));
        if (FAILED(hr)) {
            return FailHr("CopyPixels", hr);
        }
    } else {
        for (UINT y = 0; y < outHeight; y += kFullStripRows) {
            if (request.cancel.IsCancelled()) {
                return Fail(DecodeStatus::Cancelled, "cancelled");
            }
            const UINT rows = std::min(kFullStripRows, outHeight - y);
            const WICRect rect{0, static_cast<INT>(y), static_cast<INT>(outWidth), static_cast<INT>(rows)};
            hr = source->CopyPixels(&rect, buffer.Stride(), buffer.Stride() * rows,
                                    reinterpret_cast<BYTE*>(buffer.Row(y)));
            if (FAILED(hr)) {
                return FailHr("CopyPixels", hr);
            }
        }
    }

    if (orientation != 1) {
        core::FrameBuffer upright = core::ApplyExifOrientation(buffer, orientation);
        if (!upright.Valid()) {
            return Fail(DecodeStatus::OutOfMemory, "cannot allocate rotated buffer");
        }
        buffer = std::move(upright);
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
    if (hasAlpha) {
        flags |= core::kImageFlagHasAlpha;
    }
    if (downscaled) {
        flags |= core::kImageFlagDownscaled;
    }
    if (frameCount > 1 && (container == GUID_ContainerFormatGif || container == GUID_ContainerFormatWebp)) {
        flags |= core::kImageFlagAnimated;
    }
    result.image.flags = flags;
    return result;
}

ComPtr<IWICImagingFactory> CreateFactory(HRESULT& hr) {
    ComPtr<IWICImagingFactory> factory;
    hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    return factory;
}

}  // namespace

std::vector<std::string> WicDecoder::Extensions() const {
    return core::ExtensionFilter::Phase1Defaults().Extensions();
}

DecodeResult WicDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    return DecodeFile(utf8Path, request);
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
        return FailHr("CreateDecoderFromFilename", hr);
    }
    return DecodeWithDecoder(factory.Get(), decoder.Get(), request, 0);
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
    return DecodeWithDecoder(factory.Get(), decoder.Get(), request, orientationOverride);
}

}  // namespace yaiv::native::wic
