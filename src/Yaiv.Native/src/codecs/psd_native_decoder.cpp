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
#include "codecs/jpeg_decoder.h"
#include "color/icc_transform.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/image_probe.h"
#include "yaiv/core/jpeg_metadata.h"
#include "yaiv/core/psd_decoder.h"
#include "yaiv/core/utf8.h"

namespace yaiv::native::codecs {

using core::DecodeResult;
using core::DecodeStatus;

namespace {

#if defined(_WIN32) && defined(_MSC_VER)
bool ReadMapped(const std::uint8_t* data, void* out, std::size_t size) noexcept {
    __try {
        std::memcpy(out, data, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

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
        return n == 0 || ReadMapped(view_ + offset, dst, n);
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

#endif  // _WIN32

DecodeResult DecodeStoredPreview(core::IByteSource& source, const core::PsdInfo& info,
                                 const core::DecodeRequest& request) {
#if defined(YAIV_HAVE_TURBOJPEG)
    constexpr std::uint32_t maxJpegBytes = 16u << 20;
    constexpr std::uint32_t maxEdge = 4096;
    for (std::size_t i = 0; i < info.thumbnails.size(); ++i) {
        if (request.cancel.IsCancelled()) {
            return Fail(DecodeStatus::Cancelled, "cancelled");
        }
        const auto& thumbnail = info.thumbnails[i];
        if (thumbnail.length == 0 || thumbnail.length > maxJpegBytes) {
            continue;
        }
        std::vector<std::uint8_t> jpeg(thumbnail.length);
        if (!source.Read(thumbnail.offset, jpeg.data(), jpeg.size())) {
            continue;
        }
        const auto metadata = core::ParseJpegMetadata(jpeg.data(), jpeg.size());
        if (!metadata.valid || metadata.width > maxEdge || metadata.height > maxEdge) {
            continue;
        }
        auto previewRequest = request;
        previewRequest.format = core::PixelFormat::Bgra8Premultiplied;
        previewRequest.allowHdrPromotion = false;
        auto result = DecodeJpegMemory(jpeg.data(), jpeg.size(), previewRequest, 1);
        if (result.status == DecodeStatus::Cancelled || result.status == DecodeStatus::OutOfMemory) {
            return result;
        }
        if (result.status != DecodeStatus::Ok) {
            continue;
        }
        auto& image = result.image;
        if (i == 1) {
            // Photoshop 4.0 wrote legacy thumbnails with red and blue exchanged.
            auto* pixels = image.frame.Data();
            for (std::size_t offset = 0; offset < image.frame.SizeBytes(); offset += 4) {
                std::swap(pixels[offset], pixels[offset + 2]);
            }
        }
        image.formatName = info.version == 2 ? "PSB" : "PSD";
        image.flags |= core::kImageFlagDocumentPreview;
        if (!ApplyFormatPolicy(image, request)) {
            return Fail(DecodeStatus::OutOfMemory, "PSD: cannot convert stored preview");
        }
        return result;
    }
#else
    (void)source;
    (void)info;
    (void)request;
#endif
    return Fail(DecodeStatus::NoComposite, "PSD: no usable composite or embedded preview");
}

}  // namespace

DecodeResult DecodePsdDocument(core::IByteSource& source, const core::DecodeRequest& request) {
    std::uint8_t magic[6];
    if (source.Size() < sizeof(magic)) {
        return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
    }
    if (!source.Read(0, magic, sizeof(magic))) {
        return Fail(DecodeStatus::Failed, "PSD: I/O error reading file");
    }
    const auto container = core::SniffImageContainer(magic, sizeof(magic));
    if (container != core::ImageContainer::Psd && container != core::ImageContainer::Psb) {
        return Fail(DecodeStatus::Unsupported, "not a Photoshop document");
    }

    core::PsdDecodeOptions options;
    options.cancel = request.cancel;
    options.applyExifOrientation = request.applyExifOrientation;
    if (request.quality == core::QualityTier::Preview && request.maxWidth > 0 && request.maxHeight > 0) {
        options.decimation = 0;  // auto-select from header + target box in one pass
        options.targetBoxWidth = request.maxWidth;
        options.targetBoxHeight = request.maxHeight;
    }

    auto psd = core::DecodePsd(source, options);
    if (psd.status == core::PsdStatus::NoComposite || psd.status == core::PsdStatus::Unsupported ||
        psd.status == core::PsdStatus::Corrupt) {
        auto preview = DecodeStoredPreview(source, psd.info, request);
        if (preview.status != DecodeStatus::NoComposite || psd.status != core::PsdStatus::Corrupt) {
            return preview;
        }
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

std::vector<std::string> PsdNativeDecoder::Extensions() const {
    return core::ExtensionFilter::PhotoshopDefaults().Extensions();
}

DecodeResult PsdNativeDecoder::Decode(std::string_view utf8Path, const core::DecodeRequest& request) {
    if (request.cancel.IsCancelled()) {
        return Fail(DecodeStatus::Cancelled, "cancelled");
    }
#if defined(_WIN32) && defined(_MSC_VER)
    MappedFileByteSource mapped(utf8Path);
    if (mapped.NotFound()) {
        return Fail(DecodeStatus::NotFound, "PSD: cannot read file");
    }
    if (mapped.IsMapped()) {
        return DecodePsdDocument(mapped, request);
    }
#endif
    core::FileByteSource source(utf8Path);
    if (!source.IsOpen()) {
        return Fail(source.Exists() ? DecodeStatus::Failed : DecodeStatus::NotFound, "PSD: cannot read file");
    }
    return DecodePsdDocument(source, request);
}

}  // namespace yaiv::native::codecs
