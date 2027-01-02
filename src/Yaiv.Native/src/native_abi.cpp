// SPDX-License-Identifier: GPL-3.0-or-later
// Platform-neutral implementation of the C ABI declared in yaiv_native.h.
// Windows-specific decoders are plugged in through RegisterPlatformDecoders().
#include "yaiv_native.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "abi_types.h"
#include "platform_decoders.h"
#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/dock_layout.h"
#include "yaiv/core/histogram.h"
#include "yaiv/core/extension_filter.h"
#if defined(YAIV_HAVE_GZIP)
#include "codecs/gzip_reader.h"
#endif
#include "yaiv/core/image_metadata.h"
#include "yaiv/core/memory_budget.h"
#include "yaiv/core/natural_sort.h"
#include "yaiv/core/pixel_convert.h"
#include "yaiv/core/pixel_pack.h"
#include "yaiv/core/raw_tone_match.h"
#include "yaiv/core/viewport.h"
#include "yaiv/core/utf8.h"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <sys/stat.h>
#endif

static_assert(sizeof(yaiv_viewport) == 64, "yaiv_viewport layout is mirrored in C#");
static_assert(sizeof(yaiv_decode_options) == 64, "yaiv_decode_options layout is mirrored in C#");
static_assert(offsetof(yaiv_decode_options, sub_image_index) == 32, "v2 prefix of yaiv_decode_options is 32 bytes");
static_assert(offsetof(yaiv_decode_options, region_height) == 56, "yaiv_decode_options layout is mirrored in C#");
static_assert(sizeof(yaiv_image_info) == 48, "yaiv_image_info layout is mirrored in C#");
static_assert(sizeof(yaiv_source_version) == 48, "yaiv_source_version layout is mirrored in C#");
static_assert(offsetof(yaiv_image_info, content_peak_nits) == 36, "yaiv_image_info layout is mirrored in C#");
static_assert(sizeof(yaiv_sub_image) == 16, "yaiv_sub_image layout is mirrored in C#");
// Phase 4
static_assert(sizeof(yaiv_histogram) == 16 + 4 * 256 * 4, "yaiv_histogram layout is mirrored in C#");
static_assert(offsetof(yaiv_histogram, luma) == 16 + 3 * 256 * 4, "yaiv_histogram layout is mirrored in C#");
static_assert(sizeof(yaiv_dock_params) == 88, "yaiv_dock_params layout is mirrored in C#");
static_assert(offsetof(yaiv_dock_params, falloff) == 80, "yaiv_dock_params layout is mirrored in C#");
static_assert(sizeof(yaiv_dock_item) == 32, "yaiv_dock_item layout is mirrored in C#");
static_assert(sizeof(yaiv_dock_result) == 56, "yaiv_dock_result layout is mirrored in C#");
static_assert(static_cast<int>(YAIV_SORT_FILE_SIZE) == static_cast<int>(yaiv::core::SortKey::FileSize),
              "YAIV_SORT_* mirrors core::SortKey");
static_assert(static_cast<int>(YAIV_SORT_FORMAT) == static_cast<int>(yaiv::core::SortKey::Format),
              "YAIV_SORT_* mirrors core::SortKey");
static_assert(static_cast<std::uint32_t>(YAIV_IMAGE_THUMB_CACHE) ==
                  static_cast<std::uint32_t>(yaiv::core::kImageFlagThumbCache),
              "YAIV_IMAGE_* mirrors core::ImageFlags");
static_assert(static_cast<std::uint32_t>(YAIV_IMAGE_FITS) == static_cast<std::uint32_t>(yaiv::core::kImageFlagFits),
              "YAIV_IMAGE_* mirrors core::ImageFlags");
static_assert(static_cast<std::uint32_t>(YAIV_IMAGE_XISF) == static_cast<std::uint32_t>(yaiv::core::kImageFlagXisf),
              "YAIV_IMAGE_* mirrors core::ImageFlags");
static_assert(static_cast<std::uint32_t>(YAIV_IMAGE_MULTI_SIZE) ==
                  static_cast<std::uint32_t>(yaiv::core::kImageFlagMultiSize),
              "YAIV_IMAGE_* mirrors core::ImageFlags");

namespace {
constexpr uint32_t kDecodeOptionsV2Size = 32;
}

namespace yaiv::native {

const core::DecoderRegistry& Registry() {
    static const core::DecoderRegistry registry = [] {
        core::DecoderRegistry r;
        RegisterPlatformDecoders(r);
        return r;
    }();
    return registry;
}

namespace abi {

// Never read image bytes or hash a file here. ChangeTime records writes even
// when an editor restores LastWriteTime; volume + file ID catch a replacement.
static core::SourceFileVersion ReadSourceVersion(const char* path) noexcept {
    if (!path || !*path) {
        return {};
    }
#if defined(_WIN32)
    try {
        const auto name = core::PathFromUtf8(path);
        const HANDLE file = ::CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return {};
        }
        BY_HANDLE_FILE_INFORMATION info{};
        FILE_BASIC_INFO basic{};
        const bool ok = ::GetFileInformationByHandle(file, &info) &&
                        ::GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic));
        ::CloseHandle(file);
        if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !basic.ChangeTime.QuadPart) {
            return {};
        }
        const auto combine = [](DWORD high, DWORD low) { return (std::uint64_t{high} << 32) | low; };
        return {info.dwVolumeSerialNumber, combine(info.nFileIndexHigh, info.nFileIndexLow),
                combine(info.nFileSizeHigh, info.nFileSizeLow),
                static_cast<std::uint64_t>(basic.CreationTime.QuadPart),
                static_cast<std::uint64_t>(basic.LastWriteTime.QuadPart),
                static_cast<std::uint64_t>(basic.ChangeTime.QuadPart)};
    } catch (...) {
        return {};
    }
#else
    struct stat info{};
    if (::stat(path, &info) != 0 || !S_ISREG(info.st_mode)) {
        return {};
    }
    const auto ns = [](timespec t) { return static_cast<std::uint64_t>(t.tv_sec) * 1000000000ull + t.tv_nsec; };
#  if defined(__APPLE__)
    const auto modified = info.st_mtimespec, changed = info.st_ctimespec;
#  else
    const auto modified = info.st_mtim, changed = info.st_ctim;
#  endif
    return {static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino),
            static_cast<std::uint64_t>(info.st_size), 0, ns(modified), ns(changed)};
#endif
}

core::DecodeResult DecodeViewerFile(const std::string& path, const core::DecodeRequest& request) {
    // A file modified while decoding must never acquire the newer version
    // just because its old pixels were presented later from the cache.
    const auto version = request.cancel.IsCancelled() ? core::SourceFileVersion{} : ReadSourceVersion(path.c_str());
    auto result = Registry().Decode(path, request);
    result.image.sourceVersion = version;
    return result;
}

static int32_t CopyVersion(const core::SourceFileVersion& v, yaiv_source_version* out) noexcept {
    if (!out) {
        return 0;
    }
    *out = {v.volume, v.fileId, v.size, v.created, v.written, v.changed};
    return v.changed != 0;
}

yaiv_status FromDecodeStatus(core::DecodeStatus s) noexcept {
    switch (s) {
        case core::DecodeStatus::Ok: return YAIV_OK;
        case core::DecodeStatus::NotFound: return YAIV_E_NOT_FOUND;
        case core::DecodeStatus::Unsupported: return YAIV_E_UNSUPPORTED;
        case core::DecodeStatus::Corrupt: return YAIV_E_CORRUPT;
        case core::DecodeStatus::Cancelled: return YAIV_E_CANCELLED;
        case core::DecodeStatus::OutOfMemory: return YAIV_E_OUT_OF_MEMORY;
        case core::DecodeStatus::Failed: return YAIV_E_FAILED;
        case core::DecodeStatus::NoComposite: return YAIV_E_NO_COMPOSITE;
        case core::DecodeStatus::AnimationTooLarge: return YAIV_E_ANIMATION_TOO_LARGE;
    }
    return YAIV_E_FAILED;
}

yaiv_status CopyString(const std::string& value, char* buffer, int32_t bufferSize, int32_t* requiredSize) {
    if (value.size() + 1 > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) {
        return YAIV_E_FAILED;
    }
    const auto needed = static_cast<int32_t>(value.size() + 1);
    if (requiredSize != nullptr) {
        *requiredSize = needed;
    }
    if (buffer == nullptr || bufferSize < needed) {
        return YAIV_E_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, value.data(), value.size());
    buffer[value.size()] = '\0';
    return YAIV_OK;
}

}  // namespace abi

}  // namespace yaiv::native

namespace {

using yaiv::native::abi::CopyString;
using yaiv::native::abi::FromDecodeStatus;

using yaiv::core::NavCommand;
using yaiv::core::NavResult;
using yaiv::core::PixelFormat;
using yaiv::core::ScanStatus;
using yaiv::core::Viewport;
using yaiv::core::ViewportState;
using yaiv::core::ZoomMode;

yaiv_status FromScanStatus(ScanStatus s) {
    switch (s) {
        case ScanStatus::Ok: return YAIV_OK;
        case ScanStatus::NotFound: return YAIV_E_NOT_FOUND;
        case ScanStatus::Unsupported: return YAIV_E_UNSUPPORTED;
        case ScanStatus::Empty: return YAIV_E_EMPTY;
        case ScanStatus::IoError: return YAIV_E_IO;
    }
    return YAIV_E_FAILED;
}

ViewportState ToState(const yaiv_viewport& vp) {
    ViewportState s;
    s.imageWidth = vp.image_width;
    s.imageHeight = vp.image_height;
    s.viewWidth = vp.view_width;
    s.viewHeight = vp.view_height;
    s.scale = vp.scale;
    s.offsetX = vp.offset_x;
    s.offsetY = vp.offset_y;
    switch (vp.mode) {
        case YAIV_ZOOM_ACTUAL: s.mode = ZoomMode::ActualSize; break;
        case YAIV_ZOOM_CUSTOM: s.mode = ZoomMode::Custom; break;
        default: s.mode = ZoomMode::Fit; break;
    }
    return s;
}

void FromState(const ViewportState& s, yaiv_viewport& vp) {
    vp.image_width = s.imageWidth;
    vp.image_height = s.imageHeight;
    vp.view_width = s.viewWidth;
    vp.view_height = s.viewHeight;
    vp.scale = s.scale;
    vp.offset_x = s.offsetX;
    vp.offset_y = s.offsetY;
    vp.mode = static_cast<yaiv_zoom_mode>(s.mode);
    vp.reserved = 0;
}

Viewport ReadViewport(const yaiv_viewport& vp) noexcept {
    yaiv::core::ViewportLimits limits;
    limits.upscaleOnFit = vp.reserved == 1;
    return Viewport(ToState(vp), limits);
}

template <typename Fn>
void WithViewport(yaiv_viewport* vp, Fn&& fn) noexcept {
    if (vp == nullptr) {
        return;
    }
    auto v = ReadViewport(*vp);
    fn(v);
    FromState(v.State(), *vp);
    vp->reserved = v.Limits().upscaleOnFit ? 1 : 0;
}

const std::string& SupportedExtensionsJoined() {
    static const std::string joined = [] {
        std::string s;
        for (const std::string& e : yaiv::native::Registry().SupportedExtensions().Extensions()) {
            if (!s.empty()) {
                s.push_back(';');
            }
            s += e;
        }
        return s;
    }();
    return joined;
}

}  // namespace

extern "C" {

uint32_t YAIV_CALL yaiv_native_abi_version(void) {
    return YAIV_NATIVE_ABI_VERSION;
}

const char* YAIV_CALL yaiv_native_version_string(void) {
    return "Yaiv.Native 0.6.0 (Phase 6)";
}

const char* YAIV_CALL yaiv_status_message(yaiv_status status) {
    switch (status) {
        case YAIV_OK: return "ok";
        case YAIV_E_INVALID_ARG: return "invalid argument";
        case YAIV_E_NOT_FOUND: return "file or folder not found";
        case YAIV_E_UNSUPPORTED: return "unsupported format";
        case YAIV_E_CORRUPT: return "corrupt or truncated image";
        case YAIV_E_CANCELLED: return "cancelled";
        case YAIV_E_OUT_OF_MEMORY: return "out of memory";
        case YAIV_E_EMPTY: return "no supported images in folder";
        case YAIV_E_BUFFER_TOO_SMALL: return "buffer too small";
        case YAIV_E_IO: return "I/O error";
        case YAIV_E_PENDING: return "not decoded yet";
        case YAIV_E_DEVICE_LOST: return "graphics device lost";
        case YAIV_E_PROTECTED_SOURCE: return "the original is a protected source format (export only)";
        case YAIV_E_FILE_EXISTS: return "destination already exists";
        case YAIV_E_NO_COMPOSITE: return "no displayable Photoshop composite or preview";
        case YAIV_E_ANIMATION_TOO_LARGE: return "animation exceeds the playback memory limit";
        default: return "failed";
    }
}

int32_t YAIV_CALL yaiv_natural_compare(const char* a, const char* b) {
    if (a == nullptr || b == nullptr) {
        return (a == b) ? 0 : (a == nullptr ? -1 : 1);
    }
    return yaiv::core::NaturalCompare(a, b);
}

int32_t YAIV_CALL yaiv_is_supported_path(const char* utf8Path) {
    if (utf8Path == nullptr) {
        return 0;
    }
    try {
        return yaiv::native::Registry().SupportedExtensions().Matches(utf8Path) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

const char* YAIV_CALL yaiv_supported_extensions(void) {
    try {
        return SupportedExtensionsJoined().c_str();
    } catch (...) {
        return "";
    }
}

// ---- list ------------------------------------------------------------------

yaiv_list* YAIV_CALL yaiv_list_create(void) {
    return new (std::nothrow) yaiv_list();
}

void YAIV_CALL yaiv_list_destroy(yaiv_list* list) {
    delete list;
}

yaiv_status YAIV_CALL yaiv_list_open(yaiv_list* list, const char* utf8Target) {
    if (list == nullptr || utf8Target == nullptr || *utf8Target == '\0') {
        return YAIV_E_INVALID_ARG;
    }
    try {
        // Scan outside the lock: it is the slow part.
        const auto& filter = yaiv::native::Registry().SupportedExtensions();
        yaiv::core::ScanResult scan = yaiv::core::ScanImageTarget(utf8Target, filter);

        std::lock_guard lock(list->mutex);
        if (scan.status != ScanStatus::Ok) {
            list->list.Clear();
            list->directory.clear();
            return FromScanStatus(scan.status);
        }
        list->list.Assign(std::move(scan.files), std::move(scan.infos), &filter);
        list->directory = std::move(scan.directory);
        if (!scan.selectedPath.empty()) {
            list->list.SelectPath(scan.selectedPath);
        }
        return list->list.Empty() ? YAIV_E_EMPTY : YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_list_set_paths(yaiv_list* list, const char* utf8Paths, int32_t byteCount) {
    if (list == nullptr || byteCount < 0 || (byteCount != 0 && utf8Paths == nullptr)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::vector<std::string> paths;
        if (byteCount > 0) {
            std::string_view remaining(utf8Paths, static_cast<std::size_t>(byteCount));
            while (!remaining.empty()) {
                const auto end = remaining.find('\0');
                if (end == 0 || end == std::string_view::npos) {
                    return YAIV_E_INVALID_ARG;
                }
                paths.emplace_back(remaining.substr(0, end));
                remaining.remove_prefix(end + 1);
            }
        }
        std::lock_guard lock(list->mutex);
        list->list.AssignOrdered(std::move(paths));
        list->directory.clear();
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

int32_t YAIV_CALL yaiv_list_count(const yaiv_list* list) {
    if (list == nullptr) {
        return 0;
    }
    std::lock_guard lock(list->mutex);
    const std::size_t n = list->list.Size();
    return n > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())
               ? std::numeric_limits<int32_t>::max()
               : static_cast<int32_t>(n);
}

int32_t YAIV_CALL yaiv_list_current(const yaiv_list* list) {
    if (list == nullptr) {
        return -1;
    }
    std::lock_guard lock(list->mutex);
    const std::size_t i = list->list.CurrentIndex();
    return i == yaiv::core::ImageList::npos ? -1 : static_cast<int32_t>(i);
}

void YAIV_CALL yaiv_list_set_wrap(yaiv_list* list, int32_t wrap) {
    if (list == nullptr) {
        return;
    }
    std::lock_guard lock(list->mutex);
    list->list.SetPolicy(wrap != 0 ? yaiv::core::BoundaryPolicy::Wrap : yaiv::core::BoundaryPolicy::Stop);
}

yaiv_nav_result YAIV_CALL yaiv_list_navigate(yaiv_list* list, yaiv_nav_command command, int32_t* outIndex) {
    if (list == nullptr) {
        if (outIndex != nullptr) {
            *outIndex = -1;
        }
        return YAIV_NAV_EMPTY;
    }
    std::lock_guard lock(list->mutex);
    NavResult r = NavResult::Empty;
    if (command >= YAIV_NAV_NEXT && command <= YAIV_NAV_LAST) {
        r = list->list.Navigate(static_cast<NavCommand>(command));
    } else if (!list->list.Empty()) {
        r = list->list.CurrentIndex() == 0 ? NavResult::AtStart : NavResult::AtEnd;
    }
    if (outIndex != nullptr) {
        const std::size_t i = list->list.CurrentIndex();
        *outIndex = i == yaiv::core::ImageList::npos ? -1 : static_cast<int32_t>(i);
    }
    return static_cast<yaiv_nav_result>(r);
}

yaiv_status YAIV_CALL yaiv_list_select(yaiv_list* list, int32_t index) {
    if (list == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(list->mutex);
    return list->list.Select(static_cast<std::size_t>(index)) ? YAIV_OK : YAIV_E_INVALID_ARG;
}

yaiv_status YAIV_CALL yaiv_list_get_path(const yaiv_list* list, int32_t index, char* buffer, int32_t bufferSize,
                                         int32_t* requiredSize) {
    if (list == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(list->mutex);
        if (static_cast<std::size_t>(index) >= list->list.Size()) {
            return YAIV_E_INVALID_ARG;
        }
        return CopyString(list->list.PathAt(static_cast<std::size_t>(index)), buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_list_get_directory(const yaiv_list* list, char* buffer, int32_t bufferSize,
                                              int32_t* requiredSize) {
    if (list == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(list->mutex);
        return CopyString(list->directory, buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

// ---- list: Phase 4 sort orders / remove ----------------------------------------

yaiv_status YAIV_CALL yaiv_list_set_sort(yaiv_list* list, yaiv_sort_key key, int32_t descending) {
    if (list == nullptr || key < YAIV_SORT_NATURAL_NAME || key > YAIV_SORT_FORMAT) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(list->mutex);
        list->list.SetSortOrder(yaiv::core::SortOrder{static_cast<yaiv::core::SortKey>(key), descending != 0});
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_list_get_sort(const yaiv_list* list, yaiv_sort_key* outKey, int32_t* outDescending) {
    if (list == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(list->mutex);
    const yaiv::core::SortOrder order = list->list.GetSortOrder();
    if (outKey != nullptr) {
        *outKey = static_cast<yaiv_sort_key>(order.key);
    }
    if (outDescending != nullptr) {
        *outDescending = order.descending ? 1 : 0;
    }
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_list_remove(yaiv_list* list, int32_t index, int32_t* outCurrent) {
    if (list == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(list->mutex);
    if (!list->list.Remove(static_cast<std::size_t>(index))) {
        return YAIV_E_INVALID_ARG;
    }
    if (outCurrent != nullptr) {
        const std::size_t i = list->list.CurrentIndex();
        *outCurrent = i == yaiv::core::ImageList::npos ? -1 : static_cast<int32_t>(i);
    }
    return YAIV_OK;
}

int32_t YAIV_CALL yaiv_list_index_of(const yaiv_list* list, const char* utf8Path) {
    if (list == nullptr || utf8Path == nullptr) {
        return -1;
    }
    try {
        std::lock_guard lock(list->mutex);
        const auto i = list->list.IndexOf(utf8Path);
        return i && *i <= static_cast<std::size_t>(std::numeric_limits<int32_t>::max()) ? static_cast<int32_t>(*i) : -1;
    } catch (...) {
        return -1;
    }
}

// ---- viewport --------------------------------------------------------------

void YAIV_CALL yaiv_viewport_init(yaiv_viewport* vp, double imageWidth, double imageHeight, double viewWidth,
                                  double viewHeight) {
    if (vp == nullptr) {
        return;
    }
    Viewport v;
    v.SetViewSize(viewWidth, viewHeight);
    v.SetImageSize(imageWidth, imageHeight);
    FromState(v.State(), *vp);
    vp->reserved = v.Limits().upscaleOnFit ? 1 : 0;
}

void YAIV_CALL yaiv_viewport_set_view_size(yaiv_viewport* vp, double viewWidth, double viewHeight) {
    WithViewport(vp, [&](Viewport& v) { v.SetViewSize(viewWidth, viewHeight); });
}

void YAIV_CALL yaiv_viewport_fit(yaiv_viewport* vp) {
    WithViewport(vp, [](Viewport& v) { v.FitToView(); });
}

void YAIV_CALL yaiv_viewport_actual_size(yaiv_viewport* vp, double anchorX, double anchorY) {
    WithViewport(vp, [&](Viewport& v) { v.ActualSize(anchorX, anchorY); });
}

void YAIV_CALL yaiv_viewport_zoom_to(yaiv_viewport* vp, double scale, double anchorX, double anchorY) {
    WithViewport(vp, [&](Viewport& v) { v.ZoomTo(scale, anchorX, anchorY); });
}

void YAIV_CALL yaiv_viewport_pan(yaiv_viewport* vp, double dx, double dy) {
    WithViewport(vp, [&](Viewport& v) { v.Pan(dx, dy); });
}

void YAIV_CALL yaiv_viewport_toggle_fit_actual(yaiv_viewport* vp, double anchorX, double anchorY) {
    WithViewport(vp, [&](Viewport& v) { v.ToggleFitActual(anchorX, anchorY); });
}

double YAIV_CALL yaiv_viewport_fit_scale(const yaiv_viewport* vp) {
    if (vp == nullptr) {
        return 1.0;
    }
    return ReadViewport(*vp).FitScale();
}

double YAIV_CALL yaiv_viewport_wheel_target(const yaiv_viewport* vp, double fromScale, double wheelDelta) {
    if (vp == nullptr) {
        return fromScale;
    }
    return ReadViewport(*vp).WheelTargetScale(fromScale, wheelDelta);
}

int32_t YAIV_CALL yaiv_viewport_can_pan(const yaiv_viewport* vp) {
    if (vp == nullptr) {
        return 0;
    }
    return ReadViewport(*vp).CanPan() ? 1 : 0;
}

// ---- decoding --------------------------------------------------------------

yaiv_status YAIV_CALL yaiv_decode_file(const char* utf8Path, const yaiv_decode_options* options,
                                       yaiv_image** outImage) {
    if (outImage == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outImage = nullptr;
    if (utf8Path == nullptr || *utf8Path == '\0') {
        return YAIV_E_INVALID_ARG;
    }
    if (options != nullptr && options->struct_size < kDecodeOptionsV2Size) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        yaiv::core::DecodeRequest request;
        if (options != nullptr) {
            switch (options->pixel_format) {
                case YAIV_PIXEL_BGRA8_PREMULTIPLIED: request.format = PixelFormat::Bgra8Premultiplied; break;
                case YAIV_PIXEL_RGBA16F_PREMULTIPLIED: request.format = PixelFormat::Rgba16FloatPremultiplied; break;
                default: return YAIV_E_INVALID_ARG;
            }
            request.maxWidth = options->max_width;
            request.maxHeight = options->max_height;
            request.applyExifOrientation = options->apply_orientation != 0;
            request.quality = options->prefer_embedded_preview != 0 ? yaiv::core::QualityTier::Preview
                                                                    : yaiv::core::QualityTier::Full;
            request.cancel = yaiv::core::CancellationToken(options->cancel_flag);
            if (options->struct_size >= sizeof(yaiv_decode_options)) {
                request.subImageIndex = options->sub_image_index;
                request.allowHdrPromotion = (options->decode_flags & YAIV_DECODE_NO_HDR_PROMOTION) == 0;
                request.cameraRendition = (options->decode_flags & YAIV_DECODE_CAMERA_RENDITION) != 0;
                request.fitsLinear = (options->decode_flags & YAIV_DECODE_FITS_LINEAR) != 0;
                if (!(options->vector_scale >= 0.0f) || !(options->region_width >= 0.0f) ||
                    !(options->region_height >= 0.0f)) {
                    return YAIV_E_INVALID_ARG;  // negative or NaN
                }
                request.vectorScale = options->vector_scale;
                request.regionX = options->region_x;
                request.regionY = options->region_y;
                request.regionWidth = options->region_width;
                request.regionHeight = options->region_height;
            }
        }

        yaiv::core::DecodeResult result = yaiv::native::abi::DecodeViewerFile(utf8Path, request);
        if (result.status != yaiv::core::DecodeStatus::Ok) {
            return FromDecodeStatus(result.status);
        }
        if (!result.image.frame.Valid()) {
            return YAIV_E_FAILED;
        }
        auto shared = std::make_shared<const yaiv::core::DecodedImage>(std::move(result.image));
        *outImage = new yaiv_image{std::move(shared)};
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

int32_t YAIV_CALL yaiv_image_get_source_version(const yaiv_image* image, yaiv_source_version* out) {
    return yaiv::native::abi::CopyVersion(image && image->image ? image->image->sourceVersion
                                                               : yaiv::core::SourceFileVersion{}, out);
}

int32_t YAIV_CALL yaiv_get_file_version(const char* path, yaiv_source_version* out) {
    return yaiv::native::abi::CopyVersion(yaiv::native::abi::ReadSourceVersion(path), out);
}

yaiv_status YAIV_CALL yaiv_image_get_info(const yaiv_image* image, yaiv_image_info* outInfo) {
    if (image == nullptr || outInfo == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    if (!image->image) {
        return YAIV_E_INVALID_ARG;
    }
    const auto& img = *image->image;
    const auto& fb = img.frame;
    yaiv_image_info info{};
    info.width = fb.Width();
    info.height = fb.Height();
    info.stride = fb.Stride();
    info.pixel_format = static_cast<yaiv_pixel_format>(fb.Format());
    info.source_width = img.sourceWidth;
    info.source_height = img.sourceHeight;
    info.frame_count = img.frameCount;
    info.flags = img.flags;
    info.exif_orientation = img.exifOrientation;
    info.content_peak_nits = img.contentPeakNits;
    info.pixels_size = fb.SizeBytes();
    *outInfo = info;
    return YAIV_OK;
}

const uint8_t* YAIV_CALL yaiv_image_get_pixels(const yaiv_image* image) {
    if (image == nullptr || !image->image) {
        return nullptr;
    }
    return reinterpret_cast<const uint8_t*>(image->image->frame.Data());
}

yaiv_status YAIV_CALL yaiv_image_get_format_name(const yaiv_image* image, char* buffer, int32_t bufferSize,
                                                 int32_t* requiredSize) {
    if (image == nullptr || !image->image) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        return CopyString(image->image->formatName, buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

void YAIV_CALL yaiv_image_release(yaiv_image* image) {
    delete image;
}

yaiv_image* YAIV_CALL yaiv_image_retain(const yaiv_image* image) {
    if (image == nullptr || !image->image) {
        return nullptr;
    }
    return new (std::nothrow) yaiv_image{image->image};
}

// Only use display pixels where we can reconstruct the exact NoHdrPromotion
// rendition. A tone-mapped gain map or rounded RAW is not the SDR original.
yaiv_image* YAIV_CALL yaiv_clipboard_pixels(const yaiv_image* image) {
    if (!image || !image->image) return nullptr;
    try {
        const auto& src = *image->image;
        if (src.frame.Format() != PixelFormat::Rgba16FloatPremultiplied) return nullptr;
        auto copy = std::make_shared<yaiv::core::DecodedImage>();
        if (src.directHdrSdr || src.formatName == "Radiance HDR" || src.formatName == "OpenEXR") {
            yaiv::core::ToBgra8Options options;
            options.hdrContent = (src.flags & yaiv::core::kImageFlagHdr) != 0;
            options.contentPeakNits = src.contentPeakNits;
            options.reuseColors = true; // Same exact SIMD mapping as animation export.
            copy->frame = yaiv::core::ConvertToBgra8(src.frame, options);
        } else if (src.sdrBase) copy->frame = src.sdrBase({});
        else if (src.rawCopy.Valid()) copy->frame = yaiv::core::RestoreRawBgra8(src);
        else return nullptr;
        if (!copy->frame.Valid() || copy->frame.Format() != PixelFormat::Bgra8Premultiplied ||
            copy->frame.Width() != src.frame.Width() || copy->frame.Height() != src.frame.Height()) return nullptr;
        copy->sourceWidth = src.sourceWidth;
        copy->sourceHeight = src.sourceHeight;
        copy->sourceVersion = src.sourceVersion;
        copy->exifOrientation = src.exifOrientation;
        copy->formatName = src.formatName;
        copy->flags = src.flags & ~static_cast<uint32_t>(yaiv::core::kImageFlagHdr);
        return new yaiv_image{std::move(copy)};
    } catch (...) { return nullptr; }
}

yaiv_status YAIV_CALL yaiv_image_convert_to_bgra8(const yaiv_image* image, yaiv_image** outImage) {
    if (outImage == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outImage = nullptr;
    if (image == nullptr || !image->image) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const auto& src = *image->image;
        if (src.frame.Format() == PixelFormat::Bgra8Premultiplied) {
            *outImage = new yaiv_image{image->image};
            return YAIV_OK;
        }
        yaiv::core::ToBgra8Options options;
        options.hdrContent = (src.flags & yaiv::core::kImageFlagHdr) != 0;
        options.contentPeakNits = src.contentPeakNits;
        // A clipboard fallback frame uses the same exact mapping as GIF export.
        options.reuseColors = (src.flags & yaiv::core::kImageFlagAnimated) != 0;
        yaiv::core::FrameBuffer converted = yaiv::core::ConvertToBgra8(src.frame, options);
        if (!converted.Valid()) {
            return src.frame.Valid() ? YAIV_E_OUT_OF_MEMORY : YAIV_E_INVALID_ARG;
        }
        yaiv::core::DecodedImage copy;
        copy.frame = std::move(converted);
        copy.sourceWidth = src.sourceWidth;
        copy.sourceHeight = src.sourceHeight;
        copy.frameCount = src.frameCount;
        copy.flags = src.flags & ~static_cast<std::uint32_t>(yaiv::core::kImageFlagHdr);
        copy.exifOrientation = src.exifOrientation;
        copy.formatName = src.formatName;
        copy.sourceVersion = src.sourceVersion;
        *outImage = new yaiv_image{std::make_shared<const yaiv::core::DecodedImage>(std::move(copy))};
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_image_overview(const yaiv_image* image, yaiv_image** outImage) {
    if (!outImage) return YAIV_E_INVALID_ARG;
    *outImage = nullptr;
    if (!image || !image->image || !image->image->frame.Valid()) return YAIV_E_INVALID_ARG;
    try {
        const auto& src = *image->image;
        const auto [w, h] = yaiv::core::FitWithin(src.frame.Width(), src.frame.Height(), 288, 288);
        if (w == src.frame.Width() && h == src.frame.Height()) return yaiv_image_convert_to_bgra8(image, outImage);
        yaiv::core::DecodedImage small;
        small.frame = yaiv::core::ResampleArea(src.frame, w, h);
        if (!small.frame.Valid()) return YAIV_E_OUT_OF_MEMORY;
        small.sourceWidth = w;
        small.sourceHeight = h;
        small.contentPeakNits = src.contentPeakNits;
        small.flags = src.flags & (yaiv::core::kImageFlagHdr | yaiv::core::kImageFlagHasAlpha);
        yaiv_image reduced{std::make_shared<const yaiv::core::DecodedImage>(std::move(small))};
        return yaiv_image_convert_to_bgra8(&reduced, outImage);
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

// ---- sub-images ----------------------------------------------------------------

yaiv_status YAIV_CALL yaiv_probe_sub_images(const char* utf8Path, yaiv_sub_image* items, int32_t capacity,
                                            int32_t* outCount, int32_t* outDefaultIndex) {
    if (outCount != nullptr) {
        *outCount = 0;
    }
    if (outDefaultIndex != nullptr) {
        *outDefaultIndex = -1;
    }
    if (utf8Path == nullptr || *utf8Path == '\0' || capacity < 0 || (capacity > 0 && items == nullptr)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const std::vector<yaiv::core::SubImageInfo> list = yaiv::native::Registry().ListSubImages(utf8Path);
        const auto total = static_cast<int32_t>(std::min<std::size_t>(list.size(), 4096));
        if (outCount != nullptr) {
            *outCount = total;
        }
        if (total > 0 && outDefaultIndex != nullptr) {
            *outDefaultIndex = static_cast<int32_t>(list[yaiv::core::PickLargestSubImage(list)].index);
        }
        const int32_t copy = std::min(total, capacity);
        for (int32_t i = 0; i < copy; ++i) {
            const auto& e = list[static_cast<std::size_t>(i)];
            items[i] = yaiv_sub_image{e.index, e.width, e.height, e.bitsPerPixel};
        }
        return copy < total ? YAIV_E_BUFFER_TOO_SMALL : YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

// ---- Phase 4: metadata / histogram / Dock layout ---------------------------------

yaiv_status YAIV_CALL yaiv_read_image_metadata(const char* utf8Path, char* buffer, int32_t bufferSize,
                                               int32_t* requiredSize) {
    if (requiredSize != nullptr) {
        *requiredSize = 0;
    }
    if (utf8Path == nullptr || *utf8Path == '\0' || bufferSize < 0) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        yaiv::core::FileByteSource probe(utf8Path);
        if (!probe.Exists()) {
            return YAIV_E_NOT_FOUND;
        }
        if (!probe.IsOpen()) {
            return YAIV_E_IO;
        }
        const auto ext = yaiv::core::ExtractExtension(utf8Path);
#if defined(YAIV_HAVE_GZIP)
        if (yaiv::core::IsGzipFits(ext)) {
            // Metadata needs only header cards, never a second full inflation.
            auto prefix = yaiv::native::codecs::ReadGzip(utf8Path, 1u << 20, {}, true);
            if (prefix.status != yaiv::core::DecodeStatus::Ok) return YAIV_E_IO;
            yaiv::core::MemoryByteSource header(std::as_bytes(std::span(prefix.bytes)));
            auto md = yaiv::core::ReadImageMetadata(header, "fits");
            return CopyString(yaiv::core::SerializeMetadata(md), buffer, bufferSize, requiredSize);
        }
#endif
        const yaiv::core::ImageMetadata metadata = yaiv::core::ReadImageMetadata(probe, ext);
        return CopyString(yaiv::core::SerializeMetadata(metadata), buffer, bufferSize, requiredSize);
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_image_compute_histogram(const yaiv_image* image, uint32_t maxSamples,
                                                   yaiv_histogram* outHistogram) {
    if (image == nullptr || !image->image || outHistogram == nullptr ||
        outHistogram->struct_size < sizeof(yaiv_histogram)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const yaiv::core::Histogram h = yaiv::core::ComputeHistogram(
            image->image->frame, maxSamples == 0 ? yaiv::core::kDefaultHistogramSamples : maxSamples);
        outHistogram->step = h.stepX;
        outHistogram->sample_count = h.samples;
        std::copy(h.red.begin(), h.red.end(), outHistogram->red);
        std::copy(h.green.begin(), h.green.end(), outHistogram->green);
        std::copy(h.blue.begin(), h.blue.end(), outHistogram->blue);
        std::copy(h.luma.begin(), h.luma.end(), outHistogram->luma);
        return h.samples > 0 || image->image->frame.Valid() ? YAIV_OK : YAIV_E_INVALID_ARG;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_measure_luminance(const yaiv_image* image, const char* astroPath,
                                           int32_t* cancelFlag, yaiv_luminance_stats* result) {
    if (!result || (!astroPath && (!image || !image->image))) {
        return YAIV_E_INVALID_ARG;
    }
    *result = {};
    const yaiv::core::CancellationToken cancel(cancelFlag);
    try {
        yaiv::core::LuminanceStats stats;
        if (astroPath) {
            const auto ext = yaiv::core::ExtractExtension(astroPath);
            if (!yaiv::core::IsGzipFits(ext) && ext != "fit" && ext != "fits" && ext != "fts" && ext != "fz" && ext != "xisf") {
                return YAIV_E_UNSUPPORTED;
            }
            yaiv::core::ScopedDecodeThreadLimit limit(1);
            yaiv::core::DecodeRequest request;
            request.cancel = cancel;
            request.sourceLuminance = &stats;
            const auto decoded = yaiv::native::Registry().Decode(astroPath, request);
            if (decoded.status != yaiv::core::DecodeStatus::Ok) {
                return FromDecodeStatus(decoded.status);
            }
        } else {
            stats = yaiv::core::ComputeLuminance(image->image->frame, cancel);
        }
        *result = {stats.count, stats.minimum, stats.maximum, stats.mean, stats.deviation};
        return cancel.IsCancelled() ? YAIV_E_CANCELLED : YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_dock_layout(const yaiv_dock_params* params, int32_t first, yaiv_dock_item* items,
                                       int32_t itemCount, yaiv_dock_result* outResult) {
    if (params == nullptr || params->struct_size < sizeof(yaiv_dock_params) || params->count < 0 || first < 0 ||
        itemCount < 0 || (itemCount > 0 && items == nullptr) ||
        (outResult != nullptr && outResult->struct_size < sizeof(yaiv_dock_result))) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        yaiv::core::DockParams p;
        p.count = static_cast<std::size_t>(params->count);
        p.itemSize = params->item_size;
        p.gap = params->gap;
        p.padding = params->padding;
        p.pointerX = params->pointer_x;
        p.engagement = params->engagement;
        p.maxScale = params->max_scale;
        p.radius = params->radius;
        p.falloff = params->falloff == YAIV_DOCK_FALLOFF_GAUSSIAN ? yaiv::core::DockFalloff::Gaussian
                                                                  : yaiv::core::DockFalloff::Cosine;
        p.clampToBounds = params->clamp_to_bounds != 0;
        p.boundsMin = params->bounds_min;
        p.boundsMax = params->bounds_max;
        std::vector<yaiv::core::DockItem> laid(static_cast<std::size_t>(itemCount));
        const yaiv::core::DockLayoutInfo info =
            yaiv::core::ComputeDockLayout(p, static_cast<std::size_t>(first), laid);
        const std::size_t valid =
            static_cast<std::size_t>(first) >= p.count
                ? 0
                : std::min(laid.size(), p.count - static_cast<std::size_t>(first));
        for (std::size_t i = 0; i < valid; ++i) {
            items[i] = yaiv_dock_item{laid[i].left, laid[i].width, laid[i].center, laid[i].scale};
        }
        if (outResult != nullptr) {
            outResult->influence_first = static_cast<int32_t>(std::min<std::size_t>(info.influenceFirst, static_cast<std::size_t>(std::numeric_limits<int32_t>::max())));
            outResult->influence_last = static_cast<int32_t>(std::min<std::size_t>(info.influenceLast, static_cast<std::size_t>(std::numeric_limits<int32_t>::max())));
            outResult->reserved = 0;
            outResult->shift = info.shift;
            outResult->total_extra = info.totalExtra;
            outResult->rest_width = info.restWidth;
            outResult->left = info.left;
            outResult->right = info.right;
        }
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

// ---- system memory -----------------------------------------------------------

yaiv_status YAIV_CALL yaiv_query_system_memory(uint64_t* outTotal, uint64_t* outAvailable) {
    const auto info = yaiv::core::QuerySystemMemory();
    if (outTotal != nullptr) {
        *outTotal = info ? info->totalPhysical : 0;
    }
    if (outAvailable != nullptr) {
        *outAvailable = info ? info->availablePhysical : 0;
    }
    return info ? YAIV_OK : YAIV_E_FAILED;
}

}  // extern "C"
