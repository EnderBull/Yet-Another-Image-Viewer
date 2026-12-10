// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>
#include <shobjidl.h>
#include <thumbcache.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>

#include "codecs/fits_decoder.h"
#include "codecs/jpeg_decoder.h"
#include "codecs/phase11_decoders.h"
#include "yaiv/core/raw_preview_extractor.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace core = yaiv::core;
namespace codecs = yaiv::native::codecs;

enum class Format { Fits, Xisf, Raw };
struct Registration {
    GUID id;
    Format format;
    std::string_view rawExtension{};
};

// Keep these class IDs in sync with installer/yaiv.iss.
constexpr Registration kFormats[] = {
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x11}}, Format::Fits},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x12}}, Format::Xisf},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x13}}, Format::Raw, "arw"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x14}}, Format::Raw, "nef"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x15}}, Format::Raw, "pef"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x16}}, Format::Raw, "rw2"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x17}}, Format::Raw, "cr3"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x18}}, Format::Raw, "3fr"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x19}}, Format::Raw, "raf"},
    {{0x38f2f303, 0x57d7, 0x40fa, {0x98, 0x89, 0x16, 0xda, 0x87, 0x45, 0x1b, 0x1a}}, Format::Raw, "rwl"},
};
constexpr GUID kWindowsPhotoThumbnailClass{0xc7657c4a, 0x9f68, 0x40fa, {0xa4, 0xdf, 0x96, 0xbc, 0x08, 0xeb, 0x35, 0x51}};
constexpr ULONGLONG kMaxInputBytes = 2ull << 30;
constexpr UINT kMaxThumbnailEdge = 1024;
std::atomic<long> activeObjects{0};

class ThumbnailInput final : public core::IByteSource {
public:
    ThumbnailInput(IStream& stream, std::uint64_t size) : stream_(stream), size_(size) {}

    std::uint64_t Size() const noexcept override { return size_; }
    bool Read(std::uint64_t offset, void* destination, std::size_t length) override {
        if (offset > size_ || length > size_ - offset) {
            return false;
        }
        if (length == 0) {
            return true;
        }
        // Amortize Shell stream seeks for FITS blocks and RAW metadata.
        if (length >= kReadAhead / 2) {
            return ReadStream(offset, destination, length);
        }
        if (offset < cacheStart_ || offset + length > cacheEnd_) {
            if (!cache_) {
                cache_.reset(new (std::nothrow) std::byte[kReadAhead]);
                if (!cache_) {
                    return ReadStream(offset, destination, length);
                }
            }
            cacheStart_ = offset;
            cacheEnd_ = offset;
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(kReadAhead, size_ - offset));
            if (!ReadStream(offset, cache_.get(), count)) {
                return false;
            }
            cacheEnd_ += count;
        }
        std::memcpy(destination, cache_.get() + (offset - cacheStart_), length);
        return true;
    }

private:
    bool ReadStream(std::uint64_t offset, void* destination, std::size_t length) {
        if (position_ != offset) {
            LARGE_INTEGER position{};
            position.QuadPart = static_cast<LONGLONG>(offset);
            if (FAILED(stream_.Seek(position, STREAM_SEEK_SET, nullptr))) {
                position_ = UINT64_MAX;
                return false;
            }
            position_ = offset;
        }
        auto* output = static_cast<std::byte*>(destination);
        while (length > 0) {
            const auto count = static_cast<ULONG>(std::min<std::size_t>(length, 16u << 20));
            ULONG actual = 0;
            if (FAILED(stream_.Read(output, count, &actual)) || actual == 0 || actual > count) {
                position_ = UINT64_MAX;
                return false;
            }
            output += actual;
            position_ += actual;
            length -= actual;
        }
        return true;
    }

    static constexpr std::size_t kReadAhead = 64u << 10;
    IStream& stream_;
    const std::uint64_t size_;
    std::uint64_t position_ = UINT64_MAX;
    std::uint64_t cacheStart_ = 0;
    std::uint64_t cacheEnd_ = 0;
    std::unique_ptr<std::byte[]> cache_;
};

core::DecodeResult Decode(ThumbnailInput& input, const Registration& type, const core::DecodeRequest& request) {
    switch (type.format) {
        case Format::Fits: return codecs::DecodeFitsThumbnail(input, request);
        case Format::Xisf: return codecs::DecodeXisfThumbnail(input, request);
        case Format::Raw: {
            const auto preview = core::ExtractRawPreview(input, type.rawExtension,
                                                         request.maxWidth, request.maxHeight);
            if (preview.status == core::RawPreviewStatus::OutOfMemory) {
                return {core::DecodeStatus::OutOfMemory, {}, {}};
            }
            if (preview.status != core::RawPreviewStatus::Ok ||
                static_cast<std::uint64_t>(preview.width) * preview.height > 100000000ull) {
                return {core::DecodeStatus::Unsupported, {}, {}};
            }
            return codecs::DecodeJpegMemory(reinterpret_cast<const std::uint8_t*>(preview.jpeg.data()),
                                            preview.jpeg.size(), request, preview.orientation);
        }
    }
    return {core::DecodeStatus::Unsupported, {}, {}};
}

class Thumbnail final : public IThumbnailProvider, public IInitializeWithStream {
public:
    explicit Thumbnail(const Registration& type) : type_(type) { ++activeObjects; }
    ~Thumbnail() { --activeObjects; }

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
        const auto count = --refs_;
        if (!count) {
            delete this;
        }
        return count;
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
            if (hr != E_OUTOFMEMORY && type_.format == Format::Raw) {
                return RenderWithWindows(edge, bitmap, alpha);
            }
            return hr;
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
        ThumbnailInput input(*stream_.Get(), stat.cbSize.QuadPart);
        core::DecodeRequest request;
        request.format = core::PixelFormat::Bgra8Premultiplied;
        request.quality = core::QualityTier::Preview;
        request.maxWidth = edge;
        request.maxHeight = edge;
        request.allowHdrPromotion = false;
        const auto decoded = Decode(input, type_, request);
        if (decoded.status == core::DecodeStatus::OutOfMemory) {
            return E_OUTOFMEMORY;
        }
        const auto& frame = decoded.image.frame;
        if (decoded.status != core::DecodeStatus::Ok || !frame.Valid() ||
            frame.Format() != core::PixelFormat::Bgra8Premultiplied || frame.Width() > edge || frame.Height() > edge) {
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
        const auto rowBytes = static_cast<std::size_t>(frame.Width()) * 4;
        for (std::uint32_t y = 0; y < frame.Height(); ++y) {
            std::memcpy(static_cast<std::byte*>(pixels) + y * rowBytes, frame.Row(y), rowBytes);
        }
        *bitmap = output;
        return S_OK;
    }

    HRESULT RenderWithWindows(UINT edge, HBITMAP* bitmap, WTS_ALPHATYPE* alpha) {
        // Call the Windows provider directly to avoid returning to this ProgID.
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
        return FAILED(hr) ? hr : fallback->GetThumbnail(edge, bitmap, alpha);
    }

    const Registration& type_;
    std::atomic<ULONG> refs_{1};
    ComPtr<IStream> stream_;
    DWORD mode_ = STGM_READ;
};

class ThumbnailFactory final : public IClassFactory {
public:
    explicit ThumbnailFactory(const Registration& type) : type_(type) { ++activeObjects; }
    ~ThumbnailFactory() { --activeObjects; }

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
        const auto count = --refs_;
        if (!count) {
            delete this;
        }
        return count;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID id, void** object) override {
        if (!object) {
            return E_POINTER;
        }
        *object = nullptr;
        if (outer) {
            return CLASS_E_NOAGGREGATION;
        }
        auto* item = new (std::nothrow) Thumbnail(type_);
        if (!item) {
            return E_OUTOFMEMORY;
        }
        const HRESULT hr = item->QueryInterface(id, object);
        item->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) {
            ++activeObjects;
        } else {
            --activeObjects;
        }
        return S_OK;
    }

private:
    const Registration& type_;
    std::atomic<ULONG> refs_{1};
};

}  // namespace

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID id, REFIID iid, void** object) {
    if (!object) {
        return E_POINTER;
    }
    *object = nullptr;
    for (const auto& format : kFormats) {
        if (format.id == id) {
            auto* factory = new (std::nothrow) ThumbnailFactory(format);
            if (!factory) {
                return E_OUTOFMEMORY;
            }
            const HRESULT hr = factory->QueryInterface(iid, object);
            factory->Release();
            return hr;
        }
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow() { return activeObjects == 0 ? S_OK : S_FALSE; }
