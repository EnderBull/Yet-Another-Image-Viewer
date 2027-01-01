// SPDX-License-Identifier: GPL-3.0-or-later
// Exercises the platform-neutral C ABI of Yaiv.Native (native_abi.cpp) with a
// fake decoder, so the exact surface used by C# P/Invoke is tested on Linux.
// The Windows WIC decoder itself is NOT covered here.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <functional>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <chrono>
#include <vector>

#if defined(YAIV_HAVE_LIBTIFF)
#include <tiffio.h>

#include "codecs/tiff_decoder.h"
#endif

#include "animation_stream.h"
#include "platform_decoders.h"
#include "render/render_backend.h"
#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/color_transfer.h"
#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/utf8.h"
#include "yaiv_native.h"

namespace yaiv::native {

namespace {

// Pretends every existing *.jpg / *.png file is a 400x300 opaque image.
class FakeRasterDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "fake"; }
    std::vector<std::string> Extensions() const override { return {"jpg", "jpeg", "png"}; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override {
        core::DecodeResult r;
        if (request.cancel.IsCancelled()) {
            r.status = core::DecodeStatus::Cancelled;
            return r;
        }
        std::error_code ec;
        if (!std::filesystem::exists(core::PathFromUtf8(utf8Path), ec)) {
            r.status = core::DecodeStatus::NotFound;
            return r;
        }
        std::uint32_t w = 400;
        std::uint32_t h = 300;
        std::uint32_t flags = core::kImageFlagNone;
        if (request.maxWidth != 0 && request.maxHeight != 0 && (w > request.maxWidth || h > request.maxHeight)) {
            const double s = std::min(static_cast<double>(request.maxWidth) / w,
                                      static_cast<double>(request.maxHeight) / h);
            w = static_cast<std::uint32_t>(w * s);
            h = static_cast<std::uint32_t>(h * s);
            flags |= core::kImageFlagDownscaled;
        }
        r.image.frame = core::FrameBuffer::Allocate(w, h, request.format);
        std::memset(r.image.frame.Data(), 0x7F, r.image.frame.SizeBytes());
        r.image.sourceWidth = 400;
        r.image.sourceHeight = 300;
        r.image.flags = flags;
        r.image.formatName = "FAKE";
        r.status = core::DecodeStatus::Ok;
        return r;
    }
};

bool Exists(std::string_view utf8Path) {
    std::error_code ec;
    return std::filesystem::exists(core::PathFromUtf8(utf8Path), ec);
}

core::AnimationFrame SolidFrame(std::uint32_t w, std::uint32_t h, std::int32_t left, std::int32_t top,
                                std::uint32_t bgra, std::uint32_t delay, core::DisposalMethod disposal) {
    core::AnimationFrame f;
    f.pixels = core::FrameBuffer::Allocate(w, h, core::PixelFormat::Bgra8Premultiplied);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::memcpy(f.pixels.Row(y) + x * 4u, &bgra, 4);
        }
    }
    f.left = left;
    f.top = top;
    f.delayMs = delay;
    f.disposal = disposal;
    return f;
}

// *.gif: 8 x 6 still (first frame) + a 3 frame animation (files named *still*
// are not animated).
class FakeAnimatedDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "fake-anim"; }
    std::vector<std::string> Extensions() const override { return {"gif"}; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override {
        core::DecodeResult r;
        if (!Exists(utf8Path)) {
            r.status = core::DecodeStatus::NotFound;
            return r;
        }
        r.image.frame = core::FrameBuffer::Allocate(8, 6, request.format);
        r.image.sourceWidth = 8;
        r.image.sourceHeight = 6;
        r.image.frameCount = 3;
        r.image.flags = core::kImageFlagAnimated | core::kImageFlagHasAlpha;
        r.image.formatName = "GIF";
        r.status = core::DecodeStatus::Ok;
        return r;
    }
    core::AnimationDecodeResult DecodeAnimation(std::string_view utf8Path, const core::AnimationRequest& request) override {
        core::AnimationDecodeResult r;
        if (request.cancel.IsCancelled()) {
            r.status = core::DecodeStatus::Cancelled;
            return r;
        }
        if (!Exists(utf8Path)) {
            r.status = core::DecodeStatus::NotFound;
            return r;
        }
        if (utf8Path.find("still") != std::string_view::npos) {
            r.status = core::DecodeStatus::Unsupported;
            return r;
        }
        if (request.maxRawBytes < 8 * 6 * 4 + 2 * 2 * 4 + 4) {
            r.status = core::DecodeStatus::OutOfMemory;
            return r;
        }
        core::AnimationData& a = r.animation;
        a.canvasWidth = 8;
        a.canvasHeight = 6;
        a.totalPlays = 2;
        a.formatName = "GIF";
        a.frames.push_back(SolidFrame(8, 6, 0, 0, 0xFFFF0000u, 0, core::DisposalMethod::None));                // red, 0 ms -> 100
        a.frames.push_back(SolidFrame(2, 2, 1, 1, 0xFF00FF00u, 50, core::DisposalMethod::RestoreBackground));  // green
        a.frames.push_back(SolidFrame(1, 1, 7, 5, 0xFF0000FFu, 30, core::DisposalMethod::None));               // blue
        r.status = core::DecodeStatus::Ok;
        return r;
    }
};

// *.ico: sizes from the real ICO directory parser; decodes the requested size.
class FakeIcoDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "fake-ico"; }
    std::vector<std::string> Extensions() const override { return {"ico"}; }
    std::vector<core::SubImageInfo> ListSubImages(std::string_view utf8Path) override {
        std::vector<core::SubImageInfo> list = core::ProbeIcoFile(utf8Path);
        return list.size() > 1 ? list : std::vector<core::SubImageInfo>{};
    }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override {
        core::DecodeResult r;
        const std::vector<core::SubImageInfo> list = core::ProbeIcoFile(utf8Path);
        if (list.empty()) {
            r.status = Exists(utf8Path) ? core::DecodeStatus::Corrupt : core::DecodeStatus::NotFound;
            return r;
        }
        const std::size_t pick = request.subImageIndex >= 0 && static_cast<std::size_t>(request.subImageIndex) < list.size()
                                     ? static_cast<std::size_t>(request.subImageIndex)
                                     : core::PickLargestSubImage(list);
        r.image.frame = core::FrameBuffer::Allocate(list[pick].width, list[pick].height, request.format);
        r.image.sourceWidth = list[pick].width;
        r.image.sourceHeight = list[pick].height;
        r.image.frameCount = static_cast<std::uint32_t>(list.size());
        r.image.flags = core::kImageFlagHasAlpha | (list.size() > 1 ? core::kImageFlagMultiSize : 0u);
        r.image.formatName = "ICO";
        r.status = core::DecodeStatus::Ok;
        return r;
    }
};

// *.vec: 100 x 50 vector image; honours vectorScale / region / box like the SVG decoder.
class FakeVectorDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "fake-vector"; }
    std::vector<std::string> Extensions() const override { return {"vec"}; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override {
        core::DecodeResult r;
        if (!Exists(utf8Path)) {
            r.status = core::DecodeStatus::NotFound;
            return r;
        }
        const bool region = request.regionWidth > 0.0f && request.regionHeight > 0.0f;
        const double scale = request.vectorScale > 0.0 ? request.vectorScale : 1.0;
        double w = (region ? request.regionWidth : 100.0) * scale;
        double h = (region ? request.regionHeight : 50.0) * scale;
        if (!region && request.maxWidth != 0 && (w > request.maxWidth || h > request.maxHeight)) {
            const double s = std::min(request.maxWidth / w, request.maxHeight / h);
            w *= s;
            h *= s;
        }
        r.image.frame = core::FrameBuffer::Allocate(static_cast<std::uint32_t>(std::ceil(w)),
                                                    static_cast<std::uint32_t>(std::ceil(h)), request.format);
        r.image.sourceWidth = 100;
        r.image.sourceHeight = 50;
        r.image.flags = core::kImageFlagVector | core::kImageFlagHasAlpha;
        r.image.formatName = "SVG";
        r.status = core::DecodeStatus::Ok;
        return r;
    }
};

// *.jxr: HDR source (1000 nit grey); promoted to RGBA16F unless disabled.
class FakeHdrDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "fake-hdr"; }
    std::vector<std::string> Extensions() const override { return {"jxr"}; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override {
        core::DecodeResult r;
        if (!Exists(utf8Path)) {
            r.status = core::DecodeStatus::NotFound;
            return r;
        }
        const bool half = request.format == core::PixelFormat::Rgba16FloatPremultiplied || request.allowHdrPromotion;
        r.image.frame = core::FrameBuffer::Allocate(4, 2, core::PixelFormat::Rgba16FloatPremultiplied);
        const std::uint16_t px[4] = {core::FloatToHalf(12.5f), core::FloatToHalf(12.5f), core::FloatToHalf(12.5f),
                                     core::FloatToHalf(1.0f)};
        for (std::uint32_t y = 0; y < 2; ++y) {
            for (std::uint32_t x = 0; x < 4; ++x) {
                std::memcpy(r.image.frame.Row(y) + x * 8u, px, sizeof(px));
            }
        }
        r.image.sourceWidth = 4;
        r.image.sourceHeight = 2;
        r.image.formatName = "JPEG XR";
        r.image.flags = core::kImageFlagHighBitDepth;
        if (half) {
            r.image.flags |= core::kImageFlagHdr;
            r.image.contentPeakNits = 1000.0f;
        } else {
            r.image.frame = core::FrameBuffer::Allocate(4, 2, core::PixelFormat::Bgra8Premultiplied);
        }
        r.status = core::DecodeStatus::Ok;
        return r;
    }
};

// *.fits: Phase 3B FITS flag; grey 200 (Auto-STF) or 10 (fitsLinear).
class FakeFitsDecoder final : public core::IImageDecoder {
public:
    std::string_view Name() const noexcept override { return "fake-fits"; }
    std::vector<std::string> Extensions() const override { return {"fits", "fit", "fts"}; }
    core::DecodeResult Decode(std::string_view utf8Path, const core::DecodeRequest& request) override {
        core::DecodeResult r;
        if (!Exists(utf8Path)) {
            r.status = core::DecodeStatus::NotFound;
            return r;
        }
        r.image.frame = core::FrameBuffer::Allocate(2, 2, core::PixelFormat::Bgra8Premultiplied);
        const std::uint8_t v = request.fitsLinear ? 10 : 200;
        for (std::uint32_t y = 0; y < 2; ++y) {
            auto* row = reinterpret_cast<std::uint8_t*>(r.image.frame.Row(y));
            for (std::uint32_t i = 0; i < 8; ++i) {
                row[i] = (i % 4) == 3 ? 255 : v;
            }
        }
        r.image.sourceWidth = 2;
        r.image.sourceHeight = 2;
        r.image.formatName = "FITS";
        r.image.flags = core::kImageFlagFits | core::kImageFlagHighBitDepth;
        r.status = core::DecodeStatus::Ok;
        return r;
    }
};

}  // namespace

void RegisterPlatformDecoders(core::DecoderRegistry& registry) {
    registry.Register(std::make_shared<FakeRasterDecoder>());
    registry.Register(std::make_shared<FakeAnimatedDecoder>());
    registry.Register(std::make_shared<FakeIcoDecoder>());
    registry.Register(std::make_shared<FakeVectorDecoder>());
    registry.Register(std::make_shared<FakeHdrDecoder>());
    registry.Register(std::make_shared<FakeFitsDecoder>());
#if defined(YAIV_HAVE_LIBTIFF)
    registry.Register(std::make_shared<codecs::TiffDecoder>());
#endif
}

// ---- recording fake GPU backend (stands in for D3D11) --------------------------

namespace render {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // intentional alignment padding from core::RenderConstants
#endif
struct FakeBackendLog {
    bool returnNull = false;
    bool failInitialize = false;
    int attachCount = 0;
    void* lastPanel = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    float scaleX = 0.0f;
    int renders = 0;
    FrameTarget held{};
    int textures = 0;
    int trims = 0;
    core::RenderConstants constants{};
    const Texture* layer0 = nullptr;
    const Texture* layer1 = nullptr;
    DisplayQuery display{};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

FakeBackendLog& Log() {
    static FakeBackendLog log;
    return log;
}

namespace {

class FakeGpuTexture final : public BackendTexture {};

class FakeBackend final : public IRenderBackend {
public:
    yaiv_status Initialize(bool, bool, std::string& error) override {
        if (Log().failInitialize) {
            error = "fake init failure";
            return YAIV_E_FAILED;
        }
        return YAIV_OK;
    }
    BackendInfo Info() const override {
        BackendInfo i;
        i.isWarp = true;
        i.featureLevel = 0xb000;
        i.maxTextureDimension = 16384;
        i.panelAttached = attached_;
        return i;
    }
    yaiv_status AttachPanel(void* panel, std::string&) override {
        ++Log().attachCount;
        Log().lastPanel = panel;
        attached_ = true;
        return YAIV_OK;
    }
    yaiv_status DetachPanel() override {
        attached_ = false;
        return YAIV_OK;
    }
    yaiv_status Resize(std::uint32_t w, std::uint32_t h, float sx, float, std::string&) override {
        Log().width = w;
        Log().height = h;
        Log().scaleX = sx;
        return YAIV_OK;
    }
    std::uint32_t TargetWidth() const override { return Log().width; }
    std::uint32_t TargetHeight() const override { return Log().height; }
    yaiv_status CreateTexture(Texture& texture, std::string& error) override {
        if (texture.width > 16384) {
            error = "too large";
            return YAIV_E_UNSUPPORTED;
        }
        texture.gpu = std::make_shared<FakeGpuTexture>();
        ++Log().textures;
        return YAIV_OK;
    }
    yaiv_status Render(const core::RenderConstants& c, Texture* l0, Texture* l1, std::string&,
                       const FrameTarget* target) override {
        if (target) Log().held = *target;
        else ++Log().renders;
        Log().constants = c;
        Log().layer0 = l0;
        Log().layer1 = l1;
        return YAIV_OK;
    }
    void ReleaseFrame() override { Log().held = {}; }
    yaiv_status QueryDisplay(void*, DisplayQuery& out, std::string&) override {
        out = Log().display;
        return YAIV_OK;
    }
    void Trim() override { ++Log().trims; }

private:
    bool attached_ = false;
};

}  // namespace

std::unique_ptr<IRenderBackend> CreatePlatformRenderBackend() {
    if (Log().returnNull) {
        return nullptr;
    }
    return std::make_unique<FakeBackend>();
}

}  // namespace render

}  // namespace yaiv::native

namespace {

std::string GetPath(const yaiv_list* list, int32_t index) {
    int32_t required = 0;
    if (yaiv_list_get_path(list, index, nullptr, 0, &required) != YAIV_E_BUFFER_TOO_SMALL || required <= 0) {
        return {};
    }
    std::string buffer(static_cast<std::size_t>(required), '\0');
    if (yaiv_list_get_path(list, index, buffer.data(), required, nullptr) != YAIV_OK) {
        return {};
    }
    buffer.resize(static_cast<std::size_t>(required - 1));
    return buffer;
}

}  // namespace

TEST_CASE("abi: version, status strings, natural compare, supported extensions") {
    CHECK_EQ(yaiv_native_abi_version(), YAIV_NATIVE_ABI_VERSION);
    CHECK_EQ(yaiv_native_abi_version(), 3u);
    CHECK_EQ(std::string(yaiv_status_message(YAIV_E_PENDING)), std::string("not decoded yet"));
    CHECK(std::strlen(yaiv_native_version_string()) > 0);
    CHECK_EQ(std::string(yaiv_status_message(YAIV_E_UNSUPPORTED)), std::string("unsupported format"));
    CHECK(yaiv_status_message(12345) != nullptr);

    CHECK(yaiv_natural_compare("IMG_2.jpg", "IMG_10.jpg") < 0);
    CHECK(yaiv_natural_compare("照片10", "照片2") > 0);
    CHECK_EQ(yaiv_natural_compare(nullptr, nullptr), 0);
    CHECK(yaiv_natural_compare(nullptr, "a") < 0);

#if defined(YAIV_HAVE_LIBTIFF)
    CHECK_EQ(std::string(yaiv_supported_extensions()), std::string("fit;fits;fts;gif;ico;jpeg;jpg;jxr;png;tif;tiff;vec"));
#else
    CHECK_EQ(std::string(yaiv_supported_extensions()), std::string("fit;fits;fts;gif;ico;jpeg;jpg;jxr;png;vec"));
#endif
    CHECK_EQ(yaiv_is_supported_path("C:\\a\\B.JPG"), 1);
    CHECK_EQ(yaiv_is_supported_path("C:\\a\\b.txt"), 0);
    CHECK_EQ(yaiv_is_supported_path(nullptr), 0);
}

TEST_CASE("abi: list open / navigate / get path") {
    yaiv::test::ScopedTempDir dir("abi-list");
    const std::string a10 = dir.Touch("IMG_10.jpg");
    const std::string a2 = dir.Touch("IMG_2.jpg");
    const std::string a1 = dir.Touch("IMG_1.png");
    dir.Touch("ignore.txt");

    yaiv_list* list = yaiv_list_create();
    REQUIRE(list != nullptr);
    CHECK_EQ(yaiv_list_count(list), 0);
    CHECK_EQ(yaiv_list_current(list), -1);

    CHECK_EQ(yaiv_list_open(list, a2.c_str()), YAIV_OK);
    CHECK_EQ(yaiv_list_count(list), 3);
    CHECK_EQ(yaiv_list_current(list), 1);
    CHECK_EQ(GetPath(list, 0), a1);
    CHECK_EQ(GetPath(list, 1), a2);
    CHECK_EQ(GetPath(list, 2), a10);

    int32_t required = 0;
    char tiny[4];
    CHECK_EQ(yaiv_list_get_path(list, 0, tiny, sizeof(tiny), &required), YAIV_E_BUFFER_TOO_SMALL);
    CHECK_EQ(required, static_cast<int32_t>(a1.size() + 1));
    CHECK_EQ(yaiv_list_get_path(list, 3, tiny, sizeof(tiny), &required), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_list_get_path(list, -1, tiny, sizeof(tiny), &required), YAIV_E_INVALID_ARG);

    int32_t index = -5;
    CHECK_EQ(yaiv_list_navigate(list, YAIV_NAV_NEXT, &index), YAIV_NAV_MOVED);
    CHECK_EQ(index, 2);
    CHECK_EQ(yaiv_list_navigate(list, YAIV_NAV_NEXT, &index), YAIV_NAV_AT_END);
    CHECK_EQ(index, 2);
    CHECK_EQ(yaiv_list_navigate(list, YAIV_NAV_FIRST, &index), YAIV_NAV_MOVED);
    CHECK_EQ(index, 0);
    CHECK_EQ(yaiv_list_navigate(list, YAIV_NAV_PREVIOUS, &index), YAIV_NAV_AT_START);
    CHECK_EQ(yaiv_list_navigate(list, 99, &index), YAIV_NAV_AT_START);  // invalid command: no-op
    yaiv_list_set_wrap(list, 1);
    CHECK_EQ(yaiv_list_navigate(list, YAIV_NAV_PREVIOUS, &index), YAIV_NAV_MOVED);
    CHECK_EQ(index, 2);
    CHECK_EQ(yaiv_list_select(list, 1), YAIV_OK);
    CHECK_EQ(yaiv_list_select(list, 7), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_list_current(list), 1);

    std::string directory(4096, '\0');
    CHECK_EQ(yaiv_list_get_directory(list, directory.data(), 4096, &required), YAIV_OK);
    directory.resize(static_cast<std::size_t>(required - 1));
    CHECK(std::filesystem::equivalent(yaiv::core::PathFromUtf8(directory), dir.Path()));

    // Folder target selects the first image.
    CHECK_EQ(yaiv_list_open(list, dir.Utf8().c_str()), YAIV_OK);
    CHECK_EQ(yaiv_list_current(list), 0);

    // Failures leave an empty list.
    const std::string emptyDir = dir.MakeDir("empty");
    CHECK_EQ(yaiv_list_open(list, emptyDir.c_str()), YAIV_E_EMPTY);
    CHECK_EQ(yaiv_list_count(list), 0);
    CHECK_EQ(yaiv_list_open(list, (dir.Utf8() + "/ignore.txt").c_str()), YAIV_E_UNSUPPORTED);
    CHECK_EQ(yaiv_list_open(list, (dir.Utf8() + "/nope.jpg").c_str()), YAIV_E_NOT_FOUND);
    CHECK_EQ(yaiv_list_open(list, ""), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_list_open(nullptr, "x"), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_list_navigate(list, YAIV_NAV_NEXT, &index), YAIV_NAV_EMPTY);
    CHECK_EQ(index, -1);

    yaiv_list_destroy(list);
    yaiv_list_destroy(nullptr);
}

TEST_CASE("abi: opt-in small image fit and actual size survive resize independently") {
    yaiv_viewport vp{};
    yaiv_viewport_init(&vp, 200, 100, 800, 600);
    CHECK_EQ(vp.scale, 1.0);
    vp.reserved = 1;
    yaiv_viewport_fit(&vp);
    CHECK_EQ(vp.scale, 4.0);
    CHECK_EQ(vp.offset_y, 100.0);
    yaiv_viewport_toggle_fit_actual(&vp, 400, 300);
    CHECK_EQ(vp.mode, YAIV_ZOOM_ACTUAL);
    yaiv_viewport_set_view_size(&vp, 1000, 400);
    CHECK_EQ(vp.scale, 1.0);
    yaiv_viewport_toggle_fit_actual(&vp, 400, 300);
    CHECK_EQ(vp.scale, 4.0);
    yaiv_viewport_set_view_size(&vp, 1400, 600);
    CHECK_EQ(vp.scale, 6.0);
    CHECK_EQ(yaiv_viewport_fit_scale(&vp), 6.0);
    yaiv_viewport_init(&vp, 200, 100, 800, 600);
    CHECK_EQ(vp.reserved, 0);
    CHECK_EQ(vp.scale, 1.0);
}

TEST_CASE("abi: viewport round trip through the C struct") {
    yaiv_viewport vp{};
    yaiv_viewport_init(&vp, 4000, 3000, 1000, 800);
    CHECK_NEAR(vp.scale, 0.25, 1e-12);
    CHECK_EQ(vp.mode, YAIV_ZOOM_FIT);
    CHECK_NEAR(yaiv_viewport_fit_scale(&vp), 0.25, 1e-12);
    CHECK_EQ(yaiv_viewport_can_pan(&vp), 0);

    const double target = yaiv_viewport_wheel_target(&vp, vp.scale, 120);
    CHECK_NEAR(target, 0.3125, 1e-12);
    yaiv_viewport_zoom_to(&vp, 0.5, 300, 400);
    CHECK_EQ(vp.mode, YAIV_ZOOM_CUSTOM);
    CHECK_NEAR(vp.offset_x, -300.0, 1e-9);
    CHECK_NEAR(vp.offset_y, -350.0, 1e-9);
    CHECK_EQ(yaiv_viewport_can_pan(&vp), 1);

    yaiv_viewport_pan(&vp, 1e6, 0);
    CHECK_NEAR(vp.offset_x, 0.0, 1e-9);

    yaiv_viewport_toggle_fit_actual(&vp, 0, 0);  // Custom -> Fit
    CHECK_EQ(vp.mode, YAIV_ZOOM_FIT);
    yaiv_viewport_toggle_fit_actual(&vp, 500, 400);  // Fit -> 100 %
    CHECK_EQ(vp.mode, YAIV_ZOOM_ACTUAL);
    CHECK_NEAR(vp.scale, 1.0, 1e-12);

    yaiv_viewport_set_view_size(&vp, 2000, 1600);
    CHECK_NEAR(vp.scale, 1.0, 1e-12);  // 100 % survives resize
    yaiv_viewport_fit(&vp);
    CHECK_NEAR(vp.scale, 0.5, 1e-12);
    yaiv_viewport_actual_size(&vp, 1000, 800);
    CHECK_NEAR(vp.scale, 1.0, 1e-12);

    yaiv_viewport_fit(nullptr);  // null is ignored
    CHECK_NEAR(yaiv_viewport_fit_scale(nullptr), 1.0, 1e-12);
}

TEST_CASE("abi: decode, preview box, cancellation and argument checks") {
    yaiv::test::ScopedTempDir dir("abi-decode");
    const std::string file = dir.Touch("frame_0001.jpg");

    yaiv_image* image = nullptr;
    CHECK_EQ(yaiv_decode_file(file.c_str(), nullptr, &image), YAIV_OK);
    REQUIRE(image != nullptr);
    yaiv_image_info info{};
    CHECK_EQ(yaiv_image_get_info(image, &info), YAIV_OK);
    CHECK_EQ(info.width, 400u);
    CHECK_EQ(info.height, 300u);
    CHECK_EQ(info.stride, 1600u);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    CHECK_EQ(info.pixels_size, 480000u);
    CHECK_EQ(info.flags & YAIV_IMAGE_DOWNSCALED, 0u);
    REQUIRE(yaiv_image_get_pixels(image) != nullptr);
    CHECK_EQ(yaiv_image_get_pixels(image)[0], 0x7F);
    char name[16];
    CHECK_EQ(yaiv_image_get_format_name(image, name, sizeof(name), nullptr), YAIV_OK);
    CHECK_EQ(std::string(name), std::string("FAKE"));
    yaiv_image* overview = nullptr;
    CHECK_EQ(yaiv_image_overview(nullptr, &overview), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_image_overview(image, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_image_overview(image, &overview), YAIV_OK);
    REQUIRE(overview != nullptr);
    CHECK_EQ(yaiv_image_get_info(overview, &info), YAIV_OK);
    CHECK_EQ(info.width, 288u);
    CHECK_EQ(info.height, 216u);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    yaiv_image_release(overview);
    yaiv_image_release(image);

    yaiv_decode_options options{};
    options.struct_size = sizeof(options);
    options.pixel_format = YAIV_PIXEL_RGBA16F_PREMULTIPLIED;
    options.max_width = 200;
    options.max_height = 200;
    options.apply_orientation = 1;
    CHECK_EQ(yaiv_decode_file(file.c_str(), &options, &image), YAIV_OK);
    REQUIRE(image != nullptr);
    CHECK_EQ(yaiv_image_get_info(image, &info), YAIV_OK);
    CHECK_EQ(info.width, 200u);
    CHECK_EQ(info.height, 150u);
    CHECK_EQ(info.stride, 1600u);
    CHECK_EQ(info.source_width, 400u);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_RGBA16F_PREMULTIPLIED);
    CHECK((info.flags & YAIV_IMAGE_DOWNSCALED) != 0u);
    CHECK_EQ(yaiv_image_overview(image, &overview), YAIV_OK);
    REQUIRE(overview != nullptr);
    CHECK_EQ(yaiv_image_get_info(overview, &info), YAIV_OK);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    CHECK_EQ(info.width, 200u);
    yaiv_image_release(overview);
    yaiv_image_release(image);

    int32_t cancel = 1;
    options.cancel_flag = &cancel;
    CHECK_EQ(yaiv_decode_file(file.c_str(), &options, &image), YAIV_E_CANCELLED);
    CHECK(image == nullptr);
    options.cancel_flag = nullptr;

    options.pixel_format = 77;
    CHECK_EQ(yaiv_decode_file(file.c_str(), &options, &image), YAIV_E_INVALID_ARG);
    options.pixel_format = YAIV_PIXEL_BGRA8_PREMULTIPLIED;
    options.struct_size = 8;
    CHECK_EQ(yaiv_decode_file(file.c_str(), &options, &image), YAIV_E_INVALID_ARG);

    CHECK_EQ(yaiv_decode_file((dir.Utf8() + "/missing.jpg").c_str(), nullptr, &image), YAIV_E_NOT_FOUND);
    CHECK_EQ(yaiv_decode_file((dir.Utf8() + "/a.heic").c_str(), nullptr, &image), YAIV_E_UNSUPPORTED);
    CHECK_EQ(yaiv_decode_file(nullptr, nullptr, &image), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_decode_file(file.c_str(), nullptr, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_image_get_info(nullptr, &info), YAIV_E_INVALID_ARG);
    CHECK(yaiv_image_get_pixels(nullptr) == nullptr);
    yaiv_image_release(nullptr);
}

// ---------------------------------------------------------------- ABI v2 --

namespace {

std::string Seq(int i) {
    char name[32];
    std::snprintf(name, sizeof(name), "seq_%03d.jpg", i);
    return name;
}

}  // namespace

TEST_CASE("abi v2: system memory query") {
    uint64_t total = 0;
    uint64_t available = 0;
    CHECK_EQ(yaiv_query_system_memory(&total, &available), YAIV_OK);
    CHECK(total > 0);
    CHECK(available <= total);
    CHECK_EQ(yaiv_query_system_memory(nullptr, nullptr), YAIV_OK);
}

TEST_CASE("abi v2: cache config defaults and argument checks") {
    yaiv_cache_config cfg{};
    yaiv_cache_config_init(&cfg);
    CHECK_EQ(cfg.struct_size, static_cast<uint32_t>(sizeof(yaiv_cache_config)));
    CHECK_EQ(cfg.normal_budget_bytes, 1536ull * 1024 * 1024);
    CHECK_EQ(cfg.burst_policy, YAIV_BURST_AUTO);
    CHECK_EQ(cfg.burst_release_delay_ms, 500);
    CHECK_EQ(cfg.full_max_edge, 16384u);
    yaiv_cache_config_init(nullptr);

    yaiv_cache_config tooSmall = cfg;
    tooSmall.struct_size = 8;
    CHECK(yaiv_cache_create(&tooSmall) == nullptr);

    yaiv_cache* cache = yaiv_cache_create(nullptr);  // all defaults
    REQUIRE(cache != nullptr);
    yaiv_image* image = reinterpret_cast<yaiv_image*>(0x1);
    CHECK_EQ(yaiv_cache_try_get(cache, 0, YAIV_TIER_PREVIEW, &image), YAIV_E_INVALID_ARG);  // no list yet
    CHECK(image == nullptr);
    CHECK_EQ(yaiv_cache_try_get(cache, 0, 7, &image), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_try_get(cache, 0, YAIV_TIER_PREVIEW, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_try_get(nullptr, 0, YAIV_TIER_PREVIEW, &image), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_set_current(cache, 0), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_set_current(cache, -1), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_set_viewport(cache, 0, 100), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_request(cache, -1, YAIV_TIER_FULL), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_set_list(cache, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_configure(cache, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_configure(cache, &tooSmall), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_configure(cache, &cfg), YAIV_OK);
    CHECK_EQ(yaiv_cache_set_burst(nullptr, 1, 1), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_release_burst(nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_clear(nullptr), YAIV_E_INVALID_ARG);

    yaiv_cache_stats stats{};
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_E_INVALID_ARG);  // struct_size not set
    stats.struct_size = sizeof(stats);
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_OK);
    CHECK(stats.worker_threads >= 2 && stats.worker_threads <= 12);
    CHECK_EQ(stats.current_index, -1);
    CHECK_EQ(stats.normal_budget_bytes, 1536ull * 1024 * 1024);
    CHECK(stats.burst_budget_bytes >= stats.normal_budget_bytes);
    CHECK_EQ(yaiv_cache_get_stats(nullptr, &stats), YAIV_E_INVALID_ARG);
    yaiv_cache_destroy(cache);
    yaiv_cache_destroy(nullptr);
}

TEST_CASE("viewer versions follow decoded pixels across edits, replacement and cache hits") {
    namespace fs = std::filesystem;
    yaiv::test::ScopedTempDir dir("viewer-version");
    const auto name = dir.Touch("photo.jpg");
    const auto path = yaiv::core::PathFromUtf8(name);
    const auto stamp = fs::last_write_time(path);
    yaiv_source_version initial{}, displayed{}, now{};
    REQUIRE(yaiv_get_file_version(name.c_str(), &initial) == 1);
    CHECK_EQ(initial.size, 1u);
    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_file(name.c_str(), nullptr, &image) == YAIV_OK);
    REQUIRE(yaiv_image_get_source_version(image, &displayed) == 1);
    CHECK_EQ(std::memcmp(&initial, &displayed, sizeof(initial)), 0);
    yaiv_image_release(image);

    yaiv_list* list = yaiv_list_create();
    REQUIRE(yaiv_list_open(list, dir.Utf8().c_str()) == YAIV_OK);
    yaiv_cache* cache = yaiv_cache_create(nullptr);
    REQUIRE(yaiv_cache_set_list(cache, list) == YAIV_OK);
    REQUIRE(yaiv_cache_wait(cache, 0, YAIV_TIER_PREVIEW, 5000, &image) == YAIV_OK);
    yaiv_image_release(image);
    // Allow coarse system clocks to advance, then restore the user-visible timestamp.
    std::this_thread::sleep_for(std::chrono::milliseconds(32));
    std::ofstream(path, std::ios::binary) << "y";
    fs::last_write_time(path, stamp);
    REQUIRE(yaiv_get_file_version(name.c_str(), &now) == 1);
    CHECK_EQ(now.size, initial.size);
    CHECK_EQ(now.written, initial.written);
    CHECK_EQ(now.file_id, initial.file_id);
    CHECK(now.changed != initial.changed);
    REQUIRE(yaiv_cache_try_get(cache, 0, YAIV_TIER_PREVIEW, &image) == YAIV_OK);
    REQUIRE(yaiv_image_get_source_version(image, &displayed) == 1);
    CHECK_EQ(std::memcmp(&initial, &displayed, sizeof(initial)), 0);
    yaiv_image_release(image);
    yaiv_cache_destroy(cache);
    yaiv_list_destroy(list);

    fs::rename(path, path.parent_path() / "previous.jpg");
    CHECK_EQ(yaiv_get_file_version(name.c_str(), &now), 0);
    CHECK_EQ(now.changed, 0u);
    std::ofstream(path, std::ios::binary) << "z";
    fs::last_write_time(path, stamp);
    REQUIRE(yaiv_get_file_version(name.c_str(), &now) == 1);
    CHECK(now.file_id != initial.file_id);
    REQUIRE(yaiv_decode_file(name.c_str(), nullptr, &image) == YAIV_OK);
    REQUIRE(yaiv_image_get_source_version(image, &displayed) == 1);
    CHECK_EQ(std::memcmp(&now, &displayed, sizeof(now)), 0);
    yaiv_image_release(image);
}

TEST_CASE("abi v2: cache prefetch, burst playback in order, burst release, Full tier, clear") {
    yaiv::test::ScopedTempDir dir("abi-cache");
    for (int i = 0; i < 40; ++i) {
        dir.Touch(Seq(i));
    }
    yaiv_list* list = yaiv_list_create();
    REQUIRE(list != nullptr);
    REQUIRE(yaiv_list_open(list, dir.Utf8().c_str()) == YAIV_OK);

    // Fake preview at a 200x200 box: 200x150 BGRA = 120000 B (page rounded).
    const uint64_t frameBytes = 122880;
    yaiv_cache_config cfg{};
    yaiv_cache_config_init(&cfg);
    cfg.worker_threads = 3;
    cfg.normal_budget_bytes = 6 * frameBytes;
    cfg.burst_release_delay_ms = 0;  // trim as soon as the key is released
    yaiv_cache* cache = yaiv_cache_create(&cfg);
    REQUIRE(cache != nullptr);
    CHECK_EQ(yaiv_cache_set_viewport(cache, 200, 200), YAIV_OK);
    CHECK_EQ(yaiv_cache_set_list(cache, list), YAIV_OK);

    yaiv_image* image = nullptr;
    REQUIRE(yaiv_cache_wait(cache, 0, YAIV_TIER_PREVIEW, 5000, &image) == YAIV_OK);
    REQUIRE(image != nullptr);
    yaiv_image_info info{};
    CHECK_EQ(yaiv_image_get_info(image, &info), YAIV_OK);
    CHECK_EQ(info.width, 200u);
    CHECK_EQ(info.height, 150u);
    CHECK_EQ(info.source_width, 400u);
    CHECK((info.flags & YAIV_IMAGE_DOWNSCALED) != 0u);
    REQUIRE(yaiv_image_get_pixels(image) != nullptr);
    CHECK_EQ(yaiv_image_get_pixels(image)[0], 0x7F);
    yaiv_image_release(image);
    image = nullptr;

    CHECK_EQ(yaiv_cache_try_get(cache, 39, YAIV_TIER_PREVIEW, &image), YAIV_E_PENDING);  // outside the window
    CHECK_EQ(yaiv_cache_try_get(cache, 40, YAIV_TIER_PREVIEW, &image), YAIV_E_INVALID_ARG);

    // Burst: every frame 1..39 arrives, in order, while the stepper advances.
    CHECK_EQ(yaiv_cache_set_burst(cache, 1, +1), YAIV_OK);
    yaiv_cache_stats stats{};
    stats.struct_size = sizeof(stats);
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_OK);
    CHECK_EQ(stats.in_burst, 1);
    CHECK_EQ(stats.worker_threads, 3);
    CHECK(stats.budget_bytes > cfg.normal_budget_bytes);
    bool inOrder = true;
    for (int32_t i = 1; i < 40; ++i) {
        yaiv_image* frame = nullptr;
        inOrder = inOrder && yaiv_cache_wait(cache, i, YAIV_TIER_PREVIEW, 5000, &frame) == YAIV_OK && frame != nullptr;
        yaiv_image_release(frame);
        inOrder = inOrder && yaiv_cache_set_current(cache, i) == YAIV_OK;
    }
    CHECK(inOrder);
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_OK);
    CHECK_EQ(stats.current_index, 39);

    // Key released: back to the normal budget immediately (delay 0).
    CHECK_EQ(yaiv_cache_set_burst(cache, 0, 0), YAIV_OK);
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_OK);
    CHECK_EQ(stats.in_burst, 0);
    CHECK(stats.used_bytes <= cfg.normal_budget_bytes);

    // Full tier for the displayed image.
    CHECK_EQ(yaiv_cache_request(cache, 39, YAIV_TIER_FULL), YAIV_OK);
    REQUIRE(yaiv_cache_wait(cache, 39, YAIV_TIER_FULL, 5000, &image) == YAIV_OK);
    CHECK_EQ(yaiv_image_get_info(image, &info), YAIV_OK);
    CHECK_EQ(info.width, 400u);
    CHECK_EQ(info.flags & YAIV_IMAGE_DOWNSCALED, 0u);

    // Clear: cache empty, but the handle we hold keeps its pixels.
    CHECK_EQ(yaiv_cache_clear(cache), YAIV_OK);
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_OK);
    CHECK_EQ(stats.used_bytes, 0u);
    CHECK_EQ(stats.frame_count, 0u);
    CHECK_EQ(yaiv_image_get_pixels(image)[399], 0x7F);
    yaiv_image_release(image);
    image = nullptr;

    // Manual burst release API + run-time reconfiguration.
    CHECK_EQ(yaiv_cache_set_current(cache, 20), YAIV_OK);
    CHECK_EQ(yaiv_cache_set_burst(cache, 1, -1), YAIV_OK);
    REQUIRE(yaiv_cache_wait(cache, 10, YAIV_TIER_PREVIEW, 5000, &image) == YAIV_OK);
    yaiv_image_release(image);
    CHECK_EQ(yaiv_cache_release_burst(cache), YAIV_OK);
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_OK);
    CHECK(stats.used_bytes <= cfg.normal_budget_bytes);
    cfg.normal_budget_bytes = 2 * frameBytes;
    cfg.burst_policy = YAIV_BURST_FIXED;
    cfg.burst_fixed_bytes = 64ull * 1024 * 1024 * 1024;
    CHECK_EQ(yaiv_cache_configure(cache, &cfg), YAIV_OK);
    CHECK_EQ(yaiv_cache_get_stats(cache, &stats), YAIV_OK);
    CHECK(stats.used_bytes <= 2 * frameBytes);
    CHECK_EQ(stats.normal_budget_bytes, 2 * frameBytes);

    // Re-opening another folder drops everything at once.
    CHECK_EQ(yaiv_cache_set_list(cache, list), YAIV_OK);
    yaiv_cache_destroy(cache);  // joins the workers with work possibly in flight
    yaiv_list_destroy(list);
}

// ---------------------------------------------------------------- ABI v3 --

namespace {

void WriteBytes(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(yaiv::core::PathFromUtf8(path), std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// ICO with BMP entries of the given (size, bits) pairs.
std::vector<std::uint8_t> MakeIco(const std::vector<std::pair<std::uint32_t, std::uint16_t>>& entries) {
    std::vector<std::uint8_t> ico = {0, 0, 1, 0, static_cast<std::uint8_t>(entries.size()), 0};
    std::uint32_t offset = static_cast<std::uint32_t>(6 + 16 * entries.size());
    std::vector<std::uint8_t> images;
    for (const auto& [size, bits] : entries) {
        const std::uint32_t bytes = 40 + 16;
        ico.insert(ico.end(), {static_cast<std::uint8_t>(size >= 256 ? 0 : size), static_cast<std::uint8_t>(size >= 256 ? 0 : size), 0, 0, 1, 0,
                               static_cast<std::uint8_t>(bits), 0});
        for (std::uint32_t v : {bytes, offset}) {
            for (int k = 0; k < 4; ++k) {
                ico.push_back(static_cast<std::uint8_t>((v >> (8 * k)) & 0xFF));
            }
        }
        std::vector<std::uint8_t> bmp(bytes, 0);
        bmp[0] = 40;
        for (int k = 0; k < 4; ++k) {
            bmp[static_cast<std::size_t>(4 + k)] = static_cast<std::uint8_t>((size >> (8 * k)) & 0xFF);
            bmp[static_cast<std::size_t>(8 + k)] = static_cast<std::uint8_t>(((size * 2) >> (8 * k)) & 0xFF);
        }
        bmp[12] = 1;
        bmp[14] = static_cast<std::uint8_t>(bits);
        images.insert(images.end(), bmp.begin(), bmp.end());
        offset += bytes;
    }
    ico.insert(ico.end(), images.begin(), images.end());
    return ico;
}

std::uint32_t PixelAt(const yaiv_image* image, std::uint32_t x, std::uint32_t y) {
    yaiv_image_info info{};
    yaiv_image_get_info(image, &info);
    std::uint32_t v = 0;
    std::memcpy(&v, yaiv_image_get_pixels(image) + static_cast<std::size_t>(y) * info.stride + x * 4u, 4);
    return v;
}

yaiv_render_params Params(double scale, double imageW, double imageH) {
    yaiv_render_params p{};
    p.struct_size = sizeof(p);
    p.background = YAIV_BACKGROUND_CHECKERBOARD;
    p.scale = scale;
    p.image_width = imageW;
    p.image_height = imageH;
    p.hdr_output = 1;
    return p;
}

}  // namespace

TEST_CASE("abi v3: struct layouts mirrored by NativeMethods.cs") {
    CHECK_EQ(sizeof(yaiv_decode_options), static_cast<std::size_t>(64));
    CHECK_EQ(offsetof(yaiv_decode_options, cancel_flag), static_cast<std::size_t>(24));
    CHECK_EQ(offsetof(yaiv_decode_options, sub_image_index), static_cast<std::size_t>(32));
    CHECK_EQ(offsetof(yaiv_decode_options, decode_flags), static_cast<std::size_t>(36));
    CHECK_EQ(offsetof(yaiv_decode_options, vector_scale), static_cast<std::size_t>(40));
    CHECK_EQ(offsetof(yaiv_decode_options, region_x), static_cast<std::size_t>(44));
    CHECK_EQ(offsetof(yaiv_decode_options, region_height), static_cast<std::size_t>(56));
    CHECK_EQ(sizeof(yaiv_image_info), static_cast<std::size_t>(48));
    CHECK_EQ(offsetof(yaiv_image_info, content_peak_nits), static_cast<std::size_t>(36));
    CHECK_EQ(sizeof(yaiv_sub_image), static_cast<std::size_t>(16));
    CHECK_EQ(sizeof(yaiv_anim_info), static_cast<std::size_t>(40));
    CHECK_EQ(offsetof(yaiv_anim_info, total_duration_ms), static_cast<std::size_t>(24));
    CHECK_EQ(offsetof(yaiv_anim_info, raw_bytes), static_cast<std::size_t>(32));
    CHECK_EQ(sizeof(yaiv_anim_state), static_cast<std::size_t>(32));
    CHECK_EQ(offsetof(yaiv_anim_state, elapsed_in_frame_ms), static_cast<std::size_t>(24));
    CHECK_EQ(sizeof(yaiv_renderer_config), static_cast<std::size_t>(16));
    CHECK_EQ(sizeof(yaiv_renderer_info), static_cast<std::size_t>(24));
    CHECK_EQ(sizeof(yaiv_display_info), static_cast<std::size_t>(32));
    CHECK_EQ(offsetof(yaiv_display_info, sdr_white_nits), static_cast<std::size_t>(20));
    CHECK_EQ(sizeof(yaiv_rect_f), static_cast<std::size_t>(16));
    CHECK_EQ(sizeof(yaiv_render_params), static_cast<std::size_t>(104));
    CHECK_EQ(offsetof(yaiv_render_params, image_clip), static_cast<std::size_t>(88));
    CHECK_EQ(offsetof(yaiv_render_params, scale), static_cast<std::size_t>(8));
    CHECK_EQ(offsetof(yaiv_render_params, image_height), static_cast<std::size_t>(40));
    CHECK_EQ(offsetof(yaiv_render_params, dark_theme), static_cast<std::size_t>(48));
    CHECK_EQ(offsetof(yaiv_render_params, checker_size_px), static_cast<std::size_t>(56));
    CHECK_EQ(offsetof(yaiv_render_params, hdr_content), static_cast<std::size_t>(64));
    CHECK_EQ(offsetof(yaiv_render_params, tone_map_operator), static_cast<std::size_t>(72));
    CHECK_EQ(offsetof(yaiv_render_params, astro_grid_progress), static_cast<std::size_t>(80));
    CHECK_EQ(std::string(yaiv_status_message(YAIV_E_DEVICE_LOST)), std::string("graphics device lost"));
}

TEST_CASE("abi phase 4: struct layouts mirrored by NativeMethods.cs") {
    CHECK_EQ(sizeof(yaiv_histogram), static_cast<std::size_t>(4112));
    CHECK_EQ(offsetof(yaiv_histogram, sample_count), static_cast<std::size_t>(8));
    CHECK_EQ(offsetof(yaiv_histogram, red), static_cast<std::size_t>(16));
    CHECK_EQ(offsetof(yaiv_histogram, luma), static_cast<std::size_t>(16 + 3 * 1024));
    CHECK_EQ(sizeof(yaiv_dock_params), static_cast<std::size_t>(88));
    CHECK_EQ(offsetof(yaiv_dock_params, item_size), static_cast<std::size_t>(8));
    CHECK_EQ(offsetof(yaiv_dock_params, bounds_max), static_cast<std::size_t>(72));
    CHECK_EQ(offsetof(yaiv_dock_params, falloff), static_cast<std::size_t>(80));
    CHECK_EQ(offsetof(yaiv_dock_params, clamp_to_bounds), static_cast<std::size_t>(84));
    CHECK_EQ(sizeof(yaiv_dock_item), static_cast<std::size_t>(32));
    CHECK_EQ(sizeof(yaiv_dock_result), static_cast<std::size_t>(56));
    CHECK_EQ(offsetof(yaiv_dock_result, shift), static_cast<std::size_t>(16));
    CHECK_EQ(offsetof(yaiv_dock_result, right), static_cast<std::size_t>(48));
    // The v3 structs are untouched by Phase 4.
    CHECK_EQ(sizeof(yaiv_decode_options), static_cast<std::size_t>(64));
    CHECK_EQ(sizeof(yaiv_image_info), static_cast<std::size_t>(48));
    CHECK_EQ(sizeof(yaiv_cache_config), static_cast<std::size_t>(40));
    CHECK_EQ(sizeof(yaiv_cache_stats), static_cast<std::size_t>(72));
    CHECK_EQ(yaiv_native_abi_version(), 3u);
}

TEST_CASE("abi phase 4: list sort orders keep the current image, remove, index_of, cache sync") {
    yaiv::test::ScopedTempDir dir("abi-sort");
    auto write = [&](const char* name, std::size_t bytes) {
        const auto p = dir.Path() / name;
        std::ofstream(p, std::ios::binary) << std::string(bytes, 'x');
        return yaiv::core::PathToUtf8(p);
    };
    const std::string big = write("IMG_1.jpg", 5000);
    const std::string small = write("IMG_2.jpg", 10);
    const std::string mid = write("IMG_10.jpg", 700);

    yaiv_list* list = yaiv_list_create();
    REQUIRE(list != nullptr);
    yaiv_sort_key key = -1;
    int32_t desc = -1;
    CHECK_EQ(yaiv_list_get_sort(list, &key, &desc), YAIV_OK);
    CHECK_EQ(key, YAIV_SORT_NATURAL_NAME);
    CHECK_EQ(desc, 0);
    REQUIRE(yaiv_list_open(list, small.c_str()) == YAIV_OK);
    CHECK_EQ(yaiv_list_current(list), 1);  // IMG_1, IMG_2, IMG_10

    CHECK_EQ(yaiv_list_set_sort(list, YAIV_SORT_FILE_SIZE, 1), YAIV_OK);
    CHECK_EQ(GetPath(list, 0), big);
    CHECK_EQ(GetPath(list, 1), mid);
    CHECK_EQ(GetPath(list, 2), small);
    CHECK_EQ(yaiv_list_current(list), 2);  // still IMG_2
    CHECK_EQ(yaiv_list_get_sort(list, &key, &desc), YAIV_OK);
    CHECK_EQ(key, YAIV_SORT_FILE_SIZE);
    CHECK_EQ(desc, 1);
    CHECK_EQ(yaiv_list_set_sort(list, 7, 0), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_list_set_sort(nullptr, 0, 0), YAIV_E_INVALID_ARG);

    // The order sticks to the list object: a new folder open uses it.
    REQUIRE(yaiv_list_open(list, dir.Utf8().c_str()) == YAIV_OK);
    CHECK_EQ(GetPath(list, 0), big);
    CHECK_EQ(yaiv_list_current(list), 0);

    CHECK_EQ(yaiv_list_index_of(list, mid.c_str()), 1);
    CHECK_EQ(yaiv_list_index_of(list, "nope.jpg"), -1);
    CHECK_EQ(yaiv_list_index_of(nullptr, mid.c_str()), -1);

    yaiv_cache_config cfg{};
    yaiv_cache_config_init(&cfg);
    cfg.worker_threads = 2;
    yaiv_cache* cache = yaiv_cache_create(&cfg);
    REQUIRE(cache != nullptr);
    CHECK_EQ(yaiv_cache_set_viewport(cache, 200, 200), YAIV_OK);
    CHECK_EQ(yaiv_cache_set_list(cache, list), YAIV_OK);
    yaiv_image* image = nullptr;
    REQUIRE(yaiv_cache_wait(cache, 1, YAIV_TIER_PREVIEW, 5000, &image) == YAIV_OK);
    yaiv_image_release(image);

    // Delete the first image: selection stays on index 0 (= the next one).
    CHECK_EQ(yaiv_list_select(list, 0), YAIV_OK);
    int32_t current = -5;
    CHECK_EQ(yaiv_list_remove(list, 0, &current), YAIV_OK);
    CHECK_EQ(current, 0);
    CHECK_EQ(yaiv_list_count(list), 2);
    CHECK_EQ(GetPath(list, 0), mid);
    CHECK_EQ(yaiv_cache_sync_list(cache, list), YAIV_OK);
    // The previously decoded IMG_10 frame moved from index 1 to 0 without a new decode.
    image = nullptr;
    CHECK_EQ(yaiv_cache_try_get(cache, 0, YAIV_TIER_PREVIEW, &image), YAIV_OK);
    yaiv_image_release(image);
    CHECK_EQ(yaiv_list_remove(list, 9, &current), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_cache_sync_list(nullptr, list), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_list_remove(list, 1, nullptr), YAIV_OK);
    CHECK_EQ(yaiv_list_remove(list, 0, &current), YAIV_OK);
    CHECK_EQ(current, -1);
    CHECK_EQ(yaiv_cache_sync_list(cache, list), YAIV_OK);
    yaiv_cache_destroy(cache);
    yaiv_list_destroy(list);
}

TEST_CASE("abi phase 4: metadata text, histogram of a decoded image, Dock layout") {
    yaiv::test::ScopedTempDir dir("abi-meta");
    std::string header;
    auto card = [&](std::string text) {
        text.resize(80, ' ');
        header += text;
    };
    card("SIMPLE  = T");
    card("BITPIX  = 16");
    card("NAXIS   = 2");
    card("NAXIS1  = 4");
    card("NAXIS2  = 4");
    card("OBJECT  = 'M42'");
    card("EXPTIME = 300.0");
    card("END");
    header.resize(2880, ' ');
    header += std::string(2880, '\0');
    const auto fitsPath = dir.Path() / "nebula.fits";
    std::ofstream(fitsPath, std::ios::binary) << header;
    const std::string fits = yaiv::core::PathToUtf8(fitsPath);

    int32_t required = 0;
    char tiny[8];
    CHECK_EQ(yaiv_read_image_metadata(fits.c_str(), tiny, sizeof(tiny), &required), YAIV_E_BUFFER_TOO_SMALL);
    REQUIRE(required > 8);
    std::string text(static_cast<std::size_t>(required), '\0');
    CHECK_EQ(yaiv_read_image_metadata(fits.c_str(), text.data(), required, &required), YAIV_OK);
    text.resize(static_cast<std::size_t>(required - 1));
    CHECK(text.find("container\tFITS\n") != std::string::npos);
    CHECK(text.find("fits.object\tM42\n") != std::string::npos);
    CHECK(text.find("fits.exposure\t300 s\n") != std::string::npos);
    CHECK(text.find("color.bit_depth\t16\n") != std::string::npos);
    CHECK_EQ(yaiv_read_image_metadata((dir.Utf8() + "/missing.jpg").c_str(), tiny, sizeof(tiny), &required),
             YAIV_E_NOT_FOUND);
    CHECK_EQ(yaiv_read_image_metadata(nullptr, tiny, sizeof(tiny), &required), YAIV_E_INVALID_ARG);
    const std::string plain = dir.Touch("plain.jpg");  // 1 byte: no metadata at all
    CHECK_EQ(yaiv_read_image_metadata(plain.c_str(), tiny, sizeof(tiny), &required), YAIV_OK);
    CHECK_EQ(required, 1);

    // Histogram of a fake decoded 400x300 image (every byte 0x7F: premultiplied grey at 50 %).
    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_file(plain.c_str(), nullptr, &image) == YAIV_OK);
    yaiv_histogram hist{};
    hist.struct_size = sizeof(hist);
    CHECK_EQ(yaiv_image_compute_histogram(image, 0, &hist), YAIV_OK);
    CHECK_EQ(hist.sample_count, 120000u);
    CHECK_EQ(hist.step, 1u);
    CHECK_EQ(hist.red[255], 120000u);
    CHECK_EQ(hist.luma[255], 120000u);
    CHECK_EQ(yaiv_image_compute_histogram(image, 1000, &hist), YAIV_OK);
    CHECK(hist.sample_count <= 1000u);
    hist.struct_size = 16;
    CHECK_EQ(yaiv_image_compute_histogram(image, 0, &hist), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_image_compute_histogram(nullptr, 0, &hist), YAIV_E_INVALID_ARG);
    yaiv_image_release(image);

    yaiv_dock_params params{};
    params.struct_size = sizeof(params);
    params.count = 20;
    params.item_size = 56.0;
    params.gap = 6.0;
    params.padding = 10.0;
    params.pointer_x = 10.0 + 7 * 62.0 + 28.0;  // centre of item 7
    params.engagement = 1.0;
    params.max_scale = 1.6;
    params.radius = 160.0;
    yaiv_dock_item items[6]{};
    yaiv_dock_result result{};
    result.struct_size = sizeof(result);
    CHECK_EQ(yaiv_dock_layout(&params, 5, items, 6, &result), YAIV_OK);
    CHECK_NEAR(items[2].scale, 1.6, 1e-9);  // item 7
    CHECK_NEAR(items[2].center, params.pointer_x, 1e-9);
    CHECK_NEAR(items[1].scale, items[3].scale, 1e-9);
    CHECK(result.influence_first <= 7 && result.influence_last > 7);
    CHECK(result.total_extra > 0.0);
    CHECK_EQ(yaiv_dock_layout(&params, 0, nullptr, 0, nullptr), YAIV_OK);
    CHECK_EQ(yaiv_dock_layout(&params, 0, nullptr, 3, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_dock_layout(&params, -1, items, 1, nullptr), YAIV_E_INVALID_ARG);
    params.struct_size = 8;
    CHECK_EQ(yaiv_dock_layout(&params, 0, items, 1, nullptr), YAIV_E_INVALID_ARG);
}

TEST_CASE("abi v3: decode options — vector scale / region, v2 size compatibility") {
    yaiv::test::ScopedTempDir dir("abi-v3-decode");
    const std::string vec = dir.Touch("logo.vec");
    yaiv_decode_options o{};
    o.struct_size = sizeof(o);
    o.pixel_format = YAIV_PIXEL_BGRA8_PREMULTIPLIED;
    o.sub_image_index = -1;
    o.vector_scale = 3.0f;
    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_file(vec.c_str(), &o, &image) == YAIV_OK);
    yaiv_image_info info{};
    yaiv_image_get_info(image, &info);
    CHECK_EQ(info.width, 300u);
    CHECK_EQ(info.height, 150u);
    CHECK_EQ(info.source_width, 100u);
    CHECK((info.flags & YAIV_IMAGE_VECTOR) != 0u);
    yaiv_image_release(image);

    o.region_x = 10.0f;
    o.region_y = 5.0f;
    o.region_width = 20.0f;
    o.region_height = 10.0f;
    o.vector_scale = 8.0f;
    REQUIRE(yaiv_decode_file(vec.c_str(), &o, &image) == YAIV_OK);
    yaiv_image_get_info(image, &info);
    CHECK_EQ(info.width, 160u);
    CHECK_EQ(info.height, 80u);
    yaiv_image_release(image);

    // The 32-byte v2 layout is still accepted (v3 fields ignored).
    o.struct_size = 32;
    REQUIRE(yaiv_decode_file(vec.c_str(), &o, &image) == YAIV_OK);
    yaiv_image_get_info(image, &info);
    CHECK_EQ(info.width, 100u);
    yaiv_image_release(image);

    o.struct_size = sizeof(o);
    o.vector_scale = -1.0f;
    CHECK_EQ(yaiv_decode_file(vec.c_str(), &o, &image), YAIV_E_INVALID_ARG);
    o.vector_scale = std::nanf("");
    CHECK_EQ(yaiv_decode_file(vec.c_str(), &o, &image), YAIV_E_INVALID_ARG);
    o.vector_scale = 1.0f;
    o.region_width = -2.0f;
    CHECK_EQ(yaiv_decode_file(vec.c_str(), &o, &image), YAIV_E_INVALID_ARG);
    CHECK(image == nullptr);
}

TEST_CASE("abi v3: HDR promotion, content peak, retain, convert to BGRA8") {
    yaiv::test::ScopedTempDir dir("abi-v3-hdr");
    const std::string jxr = dir.Touch("sunset.jxr");
    yaiv_image* hdr = nullptr;
    REQUIRE(yaiv_decode_file(jxr.c_str(), nullptr, &hdr) == YAIV_OK);  // BGRA8 requested, promoted
    yaiv_image_info info{};
    yaiv_image_get_info(hdr, &info);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_RGBA16F_PREMULTIPLIED);
    CHECK((info.flags & YAIV_IMAGE_HDR) != 0u);
    CHECK((info.flags & YAIV_IMAGE_HIGH_BIT_DEPTH) != 0u);
    CHECK_NEAR(info.content_peak_nits, 1000.0, 1e-3);

    yaiv_image* shared = yaiv_image_retain(hdr);
    REQUIRE(shared != nullptr);
    CHECK(yaiv_image_get_pixels(shared) == yaiv_image_get_pixels(hdr));  // same pixels
    yaiv_image_release(hdr);
    CHECK(yaiv_image_get_pixels(shared) != nullptr);  // still alive

    yaiv_image* sdr = nullptr;
    REQUIRE(yaiv_image_convert_to_bgra8(shared, &sdr) == YAIV_OK);
    yaiv_image_get_info(sdr, &info);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    CHECK_EQ(info.flags & YAIV_IMAGE_HDR, 0u);
    CHECK_EQ(yaiv_image_get_pixels(sdr)[2], 255);  // 1000 nit peak -> white
    yaiv_image* again = nullptr;
    REQUIRE(yaiv_image_convert_to_bgra8(sdr, &again) == YAIV_OK);  // BGRA8: shared, no copy
    CHECK(yaiv_image_get_pixels(again) == yaiv_image_get_pixels(sdr));
    yaiv_image_release(again);
    yaiv_image_release(sdr);
    yaiv_image_release(shared);

    yaiv_decode_options o{};
    o.struct_size = sizeof(o);
    o.pixel_format = YAIV_PIXEL_BGRA8_PREMULTIPLIED;
    o.sub_image_index = -1;
    o.decode_flags = YAIV_DECODE_NO_HDR_PROMOTION;
    REQUIRE(yaiv_decode_file(jxr.c_str(), &o, &hdr) == YAIV_OK);
    yaiv_image_get_info(hdr, &info);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    CHECK_EQ(info.flags & YAIV_IMAGE_HDR, 0u);
    yaiv_image_release(hdr);

    CHECK(yaiv_image_retain(nullptr) == nullptr);
    CHECK_EQ(yaiv_image_convert_to_bgra8(nullptr, &sdr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_image_convert_to_bgra8(nullptr, nullptr), YAIV_E_INVALID_ARG);
}

TEST_CASE("abi phase 3b: YAIV_IMAGE_FITS and YAIV_DECODE_FITS_LINEAR (binary compatible)") {
    CHECK_EQ(static_cast<std::uint32_t>(YAIV_IMAGE_FITS), 1u << 8);
    CHECK_EQ(static_cast<std::uint32_t>(YAIV_DECODE_FITS_LINEAR), 1u << 1);
    CHECK_EQ(sizeof(yaiv_decode_options), static_cast<std::size_t>(64));
    CHECK_EQ(sizeof(yaiv_image_info), static_cast<std::size_t>(48));
    yaiv::test::ScopedTempDir dir("abi-fits");
    const std::string fits = dir.Touch("M42 猎户座.fits");
    CHECK_EQ(yaiv_is_supported_path(fits.c_str()), 1);
    CHECK_EQ(yaiv_is_supported_path("x.FTS"), 1);

    yaiv_image* img = nullptr;
    REQUIRE(yaiv_decode_file(fits.c_str(), nullptr, &img) == YAIV_OK);
    yaiv_image_info info{};
    yaiv_image_get_info(img, &info);
    CHECK((info.flags & YAIV_IMAGE_FITS) != 0u);
    CHECK_EQ(yaiv_image_get_pixels(img)[0], 200);  // default: Auto-STF
    yaiv_image_release(img);

    yaiv_decode_options o{};
    o.struct_size = sizeof(o);
    o.pixel_format = YAIV_PIXEL_BGRA8_PREMULTIPLIED;
    o.apply_orientation = 1;
    o.sub_image_index = -1;
    o.decode_flags = YAIV_DECODE_FITS_LINEAR;
    REQUIRE(yaiv_decode_file(fits.c_str(), &o, &img) == YAIV_OK);
    CHECK_EQ(yaiv_image_get_pixels(img)[0], 10);
    yaiv_image_release(img);

    o.decode_flags = YAIV_DECODE_FITS_LINEAR | YAIV_DECODE_NO_HDR_PROMOTION;
    REQUIRE(yaiv_decode_file(fits.c_str(), &o, &img) == YAIV_OK);
    CHECK_EQ(yaiv_image_get_pixels(img)[0], 10);
    yaiv_image_release(img);

    o.struct_size = 32;  // v2 layout: decode_flags not read -> Auto-STF
    REQUIRE(yaiv_decode_file(fits.c_str(), &o, &img) == YAIV_OK);
    CHECK_EQ(yaiv_image_get_pixels(img)[0], 200);
    yaiv_image_release(img);

    const char* exts = yaiv_supported_extensions();
    CHECK(std::string(exts).find("fits") != std::string::npos);
}

TEST_CASE("abi v3: ICO sub-images — probe, default, buffer size, decode a size") {
    yaiv::test::ScopedTempDir dir("abi-v3-ico");
    const std::string icoPath = dir.Touch("app.ico");
    WriteBytes(icoPath, MakeIco({{16u, static_cast<std::uint16_t>(32)},
                                 {48u, static_cast<std::uint16_t>(32)},
                                 {32u, static_cast<std::uint16_t>(8)},
                                 {48u, static_cast<std::uint16_t>(8)}}));
    const std::string single = dir.Touch("one.ico");
    WriteBytes(single, MakeIco({{32u, static_cast<std::uint16_t>(32)}}));

    int32_t count = -1;
    int32_t def = -2;
    yaiv_sub_image items[8]{};
    CHECK_EQ(yaiv_probe_sub_images(icoPath.c_str(), items, 8, &count, &def), YAIV_OK);
    CHECK_EQ(count, 4);
    CHECK_EQ(def, 1);  // 48x48 at 32 bpp beats 48x48 at 8 bpp
    CHECK_EQ(items[0].width, 16u);
    CHECK_EQ(items[2].bits_per_pixel, 8u);
    CHECK_EQ(items[3].index, 3u);

    yaiv_sub_image two[2]{};
    CHECK_EQ(yaiv_probe_sub_images(icoPath.c_str(), two, 2, &count, nullptr), YAIV_E_BUFFER_TOO_SMALL);
    CHECK_EQ(count, 4);
    CHECK_EQ(two[1].width, 48u);
    CHECK_EQ(yaiv_probe_sub_images(icoPath.c_str(), nullptr, 0, &count, nullptr), YAIV_E_BUFFER_TOO_SMALL);
    CHECK_EQ(yaiv_probe_sub_images(single.c_str(), items, 8, &count, &def), YAIV_OK);
    CHECK_EQ(count, 0);
    CHECK_EQ(def, -1);
    const std::string jpg = dir.Touch("photo.jpg");
    CHECK_EQ(yaiv_probe_sub_images(jpg.c_str(), items, 8, &count, nullptr), YAIV_OK);
    CHECK_EQ(count, 0);
    CHECK_EQ(yaiv_probe_sub_images(nullptr, items, 8, &count, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_probe_sub_images(icoPath.c_str(), nullptr, 3, &count, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_probe_sub_images(icoPath.c_str(), items, -1, &count, nullptr), YAIV_E_INVALID_ARG);

    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_file(icoPath.c_str(), nullptr, &image) == YAIV_OK);  // default: largest
    yaiv_image_info info{};
    yaiv_image_get_info(image, &info);
    CHECK_EQ(info.width, 48u);
    CHECK((info.flags & YAIV_IMAGE_MULTI_SIZE) != 0u);
    yaiv_image_release(image);
    yaiv_decode_options o{};
    o.struct_size = sizeof(o);
    o.pixel_format = YAIV_PIXEL_BGRA8_PREMULTIPLIED;
    o.sub_image_index = 0;
    REQUIRE(yaiv_decode_file(icoPath.c_str(), &o, &image) == YAIV_OK);
    yaiv_image_get_info(image, &info);
    CHECK_EQ(info.width, 16u);
    yaiv_image_release(image);
}

TEST_CASE("buffered animation retries each frame under transient memory pressure and bounds permanent failure") {
    using yaiv::core::DecodeStatus;
    class PressuredSource final : public yaiv::native::AnimationSource {
    public:
        PressuredSource() {
            width = height = 2;
            delays = {33, 33, 33, 33};
        }
        DecodeStatus Read(std::size_t index, yaiv::core::CancellationToken,
                          yaiv::core::AnimationFrame& frame, float&, bool) override {
            ++attempts[index];
            if (index == 3 || (index != 0 && attempts[index] < 3)) {
                return DecodeStatus::OutOfMemory;
            }
            frame.pixels = yaiv::core::FrameBuffer::Allocate(width, height, yaiv::core::PixelFormat::Bgra8Premultiplied);
            frame.blend = yaiv::core::BlendMode::Replace;
            return DecodeStatus::Ok;
        }
        unsigned attempts[4]{};
    };
    auto source = std::make_unique<PressuredSource>();
    const auto* probe = source.get();
    yaiv::native::AnimationStream stream(std::move(source));
    REQUIRE(stream.Start({}) == DecodeStatus::Ok);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    int seen = 0;
    DecodeStatus status = DecodeStatus::Ok;
    while (status == DecodeStatus::Ok && std::chrono::steady_clock::now() < deadline) {
        bool changed = false;
        status = stream.Tick(33, changed);
        if (changed) {
            yaiv_anim_state state{};
            stream.GetState(state);
            ++seen;
            CHECK_EQ(state.frame_index, seen);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(status == DecodeStatus::OutOfMemory);
    CHECK_EQ(seen, 2);
    CHECK_EQ(probe->attempts[1], 3u);
    CHECK_EQ(probe->attempts[2], 3u);
    CHECK_EQ(probe->attempts[3], 4u);
}

TEST_CASE("abi v3: animation — open, info, tick, step, seek, render, finish") {
    yaiv::test::ScopedTempDir dir("abi-v3-anim");
    const std::string gif = dir.Touch("spin.gif");
    yaiv_anim* anim = nullptr;
    REQUIRE(yaiv_anim_open(gif.c_str(), 0, nullptr, &anim) == YAIV_OK);
    REQUIRE(anim != nullptr);

    yaiv_anim_info info{};
    CHECK_EQ(yaiv_anim_get_info(anim, &info), YAIV_E_INVALID_ARG);  // struct_size not set
    info.struct_size = sizeof(info);
    REQUIRE(yaiv_anim_get_info(anim, &info) == YAIV_OK);
    CHECK_EQ(info.canvas_width, 8u);
    CHECK_EQ(info.canvas_height, 6u);
    CHECK_EQ(info.frame_count, 3u);
    CHECK_EQ(info.total_plays, 2u);
    CHECK_EQ(info.total_duration_ms, 180u);  // 0 ms frame plays as 100 ms
    CHECK((info.flags & YAIV_IMAGE_ANIMATED) != 0u);
    CHECK(info.raw_bytes >= 8u * 6u * 4u);

    yaiv_anim_state st{};
    st.struct_size = sizeof(st);
    REQUIRE(yaiv_anim_get_state(anim, &st) == YAIV_OK);
    CHECK_EQ(st.frame_index, 0);
    CHECK_EQ(st.playing, 1);
    CHECK_EQ(st.frame_delay_ms, 100u);

    int32_t changed = -1;
    CHECK_EQ(yaiv_anim_tick(anim, 99.0, &changed), YAIV_OK);
    CHECK_EQ(changed, 0);
    CHECK_EQ(yaiv_anim_tick(anim, 2.0, &changed), YAIV_OK);
    CHECK_EQ(changed, 1);
    yaiv_image* frame = nullptr;
    REQUIRE(yaiv_anim_render_frame(anim, &frame) == YAIV_OK);
    yaiv_image_info fi{};
    yaiv_image_get_info(frame, &fi);
    CHECK_EQ(fi.width, 8u);
    CHECK_EQ(fi.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    CHECK((fi.flags & YAIV_IMAGE_ANIMATED) != 0u);
    CHECK_EQ(PixelAt(frame, 1, 1), 0xFF00FF00u);  // green over red
    CHECK_EQ(PixelAt(frame, 0, 0), 0xFFFF0000u);
    yaiv_image_release(frame);

    CHECK_EQ(yaiv_anim_tick(anim, 50.0, &changed), YAIV_OK);  // -> frame 2 (green disposed)
    REQUIRE(yaiv_anim_render_frame(anim, &frame) == YAIV_OK);
    CHECK_EQ(PixelAt(frame, 1, 1), 0u);
    CHECK_EQ(PixelAt(frame, 7, 5), 0xFF0000FFu);
    yaiv_image_release(frame);

    CHECK_EQ(yaiv_anim_step(anim, -1), YAIV_OK);  // back to frame 1, paused
    REQUIRE(yaiv_anim_get_state(anim, &st) == YAIV_OK);
    CHECK_EQ(st.frame_index, 1);
    CHECK_EQ(st.playing, 0);
    REQUIRE(yaiv_anim_render_frame(anim, &frame) == YAIV_OK);
    CHECK_EQ(PixelAt(frame, 1, 1), 0xFF00FF00u);  // recomposed correctly going backwards
    CHECK_EQ(PixelAt(frame, 7, 5), 0xFFFF0000u);
    yaiv_image_release(frame);
    CHECK_EQ(yaiv_anim_tick(anim, 1000.0, &changed), YAIV_OK);  // paused: no change
    CHECK_EQ(changed, 0);
    CHECK_EQ(yaiv_anim_step(anim, 2), YAIV_OK);  // 1 + 2 wraps to 0
    yaiv_anim_get_state(anim, &st);
    CHECK_EQ(st.frame_index, 0);
    CHECK_EQ(yaiv_anim_step(anim, -4), YAIV_OK);  // 0 - 4 wraps to 2
    yaiv_anim_get_state(anim, &st);
    CHECK_EQ(st.frame_index, 2);
    CHECK_EQ(yaiv_anim_seek(anim, 0), YAIV_OK);
    CHECK_EQ(yaiv_anim_seek(anim, 3), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_anim_seek(anim, -1), YAIV_E_INVALID_ARG);

    CHECK_EQ(yaiv_anim_set_playing(anim, 1), YAIV_OK);
    for (int i = 0; i < 20; ++i) {
        yaiv_anim_tick(anim, 50.0, nullptr);  // 1000 ms > 2 plays of 180 ms
    }
    yaiv_anim_get_state(anim, &st);
    CHECK_EQ(st.finished, 1);
    CHECK_EQ(st.playing, 0);
    CHECK_EQ(st.frame_index, 2);
    CHECK_EQ(st.completed_plays, 2u);
    CHECK_EQ(yaiv_anim_toggle_playing(anim), YAIV_OK);  // restart
    yaiv_anim_get_state(anim, &st);
    CHECK_EQ(st.playing, 1);
    CHECK_EQ(st.frame_index, 0);
    yaiv_anim_destroy(anim);

    const std::string still = dir.Touch("still.gif");
    CHECK_EQ(yaiv_anim_open(still.c_str(), 0, nullptr, &anim), YAIV_E_UNSUPPORTED);
    CHECK(anim == nullptr);
    const std::string jpg = dir.Touch("photo.jpg");
    CHECK_EQ(yaiv_anim_open(jpg.c_str(), 0, nullptr, &anim), YAIV_E_UNSUPPORTED);
    CHECK_EQ(yaiv_anim_open((dir.Utf8() + "/missing.gif").c_str(), 0, nullptr, &anim), YAIV_E_NOT_FOUND);
    int32_t cancel = 1;
    CHECK_EQ(yaiv_anim_open(gif.c_str(), 0, &cancel, &anim), YAIV_E_CANCELLED);
    CHECK_EQ(yaiv_anim_open(gif.c_str(), 64, nullptr, &anim), YAIV_E_OUT_OF_MEMORY);
    CHECK_EQ(yaiv_anim_open(nullptr, 0, nullptr, &anim), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_anim_open(gif.c_str(), 0, nullptr, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_anim_tick(nullptr, 1.0, &changed), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_anim_step(nullptr, 1), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_anim_render_frame(nullptr, &frame), YAIV_E_INVALID_ARG);
    yaiv_anim_destroy(nullptr);
}

TEST_CASE("abi v3: renderer contract (fake GPU backend)") {
    using yaiv::native::render::Log;
    yaiv_renderer* r = nullptr;
    CHECK_EQ(yaiv_renderer_create(nullptr, nullptr), YAIV_E_INVALID_ARG);
    yaiv_renderer_config cfg{};
    cfg.struct_size = 4;
    CHECK_EQ(yaiv_renderer_create(&cfg, &r), YAIV_E_INVALID_ARG);
    Log().returnNull = true;
    CHECK_EQ(yaiv_renderer_create(nullptr, &r), YAIV_E_UNSUPPORTED);
    Log().returnNull = false;
    Log().failInitialize = true;
    CHECK_EQ(yaiv_renderer_create(nullptr, &r), YAIV_E_FAILED);
    Log().failInitialize = false;
    cfg.struct_size = sizeof(cfg);
    cfg.force_warp = 1;
    REQUIRE(yaiv_renderer_create(&cfg, &r) == YAIV_OK);

    yaiv_renderer_info ri{};
    ri.struct_size = sizeof(ri);
    REQUIRE(yaiv_renderer_get_info(r, &ri) == YAIV_OK);
    CHECK_EQ(ri.is_warp, 1);
    CHECK_EQ(ri.feature_level, 0xb000u);
    CHECK_EQ(ri.panel_attached, 0);

    int dummyPanel = 0;
    CHECK_EQ(yaiv_renderer_attach_panel(r, nullptr), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_renderer_attach_panel(r, &dummyPanel), YAIV_OK);
    CHECK(Log().lastPanel == &dummyPanel);
    yaiv_renderer_get_info(r, &ri);
    CHECK_EQ(ri.panel_attached, 1);
    CHECK_EQ(yaiv_renderer_resize(r, 800, 600, 0.0f, 1.0f), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_renderer_resize(r, 800, 600, std::nanf(""), 1.0f), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_renderer_resize(r, 0, 600, 1.5f, 1.5f), YAIV_OK);
    CHECK_EQ(Log().width, 1u);  // clamped to a valid swap chain size
    CHECK_EQ(yaiv_renderer_resize(r, 800, 600, 1.5f, 1.5f), YAIV_OK);
    CHECK_NEAR(Log().scaleX, 1.5, 1e-6);

    yaiv::test::ScopedTempDir dir("abi-v3-render");
    const std::string jpg = dir.Touch("photo.jpg");
    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_file(jpg.c_str(), nullptr, &image) == YAIV_OK);
    yaiv_texture* tex = nullptr;
    CHECK_EQ(yaiv_renderer_create_texture(r, nullptr, &tex), YAIV_E_INVALID_ARG);
    REQUIRE(yaiv_renderer_create_texture(r, image, &tex) == YAIV_OK);
    yaiv_image_release(image);  // the texture keeps the pixels for device-lost re-uploads

    CHECK_EQ(yaiv_renderer_set_layer(r, 2, tex, nullptr, 0), YAIV_E_INVALID_ARG);
    yaiv_rect_f bad{0.0f, 0.0f, 0.0f, 10.0f};
    CHECK_EQ(yaiv_renderer_set_layer(r, YAIV_LAYER_DETAIL, tex, &bad, 0), YAIV_E_INVALID_ARG);
    REQUIRE(yaiv_renderer_set_layer(r, YAIV_LAYER_BASE, tex, nullptr, 0) == YAIV_OK);

    yaiv_render_params p = Params(1.0, 400.0, 300.0);
    p.offset_x = 200.0;
    p.offset_y = 150.0;
    auto legacy = p;
    legacy.struct_size = static_cast<uint32_t>(offsetof(yaiv_render_params, image_clip));
    legacy.image_clip = {0.0f, 0.0f, -1.0f, 1.0f};
    CHECK_EQ(yaiv_renderer_render(r, &legacy), YAIV_OK);
    REQUIRE(yaiv_renderer_render(r, &p) == YAIV_OK);
    CHECK(Log().layer0 != nullptr);
    CHECK(Log().layer1 == nullptr);
    const auto& c = Log().constants;
    CHECK_NEAR(c.view[1], 200.0, 0);
    CHECK_NEAR(c.layerParams[0][0], 1.0, 0);
    CHECK_NEAR(c.layerParams[0][1], 0.0, 0);   // 100 %: filtered
    CHECK_NEAR(c.layerRect[0][2], 1.0 / 400.0, 1e-9);  // whole picture
    CHECK_NEAR(c.target[0], 800.0, 0);
    CHECK_NEAR(c.tone[0], 0.0, 0);             // SDR content
    CHECK_NEAR(c.tone[2], 1.0, 0);             // display unknown: SDR

    const auto presented = Log().renders;
    const auto* base = Log().layer0;
    CHECK_EQ(yaiv_renderer_hold_frame(r, &p, nullptr, 0), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_renderer_hold_frame(r, &p, &dummyPanel, 4), YAIV_E_INVALID_ARG);
    for (int turns = 0; turns < 4; ++turns) {
        REQUIRE(yaiv_renderer_hold_frame(r, &p, &dummyPanel, turns) == YAIV_OK);
        CHECK(Log().held.window == &dummyPanel && Log().held.turns == turns);
        CHECK(Log().layer0 == base && Log().renders == presented);
        CHECK_NEAR(Log().constants.view[1], 200.0, 0);
        yaiv_renderer_release_frame(r);
        CHECK(Log().held.window == nullptr);
    }

    p.scale = 2.0;  // 200 %: sharp pixel blocks
    REQUIRE(yaiv_renderer_render(r, &p) == YAIV_OK);
    CHECK_NEAR(Log().constants.layerParams[0][1], 1.0, 0);

    // Detail layer with a sub-rect; vector art never uses nearest.
    yaiv_rect_f region{100.0f, 50.0f, 50.0f, 25.0f};
    REQUIRE(yaiv_renderer_set_layer(r, YAIV_LAYER_DETAIL, tex, &region, 1) == YAIV_OK);
    REQUIRE(yaiv_renderer_render(r, &p) == YAIV_OK);
    CHECK(Log().layer1 != nullptr);
    CHECK_NEAR(Log().constants.layerRect[1][0], 100.0, 0);
    CHECK_NEAR(Log().constants.layerParams[1][1], 0.0, 0);
    CHECK_EQ(yaiv_renderer_set_layer_visible(r, YAIV_LAYER_DETAIL, 0), YAIV_OK);
    REQUIRE(yaiv_renderer_render(r, &p) == YAIV_OK);
    CHECK_NEAR(Log().constants.layerParams[1][0], 0.0, 0);
    CHECK_EQ(yaiv_renderer_set_layer(r, YAIV_LAYER_DETAIL, nullptr, nullptr, 0), YAIV_OK);
    REQUIRE(yaiv_renderer_render(r, &p) == YAIV_OK);
    CHECK(Log().layer1 == nullptr);

    // HDR display + HDR texture: the content flag and peak come from the texture.
    Log().display.state.hdrEnabled = true;
    Log().display.state.maxLuminanceNits = 800.0f;
    Log().display.state.sdrWhiteNits = 240.0f;
    Log().display.colorSpace = 12;
    yaiv_display_info di{};
    di.struct_size = sizeof(di);
    int32_t changed = 0;
    REQUIRE(yaiv_renderer_update_display(r, nullptr, &di, &changed) == YAIV_OK);
    CHECK_EQ(changed, 1);
    CHECK_EQ(di.hdr_enabled, 1);
    CHECK_NEAR(di.sdr_white_nits, 240.0, 1e-6);
    CHECK_EQ(di.color_space, 12);
    REQUIRE(yaiv_renderer_update_display(r, nullptr, &di, &changed) == YAIV_OK);
    CHECK_EQ(changed, 0);

    const std::string jxr = dir.Touch("hdr.jxr");
    REQUIRE(yaiv_decode_file(jxr.c_str(), nullptr, &image) == YAIV_OK);
    yaiv_texture* hdrTex = nullptr;
    REQUIRE(yaiv_renderer_create_texture(r, image, &hdrTex) == YAIV_OK);
    yaiv_image_release(image);
    REQUIRE(yaiv_renderer_set_layer(r, YAIV_LAYER_BASE, hdrTex, nullptr, 0) == YAIV_OK);
    p = Params(1.0, 4.0, 2.0);
    REQUIRE(yaiv_renderer_render(r, &p) == YAIV_OK);
    CHECK_NEAR(Log().constants.tone[0], 1.0, 0);          // HDR output
    CHECK_NEAR(Log().constants.tone[2], 3.0, 1e-6);       // 240 nit SDR white
    CHECK_NEAR(Log().constants.peaks[0], 1000.0 / 203.0, 1e-4);
    CHECK_NEAR(Log().constants.layerParams[0][2], 1.0, 0);  // linear half encoding
    p.hdr_output = 0;  // one-click SDR comparison
    REQUIRE(yaiv_renderer_render(r, &p) == YAIV_OK);
    CHECK_NEAR(Log().constants.tone[0], 2.0, 0);
    p.background = 9;
    CHECK_EQ(yaiv_renderer_render(r, &p), YAIV_E_INVALID_ARG);
    p = Params(0.0, 4.0, 2.0);
    CHECK_EQ(yaiv_renderer_render(r, &p), YAIV_E_INVALID_ARG);
    p = Params(1.0, 4.0, 2.0);
    p.struct_size = 16;
    CHECK_EQ(yaiv_renderer_render(r, &p), YAIV_E_INVALID_ARG);

    char text[8];
    int32_t required = 0;
    CHECK_EQ(yaiv_renderer_get_last_error(r, text, sizeof(text), &required), YAIV_OK);  // empty
    CHECK_EQ(required, 1);
    CHECK_EQ(yaiv_renderer_trim(r), YAIV_OK);
    CHECK_EQ(Log().trims, 1);
    CHECK_EQ(yaiv_renderer_detach_panel(r), YAIV_OK);

    // Textures outlive the renderer's layers; release order does not matter.
    yaiv_renderer_destroy(r);
    yaiv_texture_release(tex);
    yaiv_texture_release(hdrTex);
    yaiv_texture_release(nullptr);
    yaiv_renderer_destroy(nullptr);
}

// ---- Phase 5: secondary editor ----------------------------------------------------------

namespace {

yaiv_edit_params EditParams() {
    yaiv_edit_params p{};
    p.struct_size = sizeof(p);
    p.crop_width = 1.0f;
    p.crop_height = 1.0f;
    return p;
}

yaiv_export_options ExportOptions(yaiv_export_format format) {
    yaiv_export_options o{};
    o.struct_size = sizeof(o);
    o.format = format;
    o.quality = 90;
    o.keep_exif = 1;
    return o;
}

std::uint32_t Le32At(const std::vector<std::uint8_t>& b, std::size_t off) {
    return b[off] | (b[off + 1] << 8) | (b[off + 2] << 16) | (static_cast<std::uint32_t>(b[off + 3]) << 24);
}

std::vector<std::uint8_t> ReadBytes(const std::string& utf8) {
    std::ifstream in(yaiv::core::PathFromUtf8(utf8), std::ios::binary);
    return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::size_t CountEntries(const yaiv::test::ScopedTempDir& dir) {
    std::size_t n = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir.Path())) {
        (void)e;
        ++n;
    }
    return n;
}

}  // namespace

TEST_CASE("abi phase 5: struct layouts mirrored by NativeMethods.cs, status strings") {
    CHECK_EQ(sizeof(yaiv_edit_point), std::size_t{8});
    CHECK_EQ(sizeof(yaiv_edit_params), std::size_t{64});
    CHECK_EQ(offsetof(yaiv_edit_params, straighten_deg), std::size_t{16});
    CHECK_EQ(offsetof(yaiv_edit_params, crop_height), std::size_t{32});
    CHECK_EQ(offsetof(yaiv_edit_params, saturation), std::size_t{44});
    CHECK_EQ(offsetof(yaiv_edit_params, preview_max_edge), std::size_t{48});
    CHECK_EQ(offsetof(yaiv_edit_params, skip_annotations), std::size_t{56});
    CHECK_EQ(sizeof(yaiv_edit_annotation), std::size_t{48});
    CHECK_EQ(offsetof(yaiv_edit_annotation, background), std::size_t{8});
    CHECK_EQ(offsetof(yaiv_edit_annotation, first_point), std::size_t{20});
    CHECK_EQ(offsetof(yaiv_edit_annotation, flags), std::size_t{28});
    CHECK_EQ(offsetof(yaiv_edit_annotation, utf8_text), std::size_t{40});
    CHECK_EQ(sizeof(yaiv_export_options), std::size_t{32});
    CHECK_EQ(offsetof(yaiv_export_options, keep_exif), std::size_t{16});
    CHECK_EQ(offsetof(yaiv_export_options, allow_overwrite), std::size_t{24});
    CHECK_EQ(yaiv_native_abi_version(), 3u);  // additive: still v3
    CHECK_EQ(std::string(yaiv_status_message(YAIV_E_FILE_EXISTS)), std::string("destination already exists"));
    CHECK(std::string(yaiv_status_message(YAIV_E_PROTECTED_SOURCE)).find("protected") != std::string::npos);
}

TEST_CASE("abi phase 5: save policy, format availability, inscribed crop") {
    CHECK_EQ(yaiv_is_overwritable_path("D:\\照片\\a.JPG"), 1);
    CHECK_EQ(yaiv_is_overwritable_path("/x/a.tiff"), 1);
    CHECK_EQ(yaiv_is_overwritable_path("/x/a.CR3"), 0);
    CHECK_EQ(yaiv_is_overwritable_path("/x/a.psb"), 0);
    CHECK_EQ(yaiv_is_overwritable_path("/x/a.gif"), 0);
    CHECK_EQ(yaiv_is_overwritable_path(nullptr), 0);
    // BMP is always available and the JPEG/AVIF encoders are disabled in this test target.
    CHECK_EQ(yaiv_export_format_supported(YAIV_EXPORT_BMP, 0), 1);
    CHECK_EQ(yaiv_export_format_supported(YAIV_EXPORT_BMP, 1), 0);
    CHECK_EQ(yaiv_export_format_supported(YAIV_EXPORT_JPEG, 0), 0);
    CHECK_EQ(yaiv_export_format_supported(YAIV_EXPORT_AVIF, 1), 0);
    CHECK_EQ(yaiv_export_format_supported(99, 0), 0);
    CHECK_EQ(yaiv_export_format_supported(-1, 0), 0);

    yaiv_rect_f r{};
    REQUIRE(yaiv_edit_inscribed_crop(4000, 3000, 0, 0.0f, YAIV_CROP_FREE, &r) == YAIV_OK);
    CHECK(r.x == 0.0f && r.y == 0.0f && r.width == 1.0f && r.height == 1.0f);
    REQUIRE(yaiv_edit_inscribed_crop(4000, 3000, 1, 0.0f, YAIV_CROP_16_9, &r) == YAIV_OK);
    // Quarter turn: portrait 3000 x 4000 canvas, 16:9 becomes 9:16.
    CHECK_NEAR(r.width * 3000.0 / (r.height * 4000.0), 9.0 / 16.0, 1e-3);
    REQUIRE(yaiv_edit_inscribed_crop(4000, 3000, 0, 10.0f, YAIV_CROP_ORIGINAL, &r) == YAIV_OK);
    CHECK(r.width < 1.0f && r.x > 0.0f);
    CHECK_EQ(yaiv_edit_inscribed_crop(0, 3000, 0, 0.0f, YAIV_CROP_FREE, &r), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_edit_inscribed_crop(10, 10, 0, 0.0f, 9, &r), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_edit_inscribed_crop(10, 10, 0, 0.0f, YAIV_CROP_FREE, nullptr), YAIV_E_INVALID_ARG);
}

TEST_CASE("abi phase 5: render preview — SDR BGRA8 / HDR RGBA16F kept above SDR white") {
    yaiv::test::ScopedTempDir dir("abi-p5-preview");
    const std::string jpg = dir.Touch("照片.jpg");
    yaiv_image* src = nullptr;
    REQUIRE(yaiv_decode_file(jpg.c_str(), nullptr, &src) == YAIV_OK);  // 400 x 300 BGRA8

    yaiv_edit_params p = EditParams();
    p.rotate_quarter = 1;
    p.crop_x = 0.0f;
    p.crop_y = 0.0f;
    p.crop_width = 1.0f;
    p.crop_height = 0.5f;
    p.preview_max_edge = 100;
    yaiv_image* preview = nullptr;
    REQUIRE(yaiv_edit_render_preview(src, &p, nullptr, 0, nullptr, 0, nullptr, &preview) == YAIV_OK);
    yaiv_image_info info{};
    REQUIRE(yaiv_image_get_info(preview, &info) == YAIV_OK);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    CHECK_EQ(info.source_width, 300u);   // turned: 300 x 400, top half 300 x 200
    CHECK_EQ(info.source_height, 200u);
    CHECK(info.width <= 100u && info.height <= 100u);
    CHECK((info.flags & YAIV_IMAGE_DOWNSCALED) != 0u);
    CHECK((info.flags & YAIV_IMAGE_HAS_ALPHA) != 0u);  // the fake picture is half transparent
    yaiv_image_release(preview);

    // A brush annotation and a text annotation (no rasteriser off Windows: skipped).
    const yaiv_edit_point pts[3] = {{0.5f, 0.5f}, {0.1f, 0.1f}, {0.2f, 0.2f}};
    yaiv_edit_annotation a[2]{};
    a[0].type = YAIV_ANNOT_BRUSH;
    a[0].color[0] = 255;
    a[0].color[3] = 255;
    a[0].size = 0.1f;
    a[0].first_point = 0;
    a[0].point_count = 1;
    a[1].type = YAIV_ANNOT_TEXT;
    a[1].first_point = 1;
    a[1].point_count = 1;
    a[1].font_size = 0.05f;
    a[1].utf8_text = "盯帧";
    yaiv_edit_params plain = EditParams();
    REQUIRE(yaiv_edit_render_preview(src, &plain, a, 2, pts, 3, nullptr, &preview) == YAIV_OK);
    REQUIRE(yaiv_image_get_info(preview, &info) == YAIV_OK);
    CHECK_EQ(info.width, 400u);
    const std::uint8_t* px = yaiv_image_get_pixels(preview) + (150u * 400u + 200u) * 4u;
    CHECK_EQ(px[2], 255);  // red, opaque (BGRA)
    CHECK_EQ(px[3], 255);
    yaiv_image_release(preview);
    plain.skip_annotations = 1;
    REQUIRE(yaiv_edit_render_preview(src, &plain, a, 2, pts, 3, nullptr, &preview) == YAIV_OK);
    CHECK(yaiv_image_get_pixels(preview)[(150u * 400u + 200u) * 4u + 3u] != 255);  // crop mode: no annotations
    yaiv_image_release(preview);

    // Argument checks.
    a[0].point_count = 5;  // past the points array
    CHECK_EQ(yaiv_edit_render_preview(src, &plain, a, 2, pts, 3, nullptr, &preview), YAIV_E_INVALID_ARG);
    a[0].point_count = 1;
    a[0].type = 42;
    CHECK_EQ(yaiv_edit_render_preview(src, &plain, a, 2, pts, 3, nullptr, &preview), YAIV_E_INVALID_ARG);
    a[0].type = YAIV_ANNOT_BRUSH;
    CHECK_EQ(yaiv_edit_render_preview(src, &plain, a, 2, nullptr, 3, nullptr, &preview), YAIV_E_INVALID_ARG);
    yaiv_edit_params small = plain;
    small.struct_size = 32;
    CHECK_EQ(yaiv_edit_render_preview(src, &small, nullptr, 0, nullptr, 0, nullptr, &preview), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_edit_render_preview(nullptr, &plain, nullptr, 0, nullptr, 0, nullptr, &preview), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_edit_render_preview(src, &plain, nullptr, 0, nullptr, 0, nullptr, nullptr), YAIV_E_INVALID_ARG);
    int32_t cancel = 1;
    CHECK_EQ(yaiv_edit_render_preview(src, &plain, nullptr, 0, nullptr, 0, &cancel, &preview), YAIV_E_CANCELLED);
    CHECK(preview == nullptr);
    yaiv_image_release(src);

    // HDR source: RGBA16F output, brightened highlights stay above 1000 nits.
    const std::string jxr = dir.Touch("hdr.jxr");
    REQUIRE(yaiv_decode_file(jxr.c_str(), nullptr, &src) == YAIV_OK);
    yaiv_edit_params bright = EditParams();
    bright.brightness = 0.5f;  // +1 stop
    REQUIRE(yaiv_edit_render_preview(src, &bright, nullptr, 0, nullptr, 0, nullptr, &preview) == YAIV_OK);
    REQUIRE(yaiv_image_get_info(preview, &info) == YAIV_OK);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_RGBA16F_PREMULTIPLIED);
    CHECK((info.flags & YAIV_IMAGE_HDR) != 0u);
    CHECK(info.content_peak_nits > 1900.0f);
    std::uint16_t h = 0;
    std::memcpy(&h, yaiv_image_get_pixels(preview), 2);
    CHECK_NEAR(yaiv::core::HalfToFloat(h), 25.0, 0.05);  // 2000 nits in scRGB, not clipped
    yaiv_image_release(preview);
    yaiv_image_release(src);
    yaiv_edit_trim();
    yaiv_edit_trim();
}

TEST_CASE("export and resize check PNG depth and WebP animation on the destination itself") {
    yaiv::test::ScopedTempDir dir("abi-guard");
    const std::string jpg = dir.Touch("still.jpg");
    yaiv_image* decoded = nullptr;
    REQUIRE(yaiv_decode_file(jpg.c_str(), nullptr, &decoded) == YAIV_OK);
    std::unique_ptr<yaiv_image, decltype(&yaiv_image_release)> src(decoded, yaiv_image_release);
    const auto params = EditParams();
    using Bytes = std::vector<std::uint8_t>;
    const auto write = [&](const char* name, const Bytes& bytes) {
        const std::string path = dir.Utf8() + "/" + name;
        std::ofstream(yaiv::core::PathFromUtf8(path), std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return path;
    };
    const auto checkProtected = [&](const std::string& dest, yaiv_export_format format) {
        auto options = ExportOptions(format);
        options.allow_overwrite = 1;
        const Bytes before = ReadBytes(dest);
        for (const std::string* from : {&jpg, &dest}) {
            CHECK_EQ(yaiv_edit_export_file(src.get(), from->c_str(), dest.c_str(), &params, nullptr, 0, nullptr, 0,
                                           &options, nullptr), YAIV_E_PROTECTED_SOURCE);
            CHECK_EQ(yaiv_edit_export_resized_file(src.get(), from->c_str(), dest.c_str(), 8, 6, &options, nullptr),
                     YAIV_E_PROTECTED_SOURCE);
        }
        CHECK(ReadBytes(dest) == before);
    };

    // Only container headers are needed for the protection checks, which
    // must run before any of the optional platform encoders are invoked.
    Bytes png = {137,'P','N','G',13,10,26,10, 0,0,0,13,'I','H','D','R', 0,0,0,1, 0,0,0,1, 8,0,0,0,0, 0,0,0,0};
    CHECK_EQ(yaiv_edit_can_overwrite_file(write("plain.png", png).c_str()), 1);
    png[24] = 16;
    const auto deep = write("grey.png", png);
    CHECK_EQ(yaiv_edit_can_overwrite_file(deep.c_str()), 0);
    checkProtected(deep, YAIV_EXPORT_PNG);
    png.insert(png.end(), {0,0,0,4, 'c','I','C','P', 9,16,0,1, 0,0,0,0});
    const auto hdr = write("hdr.png", png);
    CHECK_EQ(yaiv_edit_can_overwrite_file(hdr.c_str()), 1);
    checkProtected(hdr, YAIV_EXPORT_PNG);  // SDR output would lose precision

    Bytes webp = {'R','I','F','F', 22,0,0,0, 'W','E','B','P', 'V','P','8','X', 10,0,0,0, 8,0,0,0, 1,0,0, 1,0,0};
    CHECK_EQ(yaiv_edit_can_overwrite_file(write("still.webp", webp).c_str()), 1);
    webp[20] |= 0x02;
    const auto animated = write("animated.webp", webp);
    CHECK_EQ(yaiv_edit_can_overwrite_file(animated.c_str()), 0);
    checkProtected(animated, YAIV_EXPORT_WEBP);
    CHECK_EQ(yaiv_edit_can_overwrite_file(write("disguised.jpg", webp).c_str()), 0);
}

TEST_CASE("abi phase 5: export — BMP written atomically, protected sources, existing files, cancellation") {
    yaiv::test::ScopedTempDir dir("abi-p5-export");
    const std::string jpg = dir.Touch("原图.jpg");
    yaiv_image* src = nullptr;
    REQUIRE(yaiv_decode_file(jpg.c_str(), nullptr, &src) == YAIV_OK);
    yaiv_edit_params p = EditParams();
    p.rotate_quarter = 3;
    p.crop_width = 0.5f;
    const yaiv_export_options bmp = ExportOptions(YAIV_EXPORT_BMP);
    const std::string out = dir.Utf8() + "/原图_edited.bmp";
    REQUIRE(yaiv_edit_export_file(src, jpg.c_str(), out.c_str(), &p, nullptr, 0, nullptr, 0, &bmp, nullptr) == YAIV_OK);
    const std::vector<std::uint8_t> file = ReadBytes(out);
    REQUIRE(file.size() > 54);
    CHECK(file[0] == 'B' && file[1] == 'M');
    CHECK_EQ(Le32At(file, 18), 150u);  // 300 x 400 after the turn, left half
    CHECK_EQ(Le32At(file, 22), 400u);
    CHECK_EQ(file[28], 32);            // the fake picture has alpha -> 32-bit BMP
    CHECK_EQ(CountEntries(dir), std::size_t{2});  // no temporary file left behind

    // Existing destination: refused unless allowed.
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), out.c_str(), &p, nullptr, 0, nullptr, 0, &bmp, nullptr),
             YAIV_E_FILE_EXISTS);
    yaiv_export_options replace = bmp;
    replace.allow_overwrite = 1;
    p.crop_width = 1.0f;
    REQUIRE(yaiv_edit_export_file(src, jpg.c_str(), out.c_str(), &p, nullptr, 0, nullptr, 0, &replace, nullptr) ==
            YAIV_OK);
    CHECK_EQ(Le32At(ReadBytes(out), 18), 300u);
    CHECK_EQ(CountEntries(dir), std::size_t{2});

    // The source itself: a protected RAW is never overwritten, even when allowed.
    const std::string raw = dir.Touch("IMG_0001.cr2");
    CHECK_EQ(yaiv_edit_export_file(src, raw.c_str(), raw.c_str(), &p, nullptr, 0, nullptr, 0, &replace, nullptr),
             YAIV_E_PROTECTED_SOURCE);
    CHECK_EQ(ReadBytes(raw).size(), std::size_t{1});  // untouched
    // ... nor any other existing professional file used as a destination.
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), raw.c_str(), &p, nullptr, 0, nullptr, 0, &replace, nullptr),
             YAIV_E_PROTECTED_SOURCE);
    // An overwritable source needs allow_overwrite and keeps its file type.
    const std::string own = dir.Touch("self.bmp");
    CHECK_EQ(yaiv_edit_export_file(src, own.c_str(), own.c_str(), &p, nullptr, 0, nullptr, 0, &bmp, nullptr),
             YAIV_E_PROTECTED_SOURCE);
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), jpg.c_str(), &p, nullptr, 0, nullptr, 0, &replace, nullptr),
             YAIV_E_INVALID_ARG);  // a .jpg cannot be overwritten with BMP data
    REQUIRE(yaiv_edit_export_file(src, own.c_str(), own.c_str(), &p, nullptr, 0, nullptr, 0, &replace, nullptr) ==
            YAIV_OK);
    CHECK(ReadBytes(own).size() > 54);

    // Unsupported / invalid requests.
    const yaiv_export_options jpeg = ExportOptions(YAIV_EXPORT_JPEG);
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), (dir.Utf8() + "/x.jpg").c_str(), &p, nullptr, 0, nullptr, 0,
                                   &jpeg, nullptr),
             YAIV_E_UNSUPPORTED);
    yaiv_export_options hdrBmp = bmp;
    hdrBmp.hdr = 1;  // SDR source: HDR mode falls back to SDR
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), (dir.Utf8() + "/sdr.bmp").c_str(), &p, nullptr, 0, nullptr, 0,
                                   &hdrBmp, nullptr),
             YAIV_OK);
    yaiv_export_options bad = bmp;
    bad.struct_size = 8;
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), (dir.Utf8() + "/b.bmp").c_str(), &p, nullptr, 0, nullptr, 0,
                                   &bad, nullptr),
             YAIV_E_INVALID_ARG);
    bad = bmp;
    bad.format = 17;
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), (dir.Utf8() + "/b.bmp").c_str(), &p, nullptr, 0, nullptr, 0,
                                   &bad, nullptr),
             YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), nullptr, &p, nullptr, 0, nullptr, 0, &bmp, nullptr),
             YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), (dir.Utf8() + "/no/such/dir/c.bmp").c_str(), &p, nullptr, 0,
                                   nullptr, 0, &bmp, nullptr),
             YAIV_E_NOT_FOUND);
    int32_t cancel = 1;
    CHECK_EQ(yaiv_edit_export_file(src, jpg.c_str(), (dir.Utf8() + "/c.bmp").c_str(), &p, nullptr, 0, nullptr, 0,
                                   &bmp, &cancel),
             YAIV_E_CANCELLED);
    CHECK(!std::filesystem::exists(dir.Path() / "c.bmp"));
    yaiv_image_release(src);

    // HDR source, SDR BMP export: tone mapped, 1000 nit grey -> near white, opaque 24-bit.
    const std::string jxr = dir.Touch("hdr.jxr");
    REQUIRE(yaiv_decode_file(jxr.c_str(), nullptr, &src) == YAIV_OK);
    const std::string hdrOut = dir.Utf8() + "/hdr_edited.bmp";
    const yaiv_edit_params id = EditParams();
    REQUIRE(yaiv_edit_export_file(src, jxr.c_str(), hdrOut.c_str(), &id, nullptr, 0, nullptr, 0, &bmp, nullptr) ==
            YAIV_OK);
    const std::vector<std::uint8_t> hdrFile = ReadBytes(hdrOut);
    REQUIRE(hdrFile.size() >= 54 + 4);
    CHECK_EQ(hdrFile[28], 24);
    CHECK(hdrFile[54] >= 250);  // B of the first pixel
    yaiv_image_release(src);
}

#if defined(YAIV_HAVE_LIBTIFF)
TEST_CASE("TIFF exports preserve EXIF and protect multi-page, 16-bit and metadata-bearing originals") {
    yaiv::test::ScopedTempDir dir("abi-tiff-export");
    const auto openTiff = [&](const char* name, const char* mode) {
#if defined(_WIN32)
        return TIFFOpenW((dir.Path() / name).c_str(), mode);
#else
        return TIFFOpen((dir.Path() / name).c_str(), mode);
#endif
    };
    const auto create = [&](const char* name, int pages, int depth, bool metadata, bool bigEndian = false) {
        std::unique_ptr<TIFF, decltype(&TIFFClose)> image(openTiff(name, bigEndian ? "wb" : "wl"), TIFFClose);
        REQUIRE(image != nullptr);
        TIFF* tif = image.get();
        std::uint64_t exifOffset = 0;
        if (metadata) {
            TIFFCreateEXIFDirectory(tif);
            REQUIRE(TIFFSetField(tif, EXIFTAG_DATETIMEORIGINAL, "2026:12:08 12:34:56") == 1);
            REQUIRE(TIFFSetField(tif, EXIFTAG_PIXELXDIMENSION, std::uint32_t{2}) == 1);
            REQUIRE(TIFFWriteCustomDirectory(tif, &exifOffset) == 1);
            TIFFCreateDirectory(tif);
        }
        for (int i = 0; i < pages; ++i) {
            REQUIRE(TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, std::uint32_t{2}) == 1);
            REQUIRE(TIFFSetField(tif, TIFFTAG_IMAGELENGTH, std::uint32_t{1}) == 1);
            REQUIRE(TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, depth) == 1);
            REQUIRE(TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 1) == 1);
            REQUIRE(TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK) == 1);
            if (metadata) {
                REQUIRE(TIFFSetField(tif, TIFFTAG_MAKE, "Test Camera") == 1);
                REQUIRE(TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_BOTRIGHT) == 1);
                REQUIRE(TIFFSetField(tif, TIFFTAG_EXIFIFD, exifOffset) == 1);
            }
            std::uint16_t row[] = {123, 456};
            REQUIRE(TIFFWriteScanline(tif, row, 0, 0) == 1);
            REQUIRE(TIFFWriteDirectory(tif) == 1);
        }
    };
    create("multi.tiff", 2, 8, false);
    create("high.tiff", 1, 16, false);
    create("plain.tiff", 1, 8, false);
    create("meta.tiff", 1, 8, true, true);
    const std::string multi = dir.Utf8() + "/multi.tiff";
    const std::string highDepth = dir.Utf8() + "/high.tiff";
    const std::string plain = dir.Utf8() + "/plain.tiff";
    const std::string metadata = dir.Utf8() + "/meta.tiff";
    CHECK_EQ(yaiv_edit_can_overwrite_file(plain.c_str()), 1);
    for (const auto* protectedPath : {&multi, &highDepth, &metadata}) {
        CHECK_EQ(yaiv_edit_can_overwrite_file(protectedPath->c_str()), 0);
    }

    // The normal ABI receives decoded pixels separately from the original path.
    const std::string jpg = dir.Touch("pixels.jpg");
    yaiv_image* raw = nullptr;
    REQUIRE(yaiv_decode_file(jpg.c_str(), nullptr, &raw) == YAIV_OK);
    std::unique_ptr<yaiv_image, decltype(&yaiv_image_release)> source(raw, yaiv_image_release);
    raw = nullptr;
    REQUIRE(yaiv_decode_file(multi.c_str(), nullptr, &raw) == YAIV_OK);
    std::unique_ptr<yaiv_image, decltype(&yaiv_image_release)> firstPage(raw, yaiv_image_release);
    const yaiv_edit_params params = EditParams();
    yaiv_export_options options = ExportOptions(YAIV_EXPORT_TIFF);
    options.allow_overwrite = 1;
    options.keep_exif = 1;
    const auto save = [&](const std::string& from, const std::string& to) {
        return yaiv_edit_export_file(source.get(), from.c_str(), to.c_str(), &params, nullptr, 0, nullptr, 0,
                                     &options, nullptr);
    };

    for (const auto* protectedPath : {&multi, &highDepth, &metadata}) {
        const auto before = ReadBytes(*protectedPath);
        CHECK_EQ(save(*protectedPath, *protectedPath), YAIV_E_PROTECTED_SOURCE);
        CHECK_EQ(save(plain, *protectedPath), YAIV_E_PROTECTED_SOURCE);
        CHECK_EQ(yaiv_edit_export_resized_file(source.get(), protectedPath->c_str(), protectedPath->c_str(),
                                          1, 1, &options, nullptr), YAIV_E_PROTECTED_SOURCE);
        CHECK(ReadBytes(*protectedPath) == before);
    }
    CHECK_EQ(save(plain, plain), YAIV_OK);

    const auto firstPagePath = dir.Utf8() + "/first-page.tiff";
    REQUIRE(yaiv_edit_export_file(firstPage.get(), multi.c_str(), firstPagePath.c_str(), &params, nullptr, 0,
                                  nullptr, 0, &options, nullptr) == YAIV_OK);
    std::unique_ptr<TIFF, decltype(&TIFFClose)> page(openTiff("first-page.tiff", "r"), TIFFClose);
    REQUIRE(page != nullptr);
    CHECK_EQ(TIFFNumberOfDirectories(page.get()), 1u);
    std::uint32_t pageWidth = 0;
    REQUIRE(TIFFGetField(page.get(), TIFFTAG_IMAGEWIDTH, &pageWidth) == 1);
    CHECK_EQ(pageWidth, 2u);
    const auto out = dir.Utf8() + "/exported.tiff";
    REQUIRE(save(metadata, out) == YAIV_OK);
    std::unique_ptr<TIFF, decltype(&TIFFClose)> result(openTiff("exported.tiff", "r"), TIFFClose);
    REQUIRE(result != nullptr);
    CHECK_EQ(TIFFNumberOfDirectories(result.get()), 1u);
    std::vector<std::uint8_t> row(static_cast<std::size_t>(TIFFScanlineSize(result.get())));
    REQUIRE(!row.empty());
    CHECK_EQ(TIFFReadScanline(result.get(), row.data(), 0, 0), 1);
    char* make = nullptr;
    REQUIRE(TIFFGetField(result.get(), TIFFTAG_MAKE, &make) == 1);
    CHECK_EQ(std::string(make), std::string("Test Camera"));
    std::uint16_t orientation = 0;
    REQUIRE(TIFFGetField(result.get(), TIFFTAG_ORIENTATION, &orientation) == 1);
    CHECK_EQ(orientation, ORIENTATION_TOPLEFT);
    std::uint64_t exifOffset = 0;
    REQUIRE(TIFFGetField(result.get(), TIFFTAG_EXIFIFD, &exifOffset) == 1);
    REQUIRE(TIFFReadEXIFDirectory(result.get(), exifOffset) == 1);
    char* timestamp = nullptr;
    REQUIRE(TIFFGetField(result.get(), EXIFTAG_DATETIMEORIGINAL, &timestamp) == 1);
    CHECK_EQ(std::string(timestamp), std::string("2026:12:08 12:34:56"));
    std::uint32_t width = 0;
    REQUIRE(TIFFGetField(result.get(), EXIFTAG_PIXELXDIMENSION, &width) == 1);
    CHECK_EQ(width, 400u);
}
#endif

// ---- Phase 6: thumbnail gallery / card-copy workflow --------------------------------

namespace {

std::string BufferString(const std::function<yaiv_status(char*, int32_t, int32_t*)>& get) {
    int32_t required = 0;
    if (get(nullptr, 0, &required) != YAIV_E_BUFFER_TOO_SMALL || required <= 0) {
        return "<error>";
    }
    std::string buffer(static_cast<std::size_t>(required), '\0');
    if (get(buffer.data(), required, nullptr) != YAIV_OK) {
        return "<error>";
    }
    buffer.resize(static_cast<std::size_t>(required - 1));
    return buffer;
}

std::size_t CountRegularFiles(const std::filesystem::path& dir) {
    std::size_t n = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        n += e.is_regular_file() ? 1 : 0;
    }
    return n;
}

}  // namespace

TEST_CASE("abi phase 6: struct layouts mirrored by NativeMethods.cs, constants") {
    CHECK_EQ(sizeof(yaiv_gallery_entry), static_cast<std::size_t>(40));
    CHECK_EQ(offsetof(yaiv_gallery_entry, thumbnail_index), static_cast<std::size_t>(12));
    CHECK_EQ(offsetof(yaiv_gallery_entry, group_index), static_cast<std::size_t>(16));
    CHECK_EQ(offsetof(yaiv_gallery_entry, total_size), static_cast<std::size_t>(24));
    CHECK_EQ(offsetof(yaiv_gallery_entry, mtime_utc_ns), static_cast<std::size_t>(32));
    CHECK_EQ(sizeof(yaiv_gallery_group), static_cast<std::size_t>(16));
    CHECK_EQ(offsetof(yaiv_gallery_group, collapsed), static_cast<std::size_t>(12));
    CHECK_EQ(sizeof(yaiv_rename_item), static_cast<std::size_t>(40));
    CHECK_EQ(offsetof(yaiv_rename_item, utf8_path), static_cast<std::size_t>(8));
    CHECK_EQ(offsetof(yaiv_rename_item, utf8_companion_path), static_cast<std::size_t>(16));
    CHECK_EQ(offsetof(yaiv_rename_item, modified_local_seconds), static_cast<std::size_t>(24));
    CHECK_EQ(offsetof(yaiv_rename_item, width), static_cast<std::size_t>(32));
    CHECK_EQ(static_cast<int>(YAIV_SORT_FORMAT), 3);
    CHECK_EQ(static_cast<std::uint32_t>(YAIV_IMAGE_THUMB_CACHE), 512u);
    // Earlier layouts are untouched by Phase 6.
    CHECK_EQ(sizeof(yaiv_decode_options), static_cast<std::size_t>(64));
    CHECK_EQ(sizeof(yaiv_image_info), static_cast<std::size_t>(48));
    CHECK_EQ(sizeof(yaiv_edit_params), static_cast<std::size_t>(64));
    CHECK_EQ(yaiv_native_abi_version(), 3u);
}

TEST_CASE("abi phase 6: format sort, item meta from the scan, badges") {
    yaiv::test::ScopedTempDir dir("abi-p6-list");
    auto write = [&](const char* name, std::size_t bytes, std::int64_t unixSeconds) {
        const auto p = dir.Path() / name;
        std::ofstream(p, std::ios::binary) << std::string(bytes, 'x');
        std::error_code ec;
        std::filesystem::last_write_time(p, yaiv::core::UnixNsToFileTime(unixSeconds * 1'000'000'000), ec);
        return yaiv::core::PathToUtf8(p);
    };
    const std::string b = write("b.png", 30, 1'600'000'000);
    const std::string a = write("a.jpg", 20, 1'600'000'100);
    const std::string c = write("c.JPEG", 10, 1'600'000'200);
    yaiv_list* list = yaiv_list_create();
    REQUIRE(list != nullptr);
    REQUIRE(yaiv_list_open(list, dir.Utf8().c_str()) == YAIV_OK);
    CHECK_EQ(yaiv_list_set_sort(list, YAIV_SORT_FORMAT, 0), YAIV_OK);
    CHECK_EQ(GetPath(list, 0), a);
    CHECK_EQ(GetPath(list, 1), c);
    CHECK_EQ(GetPath(list, 2), b);
    yaiv_sort_key key = -1;
    int32_t desc = -1;
    CHECK_EQ(yaiv_list_get_sort(list, &key, &desc), YAIV_OK);
    CHECK_EQ(key, YAIV_SORT_FORMAT);
    CHECK_EQ(yaiv_list_set_sort(list, YAIV_SORT_FORMAT, 1), YAIV_OK);
    CHECK_EQ(GetPath(list, 0), b);
    CHECK_EQ(yaiv_list_set_sort(list, 4, 0), YAIV_E_INVALID_ARG);

    uint64_t size = 0;
    int64_t mtime = 0;
    CHECK_EQ(yaiv_list_get_item_meta(list, 0, &size, &mtime), YAIV_OK);
    CHECK_EQ(size, 30u);
    CHECK_EQ(mtime, 1'600'000'000LL * 1'000'000'000LL);
    CHECK_EQ(yaiv_list_get_item_meta(list, 2, &size, nullptr), YAIV_OK);
    CHECK_EQ(size, 10u);  // PNG, then JPG a / c ascending: c.JPEG last
    CHECK_EQ(yaiv_list_get_item_meta(list, 3, &size, &mtime), YAIV_E_INVALID_ARG);
    CHECK_EQ(size, 0u);
    CHECK_EQ(yaiv_list_get_item_meta(nullptr, 0, &size, &mtime), YAIV_E_INVALID_ARG);

    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_format_badge("D:\\x\\IMG.jpeg", p, n, r); }),
             std::string("JPG"));
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_format_badge("/x/a.NEF", p, n, r); }),
             std::string("NEF"));
    CHECK_EQ(yaiv_format_badge(nullptr, nullptr, 0, nullptr), YAIV_E_INVALID_ARG);
    yaiv_list_destroy(list);
}

TEST_CASE("abi phase 6: gallery cards and collapsible format groups") {
    yaiv::test::ScopedTempDir dir("abi-p6-gallery");
    for (const char* name : {"IMG_2.jpg", "IMG_10.jpg", "IMG_1.png", "IMG_3.JPEG"}) {
        dir.Touch(name);
    }
    yaiv_list* list = yaiv_list_create();
    REQUIRE(yaiv_list_open(list, dir.Utf8().c_str()) == YAIV_OK);
    yaiv_gallery* g = nullptr;
    REQUIRE(yaiv_gallery_build(list, YAIV_GALLERY_COMBINE_RAW_JPG, nullptr, &g) == YAIV_OK);
    CHECK_EQ(yaiv_gallery_entry_count(g), 4);
    CHECK_EQ(yaiv_gallery_group_count(g), 0);
    yaiv_gallery_entry entries[4]{};
    CHECK_EQ(yaiv_gallery_get_entries(g, 0, entries, 4, sizeof(yaiv_gallery_entry)), YAIV_OK);
    for (int i = 0; i < 4; ++i) {
        CHECK_EQ(entries[i].struct_size, static_cast<uint32_t>(sizeof(yaiv_gallery_entry)));
        CHECK_EQ(entries[i].primary_index, i);  // list order kept (natural name)
        CHECK_EQ(entries[i].companion_index, -1);
        CHECK_EQ(entries[i].thumbnail_index, i);
        CHECK_EQ(entries[i].group_index, -1);
        CHECK_EQ(entries[i].total_size, 1u);
    }
    CHECK_EQ(yaiv_gallery_get_entries(g, 2, entries, 3, sizeof(yaiv_gallery_entry)), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_gallery_get_entries(g, 0, entries, 1, 8), YAIV_E_INVALID_ARG);
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_gallery_get_badge(g, 0, p, n, r); }),
             std::string("PNG"));
    yaiv_gallery_destroy(g);

    REQUIRE(yaiv_gallery_build(list, YAIV_GALLERY_GROUP_BY_FORMAT, "png;nope", &g) == YAIV_OK);
    REQUIRE(yaiv_gallery_group_count(g) == 2);
    yaiv_gallery_group group{};
    CHECK_EQ(yaiv_gallery_get_group(g, 0, &group), YAIV_OK);
    CHECK_EQ(group.first_entry, 0);
    CHECK_EQ(group.entry_count, 3);
    CHECK_EQ(group.collapsed, 0);
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_gallery_get_group_key(g, 0, p, n, r); }),
             std::string("JPG"));
    CHECK_EQ(yaiv_gallery_get_group(g, 1, &group), YAIV_OK);
    CHECK_EQ(group.first_entry, 3);
    CHECK_EQ(group.entry_count, 1);
    CHECK_EQ(group.collapsed, 1);
    CHECK_EQ(yaiv_gallery_get_entries(g, 0, entries, 4, sizeof(yaiv_gallery_entry)), YAIV_OK);
    CHECK_EQ(GetPath(list, entries[0].primary_index), yaiv::core::PathToUtf8(dir.Path() / "IMG_2.jpg"));
    CHECK_EQ(entries[3].group_index, 1);
    CHECK_EQ(GetPath(list, entries[3].primary_index), yaiv::core::PathToUtf8(dir.Path() / "IMG_1.png"));
    CHECK_EQ(yaiv_gallery_get_group(g, 2, &group), YAIV_E_INVALID_ARG);
    yaiv_gallery_destroy(g);
    CHECK_EQ(yaiv_gallery_build(nullptr, 0, nullptr, &g), YAIV_E_INVALID_ARG);
    CHECK(g == nullptr);
    yaiv_gallery_destroy(nullptr);
    CHECK_EQ(yaiv_gallery_entry_count(nullptr), 0);
    yaiv_list_destroy(list);
}

TEST_CASE("abi phase 6: thumbnails — disk cache hit, removable check, clear, disabled cache") {
    yaiv::test::ScopedTempDir photos("abi-p6-photos");
    yaiv::test::ScopedTempDir cacheDir("abi-p6-thumbs");
    const std::string photo = photos.Touch("IMG_1.jpg");
    CHECK_EQ(yaiv_is_removable_drive(photo.c_str()), 0);  // always 0 off Windows
    CHECK_EQ(yaiv_is_removable_drive(nullptr), 0);

    REQUIRE(yaiv_thumb_cache_configure(1, cacheDir.Utf8().c_str(), 0, 30) == YAIV_OK);
    CHECK_EQ(BufferString([](char* p, int32_t n, int32_t* r) { return yaiv_thumb_cache_get_directory(p, n, r); }),
             cacheDir.Utf8());
    CHECK_EQ(yaiv_thumb_cache_clear(), YAIV_OK);

    yaiv_image* image = nullptr;
    REQUIRE(yaiv_decode_thumbnail(photo.c_str(), 200, 1, nullptr, &image) == YAIV_OK);
    yaiv_image_info info{};
    REQUIRE(yaiv_image_get_info(image, &info) == YAIV_OK);
    CHECK_EQ(info.width, 200u);
    CHECK_EQ(info.height, 150u);
    CHECK_EQ(info.source_width, 400u);
    CHECK_EQ(info.pixel_format, YAIV_PIXEL_BGRA8_PREMULTIPLIED);
    CHECK((info.flags & YAIV_IMAGE_THUMB_CACHE) == 0);
    CHECK((info.flags & YAIV_IMAGE_DOWNSCALED) != 0);
    std::vector<uint8_t> first(yaiv_image_get_pixels(image), yaiv_image_get_pixels(image) + info.pixels_size);
    yaiv_image_release(image);
    CHECK_EQ(CountRegularFiles(cacheDir.Path()), 1u);  // written into the cache folder only
    CHECK_EQ(CountRegularFiles(photos.Path()), 1u);    // nothing beside the photo

    uint64_t bytes = 0;
    uint32_t entries = 0;
    CHECK_EQ(yaiv_thumb_cache_stats(&bytes, &entries), YAIV_OK);
    CHECK_EQ(entries, 1u);
    CHECK(bytes > 0);

    image = nullptr;
    REQUIRE(yaiv_decode_thumbnail(photo.c_str(), 200, 1, nullptr, &image) == YAIV_OK);
    REQUIRE(yaiv_image_get_info(image, &info) == YAIV_OK);
    CHECK((info.flags & YAIV_IMAGE_THUMB_CACHE) != 0);  // served from disk
    CHECK((info.flags & YAIV_IMAGE_DOWNSCALED) != 0);
    CHECK_EQ(info.width, 200u);
    CHECK_EQ(info.source_height, 300u);
    std::vector<uint8_t> second(yaiv_image_get_pixels(image), yaiv_image_get_pixels(image) + info.pixels_size);
    CHECK(first == second);  // lossless block (transparent fake pixels)
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_image_get_format_name(image, p, n, r); }),
             std::string("FAKE"));
    yaiv_image_release(image);

    // Another edge is another key; use_disk_cache 0 never touches the cache.
    image = nullptr;
    REQUIRE(yaiv_decode_thumbnail(photo.c_str(), 100, 0, nullptr, &image) == YAIV_OK);
    REQUIRE(yaiv_image_get_info(image, &info) == YAIV_OK);
    CHECK((info.flags & YAIV_IMAGE_THUMB_CACHE) == 0);
    yaiv_image_release(image);
    CHECK_EQ(CountRegularFiles(cacheDir.Path()), 1u);

    // A modified photo misses (size / time are part of the key).
    std::ofstream(yaiv::core::PathFromUtf8(photo), std::ios::binary | std::ios::app) << "more";
    image = nullptr;
    REQUIRE(yaiv_decode_thumbnail(photo.c_str(), 200, 1, nullptr, &image) == YAIV_OK);
    REQUIRE(yaiv_image_get_info(image, &info) == YAIV_OK);
    CHECK((info.flags & YAIV_IMAGE_THUMB_CACHE) == 0);
    yaiv_image_release(image);
    CHECK_EQ(CountRegularFiles(cacheDir.Path()), 2u);

    CHECK_EQ(yaiv_thumb_cache_prune(), YAIV_OK);
    CHECK_EQ(yaiv_thumb_cache_clear(), YAIV_OK);
    CHECK_EQ(yaiv_thumb_cache_stats(&bytes, &entries), YAIV_OK);
    CHECK_EQ(entries, 0u);
    CHECK_EQ(bytes, 0u);
    CHECK_EQ(CountRegularFiles(cacheDir.Path()), 0u);

    // Errors and cancellation.
    int32_t cancel = 1;
    image = nullptr;
    CHECK_EQ(yaiv_decode_thumbnail(photo.c_str(), 200, 1, &cancel, &image), YAIV_E_CANCELLED);
    CHECK(image == nullptr);
    const std::string missing = yaiv::core::PathToUtf8(photos.Path() / "missing.jpg");
    CHECK_EQ(yaiv_decode_thumbnail(missing.c_str(), 200, 1, nullptr, &image), YAIV_E_NOT_FOUND);
    CHECK_EQ(yaiv_decode_thumbnail(nullptr, 200, 1, nullptr, &image), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_decode_thumbnail(photo.c_str(), 200, 1, nullptr, nullptr), YAIV_E_INVALID_ARG);

    // Disabled: decodes still work, nothing is written.
    REQUIRE(yaiv_thumb_cache_configure(0, cacheDir.Utf8().c_str(), 0, 0) == YAIV_OK);
    image = nullptr;
    REQUIRE(yaiv_decode_thumbnail(photo.c_str(), 200, 1, nullptr, &image) == YAIV_OK);
    yaiv_image_release(image);
    CHECK_EQ(CountRegularFiles(cacheDir.Path()), 0u);
}

TEST_CASE("abi phase 6: folder picker is Windows only") {
    char buffer[64];
    int32_t required = -1;
#if !defined(_WIN32)
    CHECK_EQ(yaiv_pick_folder(nullptr, "t", nullptr, buffer, 64, &required), YAIV_E_UNSUPPORTED);
    CHECK_EQ(required, 0);
#endif
    CHECK_EQ(yaiv_pick_folder(nullptr, "t", nullptr, nullptr, 0, &required), YAIV_E_INVALID_ARG);
    (void)buffer;
}

TEST_CASE("abi phase 6: batch rename session — plan, statuses, names, execute, conflicts") {
    yaiv::test::ScopedTempDir dir("abi-p6-rename");
    const std::string base = dir.Utf8() + "/";
    for (const char* name : {"IMG_1.jpg", "IMG_2.jpg", "IMG_3.ARW", "IMG_3.JPG"}) {
        std::ofstream(dir.Path() / name, std::ios::binary) << name;
    }
    const std::string p1 = base + "IMG_1.jpg";
    const std::string p2 = base + "IMG_2.jpg";
    const std::string raw = base + "IMG_3.ARW";
    const std::string jpg = base + "IMG_3.JPG";
    yaiv_rename_item items[3]{};
    const std::string* paths[3] = {&p1, &p2, &raw};
    for (int i = 0; i < 3; ++i) {
        items[i].struct_size = sizeof(yaiv_rename_item);
        items[i].utf8_path = paths[i]->c_str();
        items[i].modified_local_seconds = 1'709'210'096 + i;  // 2024-02-29 12:34:56 (+i s)
        items[i].width = 6000;
        items[i].height = 4000;
    }
    items[2].utf8_companion_path = jpg.c_str();

    yaiv_batch_rename* s = nullptr;
    REQUIRE(yaiv_batch_rename_create(items, 3, YAIV_RENAME_READ_METADATA, nullptr, &s) == YAIV_OK);
    int32_t ok = -1;
    int32_t conflicts = -1;
    int32_t offset = 0;
    CHECK_EQ(yaiv_batch_rename_plan(s, "bad{oops}", &ok, &conflicts, &offset), YAIV_E_INVALID_ARG);
    CHECK_EQ(offset, 3);
    yaiv_rename_status status = -1;
    CHECK_EQ(yaiv_batch_rename_get_status(s, 0, &status), YAIV_E_INVALID_ARG);  // not planned yet

    CHECK_EQ(yaiv_batch_rename_plan(s, "same", &ok, &conflicts, &offset), YAIV_OK);
    CHECK_EQ(ok, 0);
    CHECK_EQ(conflicts, 3);  // same.jpg twice, and the pair's same.JPG is the same name (case-insensitive)
    CHECK_EQ(yaiv_batch_rename_get_status(s, 0, &status), YAIV_OK);
    CHECK_EQ(status, YAIV_RENAME_DUPLICATE_IN_BATCH);
    CHECK_EQ(yaiv_batch_rename_execute(s, nullptr), YAIV_E_FILE_EXISTS);
    CHECK(std::filesystem::exists(dir.Path() / "IMG_1.jpg"));

    // Reversed sequence: IMG_1 <-> IMG_2 swap (a cycle) and the pair -> IMG_0.
    CHECK_EQ(yaiv_batch_rename_plan(s, "IMG_{seq:digits=1,start=2,step=-1}", &ok, &conflicts, &offset), YAIV_OK);
    CHECK_EQ(ok, 3);
    CHECK_EQ(conflicts, 0);
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_batch_rename_get_new_name(s, 2, 0, p, n, r); }),
             std::string("IMG_0.ARW"));
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_batch_rename_get_new_name(s, 2, 1, p, n, r); }),
             std::string("IMG_0.JPG"));
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_batch_rename_get_new_name(s, 0, 0, p, n, r); }),
             std::string("IMG_2.jpg"));
    // Date / resolution capsules use the supplied facts.
    CHECK_EQ(yaiv_batch_rename_plan(s, "{date:YYYYMMDD}_{time:HHmmss}_{res}", &ok, &conflicts, &offset), YAIV_OK);
    CHECK_EQ(BufferString([&](char* p, int32_t n, int32_t* r) { return yaiv_batch_rename_get_new_name(s, 1, 0, p, n, r); }),
             std::string("20240229_123457_6000x4000.jpg"));
    CHECK_EQ(yaiv_batch_rename_plan(s, "IMG_{seq:digits=1,start=2,step=-1}", &ok, &conflicts, &offset), YAIV_OK);
    int32_t renamed = -1;
    CHECK_EQ(yaiv_batch_rename_execute(s, &renamed), YAIV_OK);
    CHECK_EQ(renamed, 4);
    auto read = [&](const char* name) {
        std::ifstream in(dir.Path() / name, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    CHECK_EQ(read("IMG_2.jpg"), std::string("IMG_1.jpg"));
    CHECK_EQ(read("IMG_1.jpg"), std::string("IMG_2.jpg"));
    CHECK_EQ(read("IMG_0.ARW"), std::string("IMG_3.ARW"));
    CHECK_EQ(read("IMG_0.JPG"), std::string("IMG_3.JPG"));
    CHECK_EQ(CountRegularFiles(dir.Path()), 4u);  // no temporary left
    yaiv_batch_rename_destroy(s);

    // A file appearing after planning is caught by execute (fresh listing).
    yaiv_rename_item one{};
    one.struct_size = sizeof(yaiv_rename_item);
    const std::string p0 = base + "IMG_0.ARW";
    one.utf8_path = p0.c_str();
    one.modified_local_seconds = INT64_MIN;
    REQUIRE(yaiv_batch_rename_create(&one, 1, 0, nullptr, &s) == YAIV_OK);
    CHECK_EQ(yaiv_batch_rename_plan(s, "late", &ok, &conflicts, nullptr), YAIV_OK);
    CHECK_EQ(ok, 1);
    std::ofstream(dir.Path() / "LATE.arw") << "x";
    CHECK_EQ(yaiv_batch_rename_execute(s, &renamed), YAIV_E_FILE_EXISTS);
    CHECK(std::filesystem::exists(dir.Path() / "IMG_0.ARW"));
    yaiv_batch_rename_destroy(s);

    int32_t cancel = 1;
    CHECK_EQ(yaiv_batch_rename_create(&one, 1, 0, &cancel, &s), YAIV_E_CANCELLED);
    yaiv_rename_item broken = one;
    broken.struct_size = 8;
    CHECK_EQ(yaiv_batch_rename_create(&broken, 1, 0, nullptr, &s), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_batch_rename_create(nullptr, 1, 0, nullptr, &s), YAIV_E_INVALID_ARG);
    CHECK_EQ(yaiv_batch_rename_execute(nullptr, nullptr), YAIV_E_INVALID_ARG);
    yaiv_batch_rename_destroy(nullptr);
}

YAIV_TEST_MAIN()
