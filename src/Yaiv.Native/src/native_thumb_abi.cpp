// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decision Q23): drive type check, on-disk thumbnail cache and the fast
// thumbnail decode of the gallery (yaiv_is_removable_drive, yaiv_thumb_cache_*,
// yaiv_decode_thumbnail). No COM: nothing here holds a COM object.
#include "yaiv_native.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "abi_types.h"
#include "platform_decoders.h"
#if defined(YAIV_HAVE_LIBRAW)
#include "raw/raw_decoder.h"
#endif
#include "yaiv/core/directory_scanner.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/pixel_convert.h"
#include "yaiv/core/thumb_blob.h"
#include "yaiv/core/thumb_disk_cache.h"
#include "yaiv/core/utf8.h"

#if defined(_WIN32)
#  include <windows.h>
#  include <winioctl.h>
#else
#  include <sys/stat.h>
#endif

#if defined(YAIV_HAVE_TURBOJPEG)
#  include <turbojpeg.h>
#  include "codecs/jpeg_decoder.h"
#endif

namespace {

namespace core = yaiv::core;
namespace fs = std::filesystem;
using yaiv::native::abi::CopyString;
using yaiv::native::abi::FromDecodeStatus;

constexpr std::uint32_t kDefaultThumbEdge = 360;
constexpr std::uint32_t kMinThumbEdge = 16;
constexpr std::uint32_t kMaxThumbEdge = 2048;
constexpr int kThumbJpegQuality = 85;

// Process-wide cache: a function-local static (thread-safe initialisation,
// plain C++ members only, so destruction at process exit is harmless).
core::ThumbDiskCache& Cache() {
    static core::ThumbDiskCache cache(core::ThumbCacheConfig{false, "", 0, core::kDefaultThumbCacheAgeDays});
    return cache;
}

std::string DefaultCacheDirectory() {
#if defined(_WIN32)
    wchar_t buffer[32768];
    const DWORD n = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, static_cast<DWORD>(std::size(buffer)));
    if (n == 0 || n >= std::size(buffer)) {
        return {};
    }
    const fs::path dir = fs::path(std::wstring(buffer, n)) / L"YetAnotherImageViewer" / L"ThumbCache";
    return core::PathToUtf8(dir);
#else
    fs::path base;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && *xdg != '\0') {
        base = core::PathFromUtf8(xdg);
    } else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        base = core::PathFromUtf8(home) / ".cache";
    } else {
        return {};
    }
    return core::PathToUtf8(base / "YetAnotherImageViewer" / "ThumbCache");
#endif
}

#if defined(_WIN32)
bool IsExternalVolume(const std::wstring& volume) noexcept {
    // Zero desired access: query the device without opening its files or requesting writes.
    const HANDLE handle = ::CreateFileW(volume.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return true;
    }
    STORAGE_PROPERTY_QUERY query{StorageDeviceProperty, PropertyStandardQuery, {0}};
    alignas(STORAGE_DEVICE_DESCRIPTOR) std::array<std::byte, 4096> buffer{};
    DWORD written = 0;
    const BOOL ok = ::DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                                      buffer.data(), static_cast<DWORD>(buffer.size()), &written, nullptr);
    ::CloseHandle(handle);
    if (!ok || written < offsetof(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties)) {
        return true;
    }
    STORAGE_DEVICE_DESCRIPTOR descriptor{};
    std::memcpy(&descriptor, buffer.data(), std::min<std::size_t>(written, sizeof(descriptor)));
    return descriptor.RemovableMedia || descriptor.BusType == BusTypeUsb || descriptor.BusType == BusTypeSd ||
           descriptor.BusType == BusTypeMmc || descriptor.BusType == BusTypeUnknown;
}
#endif

bool IsRemovable(std::string_view utf8Path) {
#if defined(_WIN32)
    try {
        const std::wstring wide = core::PathFromUtf8(utf8Path).wstring();
        std::vector<wchar_t> root(wide.size() + 2, L'\0');
        if (!::GetVolumePathNameW(wide.c_str(), root.data(), static_cast<DWORD>(root.size()))) {
            return true;  // unknown volume: never cache on disk
        }
        if (::GetDriveTypeW(root.data()) != DRIVE_FIXED) {
            return true;
        }
        wchar_t volumeName[64]{};
        if (!::GetVolumeNameForVolumeMountPointW(root.data(), volumeName, static_cast<DWORD>(std::size(volumeName)))) {
            return true;
        }
        std::wstring volume(volumeName);
        volume.pop_back();  // open the volume itself rather than its root directory
        // Thumbnail workers share a short-lived result per volume. Using the
        // volume GUID keeps a newly inserted drive from inheriting a drive letter's result.
        struct VolumeCheck { ULONGLONG expires; bool removable; };
        static std::mutex mutex;
        static std::unordered_map<std::wstring, VolumeCheck> checked;
        const auto now = ::GetTickCount64();
        std::lock_guard lock(mutex);
        const auto previous = checked.find(volume);
        if (previous != checked.end() && now < previous->second.expires) {
            return previous->second.removable;
        }
        const bool removable = IsExternalVolume(volume);
        if (checked.size() >= 32) {
            checked.clear();
        }
        checked.insert_or_assign(volume, VolumeCheck{now + 2000, removable});
        return removable;
    } catch (...) {
        return true;
    }
#else
    (void)utf8Path;
    return false;
#endif
}

bool HasLocalCacheLocation() {
    const auto path = Cache().Config().cacheDir;
    return !path.empty() && !IsRemovable(path);
}

// Queried only by thumbnail workers. Never reuse an on-disk thumbnail if the
// source cannot be identified reliably, but still allow a direct decode.
std::optional<core::ThumbCacheKey> SourceKey(const fs::path& path, const char* utf8Path, std::uint32_t edge) {
    core::ThumbCacheKey key;
    key.path = utf8Path;
#if defined(YAIV_HAVE_SVG_TEXT)
    // Age out only SVG previews from older renderers.
    const auto extension = core::ExtractExtension(utf8Path);
    if (extension == "svg" || extension == "svgz") {
#if defined(YAIV_HAVE_SVG_EFFECTS)
        key.path += "|svg-effects-v2";
#else
        key.path += "|svg-text-v1";
#endif
    }
#endif
    key.maxEdge = edge;
#if defined(_WIN32)
    const HANDLE file = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    FILE_ID_INFO id{};
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO size{};
    const bool ok = ::GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id)) &&
                    ::GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) &&
                    ::GetFileInformationByHandleEx(file, FileStandardInfo, &size, sizeof(size));
    ::CloseHandle(file);
    if (!ok || size.Directory || !basic.ChangeTime.QuadPart) {
        return std::nullopt;
    }
    key.volume = id.VolumeSerialNumber;
    std::memcpy(&key.fileIdLow, id.FileId.Identifier, 8);
    std::memcpy(&key.fileIdHigh, id.FileId.Identifier + 8, 8);
    key.fileSize = static_cast<std::uint64_t>(size.EndOfFile.QuadPart);
    key.mtimeUtcNs = core::FileTimeToUnixNs(fs::file_time_type(fs::file_time_type::duration(basic.LastWriteTime.QuadPart)));
    key.changeTime = static_cast<std::uint64_t>(basic.ChangeTime.QuadPart);
#else
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return std::nullopt;
    }
    key.volume = static_cast<std::uint64_t>(info.st_dev);
    key.fileIdLow = static_cast<std::uint64_t>(info.st_ino);
    key.fileSize = static_cast<std::uint64_t>(info.st_size);
#if defined(__APPLE__)
    const auto modified = info.st_mtimespec, changed = info.st_ctimespec;
#else
    const auto modified = info.st_mtim, changed = info.st_ctim;
#endif
    key.mtimeUtcNs = modified.tv_sec * 1'000'000'000ll + modified.tv_nsec;
    key.changeTime = static_cast<std::uint64_t>(changed.tv_sec) * 1'000'000'000ull +
                     static_cast<std::uint64_t>(changed.tv_nsec);
#endif
    return key;
}

std::shared_ptr<const core::DecodedImage> FromBlob(const std::vector<std::uint8_t>& blob) {
    std::span<const std::uint8_t> payload;
    const auto info = core::ReadThumbBlob(blob, &payload);
    if (!info) {
        return nullptr;
    }
    core::DecodedImage image;
    if (info->codec == core::ThumbCodec::Qoi) {
        const auto pixels = core::QoiDecodeBgra(payload, info->width, info->height);
        if (!pixels) {
            return nullptr;
        }
        image.frame = core::FrameBuffer::Allocate(info->width, info->height, core::PixelFormat::Bgra8Premultiplied);
        if (!image.frame.Valid()) {
            return nullptr;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(info->width) * 4u;
        for (std::uint32_t y = 0; y < info->height; ++y) {
            std::memcpy(image.frame.Row(y), pixels->data() + y * rowBytes, rowBytes);
        }
    } else {
#if defined(YAIV_HAVE_TURBOJPEG)
        core::DecodeRequest request;
        request.format = core::PixelFormat::Bgra8Premultiplied;
        request.quality = core::QualityTier::Full;
        request.applyExifOrientation = false;
        request.allowHdrPromotion = false;
        core::DecodeResult decoded =
            yaiv::native::codecs::DecodeJpegMemory(payload.data(), payload.size(), request, 1);
        if (decoded.status != core::DecodeStatus::Ok || decoded.image.frame.Width() != info->width ||
            decoded.image.frame.Height() != info->height ||
            decoded.image.frame.Format() != core::PixelFormat::Bgra8Premultiplied) {
            return nullptr;
        }
        image.frame = std::move(decoded.image.frame);
#else
        return nullptr;  // written by a build with libjpeg-turbo: a miss here
#endif
    }
    image.sourceWidth = info->sourceWidth;
    image.sourceHeight = info->sourceHeight;
    image.exifOrientation = info->exifOrientation;
    image.flags = info->flags | core::kImageFlagThumbCache;
    image.formatName = info->formatName;
    return std::make_shared<const core::DecodedImage>(std::move(image));
}

std::vector<std::uint8_t> ToBlob(const core::DecodedImage& image) {
    const core::FrameBuffer& f = image.frame;
    core::ThumbBlobInfo info;
    info.flags = image.flags & ~static_cast<std::uint32_t>(core::kImageFlagThumbCache);
    info.width = f.Width();
    info.height = f.Height();
    info.sourceWidth = image.sourceWidth;
    info.sourceHeight = image.sourceHeight;
    info.exifOrientation = image.exifOrientation;
    info.formatName = image.formatName;
    const auto* base = reinterpret_cast<const std::uint8_t*>(f.Data());
#if defined(YAIV_HAVE_TURBOJPEG)
    if (core::IsOpaqueBgra(base, f.Width(), f.Height(), f.Stride())) {
        tjhandle tj = tj3Init(TJINIT_COMPRESS);
        if (tj != nullptr) {
            unsigned char* jpeg = nullptr;
            size_t jpegSize = 0;
            const bool ok = tj3Set(tj, TJPARAM_QUALITY, kThumbJpegQuality) == 0 &&
                            tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_420) == 0 &&
                            tj3Compress8(tj, base, static_cast<int>(f.Width()), static_cast<int>(f.Stride()),
                                         static_cast<int>(f.Height()), TJPF_BGRA, &jpeg, &jpegSize) == 0 &&
                            jpeg != nullptr && jpegSize > 0;
            std::vector<std::uint8_t> blob;
            if (ok) {
                info.codec = core::ThumbCodec::Jpeg;
                blob = core::WriteThumbBlob(info, std::span<const std::uint8_t>(jpeg, jpegSize));
            }
            tj3Free(jpeg);
            tj3Destroy(tj);
            if (ok) {
                return blob;
            }
        }
    }
#endif
    // Lossless compact block (transparency, or no JPEG encoder in this build).
    info.codec = core::ThumbCodec::Qoi;
    const std::size_t rowBytes = static_cast<std::size_t>(f.Width()) * 4u;
    std::vector<std::uint8_t> packed;
    const std::uint8_t* pixels = base;
    if (f.Stride() != rowBytes) {
        packed.resize(rowBytes * f.Height());
        for (std::uint32_t y = 0; y < f.Height(); ++y) {
            std::memcpy(packed.data() + y * rowBytes, f.Row(y), rowBytes);
        }
        pixels = packed.data();
    }
    const std::vector<std::uint8_t> qoi = core::QoiEncodeBgra(pixels, f.Width(), f.Height());
    if (qoi.empty()) {
        return {};
    }
    return core::WriteThumbBlob(info, qoi);
}

}  // namespace

extern "C" {

int32_t YAIV_CALL yaiv_is_removable_drive(const char* utf8Path) {
    if (utf8Path == nullptr || *utf8Path == '\0') {
        return 0;
    }
    return IsRemovable(utf8Path) ? 1 : 0;
}

yaiv_status YAIV_CALL yaiv_thumb_cache_configure(int32_t enabled, const char* utf8Dir, uint64_t maxBytes,
                                                 uint32_t maxAgeDays) {
    try {
        core::ThumbCacheConfig config;
        config.enabled = enabled != 0;
        config.cacheDir = (utf8Dir != nullptr && *utf8Dir != '\0') ? std::string(utf8Dir) : DefaultCacheDirectory();
        config.maxBytes = maxBytes;
        config.maxAgeDays = maxAgeDays;
        if (!config.cacheDir.empty() && IsRemovable(config.cacheDir)) {
            config.enabled = false;
            config.cacheDir.clear();
            Cache().Configure(config);
            return YAIV_E_UNSUPPORTED;
        }
        Cache().Configure(config);
        return config.cacheDir.empty() && config.enabled ? YAIV_E_NOT_FOUND : YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_thumb_cache_get_directory(char* buffer, int32_t bufferSize, int32_t* requiredSize) {
    try {
        std::string dir = Cache().Config().cacheDir;
        if (dir.empty()) {
            dir = DefaultCacheDirectory();
        }
        return CopyString(dir, buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_thumb_cache_stats(uint64_t* outBytes, uint32_t* outEntries) {
    if (outBytes != nullptr) *outBytes = 0;
    if (outEntries != nullptr) *outEntries = 0;
    try {
        if (!HasLocalCacheLocation()) return YAIV_OK;
        const core::ThumbCacheStats stats = Cache().QueryStats();
        if (outBytes != nullptr) *outBytes = stats.totalBytes;
        if (outEntries != nullptr) *outEntries = stats.entryCount;
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_thumb_cache_clear(void) {
    try {
        if (!HasLocalCacheLocation()) return YAIV_E_UNSUPPORTED;
        return Cache().ClearAll() ? YAIV_OK : YAIV_E_IO;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_thumb_cache_prune(void) {
    try {
        if (!HasLocalCacheLocation()) return YAIV_E_UNSUPPORTED;
        Cache().Prune();
        return YAIV_OK;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

static yaiv_status DecodeThumbnailImpl(bool probe, const char* utf8Path, uint32_t maxEdge, int32_t useDiskCache,
                                            int32_t* cancelFlag, yaiv_image** outImage) {
    if (outImage == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outImage = nullptr;
    if (utf8Path == nullptr || *utf8Path == '\0') {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const std::uint32_t edge = maxEdge == 0 ? kDefaultThumbEdge : std::clamp(maxEdge, kMinThumbEdge, kMaxThumbEdge);
        const core::CancellationToken cancel(cancelFlag);
        if (cancel.IsCancelled()) {
            return YAIV_E_CANCELLED;
        }
        const fs::path path = core::PathFromUtf8(utf8Path);
        const bool disk = useDiskCache != 0 && Cache().Enabled() && !IsRemovable(utf8Path) && HasLocalCacheLocation();
        auto key = disk ? SourceKey(path, utf8Path, edge) : std::nullopt;
        if (key) {
            if (const auto blob = Cache().Get(*key)) {
                if (auto cached = FromBlob(*blob)) {
                    const auto now = SourceKey(path, utf8Path, edge);
                    if (now == key) {
                        *outImage = new yaiv_image{std::move(cached)};
                        return YAIV_OK;
                    }
                    key = now;
                }
            }
        }
        if (!key) {
            std::error_code ec;
            if (!fs::exists(path, ec)) {
                return ec ? YAIV_E_IO : YAIV_E_NOT_FOUND;
            }
        }

        core::DecodeRequest request;
        request.format = core::PixelFormat::Bgra8Premultiplied;
        request.quality = core::QualityTier::Preview;  // RAW embedded JPEG, DCT scaling, ...
        request.maxWidth = edge;
        request.maxHeight = edge;
        request.applyExifOrientation = true;
        request.allowHdrPromotion = false;
        request.cancel = cancel;
        request.finalThumbnail = !probe;
        core::DecodeResult result;
        if (probe) {
#if defined(YAIV_HAVE_LIBRAW)
            result = yaiv::native::raw::QuickDngThumbnail(utf8Path, request);
#else
            return YAIV_E_UNSUPPORTED;
#endif
        } else {
            result = yaiv::native::Registry().Decode(utf8Path, request);
        }
        if (result.status != core::DecodeStatus::Ok) {
            return FromDecodeStatus(result.status);
        }
        if (!result.image.frame.Valid()) {
            return YAIV_E_FAILED;
        }
        core::DecodedImage image = std::move(result.image);
        if (image.frame.Format() != core::PixelFormat::Bgra8Premultiplied) {
            core::ToBgra8Options options;
            options.hdrContent = (image.flags & core::kImageFlagHdr) != 0;
            options.contentPeakNits = image.contentPeakNits;
            core::FrameBuffer converted = core::ConvertToBgra8(image.frame, options);
            if (!converted.Valid()) {
                return YAIV_E_OUT_OF_MEMORY;
            }
            image.frame = std::move(converted);
            image.flags &= ~static_cast<std::uint32_t>(core::kImageFlagHdr);
            image.contentPeakNits = 0.0f;
        }
        if (!probe && key && !cancel.IsCancelled() && HasLocalCacheLocation()) {
            const std::vector<std::uint8_t> blob = ToBlob(image);
            if (SourceKey(path, utf8Path, edge) != key) {
                return YAIV_E_IO;  // file changed mid-decode, do not publish the stale pixels
            }
            if (!blob.empty() && !cancel.IsCancelled()) {
                Cache().Put(*key, blob);  // best effort: a failed write is just a future miss
            }
        }
        *outImage = new yaiv_image{std::make_shared<const core::DecodedImage>(std::move(image))};
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_decode_thumbnail(const char* path, uint32_t edge, int32_t disk,
                                               int32_t* cancel, yaiv_image** out) {
    return DecodeThumbnailImpl(false, path, edge, disk, cancel, out);
}

yaiv_status YAIV_CALL yaiv_probe_dng_thumbnail(const char* path, uint32_t edge, int32_t disk,
                                               int32_t* cancel, yaiv_image** out) {
    return DecodeThumbnailImpl(true, path, edge, disk, cancel, out);
}

}  // extern "C"
