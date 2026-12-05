// SPDX-License-Identifier: GPL-3.0-or-later
// Exercises the platform-neutral C ABI of Yaiv.Native (native_abi.cpp) with a
// fake decoder, so the exact surface used by C# P/Invoke is tested on Linux.
// The Windows WIC decoder itself is NOT covered here.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "platform_decoders.h"
#include "test_harness.h"
#include "test_temp_dir.h"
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

}  // namespace

void RegisterPlatformDecoders(core::DecoderRegistry& registry) {
    registry.Register(std::make_shared<FakeRasterDecoder>());
}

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
    CHECK_EQ(yaiv_native_abi_version(), 2u);
    CHECK_EQ(std::string(yaiv_status_message(YAIV_E_PENDING)), std::string("not decoded yet"));
    CHECK(std::strlen(yaiv_native_version_string()) > 0);
    CHECK_EQ(std::string(yaiv_status_message(YAIV_E_UNSUPPORTED)), std::string("unsupported format"));
    CHECK(yaiv_status_message(12345) != nullptr);

    CHECK(yaiv_natural_compare("IMG_2.jpg", "IMG_10.jpg") < 0);
    CHECK(yaiv_natural_compare("照片10", "照片2") > 0);
    CHECK_EQ(yaiv_natural_compare(nullptr, nullptr), 0);
    CHECK(yaiv_natural_compare(nullptr, "a") < 0);

    CHECK_EQ(std::string(yaiv_supported_extensions()), std::string("jpeg;jpg;png"));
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

YAIV_TEST_MAIN()
