// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/psd_native_decoder.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "codecs/codec_common.h"
#include "color/icc_transform.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/psd_decoder.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {

using core::DecodeResult;
using core::DecodeStatus;

namespace {

#if defined(_WIN32)
// Zero-copy read-only OS memory-mapped view of a PSD / PSB file.
// Untouched gigabytes of Layer & Mask data (Section 4) are never faulted from
// disk, and multi-threaded composite decoding reads straight from mapped pages
// without allocating a 1 GB+ intermediate buffer or issuing thousands of seeks.
class MappedFileByteSource final : public core::IByteSource {
public:
    explicit MappedFileByteSource(std::string_view utf8Path) {
        const std::filesystem::path path = core::PathFromUtf8(utf8Path);
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            notFound_ = (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND);
            return;
        }
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(file_, &sz) || sz.QuadPart <= 0) {
            return;
        }
        size_ = static_cast<std::uint64_t>(sz.QuadPart);
        if (size_ > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
            return;
        }
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping_ == nullptr) {
            return;
        }
        view_ = static_cast<const std::uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
    }

    ~MappedFileByteSource() override {
        if (view_ != nullptr) {
            UnmapViewOfFile(view_);
        }
        if (mapping_ != nullptr) {
            CloseHandle(mapping_);
        }
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
        }
    }

    MappedFileByteSource(const MappedFileByteSource&) = delete;
    MappedFileByteSource& operator=(const MappedFileByteSource&) = delete;

    bool IsMapped() const noexcept { return view_ != nullptr; }
    bool NotFound() const noexcept { return notFound_; }

    std::uint64_t Size() const noexcept override { return size_; }

    bool Read(std::uint64_t offset, void* dst, std::size_t n) override {
        if (view_ == nullptr || offset > size_ || n > size_ - offset) {
            return false;
        }
        if (n > 0) {
            std::memcpy(dst, view_ + offset, n);
        }
        return true;
    }

    std::span<const std::uint8_t> MappedData() const noexcept override {
        return view_ != nullptr ? std::span<const std::uint8_t>(view_, static_cast<std::size_t>(size_))
                                : std::span<const std::uint8_t>{};
    }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    const std::uint8_t* view_ = nullptr;
    std::uint64_t size_ = 0;
    bool notFound_ = false;
};

void DecodePsdInto(core::IByteSource* src, const core::PsdDecodeOptions* opts, core::PsdImage* out) {
    *out = core::DecodePsd(*src, *opts);
}

#if defined(_MSC_VER)
// Guards against EXCEPTION_IN_PAGE_ERROR if a removable / network drive drops
// while reading mapped pages. Keeps zero C++ unwind objects in this frame.
bool DecodePsdMappedGuarded(core::IByteSource* src, const core::PsdDecodeOptions* opts, core::PsdImage* out) {
    __try {
        DecodePsdInto(src, opts, out);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
#else
bool DecodePsdMappedGuarded(core::IByteSource* src, const core::PsdDecodeOptions* opts, core::PsdImage* out) {
    DecodePsdInto(src, opts, out);
    return true;
}
#endif
#endif  // _WIN32

}  // namespace

std::vector<std::string> PsdNativeDecoder::Extensions() const {
    return core::ExtensionFilter::PhotoshopDefaults().Extensions();
}

DecodeResult PsdNativeDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
    core::PsdDecodeOptions options;
    options.cancel = request.cancel;
    options.applyExifOrientation = request.applyExifOrientation;
    if (request.quality == core::QualityTier::Preview && request.maxWidth > 0 && request.maxHeight > 0) {
        options.decimation = 0;  // auto-select from header + target box in one pass
        options.targetBoxWidth = request.maxWidth;
        options.targetBoxHeight = request.maxHeight;
    }

    core::PsdImage psd;
    bool decodedFromMap = false;
#if defined(_WIN32)
    {
        MappedFileByteSource mapped(utf8Path);
        if (mapped.NotFound()) {
            return Fail(DecodeStatus::NotFound, "PSD: cannot read file");
        }
        if (mapped.IsMapped()) {
            const std::span<const std::uint8_t> bytes = mapped.MappedData();
            if (bytes.size() < 6) {
                return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
            }
            const core::ImageContainer container = core::SniffImageContainer(bytes.data(), 6);
            if (container != core::ImageContainer::Psd && container != core::ImageContainer::Psb) {
                return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
            }
            if (!DecodePsdMappedGuarded(&mapped, &options, &psd)) {
                return Fail(DecodeStatus::Failed, "PSD: I/O error reading mapped file");
            }
            decodedFromMap = true;
        }
    }
#endif
    if (!decodedFromMap) {
        core::FileByteSource source(utf8Path);
        if (!source.IsOpen()) {
            return Fail(source.Exists() ? DecodeStatus::Failed : DecodeStatus::NotFound, "PSD: cannot read file");
        }
        std::uint8_t magic[6];
        if (source.Size() < sizeof(magic) || !source.Read(0, magic, sizeof(magic))) {
            return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
        }
        const core::ImageContainer container = core::SniffImageContainer(magic, sizeof(magic));
        if (container != core::ImageContainer::Psd && container != core::ImageContainer::Psb) {
            return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
        }
        psd = core::DecodePsd(source, options);
    }
    switch (psd.status) {
        case core::PsdStatus::Ok: break;
        case core::PsdStatus::Cancelled: return Fail(DecodeStatus::Cancelled, "cancelled");
        case core::PsdStatus::OutOfMemory:
        case core::PsdStatus::TooLarge: return Fail(DecodeStatus::OutOfMemory, psd.message);
        case core::PsdStatus::Corrupt: return Fail(DecodeStatus::Corrupt, psd.message);
        case core::PsdStatus::NotPsd:
        case core::PsdStatus::Unsupported:
        default: return Fail(DecodeStatus::Unsupported, psd.message);
    }
    color::ConvertRequest cr;
    cr.view = psd.View();
    cr.icc = psd.info.icc;
    cr.fallback.transfer = psd.transfer;
    cr.allowWideGamut = request.allowHdrPromotion;
    cr.cancel = request.cancel;
    const bool floatDoc = psd.info.depth == 32;
    if (floatDoc) {
        cr.forceScRgb = true;  // linear 32-bit: keep values above SDR white
        cr.hdr = true;
    } else if (psd.info.colorMode == core::PsdColorMode::Lab) {
        cr.forceScRgb = request.allowHdrPromotion;  // Lab gamut exceeds sRGB
    }
    core::DecodedImage image;
    image.formatName = psd.info.version == 2 ? "PSB" : "PSD";
    const DecodeStatus s = color::ConvertToImage(image, cr);
    if (s != DecodeStatus::Ok) {
        return Fail(s, "PSD colour conversion failed");
    }
    psd.pixels = {};
    if ((image.flags & core::kImageFlagHdr) != 0 && image.contentPeakNits <= core::kScRgbWhiteNits * 1.05f) {
        image.flags &= ~static_cast<std::uint32_t>(core::kImageFlagHdr);
        image.contentPeakNits = 0.0f;
    }
    if (FinishFrame(image, psd.info.orientation, psd.info.width, psd.info.height, request) != DecodeStatus::Ok ||
        !ApplyFormatPolicy(image, request)) {
        return Fail(DecodeStatus::OutOfMemory, "PSD: out of memory");
    }
    DecodeResult r;
    r.status = DecodeStatus::Ok;
    r.image = std::move(image);
    r.message = psd.message;
    return r;
}

}  // namespace yaiv::native::codecs
