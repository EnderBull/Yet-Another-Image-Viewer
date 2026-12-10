// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>
#include <shobjidl.h>
#include <thumbcache.h>
#include <wrl/client.h>
#include <turbojpeg.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <vector>

#include "codecs/jpeg_decoder.h"
#include "shell/progressive_jpeg_thumbnail.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace core = yaiv::core;

// Also registered by installer/yaiv.iss on the Yaiv JPEG ProgID.
constexpr GUID kJpegThumbnailClass{0xed79935b, 0x11d5, 0x46eb, {0xbb, 0x3c, 0x65, 0xc7, 0x07, 0x82, 0x00, 0x86}};
constexpr GUID kWindowsPhotoThumbnailClass{0xc7657c4a, 0x9f68, 0x40fa, {0xa4, 0xdf, 0x96, 0xbc, 0x08, 0xeb, 0x35, 0x51}};
constexpr ULONGLONG kMaxInputBytes = 64ull * 1024 * 1024;
constexpr long long kMaxSourcePixels = 100000000;
constexpr UINT kMaxThumbnailEdge = 1024;
std::atomic<long> g_activeObjects{0};

enum class JpegKind { Unsupported, Regular, Progressive };

JpegKind InspectJpeg(const std::vector<unsigned char>& data) {
    tjhandle decoder = tj3Init(TJINIT_DECOMPRESS);
    if (!decoder) {
        return JpegKind::Unsupported;
    }
    const bool headerRead = tj3DecompressHeader(decoder, data.data(), data.size()) == 0;
    const int width = tj3Get(decoder, TJPARAM_JPEGWIDTH);
    const int height = tj3Get(decoder, TJPARAM_JPEGHEIGHT);
    const bool supported = headerRead && width > 0 && height > 0 &&
        static_cast<long long>(width) * height <= kMaxSourcePixels &&
        tj3Get(decoder, TJPARAM_PRECISION) == 8 && tj3Get(decoder, TJPARAM_LOSSLESS) == 0;
    const bool progressive = supported && tj3Get(decoder, TJPARAM_PROGRESSIVE) == 1;
    tj3Destroy(decoder);
    if (!supported) {
        return JpegKind::Unsupported;
    }
    return progressive ? JpegKind::Progressive : JpegKind::Regular;
}

class JpegThumbnail final : public IThumbnailProvider, public IInitializeWithStream {
public:
    JpegThumbnail() { ++g_activeObjects; }
    ~JpegThumbnail() { --g_activeObjects; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (!object) {
            return E_POINTER;
        }
        *object = nullptr;
        if (id == IID_IUnknown || id == __uuidof(IThumbnailProvider)) {
            *object = static_cast<IThumbnailProvider*>(this);
        } else if (id == __uuidof(IInitializeWithStream)) {
            *object = static_cast<IInitializeWithStream*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --refs_;
        if (!refs) {
            delete this;
        }
        return refs;
    }

    HRESULT STDMETHODCALLTYPE Initialize(IStream* stream, DWORD mode) override {
        if (!stream) {
            return E_INVALIDARG;
        }
        if (stream_) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        stream_ = stream;
        mode_ = mode;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetThumbnail(UINT edge, HBITMAP* bitmap, WTS_ALPHATYPE* alpha) override {
        if (!bitmap || !alpha) {
            return E_POINTER;
        }
        *bitmap = nullptr;
        *alpha = WTSAT_UNKNOWN;
        if (!stream_ || !edge) {
            return E_INVALIDARG;
        }
        try {
            const HRESULT hr = Render(std::min(edge, kMaxThumbnailEdge), bitmap);
            if (SUCCEEDED(hr)) {
                *alpha = WTSAT_RGB;
                return hr;
            }
            if (hr == E_OUTOFMEMORY) {
                return hr;
            }
            return RenderWithWindows(edge, bitmap, alpha);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

private:
    HRESULT Render(UINT edge, HBITMAP* bitmap) {
        STATSTG stat{};
        if (FAILED(stream_->Stat(&stat, STATFLAG_NONAME)) ||
            stat.cbSize.QuadPart < 4 || stat.cbSize.QuadPart > kMaxInputBytes) {
            return WINCODEC_ERR_UNSUPPORTEDOPERATION;
        }
        LARGE_INTEGER start{};
        if (FAILED(stream_->Seek(start, STREAM_SEEK_SET, nullptr))) {
            return STG_E_SEEKERROR;
        }
        std::vector<unsigned char> data(static_cast<std::size_t>(stat.cbSize.QuadPart));
        // A Shell stream can complete the read in multiple chunks.
        std::size_t offset = 0;
        while (offset < data.size()) {
            const auto remaining = static_cast<ULONG>(data.size() - offset);
            ULONG actual = 0;
            const HRESULT hr = stream_->Read(data.data() + offset, remaining, &actual);
            if (FAILED(hr) || actual == 0 || actual > remaining) {
                return STG_E_READFAULT;
            }
            offset += actual;
        }
        const auto kind = InspectJpeg(data);
        if (kind == JpegKind::Unsupported) {
            return WINCODEC_ERR_BADIMAGE;
        }

        core::DecodeRequest request;
        request.format = core::PixelFormat::Bgra8Premultiplied;
        request.quality = core::QualityTier::Preview;
        request.maxWidth = edge;
        request.maxHeight = edge;
        request.applyExifOrientation = true;
        request.allowHdrPromotion = false;
        core::DecodeResult decoded;
        if (kind == JpegKind::Progressive) {
            decoded = yaiv::native::shell::TryDecodeProgressiveJpegThumbnail(data, request);
        }
        if (decoded.status != core::DecodeStatus::Ok) {
            decoded = yaiv::native::codecs::DecodeJpegMemory(data.data(), data.size(), request, 0);
        }
        const auto& frame = decoded.image.frame;
        if (decoded.status == core::DecodeStatus::OutOfMemory) {
            return E_OUTOFMEMORY;
        }
        if (decoded.status != core::DecodeStatus::Ok || !frame.Valid() ||
            frame.Format() != core::PixelFormat::Bgra8Premultiplied ||
            frame.Width() > edge || frame.Height() > edge) {
            return WINCODEC_ERR_BADIMAGE;
        }

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = static_cast<LONG>(frame.Width());
        info.bmiHeader.biHeight = -static_cast<LONG>(frame.Height());
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels = nullptr;
        HBITMAP output = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!output) {
            return E_OUTOFMEMORY;
        }
        std::memcpy(pixels, frame.Data(), frame.SizeBytes());
        *bitmap = output;
        return S_OK;
    }

    HRESULT RenderWithWindows(UINT edge, HBITMAP* bitmap, WTS_ALPHATYPE* alpha) {
        // Ask the built-in handler directly so fallback does not resolve back to this ProgID.
        LARGE_INTEGER start{};
        HRESULT hr = stream_->Seek(start, STREAM_SEEK_SET, nullptr);
        ComPtr<IThumbnailProvider> fallback;
        if (SUCCEEDED(hr)) {
            hr = CoCreateInstance(kWindowsPhotoThumbnailClass, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fallback));
        }
        ComPtr<IInitializeWithStream> initialize;
        if (SUCCEEDED(hr)) {
            hr = fallback.As(&initialize);
        }
        if (SUCCEEDED(hr)) {
            hr = initialize->Initialize(stream_.Get(), mode_);
        }
        if (FAILED(hr)) {
            return hr;
        }
        return fallback->GetThumbnail(edge, bitmap, alpha);
    }

    std::atomic<ULONG> refs_{1};
    ComPtr<IStream> stream_;
    DWORD mode_ = STGM_READ;
};

class ThumbnailFactory final : public IClassFactory {
public:
    ThumbnailFactory() { ++g_activeObjects; }
    ~ThumbnailFactory() { --g_activeObjects; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (!object) {
            return E_POINTER;
        }
        *object = nullptr;
        if (id != IID_IUnknown && id != IID_IClassFactory) {
            return E_NOINTERFACE;
        }
        *object = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --refs_;
        if (!refs) {
            delete this;
        }
        return refs;
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID id, void** object) override {
        if (!object) {
            return E_POINTER;
        }
        *object = nullptr;
        if (outer) {
            return CLASS_E_NOAGGREGATION;
        }
        auto* instance = new (std::nothrow) JpegThumbnail;
        if (!instance) {
            return E_OUTOFMEMORY;
        }
        const HRESULT hr = instance->QueryInterface(id, object);
        instance->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) {
            ++g_activeObjects;
        } else {
            --g_activeObjects;
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
};

} // namespace

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID id, REFIID iid, void** object) {
    if (!object) {
        return E_POINTER;
    }
    *object = nullptr;
    if (id != kJpegThumbnailClass) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto* factory = new (std::nothrow) ThumbnailFactory;
    if (!factory) {
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = factory->QueryInterface(iid, object);
    factory->Release();
    return hr;
}

extern "C" HRESULT WINAPI DllCanUnloadNow() {
    return g_activeObjects == 0 ? S_OK : S_FALSE;
}
