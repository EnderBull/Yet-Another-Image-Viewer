// SPDX-License-Identifier: GPL-3.0-or-later
#include "svg/svg_decoder.h"

#include <windows.h>
#include <d2d1_3.h>
#include <d3d11.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "yaiv/core/extension_filter.h"
#include "codecs/gzip_reader.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/svg_style_inliner.h"

namespace yaiv::native::svg {

namespace {

using core::DecodeResult;
using core::DecodeStatus;
using Microsoft::WRL::ComPtr;

constexpr std::uint64_t kMaxSvgBytes = 256ull << 20;
constexpr std::uint32_t kMaxEdge = 16384;               // D3D11 texture limit
constexpr std::uint64_t kMaxPixels = 256ull << 20;       // 1 GiB of BGRA8
constexpr float kDefaultWidth = 300.0f;                  // CSS replaced-element default
constexpr float kDefaultHeight = 150.0f;

DecodeResult Fail(DecodeStatus status, const char* what, HRESULT hr = S_OK) {
    DecodeResult r;
    r.status = status;
    char buffer[160];
    std::snprintf(buffer, sizeof(buffer), "SVG: %s (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
    r.message = buffer;
    return r;
}

// Process-wide Direct2D device on a free-threaded D3D11 device (hardware,
// WARP fallback). Device contexts are created per decode (not thread-safe).
struct SharedDevices {
    std::mutex mutex;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID2D1Device> d2d;

    HRESULT Get(ComPtr<ID2D1Device>& out) {
        std::lock_guard lock(mutex);
        if (!d2d) {
            HRESULT hr = S_OK;
            if (!factory) {
                D2D1_FACTORY_OPTIONS options{};
                hr = ::D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1), &options,
                                         reinterpret_cast<void**>(factory.ReleaseAndGetAddressOf()));
                if (FAILED(hr)) {
                    return hr;
                }
            }
            const UINT flags = static_cast<UINT>(D3D11_CREATE_DEVICE_BGRA_SUPPORT);
            hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION,
                                     d3d.ReleaseAndGetAddressOf(), nullptr, nullptr);
            if (FAILED(hr)) {
                hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION,
                                         d3d.ReleaseAndGetAddressOf(), nullptr, nullptr);
            }
            if (FAILED(hr)) {
                return hr;
            }
            ComPtr<IDXGIDevice> dxgi;
            hr = d3d.As(&dxgi);
            if (SUCCEEDED(hr)) {
                hr = factory->CreateDevice(dxgi.Get(), d2d.ReleaseAndGetAddressOf());
            }
            if (FAILED(hr)) {
                d3d.Reset();
                return hr;
            }
        }
        out = d2d;
        return S_OK;
    }

    void Reset() {
        std::lock_guard lock(mutex);
        d2d.Reset();
        d3d.Reset();
    }
};

SharedDevices& Devices() {
    static SharedDevices devices;
    return devices;
}

std::optional<float> NumberAttribute(ID2D1SvgElement* element, const wchar_t* name) {
    if (!element->IsAttributeSpecified(name, nullptr)) {
        return std::nullopt;
    }
    D2D1_SVG_LENGTH length{};
    if (FAILED(element->GetAttributeValue(name, D2D1_SVG_ATTRIBUTE_POD_TYPE_LENGTH, &length, sizeof(length))) ||
        length.units != D2D1_SVG_LENGTH_UNITS_NUMBER || !(length.value > 0.0f) || !std::isfinite(length.value)) {
        return std::nullopt;  // percentages and invalid values: fall back to the viewBox
    }
    return length.value;
}

struct Intrinsic {
    float width = kDefaultWidth;
    float height = kDefaultHeight;
};

Intrinsic IntrinsicSize(ID2D1SvgElement* root) {
    Intrinsic size;
    const std::optional<float> w = NumberAttribute(root, L"width");
    const std::optional<float> h = NumberAttribute(root, L"height");
    D2D1_SVG_VIEWBOX viewBox{};
    const bool hasViewBox =
        root->IsAttributeSpecified(L"viewBox", nullptr) &&
        SUCCEEDED(root->GetAttributeValue(L"viewBox", D2D1_SVG_ATTRIBUTE_POD_TYPE_VIEWBOX, &viewBox, sizeof(viewBox))) &&
        viewBox.width > 0.0f && viewBox.height > 0.0f;
    if (w && h) {
        size = {*w, *h};
    } else if (w && hasViewBox) {
        size = {*w, *w * viewBox.height / viewBox.width};
    } else if (h && hasViewBox) {
        size = {*h * viewBox.width / viewBox.height, *h};
    } else if (hasViewBox) {
        size = {viewBox.width, viewBox.height};
    } else if (w) {
        size.width = *w;
    } else if (h) {
        size.height = *h;
    }
    size.width = std::clamp(size.width, 1.0f, 1.0e6f);
    size.height = std::clamp(size.height, 1.0f, 1.0e6f);
    return size;
}

DecodeResult FinishSvg(core::FrameBuffer frame, Intrinsic intrinsic, bool hasRegion, unsigned width, unsigned height) {
    DecodeResult result;
    result.status = DecodeStatus::Ok;
    result.image.frame = std::move(frame);
    result.image.sourceWidth = static_cast<std::uint32_t>(std::lround(std::max(intrinsic.width, 1.0f)));
    result.image.sourceHeight = static_cast<std::uint32_t>(std::lround(std::max(intrinsic.height, 1.0f)));
    result.image.frameCount = 1;
    result.image.formatName = "SVG";
    std::uint32_t flags = core::kImageFlagHasAlpha | core::kImageFlagVector;
    if (!hasRegion && (width < result.image.sourceWidth || height < result.image.sourceHeight)) {
        flags |= core::kImageFlagDownscaled;
    }
    result.image.flags = flags;
    return result;
}

DecodeResult Rasterise(ID2D1Device* device, const std::vector<std::uint8_t>& bytes, const core::DecodeRequest& request,
                       bool& recreateDevice) {
    recreateDevice = false;
    ComPtr<ID2D1DeviceContext> context;
    HRESULT hr = device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context);
    if (FAILED(hr)) {
        return Fail(DecodeStatus::Failed, "CreateDeviceContext", hr);
    }
    ComPtr<ID2D1DeviceContext5> context5;
    if (FAILED(context.As(&context5))) {
        return Fail(DecodeStatus::Unsupported, "ID2D1DeviceContext5 (Windows 10 1703+) not available");
    }
    ComPtr<IStream> stream;
    stream.Attach(::SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size())));
    if (!stream) {
        return Fail(DecodeStatus::OutOfMemory, "SHCreateMemStream");
    }
    ComPtr<ID2D1SvgDocument> document;
    hr = context5->CreateSvgDocument(stream.Get(), D2D1_SIZE_F{kDefaultWidth, kDefaultHeight}, &document);
    if (FAILED(hr)) {
        return Fail(DecodeStatus::Corrupt, "CreateSvgDocument (invalid or unsupported SVG)", hr);
    }
    ComPtr<ID2D1SvgElement> root;
    document->GetRoot(&root);
    if (!root) {
        return Fail(DecodeStatus::Corrupt, "SVG without root element");
    }
    const Intrinsic intrinsic = IntrinsicSize(root.Get());
    hr = document->SetViewportSize(D2D1_SIZE_F{intrinsic.width, intrinsic.height});
    if (FAILED(hr)) {
        return Fail(DecodeStatus::Failed, "SetViewportSize", hr);
    }

    // Region (intrinsic units) and raster scale.
    float rx = 0.0f;
    float ry = 0.0f;
    float rw = intrinsic.width;
    float rh = intrinsic.height;
    const bool hasRegion = request.regionWidth > 0.0f && request.regionHeight > 0.0f;
    if (hasRegion) {
        rx = std::clamp(request.regionX, 0.0f, intrinsic.width);
        ry = std::clamp(request.regionY, 0.0f, intrinsic.height);
        rw = std::min(request.regionWidth, intrinsic.width - rx);
        rh = std::min(request.regionHeight, intrinsic.height - ry);
        if (!(rw > 0.0f) || !(rh > 0.0f)) {
            return Fail(DecodeStatus::Failed, "empty SVG region");
        }
    }
    double scale = request.vectorScale > 0.0 ? request.vectorScale : 1.0;
    double outW = rw * scale;
    double outH = rh * scale;
    const auto fit = [&](double boxW, double boxH) {
        if (boxW > 0.0 && boxH > 0.0 && (outW > boxW || outH > boxH)) {
            const double s = std::min(boxW / outW, boxH / outH);
            outW *= s;
            outH *= s;
        }
    };
    if (!hasRegion) {
        fit(request.maxWidth, request.maxHeight);
    }
    fit(kMaxEdge, kMaxEdge);
    if (outW * outH > static_cast<double>(kMaxPixels)) {
        const double s = std::sqrt(static_cast<double>(kMaxPixels) / (outW * outH));
        outW *= s;
        outH *= s;
    }
    const auto width = static_cast<std::uint32_t>(std::clamp(std::ceil(outW - 1e-6), 1.0, static_cast<double>(kMaxEdge)));
    const auto height = static_cast<std::uint32_t>(std::clamp(std::ceil(outH - 1e-6), 1.0, static_cast<double>(kMaxEdge)));

    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }

#ifdef YAIV_HAVE_SVG_EFFECTS
    if (NeedsEffects(bytes)) {
        const float region[] = {rx / intrinsic.width, ry / intrinsic.height, rw / intrinsic.width, rh / intrinsic.height};
        auto frame = RenderEffects(bytes, width, height, region, request.cancel);
        if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
        if (!frame.Valid()) return Fail(DecodeStatus::Failed, "complex SVG renderer unavailable or limit exceeded");
        return FinishSvg(std::move(frame), intrinsic, hasRegion, width, height);
    }
#endif
    const D2D1_PIXEL_FORMAT format{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
    D2D1_BITMAP_PROPERTIES1 targetProps{};
    targetProps.pixelFormat = format;
    targetProps.dpiX = 96.0f;
    targetProps.dpiY = 96.0f;
    targetProps.bitmapOptions =
        static_cast<D2D1_BITMAP_OPTIONS>(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW);
    ComPtr<ID2D1Bitmap1> target;
    hr = context->CreateBitmap(D2D1_SIZE_U{width, height}, nullptr, 0, targetProps, &target);
    if (FAILED(hr)) {
        return Fail(hr == E_OUTOFMEMORY ? DecodeStatus::OutOfMemory : DecodeStatus::Failed, "CreateBitmap(target)", hr);
    }
    context->SetTarget(target.Get());
    context->SetDpi(96.0f, 96.0f);
    context->BeginDraw();
    context->Clear(D2D1_COLOR_F{0.0f, 0.0f, 0.0f, 0.0f});
    // Exact fill of the output: p' = (p - region.origin) * (out / region.size).
    const float sx = static_cast<float>(width) / rw;
    const float sy = static_cast<float>(height) / rh;
    const D2D1_MATRIX_3X2_F transform{sx, 0.0f, 0.0f, sy, -rx * sx, -ry * sy};
    context->SetTransform(transform);
    context5->DrawSvgDocument(document.Get());
    hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        recreateDevice = true;
        return Fail(DecodeStatus::Failed, "Direct2D device lost", hr);
    }
    if (FAILED(hr)) {
        return Fail(DecodeStatus::Failed, "EndDraw", hr);
    }

    D2D1_BITMAP_PROPERTIES1 readProps = targetProps;
    readProps.bitmapOptions =
        static_cast<D2D1_BITMAP_OPTIONS>(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW);
    ComPtr<ID2D1Bitmap1> readback;
    hr = context->CreateBitmap(D2D1_SIZE_U{width, height}, nullptr, 0, readProps, &readback);
    if (SUCCEEDED(hr)) {
        hr = readback->CopyFromBitmap(nullptr, target.Get(), nullptr);
    }
    D2D1_MAPPED_RECT mapped{};
    if (SUCCEEDED(hr)) {
        hr = readback->Map(D2D1_MAP_OPTIONS_READ, &mapped);
    }
    if (FAILED(hr)) {
        return Fail(DecodeStatus::Failed, "GPU readback", hr);
    }
    core::FrameBuffer frame = core::FrameBuffer::Allocate(width, height, core::PixelFormat::Bgra8Premultiplied);
    if (!frame.Valid()) {
        readback->Unmap();
        return Fail(DecodeStatus::OutOfMemory, "cannot allocate frame buffer");
    }
    for (std::uint32_t y = 0; y < height; ++y) {
        std::memcpy(frame.Row(y), mapped.bits + static_cast<std::size_t>(y) * mapped.pitch, frame.Stride());
    }
    readback->Unmap();

    return FinishSvg(std::move(frame), intrinsic, hasRegion, width, height);
}

}  // namespace

std::vector<std::string> SvgDecoder::Extensions() const {
    return core::ExtensionFilter::VectorDefaults().Extensions();
}

DecodeResult SvgDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    std::optional<std::vector<std::uint8_t>> bytes;
    if (core::ExtractExtension(utf8Path) == "svgz") {
        auto inflated = codecs::ReadGzip(utf8Path, kMaxSvgBytes, request.cancel);
        if (inflated.status != DecodeStatus::Ok) return Fail(inflated.status, "cannot decompress SVGZ");
        bytes = std::move(inflated.bytes);
    } else {
        bytes = core::ReadFileBytes(utf8Path, kMaxSvgBytes);
    }
    if (!bytes) {
        return Fail(DecodeStatus::NotFound, "cannot read file (missing or larger than 256 MiB)");
    }
    return RenderSvg(*bytes, request);
}

DecodeResult RenderSvg(const std::vector<std::uint8_t>& data, const core::DecodeRequest& request) {
    if (data.empty()) {
        return Fail(DecodeStatus::Corrupt, "empty file");
    }
    // Inline <style> CSS rules and style="..." attributes into native SVG
    // presentation attributes so Direct2D renders Illustrator / Figma exports
    // with full colour instead of default black.
    const std::optional<std::vector<std::uint8_t>> styled = core::InlineSvgCssStylesBytes(data);
    const auto& input = styled ? *styled : data;
#ifdef YAIV_HAVE_SVG_TEXT
    const auto outlined = OutlineSvgText(input, request.cancel);
    if (request.cancel.IsCancelled()) return Fail(DecodeStatus::Cancelled, "cancelled");
    const auto& svgBytes = outlined.empty() ? input : outlined;
#else
    const auto& svgBytes = input;
#endif
    for (int attempt = 0; attempt < 2; ++attempt) {
        ComPtr<ID2D1Device> device;
        const HRESULT hr = Devices().Get(device);
        if (FAILED(hr)) {
            return Fail(DecodeStatus::Failed, "Direct2D / D3D11 device", hr);
        }
        bool recreate = false;
        DecodeResult result = Rasterise(device.Get(), svgBytes, request, recreate);
        if (!recreate) {
            return result;
        }
        Devices().Reset();  // GPU reset: rebuild the shared devices once
    }
    return Fail(DecodeStatus::Failed, "Direct2D device lost twice");
}

}  // namespace yaiv::native::svg
