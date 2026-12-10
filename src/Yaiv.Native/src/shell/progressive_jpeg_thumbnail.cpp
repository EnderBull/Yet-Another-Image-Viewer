// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/progressive_jpeg_thumbnail.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <new>
#include <setjmp.h>
#include <utility>
#include <vector>

#include <jpeglib.h>

#include "codecs/codec_common.h"
#include "yaiv/core/icc_profile.h"
#include "yaiv/core/jpeg_metadata.h"
#include "yaiv/core/pixel_pack.h"

namespace yaiv::native::shell {
namespace {

using Bytes = std::span<const std::uint8_t>;

struct Component {
    int id = 0;
    int h = 0;
    int v = 0;
    bool dcOnly = false;
    bool discardedAc = false;
    std::array<int, 64> lowBit{};
};

struct Range {
    std::size_t first;
    std::size_t last;
};

std::size_t ScanEnd(Bytes data, std::size_t at) {
    while (at < data.size()) {
        const auto* found = static_cast<const std::uint8_t*>(
            std::memchr(data.data() + at, 0xff, data.size() - at));
        if (!found) {
            return data.size();
        }
        const auto start = static_cast<std::size_t>(found - data.data());
        at = start + 1;
        while (at < data.size() && data[at] == 0xff) {
            ++at;
        }
        if (at < data.size() && (data[at] == 0 || (data[at] >= 0xd0 && data[at] <= 0xd7))) {
            ++at;
        } else {
            return start;
        }
    }
    return data.size();
}

bool ParseFrame(Bytes frame, std::span<Component> components) {
    if (frame.size() != 6 + 3 * components.size() || frame[0] != 8 || frame[5] != components.size()) {
        return false;
    }
    int maxH = 1;
    int maxV = 1;
    for (std::size_t i = 0; i < components.size(); ++i) {
        auto& component = components[i];
        component.id = frame[6 + 3 * i];
        component.h = frame[7 + 3 * i] >> 4;
        component.v = frame[7 + 3 * i] & 15;
        if (component.h < 1 || component.h > 2 || component.v < 1 || component.v > 2) {
            return false;
        }
        for (std::size_t prior = 0; prior < i; ++prior) {
            if (components[prior].id == component.id) {
                return false;
            }
        }
        component.lowBit.fill(-1);
        maxH = std::max(maxH, component.h);
        maxV = std::max(maxV, component.v);
    }
    for (auto& component : components) {
        // At 1/8 scale libjpeg-turbo can use 2x2 IDCT on components that
        // are subsampled in both directions. Those still need their AC scans.
        component.dcOnly = maxH != 2 * component.h || maxV != 2 * component.v;
    }
    return true;
}

bool ParseScan(Bytes header, std::span<Component> components, bool& skip) {
    if (header.empty()) {
        return false;
    }
    const std::size_t n = header[0];
    if (n == 0 || n > components.size() || header.size() != 4 + 2 * n) {
        return false;
    }
    const int first = header[1 + 2 * n];
    const int last = header[2 + 2 * n];
    const int high = header[3 + 2 * n] >> 4;
    const int low = header[3 + 2 * n] & 15;
    if (first > last || last > 63 || high > 13 || low > 13 ||
        (first == 0 ? last != 0 : n != 1) || (high != 0 && high != low + 1)) {
        return false;
    }
    skip = false;
    for (std::size_t i = 0; i < n; ++i) {
        const int id = header[1 + 2 * i];
        const auto component = std::find_if(components.begin(), components.end(),
                                            [&](const Component& c) { return c.id == id; });
        if (component == components.end() || (first != 0 && component->lowBit[0] < 0)) {
            return false;
        }
        for (int k = first; k <= last; ++k) {
            if (component->lowBit[k] != (high == 0 ? -1 : high)) {
                return false;
            }
            component->lowBit[k] = low;
        }
        skip = first != 0 && component->dcOnly;
        component->discardedAc |= skip;
    }
    return true;
}

std::vector<std::uint8_t> ReduceProgressive(Bytes data, std::span<Component> components) {
    std::array<Range, 48> removed{};
    unsigned dropCount = 0;
    unsigned scanCount = 0;
    bool foundFrame = false;
    std::size_t at = 2;
    while (at < data.size()) {
        const std::size_t start = at;
        if (data[at] != 0xff) {
            return {};
        }
        while (at < data.size() && data[at] == 0xff) {
            ++at;
        }
        if (at == data.size()) {
            return {};
        }
        const int marker = data[at++];
        if (marker == 0xd9) {
            // Compare against a complete decode with no block smoothing.
            // A legal but incomplete scan script stays on the normal path.
            if (at != data.size() || dropCount == 0 ||
                std::any_of(components.begin(), components.end(), [](const Component& c) {
                    return std::any_of(c.lowBit.begin(), c.lowBit.end(), [](int bit) { return bit != 0; });
                })) {
                return {};
            }
            std::size_t size = data.size();
            for (unsigned i = 0; i < dropCount; ++i) {
                size -= removed[i].last - removed[i].first;
            }
            if (size > data.size() - data.size() / 8) {
                return {};
            }
            std::vector<std::uint8_t> output;
            output.reserve(size);
            std::size_t copied = 0;
            for (unsigned i = 0; i < dropCount; ++i) {
                output.insert(output.end(), data.data() + copied, data.data() + removed[i].first);
                copied = removed[i].last;
            }
            output.insert(output.end(), data.data() + copied, data.data() + data.size());
            return output;
        }
        if (data.size() - at < 2) {
            return {};
        }
        const std::size_t length = static_cast<std::size_t>(data[at]) * 256 + data[at+1];
        if (length < 2 || length > data.size() - at) {
            return {};
        }
        const Bytes contents = data.subspan(at + 2, length - 2);
        at += length;
        if (marker == 0xc2) {
            if (foundFrame || !ParseFrame(contents, components)) {
                return {};
            }
            foundFrame = true;
        } else if (marker == 0xda) {
            bool skip = false;
            if (!foundFrame || ++scanCount > removed.size() || !ParseScan(contents, components, skip)) {
                return {};
            }
            const auto end = ScanEnd(data, at);
            if (end <= at || end == data.size()) {
                return {};
            }
            if (skip) {
                removed[dropCount++] = {start, end};
            }
            at = end;
        } else if (marker != 0xc4 && marker != 0xdb && marker != 0xdd && marker != 0xfe &&
                   (marker < 0xe0 || marker > 0xef)) {
            return {};
        } else if (marker == 0xe2 && contents.size() >= 4 && std::memcmp(contents.data(), "MPF\0", 4) == 0) {
            return {};
        }
    }
    return {};
}

struct JpegReader {
    jpeg_decompress_struct decoder{};
    jpeg_error_mgr error{};
    ~JpegReader() { jpeg_destroy_decompress(&decoder); }
};

// libjpeg errors jump within this function. All owning objects belong to the
// caller, so the error path returns through their normal destructors.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4611)
#endif
bool ReadBgra(JpegReader& state, jmp_buf& jump, Bytes image, std::span<const Component> components,
              core::FrameBuffer& frame) {
    auto& cinfo = state.decoder;
    cinfo.err = jpeg_std_error(&state.error);
    cinfo.client_data = &jump;
    cinfo.err->error_exit = [](j_common_ptr context) {
        longjmp(*static_cast<jmp_buf*>(context->client_data), 1);
    };
    cinfo.err->output_message = [](j_common_ptr) {};
    if (setjmp(jump) != 0) {
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, image.data(), static_cast<unsigned long>(image.size()));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK || !cinfo.progressive_mode ||
        (cinfo.jpeg_color_space != JCS_GRAYSCALE && cinfo.jpeg_color_space != JCS_RGB &&
         cinfo.jpeg_color_space != JCS_YCbCr)) {
        return false;
    }
    cinfo.out_color_space = JCS_EXT_BGRA;
    cinfo.scale_num = 1;
    cinfo.scale_denom = 8;
    // The removed scans make libjpeg's default progressive smoothing infer
    // missing detail, including DC. The input scan script was complete,
    // so disabling this restores the same IDCT result as the full stream.
    cinfo.do_block_smoothing = FALSE;
    jpeg_calc_output_dimensions(&cinfo);
    if (static_cast<std::size_t>(cinfo.num_components) != components.size()) {
        return false;
    }
    for (std::size_t i = 0; i < components.size(); ++i) {
        const auto& decoded = cinfo.comp_info[i];
#if JPEG_LIB_VERSION >= 70
        const bool averagesOnly = decoded.DCT_h_scaled_size == 1 && decoded.DCT_v_scaled_size == 1;
#else
        const bool averagesOnly = decoded.DCT_scaled_size == 1;
#endif
        if (decoded.component_id != components[i].id || (components[i].discardedAc && !averagesOnly)) {
            return false;
        }
    }
    if (!jpeg_start_decompress(&cinfo) || cinfo.output_components != 4 ||
        cinfo.output_width != frame.Width() || cinfo.output_height != frame.Height()) {
        return false;
    }
    while (cinfo.output_scanline < cinfo.output_height) {
        auto* row = reinterpret_cast<JSAMPROW>(frame.Row(cinfo.output_scanline));
        if (jpeg_read_scanlines(&cinfo, &row, 1) != 1) {
            return false;
        }
    }
    return jpeg_finish_decompress(&cinfo) && cinfo.err->num_warnings == 0;
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace

core::DecodeResult TryDecodeProgressiveJpegThumbnail(Bytes data, const core::DecodeRequest& request) try {
    const auto meta = core::ParseJpegMetadata(data.data(), data.size());
    if (!meta.valid || !meta.progressive || meta.precision != 8 || meta.arithmetic ||
        (meta.components != 1 && meta.components != 3) || !meta.mpf.empty() || !meta.iso21496.empty() ||
        meta.xmp.find("hdrgm:") != std::string::npos || meta.xmp.find("GainMap") != std::string::npos) {
        return {};
    }
    const auto [targetWidth, targetHeight] = core::FitWithin(meta.width, meta.height, request.maxWidth, request.maxHeight);
    if (targetWidth > (meta.width + 7) / 8 || targetHeight > (meta.height + 7) / 8) {
        return {};
    }
    if (!meta.icc.empty()) {
        const auto icc = core::ParseIccProfile(meta.icc.data(), meta.icc.size());
        if (!icc.valid || !core::IccIsSrgbEquivalent(icc)) {
            return {};
        }
    }

    std::array<Component, 3> storage{};
    const std::span<Component> components(storage.data(), meta.components);
    const auto reduced = ReduceProgressive(data, components);
    if (reduced.empty()) {
        return {};
    }
    core::DecodedImage image;
    image.frame = core::FrameBuffer::Allocate((meta.width + 7) / 8, (meta.height + 7) / 8,
                                             core::PixelFormat::Bgra8Premultiplied);
    jmp_buf jump;
    JpegReader reader;
    if (!image.frame.Valid() || !ReadBgra(reader, jump, reduced, components, image.frame) ||
        codecs::FinishFrame(image, meta.orientation, meta.width, meta.height, request) != core::DecodeStatus::Ok) {
        return {};
    }
    return {core::DecodeStatus::Ok, std::move(image), {}};
} catch (const std::bad_alloc&) {
    // The optional scan buffer may not fit. The regular decoder can retry
    // using the original stream without allocating that buffer.
    return {};
}

}  // namespace yaiv::native::shell
