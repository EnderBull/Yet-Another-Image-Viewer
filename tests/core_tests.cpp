// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for Yaiv.Core (natural sort, extension filter, image list /
// navigation state machine, directory scan, viewport math, frame buffers,
// decoder registry).
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "test_harness.h"
#include "test_temp_dir.h"
#include "yaiv/core/decoder_registry.h"
#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_list.h"
#include "yaiv/core/natural_sort.h"
#include "yaiv/core/utf8.h"
#include "yaiv/core/viewport.h"

using namespace yaiv::core;

namespace {

int Sign(int v) {
    return (v > 0) - (v < 0);
}

}  // namespace

// ---------------------------------------------------------------- UTF-8 --

TEST_CASE("utf8: decodes multi-byte sequences and recovers from invalid bytes") {
    const std::string text = "A\xC3\xA9\xE7\x85\xA7\xF0\x9F\x93\xB7";  // A é 照 📷
    std::size_t pos = 0;
    CHECK_EQ(DecodeUtf8(text, pos), U'A');
    CHECK_EQ(DecodeUtf8(text, pos), U'\u00E9');
    CHECK_EQ(DecodeUtf8(text, pos), U'\u7167');
    CHECK_EQ(DecodeUtf8(text, pos), U'\U0001F4F7');
    CHECK_EQ(pos, text.size());

    const std::string bad = "\xFF\xC3";  // invalid lead byte, truncated sequence
    pos = 0;
    CHECK_EQ(DecodeUtf8(bad, pos), kReplacementChar);
    CHECK_EQ(pos, 1u);
    CHECK_EQ(DecodeUtf8(bad, pos), kReplacementChar);
    CHECK_EQ(pos, 2u);

    const std::string overlong = "\xC0\xAF";
    pos = 0;
    CHECK_EQ(DecodeUtf8(overlong, pos), kReplacementChar);
}

TEST_CASE("utf8: simple case folding") {
    CHECK_EQ(SimpleCaseFold(U'A'), U'a');
    CHECK_EQ(SimpleCaseFold(U'\u00C9'), U'\u00E9');  // É -> é
    CHECK_EQ(SimpleCaseFold(U'\u00D7'), U'\u00D7');  // × unchanged
    CHECK_EQ(SimpleCaseFold(U'\u0141'), U'\u0142');  // Ł -> ł
    CHECK_EQ(SimpleCaseFold(U'\u0394'), U'\u03B4');  // Δ -> δ
    CHECK_EQ(SimpleCaseFold(U'\u0416'), U'\u0436');  // Ж -> ж
    CHECK_EQ(SimpleCaseFold(U'\uFF21'), U'\uFF41');  // Ａ -> ａ
    CHECK_EQ(SimpleCaseFold(U'\u7167'), U'\u7167');  // 照 unchanged
}

TEST_CASE("utf8: path round trip keeps non-ASCII names") {
    const std::string name = "照片 IMG_01 é.jpg";
    CHECK_EQ(PathToUtf8(PathFromUtf8(name)), name);
}

// --------------------------------------------------------- natural sort --

TEST_CASE("natural sort: numbers compare by value (Explorer style)") {
    CHECK(NaturalCompare("IMG_2.jpg", "IMG_10.jpg") < 0);
    CHECK(NaturalCompare("IMG_10.jpg", "IMG_2.jpg") > 0);
    CHECK(NaturalCompare("IMG_9.jpg", "IMG_10.jpg") < 0);
    CHECK(NaturalCompare("IMG_10.jpg", "IMG_100.jpg") < 0);
    CHECK(NaturalCompare("frame2_part10", "frame2_part9") > 0);
    CHECK(NaturalCompare("002", "3") < 0);
    CHECK(NaturalCompare("0", "00") < 0);
}

TEST_CASE("natural sort: arbitrarily long digit runs do not overflow") {
    CHECK(NaturalCompare("f99999999999999999999999999", "f100000000000000000000000000") < 0);
    CHECK(NaturalCompare("f123456789012345678901234567890", "f123456789012345678901234567891") < 0);
}

TEST_CASE("natural sort: case-insensitive with deterministic tie-break") {
    CHECK(NaturalCompare("img_2.JPG", "IMG_3.jpg") < 0);
    CHECK(NaturalCompare("Apple", "banana") < 0);
    CHECK(NaturalCompare("ÉTÉ", "été") != 0);                     // distinct strings never compare equal
    CHECK_EQ(Sign(NaturalCompare("ÉTÉ", "été")), -Sign(NaturalCompare("été", "ÉTÉ")));
    CHECK(NaturalCompare("été2", "ÉTÉ10") < 0);                   // folding before numeric compare
    CHECK_EQ(NaturalCompare("same.png", "same.png"), 0);
}

TEST_CASE("natural sort: leading zeros only break ties") {
    CHECK(NaturalCompare("IMG_2.jpg", "IMG_0002.jpg") < 0);
    CHECK(NaturalCompare("IMG_0002.jpg", "IMG_3.jpg") < 0);
    CHECK(NaturalCompare("IMG_0002.jpg", "IMG_2.jpg") > 0);
}

TEST_CASE("natural sort: punctuation < digits < letters, prefix first") {
    CHECK(NaturalCompare("a.jpg", "a1.jpg") < 0);
    CHECK(NaturalCompare("a_1.jpg", "a1.jpg") < 0);
    CHECK(NaturalCompare("a1.jpg", "alpha.jpg") < 0);
    CHECK(NaturalCompare("IMG-3.jpg", "IMG_1.jpg") < 0);
    CHECK(NaturalCompare("photo", "photo1") < 0);
    CHECK(NaturalCompare("photo 2", "photo2") < 0);
}

TEST_CASE("natural sort: UTF-8 (CJK and full-width digits)") {
    CHECK(NaturalCompare("照片2.png", "照片10.png") < 0);
    CHECK(NaturalCompare("图２.png", "图１０.png") < 0);   // full-width digits
    CHECK(NaturalCompare("图２.png", "图10.png") < 0);    // mixed widths compare by value
    CHECK(NaturalCompare("Zeta.png", "照片.png") < 0);    // Latin before CJK
    CHECK(NaturalCompare("照片、1", "照片1") < 0);        // CJK punctuation before digits
}

TEST_CASE("natural sort: sorts a realistic folder like Explorer and is a strict weak order") {
    std::vector<std::string> names = {
        "IMG_10.jpg", "照片10.png", "IMG_2.jpg", "img_1.JPG", "Zeta.png",    "IMG_100.jpg", "a1.jpg",
        "IMG_9.jpg",  "a.jpg",      "照片2.png", "alpha.png", "IMG_0002.jpg", "a_1.jpg",     "IMG-3.jpg",
    };
    const std::vector<std::string> expected = {
        "a.jpg",     "a_1.jpg",    "a1.jpg",    "alpha.png",   "IMG-3.jpg", "img_1.JPG", "IMG_2.jpg",
        "IMG_0002.jpg", "IMG_9.jpg", "IMG_10.jpg", "IMG_100.jpg", "Zeta.png", "照片2.png", "照片10.png",
    };
    std::vector<std::string> sorted = names;
    std::sort(sorted.begin(), sorted.end(), NaturalLess{});
    CHECK(sorted == expected);

    // Antisymmetry + transitivity over every pair / triple.
    for (const auto& a : names) {
        CHECK_EQ(NaturalCompare(a, a), 0);
        for (const auto& b : names) {
            CHECK_EQ(Sign(NaturalCompare(a, b)), -Sign(NaturalCompare(b, a)));
            for (const auto& c : names) {
                if (NaturalCompare(a, b) < 0 && NaturalCompare(b, c) < 0) {
                    CHECK(NaturalCompare(a, c) < 0);
                }
            }
        }
    }
}

// ----------------------------------------------------- extension filter --

TEST_CASE("extension filter: extraction and matching") {
    CHECK_EQ(ExtractExtension("C:\\photos.2024\\IMG.JPG"), std::string("jpg"));
    CHECK_EQ(ExtractExtension("/home/u/a.b/c.TiFf"), std::string("tiff"));
    CHECK_EQ(ExtractExtension("README"), std::string(""));
    CHECK_EQ(ExtractExtension(".hidden"), std::string(""));
    CHECK_EQ(ExtractExtension("trailingdot."), std::string(""));
    CHECK_EQ(std::string(FileNamePart("C:\\a\\b/c.png")), std::string("c.png"));

    const ExtensionFilter filter = ExtensionFilter::Phase1Defaults();
    for (const char* p : {"a.jpg", "b.JPEG", "c.png", "d.webp", "e.bmp", "f.gif", "g.tif", "h.TIFF", "照片.Jpg"}) {
        CHECK(filter.Matches(p));
    }
    for (const char* p : {"a.txt", "b.heic", "c.cr3", "noext", "d.jpg.part"}) {
        CHECK(!filter.Matches(p));
    }

    ExtensionFilter custom;
    custom.Add(".CR3");
    custom.Add("cr3");
    custom.Add("NEF");
    CHECK_EQ(custom.Extensions().size(), 2u);
    CHECK(custom.ContainsExtension(".nef"));
    CHECK(custom.Matches("DSC_0001.NEF"));
}

// ------------------------------------------------- image list / nav FSM --

TEST_CASE("image list: assign filters, sorts naturally and dedupes") {
    const ExtensionFilter filter = ExtensionFilter::Phase1Defaults();
    ImageList list;
    CHECK(list.Empty());
    CHECK_EQ(list.CurrentIndex(), ImageList::npos);
    CHECK(list.Current() == nullptr);

    list.Assign({"/d/IMG_10.jpg", "/d/notes.txt", "/d/IMG_2.jpg", "/d/IMG_1.png", "/d/IMG_2.jpg"}, &filter);
    REQUIRE(list.Size() == 3);
    CHECK_EQ(list.PathAt(0), std::string("/d/IMG_1.png"));
    CHECK_EQ(list.PathAt(1), std::string("/d/IMG_2.jpg"));
    CHECK_EQ(list.PathAt(2), std::string("/d/IMG_10.jpg"));
    CHECK_EQ(list.CurrentIndex(), 0u);
}

TEST_CASE("image list: navigation stops at the boundaries by default") {
    ImageList list;
    list.Assign({"a1.jpg", "a2.jpg", "a3.jpg"});
    CHECK_EQ(list.Policy(), BoundaryPolicy::Stop);
    CHECK_EQ(list.Navigate(NavCommand::Previous), NavResult::AtStart);
    CHECK_EQ(list.CurrentIndex(), 0u);
    CHECK_EQ(list.Navigate(NavCommand::Next), NavResult::Moved);
    CHECK_EQ(list.Navigate(NavCommand::Next), NavResult::Moved);
    CHECK_EQ(list.CurrentIndex(), 2u);
    CHECK_EQ(list.Navigate(NavCommand::Next), NavResult::AtEnd);
    CHECK_EQ(list.CurrentIndex(), 2u);
    CHECK_EQ(list.Navigate(NavCommand::First), NavResult::Moved);
    CHECK_EQ(list.CurrentIndex(), 0u);
    CHECK_EQ(list.Navigate(NavCommand::First), NavResult::AtStart);
    CHECK_EQ(list.Navigate(NavCommand::Last), NavResult::Moved);
    CHECK_EQ(list.Navigate(NavCommand::Last), NavResult::AtEnd);
    CHECK_EQ(list.Navigate(static_cast<NavCommand>(42)), NavResult::AtEnd);  // unknown command is a no-op
    CHECK_EQ(list.CurrentIndex(), 2u);
}

TEST_CASE("image list: wrap policy, single image and empty list") {
    ImageList list;
    list.SetPolicy(BoundaryPolicy::Wrap);
    list.Assign({"1.jpg", "2.jpg", "3.jpg"});
    CHECK_EQ(list.Navigate(NavCommand::Previous), NavResult::Moved);
    CHECK_EQ(list.CurrentIndex(), 2u);
    CHECK_EQ(list.Navigate(NavCommand::Next), NavResult::Moved);
    CHECK_EQ(list.CurrentIndex(), 0u);

    list.Assign({"only.jpg"});
    CHECK_EQ(list.Navigate(NavCommand::Next), NavResult::AtEnd);  // no self-wrap
    CHECK_EQ(list.Navigate(NavCommand::Previous), NavResult::AtStart);

    list.Assign({});
    CHECK_EQ(list.Navigate(NavCommand::Next), NavResult::Empty);
    CHECK_EQ(list.CurrentIndex(), ImageList::npos);
    CHECK(!list.Select(0));
}

TEST_CASE("image list: select by path is case- and separator-insensitive") {
    ImageList list;
    list.Assign({"C:\\Photos\\IMG_2.jpg", "C:\\Photos\\IMG_10.jpg", "C:\\Photos\\照片.png"});
    CHECK(list.SelectPath("C:\\Photos\\IMG_10.jpg"));
    CHECK_EQ(list.CurrentIndex(), 1u);
    CHECK(list.SelectPath("c:/photos/img_2.JPG"));
    CHECK_EQ(list.CurrentIndex(), 0u);
    CHECK(list.SelectPath("C:/Photos/照片.PNG"));
    CHECK_EQ(list.CurrentIndex(), 2u);
    CHECK(!list.SelectPath("C:/Photos/missing.jpg"));
    CHECK_EQ(list.CurrentIndex(), 2u);
}

// ------------------------------------------------------ directory scan --

TEST_CASE("directory scan: file target selects the file, folder target lists images") {
    yaiv::test::ScopedTempDir dir("scan");
    const std::string img10 = dir.Touch("IMG_10.jpg");
    const std::string img2 = dir.Touch("IMG_2.JPG");
    const std::string cjk = dir.Touch("照片1.png");
    dir.Touch("notes.txt");
    dir.MakeDir("folder.jpg");  // directories with image-like names are skipped
    const ExtensionFilter filter = ExtensionFilter::Phase1Defaults();

    ScanResult fileScan = ScanImageTarget(img10, filter);
    CHECK_EQ(fileScan.status, ScanStatus::Ok);
    CHECK_EQ(fileScan.files.size(), 3u);
    CHECK_EQ(fileScan.selectedPath, img10);

    ImageList list;
    list.Assign(fileScan.files, &filter);
    CHECK(list.SelectPath(fileScan.selectedPath));
    REQUIRE(list.Size() == 3);
    CHECK_EQ(list.PathAt(0), img2);
    CHECK_EQ(list.PathAt(1), img10);
    CHECK_EQ(list.PathAt(2), cjk);
    CHECK_EQ(list.CurrentIndex(), 1u);

    ScanResult folderScan = ScanImageTarget(dir.Utf8(), filter);
    CHECK_EQ(folderScan.status, ScanStatus::Ok);
    CHECK_EQ(folderScan.files.size(), 3u);
    CHECK(folderScan.selectedPath.empty());
}

TEST_CASE("directory scan: error statuses") {
    yaiv::test::ScopedTempDir dir("scan-errors");
    const ExtensionFilter filter = ExtensionFilter::Phase1Defaults();
    const std::string txt = dir.Touch("readme.txt");
    const std::string emptyDir = dir.MakeDir("empty");

    CHECK_EQ(ScanImageTarget(dir.Utf8() + "/does-not-exist.jpg", filter).status, ScanStatus::NotFound);
    CHECK_EQ(ScanImageTarget(txt, filter).status, ScanStatus::Unsupported);
    CHECK_EQ(ScanImageTarget(emptyDir, filter).status, ScanStatus::Empty);
}

// ------------------------------------------------------------ viewport --

TEST_CASE("viewport: fit scales down large images and centres them") {
    Viewport vp;
    vp.SetViewSize(1000, 800);
    vp.SetImageSize(4000, 3000);
    const ViewportState& s = vp.State();
    CHECK_NEAR(s.scale, 0.25, 1e-12);
    CHECK_NEAR(s.offsetX, 0.0, 1e-9);
    CHECK_NEAR(s.offsetY, 25.0, 1e-9);
    CHECK_EQ(s.mode, ZoomMode::Fit);
    CHECK(!vp.CanPan());
}

TEST_CASE("viewport: fit never upscales small images unless allowed") {
    Viewport vp;
    vp.SetViewSize(1000, 800);
    vp.SetImageSize(200, 100);
    CHECK_NEAR(vp.State().scale, 1.0, 1e-12);
    CHECK_NEAR(vp.State().offsetX, 400.0, 1e-9);
    CHECK_NEAR(vp.State().offsetY, 350.0, 1e-9);
    vp.ToggleFitActual(10, 10);  // fit == 100 %: nothing to toggle
    CHECK_EQ(vp.State().mode, ZoomMode::Fit);
    CHECK_NEAR(vp.State().scale, 1.0, 1e-12);

    ViewportLimits limits;
    limits.upscaleOnFit = true;
    Viewport up(ViewportState{}, limits);
    up.SetViewSize(1000, 800);
    up.SetImageSize(200, 100);
    CHECK_NEAR(up.State().scale, 5.0, 1e-12);
}

TEST_CASE("viewport: zoom keeps the image point under the mouse pointer") {
    Viewport vp;
    vp.SetViewSize(1000, 800);
    vp.SetImageSize(4000, 3000);
    const Point before = vp.ViewToImage(300, 400);
    CHECK_NEAR(before.x, 1200.0, 1e-9);
    CHECK_NEAR(before.y, 1500.0, 1e-9);

    vp.ZoomTo(0.5, 300, 400);
    CHECK_EQ(vp.State().mode, ZoomMode::Custom);
    CHECK_NEAR(vp.State().scale, 0.5, 1e-12);
    CHECK_NEAR(vp.State().offsetX, -300.0, 1e-9);
    CHECK_NEAR(vp.State().offsetY, -350.0, 1e-9);
    const Point after = vp.ViewToImage(300, 400);
    CHECK_NEAR(after.x, before.x, 1e-9);
    CHECK_NEAR(after.y, before.y, 1e-9);

    // A sequence of smooth zoom steps around one anchor stays anchored.
    const Point anchorImage = vp.ViewToImage(640, 210);
    for (double s : {0.6, 0.83, 1.3, 2.7, 4.0, 3.1, 1.7}) {
        vp.ZoomTo(s, 640, 210);
        const Point p = vp.ViewToImage(640, 210);
        CHECK_NEAR(p.x, anchorImage.x, 1e-6);
        CHECK_NEAR(p.y, anchorImage.y, 1e-6);
    }
    CHECK(vp.CanPan());
}

TEST_CASE("viewport: 100% anchored at the double-click point, pixel snapped, toggles back to fit") {
    Viewport vp;
    vp.SetViewSize(1000, 800);
    vp.SetImageSize(4000, 3000);
    vp.ToggleFitActual(500.3, 400.7);
    const ViewportState& s = vp.State();
    CHECK_EQ(s.mode, ZoomMode::ActualSize);
    CHECK_NEAR(s.scale, 1.0, 1e-12);
    CHECK_NEAR(s.offsetX, std::round(s.offsetX), 1e-12);
    CHECK_NEAR(s.offsetY, std::round(s.offsetY), 1e-12);
    CHECK_NEAR(s.offsetX, -1501.0, 1e-9);  // 500.3 - 2001.2 = -1500.9 -> -1501
    CHECK_NEAR(s.offsetY, -1102.0, 1e-9);  // 400.7 - 1502.8 = -1102.1 -> -1102

    vp.ToggleFitActual(0, 0);
    CHECK_EQ(vp.State().mode, ZoomMode::Fit);
    CHECK_NEAR(vp.State().scale, 0.25, 1e-12);
}

TEST_CASE("viewport: panning is clamped to the image edges") {
    Viewport vp;
    vp.SetViewSize(1000, 800);
    vp.SetImageSize(4000, 3000);
    vp.ActualSize(500, 400);
    vp.Pan(1e6, 1e6);
    CHECK_NEAR(vp.State().offsetX, 0.0, 1e-9);
    CHECK_NEAR(vp.State().offsetY, 0.0, 1e-9);
    vp.Pan(-1e7, -1e7);
    CHECK_NEAR(vp.State().offsetX, -3000.0, 1e-9);
    CHECK_NEAR(vp.State().offsetY, -2200.0, 1e-9);
    vp.Pan(250, 0);
    CHECK_NEAR(vp.State().offsetX, -2750.0, 1e-9);
}

TEST_CASE("viewport: resize re-fits in fit mode, keeps the centre otherwise") {
    Viewport vp;
    vp.SetViewSize(1000, 800);
    vp.SetImageSize(4000, 3000);
    vp.SetViewSize(2000, 1600);
    CHECK_NEAR(vp.State().scale, 0.5, 1e-12);
    CHECK_EQ(vp.State().mode, ZoomMode::Fit);

    vp.SetViewSize(1000, 800);
    vp.ZoomTo(0.5, 300, 400);
    const Point centre = vp.ViewToImage(500, 400);
    CHECK_NEAR(centre.x, 1600.0, 1e-9);
    CHECK_NEAR(centre.y, 1500.0, 1e-9);
    vp.SetViewSize(800, 600);
    const Point newCentre = vp.ViewToImage(400, 300);
    CHECK_NEAR(newCentre.x, 1600.0, 1e-9);
    CHECK_NEAR(newCentre.y, 1500.0, 1e-9);
    CHECK_NEAR(vp.State().scale, 0.5, 1e-12);
}

TEST_CASE("viewport: wheel target snaps to 100% / fit and clamps") {
    Viewport vp;
    vp.SetViewSize(1000, 800);
    vp.SetImageSize(4000, 3000);  // fit = 0.25
    CHECK_NEAR(vp.WheelTargetScale(0.25, 120), 0.3125, 1e-12);
    CHECK_NEAR(vp.WheelTargetScale(0.9, 120), 1.0, 1e-12);   // crosses 100 %
    CHECK_NEAR(vp.WheelTargetScale(1.1, -120), 1.0, 1e-12);  // crosses 100 % downwards
    CHECK_NEAR(vp.WheelTargetScale(1.0, 120), 1.25, 1e-12);  // starting at a snap point leaves it
    CHECK_NEAR(vp.WheelTargetScale(0.3, -240), 0.25, 1e-12); // crosses fit
    CHECK_NEAR(vp.WheelTargetScale(64.0, 120), 64.0, 1e-12); // max
    CHECK_NEAR(vp.WheelTargetScale(vp.MinScale(), -120), vp.MinScale(), 1e-12);
    CHECK_NEAR(vp.MinScale(), 0.0625, 1e-12);
    CHECK_NEAR(vp.WheelTargetScale(0.5, 0), 0.5, 1e-12);
    CHECK_NEAR(vp.WheelTargetScale(2.0, 12), 2.0 * std::pow(1.25, 0.1), 1e-12);  // precision touchpad
}

TEST_CASE("viewport: degenerate sizes are harmless") {
    Viewport vp;
    vp.SetImageSize(4000, 3000);  // no view yet
    CHECK(!vp.HasContent());
    vp.ZoomTo(2.0, 0, 0);
    vp.Pan(10, 10);
    CHECK_NEAR(vp.State().scale, 1.0, 1e-12);
    vp.SetViewSize(1000, 800);  // first layout pass fits
    CHECK_NEAR(vp.State().scale, 0.25, 1e-12);
    vp.ZoomTo(std::nan(""), 0, 0);
    CHECK_NEAR(vp.State().scale, 0.25, 1e-12);
}

// -------------------------------------------------------- frame buffer --

namespace {

FrameBuffer MakeIdBuffer(std::uint32_t w, std::uint32_t h) {
    FrameBuffer fb = FrameBuffer::Allocate(w, h, PixelFormat::Bgra8Premultiplied);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::byte* px = fb.Row(y) + x * 4;
            px[0] = static_cast<std::byte>(y * w + x);
            px[1] = px[2] = px[3] = std::byte{0};
        }
    }
    return fb;
}

std::vector<int> Ids(const FrameBuffer& fb) {
    std::vector<int> ids;
    for (std::uint32_t y = 0; y < fb.Height(); ++y) {
        for (std::uint32_t x = 0; x < fb.Width(); ++x) {
            ids.push_back(static_cast<int>(fb.Row(y)[x * 4]));
        }
    }
    return ids;
}

}  // namespace

TEST_CASE("frame buffer: allocation and overflow guards") {
    FrameBuffer fb = FrameBuffer::Allocate(3, 2, PixelFormat::Bgra8Premultiplied);
    CHECK(fb.Valid());
    CHECK_EQ(fb.Stride(), 12u);
    CHECK_EQ(fb.SizeBytes(), 24u);
    FrameBuffer hdr = FrameBuffer::Allocate(3, 2, PixelFormat::Rgba16FloatPremultiplied);
    CHECK_EQ(hdr.Stride(), 24u);
    CHECK(!FrameBuffer::Allocate(0, 10, PixelFormat::Bgra8Premultiplied).Valid());
    CHECK(!FrameBuffer::Allocate(10, 10, PixelFormat::Unknown).Valid());
    CHECK(!FrameBuffer::Allocate(0xFFFFFFFFu, 1, PixelFormat::Rgba16FloatPremultiplied).Valid());  // stride overflow
}

TEST_CASE("frame buffer: EXIF orientation 1..8") {
    const FrameBuffer src = MakeIdBuffer(3, 2);  // 0 1 2 / 3 4 5
    CHECK(!ApplyExifOrientation(src, 1).Valid());
    CHECK(!ApplyExifOrientation(src, 0).Valid());
    CHECK(!ApplyExifOrientation(src, 9).Valid());

    struct Expect {
        int orientation;
        std::uint32_t w, h;
        std::vector<int> ids;
    };
    const Expect cases[] = {
        {2, 3, 2, {2, 1, 0, 5, 4, 3}},
        {3, 3, 2, {5, 4, 3, 2, 1, 0}},
        {4, 3, 2, {3, 4, 5, 0, 1, 2}},
        {5, 2, 3, {0, 3, 1, 4, 2, 5}},
        {6, 2, 3, {3, 0, 4, 1, 5, 2}},
        {7, 2, 3, {5, 2, 4, 1, 3, 0}},
        {8, 2, 3, {2, 5, 1, 4, 0, 3}},
    };
    for (const Expect& e : cases) {
        const FrameBuffer out = ApplyExifOrientation(src, e.orientation);
        REQUIRE(out.Valid());
        CHECK_EQ(out.Width(), e.w);
        CHECK_EQ(out.Height(), e.h);
        CHECK(Ids(out) == e.ids);
    }
    // Rotating CW then CCW is the identity.
    const FrameBuffer cw = ApplyExifOrientation(src, 6);
    const FrameBuffer back = ApplyExifOrientation(cw, 8);
    CHECK(Ids(back) == Ids(src));
}

// ---------------------------------------------------- decoder registry --

namespace {

class FakeDecoder final : public IImageDecoder {
public:
    FakeDecoder(std::string name, std::vector<std::string> exts, int priority, DecodeStatus status)
        : name_(std::move(name)), exts_(std::move(exts)), priority_(priority), status_(status) {}
    std::string_view Name() const noexcept override { return name_; }
    std::vector<std::string> Extensions() const override { return exts_; }
    int Priority() const noexcept override { return priority_; }
    DecodeResult Decode(std::string_view, const DecodeRequest&) override {
        ++calls;
        DecodeResult r;
        r.status = status_;
        if (status_ == DecodeStatus::Ok) {
            r.image.frame = FrameBuffer::Allocate(1, 1, PixelFormat::Bgra8Premultiplied);
            r.image.formatName = name_;
        }
        return r;
    }
    int calls = 0;

private:
    std::string name_;
    std::vector<std::string> exts_;
    int priority_;
    DecodeStatus status_;
};

}  // namespace

TEST_CASE("decoder registry: priority order, fallback on Unsupported, extension union") {
    DecoderRegistry registry;
    auto generic = std::make_shared<FakeDecoder>("generic", std::vector<std::string>{"jpg", "png"}, 0, DecodeStatus::Ok);
    auto special = std::make_shared<FakeDecoder>("special", std::vector<std::string>{"jpg"}, 10, DecodeStatus::Unsupported);
    auto raw = std::make_shared<FakeDecoder>("raw", std::vector<std::string>{"cr3"}, 5, DecodeStatus::Corrupt);
    registry.Register(generic);
    registry.Register(special);
    registry.Register(raw);
    registry.Register(nullptr);
    CHECK_EQ(registry.DecoderCount(), 3u);

    const auto candidates = registry.CandidatesFor("C:/x/IMG.JPG");
    REQUIRE(candidates.size() == 2);
    CHECK_EQ(candidates[0]->Name(), std::string_view("special"));
    CHECK_EQ(candidates[1]->Name(), std::string_view("generic"));

    DecodeResult r = registry.Decode("C:/x/IMG.JPG", DecodeRequest{});
    CHECK_EQ(r.status, DecodeStatus::Ok);
    CHECK_EQ(r.image.formatName, std::string("generic"));
    CHECK_EQ(special->calls, 1);
    CHECK_EQ(generic->calls, 1);

    CHECK_EQ(registry.Decode("a.cr3", DecodeRequest{}).status, DecodeStatus::Corrupt);  // real error stops the chain
    CHECK_EQ(registry.Decode("a.heic", DecodeRequest{}).status, DecodeStatus::Unsupported);

    const auto& exts = registry.SupportedExtensions().Extensions();
    CHECK((exts == std::vector<std::string>{"cr3", "jpg", "png"}));

    std::int32_t cancelFlag = 1;
    DecodeRequest cancelled;
    cancelled.cancel = CancellationToken(&cancelFlag);
    CHECK_EQ(registry.Decode("a.png", cancelled).status, DecodeStatus::Cancelled);
}

YAIV_TEST_MAIN()
