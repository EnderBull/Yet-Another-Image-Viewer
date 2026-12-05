// SPDX-License-Identifier: GPL-3.0-or-later
// Exercises the platform-neutral C ABI of Yaiv.Native (native_abi.cpp) with a
// fake decoder, so the exact surface used by C# P/Invoke is tested on Linux.
// The Windows WIC decoder itself is NOT covered here.
#include <algorithm>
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

YAIV_TEST_MAIN()
