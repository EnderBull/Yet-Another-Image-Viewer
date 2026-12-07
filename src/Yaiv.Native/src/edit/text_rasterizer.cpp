// SPDX-License-Identifier: GPL-3.0-or-later
#include "edit/text_rasterizer.h"

#if defined(_WIN32)

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "wic/com_init.h"

namespace yaiv::native::edit {

namespace {

using Microsoft::WRL::ComPtr;

// Largest text bitmap (pixels) rendered in one go (~ 8192 x 8192).
constexpr std::uint64_t kMaxMaskPixels = 64ull << 20;

struct Factories {
    std::mutex mutex;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IWICImagingFactory> wic;
    bool tried = false;

    bool Get(ComPtr<IDWriteFactory>& dw, ComPtr<ID2D1Factory>& d2, ComPtr<IWICImagingFactory>& w) {
        std::lock_guard lock(mutex);
        if (!tried) {
            tried = true;
            HRESULT hr = ::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                               reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()));
            if (SUCCEEDED(hr)) {
                D2D1_FACTORY_OPTIONS options{};
                hr = ::D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory), &options,
                                         reinterpret_cast<void**>(d2d.GetAddressOf()));
            }
            if (SUCCEEDED(hr)) {
                hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(wic.GetAddressOf()));
            }
            if (FAILED(hr)) {
                dwrite.Reset();
                d2d.Reset();
                wic.Reset();
            }
        }
        dw = dwrite;
        d2 = d2d;
        w = wic;
        return dw && d2 && w;
    }
};

Factories& Shared() {
    static Factories f;
    return f;
}

std::wstring Widen(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > 1u << 20) {
        return {};
    }
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
    return w;
}

bool Rasterize(std::string_view utf8, float fontPx, core::TextMask& out) {
    if (!(fontPx >= 1.0f) || fontPx > 4096.0f) {
        return false;
    }
    const std::wstring text = Widen(utf8);
    if (text.empty()) {
        return false;
    }
    wic::ThreadComScope com;
    if (!com.Usable()) {
        return false;
    }
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IWICImagingFactory> wicFactory;
    if (!Shared().Get(dwrite, d2d, wicFactory)) {
        return false;
    }
    ComPtr<IDWriteTextFormat> format;
    // Microsoft YaHei UI covers CJK + Latin; DirectWrite's system font
    // fallback supplies any other script / symbol.
    HRESULT hr = dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontPx, L"zh-cn",
                                          format.GetAddressOf());
    if (FAILED(hr)) {
        hr = dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, fontPx, L"en-us", format.GetAddressOf());
    }
    if (FAILED(hr)) {
        return false;
    }
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteTextLayout> layout;
    hr = dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format.Get(), 1.0e6f, 1.0e6f,
                                  layout.GetAddressOf());
    if (FAILED(hr)) {
        return false;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) {
        return false;
    }
    // Shrink the layout box to the text so overhangs are measured against it.
    layout->SetMaxWidth(std::max(1.0f, metrics.widthIncludingTrailingWhitespace));
    layout->SetMaxHeight(std::max(1.0f, metrics.height));
    DWRITE_OVERHANG_METRICS overhang{};
    layout->GetOverhangMetrics(&overhang);
    // Whole-pixel padding so the anchor maps to an exact mask pixel.
    const float padL = std::ceil(std::max(0.0f, overhang.left)) + 2.0f;
    const float padT = std::ceil(std::max(0.0f, overhang.top)) + 2.0f;
    const float padR = std::ceil(std::max(0.0f, overhang.right)) + 2.0f;
    const float padB = std::ceil(std::max(0.0f, overhang.bottom)) + 2.0f;
    const auto w = static_cast<std::uint32_t>(std::ceil(metrics.widthIncludingTrailingWhitespace + padL + padR));
    const auto h = static_cast<std::uint32_t>(std::ceil(metrics.height + padT + padB));
    if (w == 0 || h == 0 || static_cast<std::uint64_t>(w) * h > kMaxMaskPixels) {
        return false;
    }
    ComPtr<IWICBitmap> bitmap;
    hr = wicFactory->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bitmap.GetAddressOf());
    if (FAILED(hr)) {
        return false;
    }
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> target;
    hr = d2d->CreateWicBitmapRenderTarget(bitmap.Get(), props, target.GetAddressOf());
    if (FAILED(hr)) {
        return false;
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    hr = target->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), brush.GetAddressOf());
    if (FAILED(hr)) {
        return false;
    }
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    target->DrawTextLayout(D2D1::Point2F(padL, padT), layout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    hr = target->EndDraw();
    if (FAILED(hr)) {
        return false;
    }
    std::vector<std::uint8_t> bgra;
    try {
        bgra.resize(static_cast<std::size_t>(w) * h * 4u);
        out.alpha.assign(static_cast<std::size_t>(w) * h, 0);
    } catch (const std::bad_alloc&) {
        return false;
    }
    const WICRect rect{0, 0, static_cast<INT>(w), static_cast<INT>(h)};
    hr = bitmap->CopyPixels(&rect, w * 4u, static_cast<UINT>(bgra.size()), bgra.data());
    if (FAILED(hr)) {
        return false;
    }
    for (std::size_t i = 0; i < out.alpha.size(); ++i) {
        out.alpha[i] = bgra[i * 4u + 3u];
    }
    out.width = w;
    out.height = h;
    out.originX = static_cast<std::int32_t>(std::lround(padL));
    out.originY = static_cast<std::int32_t>(std::lround(padT));
    return true;
}

}  // namespace

core::TextRasterizer PlatformTextRasterizer() {
    return [](std::string_view utf8, float fontPx, core::TextMask& out) {
        try {
            return Rasterize(utf8, fontPx, out);
        } catch (...) {
            return false;
        }
    };
}

}  // namespace yaiv::native::edit

#else

namespace yaiv::native::edit {

core::TextRasterizer PlatformTextRasterizer() {
    return {};
}

}  // namespace yaiv::native::edit

#endif
