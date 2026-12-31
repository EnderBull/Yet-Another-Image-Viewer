// SPDX-License-Identifier: GPL-3.0-or-later
// Encoders only. Never open the clipboard here or change the running player.
#include "yaiv_native.h"
#include "abi_types.h"
#include "animation_stream.h"
#include "clipboard_jpeg_strips.h"
#include "platform_decoders.h"
#include "wic/com_init.h"
#include "yaiv/core/animation.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/memory_budget.h"
#include "yaiv/core/pixel_convert.h"
#include "yaiv/core/raw_tone_match.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>
#include <thread>
#include <wincodec.h>
#include <wrl/client.h>
#if defined(_M_X64)
#include <emmintrin.h>
#endif
#if defined(YAIV_HAVE_TURBOJPEG)
#include <turbojpeg.h>
#endif
#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
#include <libdeflate.h>
#include <zlib.h>
#endif
#if defined(YAIV_HAVE_GIFLIB)
#include <gif_lib.h>
#endif

namespace {
namespace core = yaiv::core;
namespace native = yaiv::native;
constexpr size_t kMaxBytes = 256ull << 20;

void* Transfer(const void* data, size_t size) {
    if (!data || !size || size > kMaxBytes) return nullptr;
    auto memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (auto* dest = GlobalLock(memory)) {
        std::memcpy(dest, data, size);
        GlobalUnlock(memory);
        return memory;
    }
    GlobalFree(memory);
    return nullptr;
}

// std::async may borrow a pool thread. Restore its priority before returning
// it to the pool, also on cancellation, allocation failure or encoder errors.
class ExportPriority {
    int previous_ = GetThreadPriority(GetCurrentThread());
    bool changed_ = previous_ != THREAD_PRIORITY_ERROR_RETURN && previous_ >= THREAD_PRIORITY_NORMAL &&
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
public:
    ~ExportPriority() {
        if (changed_) SetThreadPriority(GetCurrentThread(), previous_);
    }
};

#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
// Match BitmapEncoder's PBGRA -> straight RGBA conversion, including its
// truncated reciprocal. A floating-point divide changes some channels by 1.
void FilterPngRow(const uint8_t* src, uint32_t width, uint8_t* out) {
    static constexpr auto scale = [] {
        std::array<unsigned, 256> factor{};
        factor[0] = 1u << 16;
        for (unsigned i = 1; i < 256; ++i) factor[i] = (255u << 16) / i;
        return factor;
    }();
    *out++ = 1; // PNG Sub filter. Each row can be prepared independently.
    unsigned r = 0, g = 0, b = 0, a = 0;
    for (uint32_t x = 0; x < width; ++x, src += 4) {
        const auto f = scale[src[3]];
        const auto channel = [f](unsigned v) { return std::min(255u, (v * f) >> 16); };
        const auto red = channel(src[2]), green = channel(src[1]), blue = channel(src[0]);
        *out++ = static_cast<uint8_t>(red - r);
        *out++ = static_cast<uint8_t>(green - g);
        *out++ = static_cast<uint8_t>(blue - b);
        *out++ = static_cast<uint8_t>(src[3] - a);
        r = red; g = green; b = blue; a = src[3];
    }
}

struct PngStrip {
    std::unique_ptr<uint8_t[]> bytes;
    uint32_t size = 0, rawSize = 0, checksum = 0;

    bool Encode(const core::FrameBuffer& frame, uint32_t begin, uint32_t end) {
        const uint32_t row = frame.Width() * 4 + 1;
        rawSize = row * (end - begin);
        auto raw = std::make_unique_for_overwrite<uint8_t[]>(rawSize);
        for (uint32_t y = begin; y < end; ++y)
            FilterPngRow(reinterpret_cast<const uint8_t*>(frame.Row(y)), frame.Width(), raw.get() + (y - begin) * row);
        checksum = libdeflate_adler32(1, raw.get(), rawSize);

        // One raw DEFLATE stream, assembled in row order. SYNC_FLUSH ends
        // each intermediate piece on a byte boundary, without a final block.
        z_stream z{};
        if (deflateInit2(&z, Z_BEST_SPEED, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        struct End { z_stream* z; ~End() { deflateEnd(z); } } guard{&z};
        z.avail_out = deflateBound(&z, rawSize) + 16;
        bytes = std::make_unique_for_overwrite<uint8_t[]>(z.avail_out);
        z.next_in = raw.get();
        z.avail_in = rawSize;
        z.next_out = bytes.get();
        const bool last = end == frame.Height();
        const int result = deflate(&z, last ? Z_FINISH : Z_SYNC_FLUSH);
        size = z.total_out;
        return result == (last ? Z_STREAM_END : Z_OK) && !z.avail_in && z.avail_out;
    }
};

void* EncodePng(const core::FrameBuffer& frame) {
    const auto width = frame.Width(), height = frame.Height();
    if (!width || !height || !frame.Valid() || frame.Format() != core::PixelFormat::Bgra8Premultiplied ||
        uint64_t(width) * height > (128ull << 20)) return nullptr;
    const auto rows = std::max(1u, (1u << 20) / (4 * width + 1));
    const auto count = (height + rows - 1) / rows;
    const auto workers = std::min(count, std::clamp(std::thread::hardware_concurrency() / 2, 1u, 10u));
    std::vector<PngStrip> strips(count);
    auto encode = [&](unsigned first) {
        ExportPriority priority;
        for (unsigned i = first; i < count; i += workers)
            if (!strips[i].Encode(frame, rows * i, std::min(height, rows * (i + 1)))) return false;
        return true;
    };
    std::vector<std::future<bool>> tasks;
    for (unsigned i = 1; i < workers; ++i) tasks.emplace_back(std::async(std::launch::async, encode, i));
    if (!encode(0)) return nullptr;
    for (auto& task : tasks) if (!task.get()) return nullptr;

    // The six chunks, signature and zlib wrapper are the only overhead.
    // Fill the final, movable handle directly, before opening the clipboard.
    constexpr size_t overhead = 8 + 6 * 12 + 13 + 1 + 4 + 9 + 6;
    size_t size = overhead;
    uint32_t checksum = 1;
    for (const auto& strip : strips) {
        size += strip.size;
        if (size > kMaxBytes) return nullptr;
        checksum = adler32_combine(checksum, strip.checksum, strip.rawSize);
    }
    const auto memory = GlobalAlloc(GMEM_MOVEABLE, size);
    auto* p = static_cast<uint8_t*>(GlobalLock(memory));
    if (!p) { GlobalFree(memory); return nullptr; }
    const auto put = [&](const void* data, size_t n) { std::memcpy(p, data, n); p += n; };
    const auto word = [&](uint32_t n) {
        *p++ = static_cast<uint8_t>(n >> 24);
        *p++ = static_cast<uint8_t>(n >> 16);
        *p++ = static_cast<uint8_t>(n >> 8);
        *p++ = static_cast<uint8_t>(n);
    };
    const auto chunk = [&](const char* type, auto body) {
        auto* length = p;
        p += 4;
        put(type, 4);
        body();
        auto* end = p;
        p = length;
        word(static_cast<uint32_t>(end - length - 8));
        p = end;
        word(libdeflate_crc32(0, length + 4, end - length - 4));
    };
    put("\x89PNG\r\n\x1a\n", 8);
    chunk("IHDR", [&] { word(width); word(height); put("\x08\x06\0\0\0", 5); });
    chunk("sRGB", [&] { *p++ = 0; });
    chunk("gAMA", [&] { word(45455); });
    chunk("pHYs", [&] { word(3779); word(3779); *p++ = 1; }); // 96 DPI
    chunk("IDAT", [&] {
        put("\x78\x01", 2);
        for (const auto& strip : strips) put(strip.bytes.get(), strip.size);
        word(checksum);
    });
    chunk("IEND", [] {});
    GlobalUnlock(memory);
    return memory;
}
#endif

#if defined(YAIV_HAVE_GIFLIB)
using Microsoft::WRL::ComPtr;
using Bytes = std::vector<uint8_t>;

struct Output {
    Bytes bytes;
    bool failed = false;
    static int Write(GifFileType* gif, const GifByteType* block, int count) noexcept {
        auto& out = *static_cast<Output*>(gif->UserData);
        if (out.failed || count < 0 || static_cast<size_t>(count) > kMaxBytes - out.bytes.size()) {
            out.failed = true;
            return 0;
        }
        try {
            out.bytes.insert(out.bytes.end(), block, block + count);
            return count;
        } catch (...) {
            out.failed = true;
            return 0;
        }
    }
};

struct CloseGif {
    void operator()(GifFileType* gif) const { EGifCloseFile(gif, nullptr); }
};

// Preserve small palettes exactly. For photographic frames use WIC's adaptive
// palette and error diffusion. The last index is reserved for transparent pixels.
struct IndexedFrame {
    // A histogram key while counting colors, then its final palette index.
    struct Run { uint16_t value, length; };
    std::array<GifColorType, 256> colors{};
    Bytes indices;
    std::vector<Run> indexedRuns;
    bool transparent = false;

    static size_t RunEnd(const uint32_t* pixels, size_t i, size_t count, uint32_t color) noexcept {
#if defined(_M_X64)
        const auto four = _mm_set1_epi32(static_cast<int>(color));
        while (count - i >= 4) {
            const auto block = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pixels + i));
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(block, four)) != 65535) break;
            i += 4;
        }
#endif
        while (i < count && pixels[i] == color) ++i;
        return i;
    }

    bool Map(IWICImagingFactory* factory, const core::FrameBuffer& frame) {
        const auto w = frame.Width(), h = frame.Height();
        indices.resize(static_cast<size_t>(w) * h);
        std::unordered_map<uint32_t, uint8_t> exact;
        for (uint32_t y = 0; y < h; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(frame.Row(y));
            auto* target = indices.data() + size_t(y) * w;
            for (uint32_t x = 0; x < w; ++x) {
                const auto pixel = row[x];
                if (x && pixel == row[x - 1]) {
                    const auto end = static_cast<uint32_t>(RunEnd(row, x + 1, w, pixel));
                    std::memset(target + x, target[x - 1], end - x);
                    x = end - 1;
                    continue;
                }
                if (pixel < 0x80000000u) {
                    transparent = true;
                    target[x] = 255;
                    if (exact.size() == 256) return Quantize(factory, frame);
                    continue;
                }
                if (pixel < 0xff000000u) return Quantize(factory, frame);
                auto [it, inserted] = exact.try_emplace(pixel, static_cast<uint8_t>(exact.size()));
                if (inserted) {
                    if (exact.size() > (transparent ? 255u : 256u)) return Quantize(factory, frame);
                    colors[it->second] = {uint8_t(pixel >> 16), uint8_t(pixel >> 8), uint8_t(pixel)};
                }
                target[x] = it->second;
            }
        }
        return true;
    }

    bool Quantize(IWICImagingFactory* factory, const core::FrameBuffer& frame) {
        if (MapFlat(frame)) return true;
        const auto w = frame.Width(), h = frame.Height();
        ComPtr<IWICBitmap> bitmap;
        ComPtr<IWICPalette> palette;
        ComPtr<IWICFormatConverter> converter;
        WICColor table[256]{};
        UINT count = 0;
        if (FAILED(factory->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA,
                frame.Stride(), static_cast<UINT>(frame.SizeBytes()),
                const_cast<BYTE*>(reinterpret_cast<const BYTE*>(frame.Data())), &bitmap)) ||
            FAILED(factory->CreatePalette(&palette)) ||
            FAILED(palette->InitializeFromBitmap(bitmap.Get(), 256, TRUE)) ||
            FAILED(palette->GetColors(256, table, &count)) ||
            FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(bitmap.Get(), GUID_WICPixelFormat8bppIndexed,
                WICBitmapDitherTypeErrorDiffusion, palette.Get(), 50.0, WICBitmapPaletteTypeCustom)) ||
            FAILED(converter->CopyPixels(nullptr, w, static_cast<UINT>(indices.size()), indices.data()))) return false;
        for (UINT i = 0; i < count; ++i) {
            const auto p = table[i];
            colors[i] = {uint8_t(p >> 16), uint8_t(p >> 8), uint8_t(p)};
        }
        transparent = false;
        for (auto& index : indices) {
            if (index >= count) return false;
            if (!(table[index] >> 24)) {
                transparent = true;
                index = 255;
            }
        }
        return true;
    }

    // Artwork with broad flat areas can acquire thousands of near-identical
    // colors in a lossy video codec. Build a weighted palette from all runs.
    // Keep the adaptive dithered path for photos, translucent art and gradients.
    bool MapFlat(const core::FrameBuffer& frame) {
        const auto* pixels = reinterpret_cast<const uint32_t*>(frame.Data());
        const auto n = indices.size();
        if (n < 262144) return false;
        // Keep the original sample grid and threshold. A photographic prefix
        // merits the full check before building bins. Otherwise count sampled
        // transitions at run starts and avoid another read of the whole frame.
        constexpr size_t sample = 61;
        const size_t probeEnd = std::min<size_t>(n, 65536);
        size_t changes = 0, probe = 1;
        for (; probe < probeEnd; probe += sample) changes += pixels[probe] != pixels[probe - 1];
        if (changes > probeEnd / (sample * 8)) {
            for (; probe < n; probe += sample) changes += pixels[probe] != pixels[probe - 1];
            if (changes > n / (sample * 8)) return false;
        }
        changes = 0;

        struct Bin {
            uint32_t count = 0;
            uint64_t sums[3]{};
            uint8_t rgb[3]{};
            uint8_t index = 0;
        };
        const auto key = [](uint32_t p) {
            return ((p >> 9) & 0x7c00) | ((p >> 6) & 0x3e0) | ((p >> 3) & 31);
        };
        std::vector<Bin> bins(32768);
        std::vector<Bin*> used;
        // Keep a compact list of palette bins while counting the runs. Avoid
        // looking up every single pixel in a large histogram a second time.
        // Borrow the slot's capacity. A fallback must leave no visible runs.
        auto runs = std::exchange(indexedRuns, {});
        runs.reserve(n / 24);
        for (size_t i = 0; i < n;) {
            const auto p = pixels[i];
            if (p < 0xff000000u) return false;
            if (i % sample == 1 && ++changes > n / (sample * 8)) return false;
            const auto begin = i;
            i = RunEnd(pixels, i + 1, n, p);
            const auto id = static_cast<uint16_t>(key(p));
            auto& bin = bins[id];
            if (!bin.count) used.push_back(&bin);
            const auto length = static_cast<uint32_t>(i - begin);
            bin.count += length;
            for (unsigned c = 0; c < 3; ++c) bin.sums[c] += uint64_t(uint8_t(p >> (16 - c * 8))) * length;
            if (runs.size() > n / 8) continue;
            if (!runs.empty() && runs.back().value == id && runs.back().length + length <= 65535) {
                runs.back().length += static_cast<uint16_t>(length);
            } else {
                for (uint32_t j = 0; j < length; j += 65535)
                    runs.push_back({id, static_cast<uint16_t>(std::min(65535u, length - j))});
            }
        }
        if (used.size() > 4096) return false;
        for (auto* bin : used)
            for (int c = 0; c < 3; ++c) bin->rgb[c] = uint8_t((bin->sums[c] + bin->count / 2) / bin->count);

        struct Box {
            size_t begin, end;
            int channel, split;
            uint64_t score;
        };
        const auto measure = [&](size_t begin, size_t end) {
            int lo[3]{255,255,255}, hi[3]{};
            uint64_t weight = 0;
            for (auto i = begin; i < end; ++i) {
                weight += used[i]->count;
                for (int c = 0; c < 3; ++c) {
                    lo[c] = std::min<int>(lo[c], used[i]->rgb[c]);
                    hi[c] = std::max<int>(hi[c], used[i]->rgb[c]);
                }
            }
            int axis = 0;
            for (int c = 1; c < 3; ++c)
                if (hi[c] - lo[c] > hi[axis] - lo[axis]) axis = c;
            const int range = hi[axis] - lo[axis];
            return Box{begin, end, axis, (lo[axis] + hi[axis]) / 2, weight * range * range};
        };
        std::vector<Box> boxes{measure(0, used.size())};
        while (boxes.size() < colors.size()) {
            auto& b = *std::max_element(boxes.begin(), boxes.end(),
                [](const Box& a, const Box& other) { return a.score < other.score; });
            if (!b.score) break;
            auto middle = std::partition(used.begin() + b.begin, used.begin() + b.end,
                [&](const Bin* bin) { return bin->rgb[b.channel] <= b.split; });
            const size_t split = middle - used.begin();
            const size_t end = b.end;
            b = measure(b.begin, split);
            boxes.push_back(measure(split, end));
        }
        for (size_t index = 0; index < boxes.size(); ++index) {
            const auto& b = boxes[index];
            uint64_t count = 0, sum[3]{};
            for (auto i = b.begin; i < b.end; ++i) {
                used[i]->index = static_cast<uint8_t>(index);
                count += used[i]->count;
                for (int c = 0; c < 3; ++c) sum[c] += used[i]->sums[c];
            }
            const auto mean = [&](int c) { return uint8_t((sum[c] + count / 2) / count); };
            colors[index] = {mean(0), mean(1), mean(2)};
        }
        transparent = false;
        if (runs.size() <= n / 8) {
            for (auto& run : runs) run.value = bins[run.value].index;
            indexedRuns = std::move(runs);
        } else {
            for (size_t i = 0; i < n; ++i) indices[i] = bins[key(pixels[i])].index;
        }
        return true;
    }

    void ExpandRuns() {
        auto* dest = indices.data();
        for (const auto& run : indexedRuns) {
            std::memset(dest, run.value, run.length);
            dest += run.length;
        }
    }
};

struct GifBlock {
    Bytes bytes;
    bool transparent = false;
};

struct Scratch {
    core::FrameBuffer sdr;
    Bytes indices;
    std::vector<IndexedFrame::Run> runs;
};

// DecodeAnimation returns frame rectangles for GIF and WebP. Consume these
// in order so composition stays sequential while compression can run ahead.
class RectangleSource final : public native::AnimationSource {
    core::AnimationData data_;
    size_t next_ = 0;
public:
    explicit RectangleSource(core::AnimationData data) : data_(std::move(data)) {
        width = data_.canvasWidth;
        height = data_.canvasHeight;
        totalPlays = data_.totalPlays;
        hdr = data_.hdr;
        hasAlpha = data_.hasAlpha;
        formatName = data_.formatName;
        delays.reserve(data_.frames.size());
        for (const auto& frame : data_.frames) delays.push_back(frame.delayMs);
    }

    size_t RestartAt(size_t) const noexcept override { return 0; }

    core::DecodeStatus Read(size_t i, core::CancellationToken cancel, core::AnimationFrame& frame,
                            float& peak, bool) override {
        if (cancel.IsCancelled()) return core::DecodeStatus::Cancelled;
        if (i != next_ || i >= data_.frames.size()) return core::DecodeStatus::Failed;
        frame = std::move(data_.frames[next_++]);
        peak = data_.contentPeakNits;
        return core::DecodeStatus::Ok;
    }
};

// GIF LZW, 256-entry local table. The normal encoder follows the entire
// dictionary chain one pixel at a time. For flat art we also remember the
// codes for A, AA, AAA, ... and take the longest matching run in one step.
// Mixed strings, width changes and dictionary clears still use normal LZW.
bool WriteRuns(GifFileType* gif, const IndexedFrame& frame, core::CancellationToken cancel) {
    constexpr unsigned clear = 256, end = 257;
    unsigned next = end + 1, bits = 9, pending = 0, available = 0;
    std::array<uint8_t, 256> block{};
    const auto flush = [&] {
        if (block[0] && EGifPutCodeNext(gif, block.data()) == GIF_ERROR) return false;
        block[0] = 0;
        return !cancel.IsCancelled();
    };
    const auto emit = [&](unsigned code) {
        pending |= code << available;
        available += bits;
        while (available >= 8) {
            block[++block[0]] = static_cast<uint8_t>(pending);
            if (block[0] == 255 && !flush()) return false;
            pending >>= 8;
            available -= 8;
        }
        if (next == (1u << bits)) ++bits;
        return true;
    };
    std::array<uint32_t, 8192> dictionary{};
    std::array<std::vector<uint16_t>, 256> chains;
    if (!emit(clear)) return false;
    unsigned prefix = 0;
    const auto consume = [&](uint8_t color, size_t remaining) {
        auto& chain = chains[color];
        while (remaining) {
            if (prefix == color && !chain.empty()) {
                const size_t extra = std::min(remaining, chain.size());
                prefix = chain[extra - 1];
                remaining -= extra;
                if (!remaining) break;
            }
            --remaining;
            const unsigned key = (prefix << 8) | color;
            unsigned slot = (key * 2654435761u) >> 19;
            while (dictionary[slot] && (dictionary[slot] >> 12) != key) slot = (slot + 1) & 8191;
            if (dictionary[slot]) {
                prefix = dictionary[slot] & 4095;
                continue;
            }
            if (!emit(prefix)) return false;
            if (next == 4095) {
                if (!emit(clear)) return false;
                next = end + 1;
                bits = 9;
                dictionary.fill(0);
                for (auto& c : chains) c.clear();
            } else {
                if (prefix == static_cast<unsigned>(chain.empty() ? color : chain.back()))
                    chain.push_back(static_cast<uint16_t>(next));
                dictionary[slot] = (key << 12) | next++;
            }
            prefix = color;
        }
        return true;
    };
    const auto& runs = frame.indexedRuns;
    if (!runs.empty()) {
        // Adjacent bins may share an index. Join these and runs split at
        // 65535 pixels, yielding exactly the same input as a pixel scan.
        prefix = runs.front().value;
        for (size_t i = 0; i < runs.size();) {
            const auto color = runs[i].value;
            size_t length = runs[i].length - (i == 0);
            while (++i < runs.size() && runs[i].value == color) length += runs[i].length;
            if (!consume(static_cast<uint8_t>(color), length)) return false;
        }
    } else {
        prefix = frame.indices.front();
        const auto* p = frame.indices.data() + 1;
        const auto* stop = frame.indices.data() + frame.indices.size();
        while (p < stop) {
            const uint8_t color = *p;
            const auto* begin = p++;
            const uint64_t eight = color * 0x0101010101010101ull;
            while (stop - p >= 8 && std::memcmp(p, &eight, 8) == 0) p += 8;
            while (p < stop && *p == color) ++p;
            if (!consume(color, static_cast<size_t>(p - begin))) return false;
        }
    }
    if (!emit(prefix) || !emit(end)) return false;
    if (available) block[++block[0]] = static_cast<uint8_t>(pending);
    return flush() && EGifPutCodeNext(gif, nullptr) != GIF_ERROR;
}

class GifWriter {
    Output output_;
    std::unique_ptr<GifFileType, CloseGif> gif_;
    ComPtr<IWICImagingFactory> factory_;
    int turns_;
    int carry_ = 0;
    uint32_t width_ = 0, height_ = 0;
    struct Location { size_t offset, size; bool transparent; };
    std::vector<Location> locations_;
    std::vector<size_t> slots_;

public:
    explicit GifWriter(int turns) : turns_(turns) {}

    bool Begin(uint32_t width, uint32_t height, uint32_t plays) {
        if (!width || !height || width > 65535 || height > 65535 ||
            uint64_t(width) * height > (64ull << 20) ||
            FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory_)))) return false;
        width_ = width;
        height_ = height;
        if (turns_ & 1) std::swap(width, height);
        gif_.reset(EGifOpen(&output_, Output::Write, nullptr));
        if (!gif_) return false;
        auto* gif = gif_.get();
        EGifSetGifVersion(gif, true);
        if (EGifPutScreenDesc(gif, width, height, 8, 0, nullptr) == GIF_ERROR) return false;
        if (plays == 1) return true;
        const auto loops = plays == 0 ? 0u : std::min(65535u, plays - 1);
        const uint8_t ext[]{1, uint8_t(loops), uint8_t(loops >> 8)};
        return EGifPutExtensionLeader(gif, APPLICATION_EXT_FUNC_CODE) != GIF_ERROR &&
               EGifPutExtensionBlock(gif, 11, "NETSCAPE2.0") != GIF_ERROR &&
               EGifPutExtensionBlock(gif, 3, ext) != GIF_ERROR && EGifPutExtensionTrailer(gif) != GIF_ERROR;
    }

    bool Encode(const core::FrameBuffer& pixels, float peak, core::CancellationToken cancel, GifBlock& block,
                Scratch& scratch) {
        if (cancel.IsCancelled()) return false;
        if (!pixels.Valid() || pixels.Width() != width_ || pixels.Height() != height_) return false;
        auto& sdr = scratch.sdr;
        if (pixels.Format() != core::PixelFormat::Bgra8Premultiplied) {
            core::ToBgra8Options options;
            options.hdrContent = true;
            options.contentPeakNits = peak;
            options.reuseColors = true;
            sdr = core::ConvertToBgra8(pixels, options, std::move(sdr));
            if (!sdr.Valid()) return false;
        } else {
            sdr = {};
        }
        IndexedFrame frame;
        frame.indices = std::move(scratch.indices);
        frame.indexedRuns = std::move(scratch.runs);
        frame.indexedRuns.clear();
        if (!frame.Map(factory_.Get(), sdr.Valid() ? sdr : pixels) || cancel.IsCancelled()) return false;
        const auto w = (turns_ & 1) ? height_ : width_;
        const auto h = (turns_ & 1) ? width_ : height_;
        // Each full image has a local palette and an independent LZW dictionary.
        // Keep the descriptor, palette and compressed data, omitting the worker's
        // screen descriptor and trailer. The owner writes timing in source order.
        output_.bytes.clear();
        ColorMapObject map{256, 8, false, frame.colors.data()};
        if (EGifPutImageDesc(gif_.get(), 0, 0, w, h, false, &map) == GIF_ERROR) return false;
        size_t changes = 0;
        const size_t n = frame.indices.size();
        // MapFlat already checked the same sample positions against a stricter
        // 1/8 threshold. Remapping equal colors cannot introduce a change.
        if (turns_) frame.ExpandRuns();
        else if (frame.indexedRuns.empty() && n >= 65536) {
            for (size_t i = 1; i < n; i += 61) changes += frame.indices[i] != frame.indices[i - 1];
        }
        const bool runs = !turns_ && n >= 65536 && changes < n / (61 * 6);
        if (runs && !WriteRuns(gif_.get(), frame, cancel)) return false;
        Bytes row(turns_ ? w : 0);
        for (uint32_t y = 0; !runs && y < h; ++y) {
            auto* line = frame.indices.data() + size_t(y) * w;
            if (turns_) {
                for (uint32_t x = 0; x < w; ++x) {
                    const auto sx = turns_ == 1 ? y : turns_ == 2 ? width_ - x - 1 : width_ - y - 1;
                    const auto sy = turns_ == 1 ? height_ - x - 1 : turns_ == 2 ? height_ - y - 1 : x;
                    row[x] = frame.indices[size_t(sy) * width_ + sx];
                }
                line = row.data();
            }
            if (cancel.IsCancelled() || EGifPutLine(gif_.get(), line, w) == GIF_ERROR) return false;
        }
        if (EGifCloseFile(gif_.release(), nullptr) == GIF_ERROR || output_.failed ||
            output_.bytes.empty() || output_.bytes.back() != 0x3b) return false;
        output_.bytes.pop_back();
        block.bytes = std::move(output_.bytes);
        block.transparent = frame.transparent;
        scratch.indices = std::move(frame.indices);
        scratch.runs = std::move(frame.indexedRuns);
        return true;
    }

    static GifBlock Compress(const core::FrameBuffer& pixels, float peak, int turns,
                             core::CancellationToken cancel, Scratch& scratch) {
        ExportPriority priority;
        native::wic::ThreadComScope com;
        GifWriter frame(turns);
        GifBlock result;
        if (!com.Usable() || !frame.Begin(pixels.Width(), pixels.Height(), 1) ||
            !frame.Encode(pixels, peak, cancel, result, scratch)) return {};
        return result;
    }

    bool Append(uint32_t ms, const GifBlock& block, size_t slot) {
        if (slot > locations_.size() || (slot == locations_.size() && block.bytes.empty())) return false;
        const bool repeat = slot < locations_.size();
        const bool transparent = repeat ? locations_[slot].transparent : block.transparent;
        // Quantize cumulative time so 33/34 ms frames don't drift over a loop.
        const int duration = static_cast<int>(std::min(ms, 655350u)) + carry_;
        const int ticks = std::clamp((duration + 5) / 10, 1, 65535);
        carry_ = std::clamp(duration - ticks * 10, -5, 4);
        const uint8_t gce[]{uint8_t(8 | (transparent ? 1 : 0)), uint8_t(ticks), uint8_t(ticks >> 8), 255};
        if (EGifPutExtension(gif_.get(), GRAPHICS_EXT_FUNC_CODE, 4, gce) == GIF_ERROR || output_.failed) return false;
        auto& bytes = output_.bytes;
        const auto offset = bytes.size();
        const auto size = repeat ? locations_[slot].size : block.bytes.size();
        if (size > kMaxBytes - offset) return false;
        bytes.resize(offset + size);
        std::memcpy(bytes.data() + offset, repeat ? bytes.data() + locations_[slot].offset : block.bytes.data(), size);
        if (!repeat) locations_.push_back({offset, size, transparent});
        return true;
    }

    // Independent AV1 groups may decode in parallel. Bound both the number
    // of large surfaces and the aggregate compressed bytes across workers.
    struct Groups {
        std::vector<GifBlock> frames;
        std::vector<size_t> distinct;
        std::atomic_size_t bytes{};
        std::atomic_bool failed{};
    };

    bool Stream(std::unique_ptr<native::AnimationSource> opened, core::CancellationToken cancel,
                size_t first, size_t count, size_t lanes, Groups* groups = nullptr) {
        const auto& source = *opened;
        const auto slot = [&](size_t index) { return slots_.empty() || groups ? index : slots_[index]; };
        const auto index = [&](size_t i) { return groups && !groups->distinct.empty() ? groups->distinct[i] : i; };
        native::AnimationStream offline(std::move(opened), true);
        // Overlap sequential decode with compression, but never retain a whole
        // animation just for export. The oldest job always retires first.
        struct Job {
            std::shared_ptr<core::DecodedImage> image;
            std::shared_ptr<const core::DecodedImage> cached;
            Scratch scratch;
            std::future<GifBlock> result;
        };
        std::deque<Job> pending;
        core::FrameBuffer spare;
        Scratch scratch;
        size_t next = first, unique = first;
        const auto retire = [&]() {
            auto& job = pending.front();
            auto block = job.result.valid() ? job.result.get() : GifBlock{};
            if (cancel.IsCancelled()) return false;
            if (groups) {
                if (block.bytes.empty() || groups->bytes.fetch_add(block.bytes.size()) + block.bytes.size() > kMaxBytes)
                    return false;
                groups->frames[next] = std::move(block);
            } else if (!Append(source.delays[next], block, slot(next))) return false;
            if (job.image && job.image.use_count() == 1) spare = std::move(job.image->frame);
            scratch = std::move(job.scratch);
            pending.pop_front();
            ++next;
            return true;
        };
        for (size_t i = first; i < count; ++i) {
            if (cancel.IsCancelled() || (groups && groups->failed)) return false;
            if (pending.size() >= lanes && !retire()) return false;
            auto& job = pending.emplace_back();
            job.scratch = std::move(scratch);
            if (slot(i) < unique) continue;
            ++unique;
            const auto current = index(i);
            const bool ahead = lanes > 1 && i + 1 < count && slot(i + 1) == unique && index(i + 1) == current + 1;
            // The APNG slots are present only for independent full-canvas
            // replacements. Never skip a blend or disposal dependency.
            if (!slots_.empty() && source.snapshot && current < source.snapshot->canvases.size())
                job.cached = source.snapshot->canvases[current];
            if (!job.cached) {
                job.image = offline.ReadOffline(current, cancel, std::move(spare), ahead);
                if (!job.image) return false;
            }
            const auto policy = lanes > 1 ? std::launch::async : std::launch::deferred;
            // deque end insertions preserve references. Join before moving scratch.
            job.result = std::async(policy, [&job, turns = turns_, cancel] {
                const auto& image = job.cached ? *job.cached : *job.image;
                return Compress(image.frame, image.contentPeakNits, turns, cancel, job.scratch);
            });
        }
        while (!pending.empty()) if (!retire()) return false;
        return true;
    }

    bool Convert(std::unique_ptr<native::AnimationSource> opened, const char* path, core::CancellationToken cancel) {
        const auto pixels = uint64_t(width_) * height_;
        const auto count = opened->delays.size();
        const auto memory = core::QuerySystemMemory();
        const auto budget = memory ? std::min<uint64_t>(2 * core::kGiB, memory->availablePhysical / 5)
                                   : 128 * core::kMiB;
        const auto cores = std::thread::hardware_concurrency();
        const size_t capacity = budget / (pixels * 18 + 1);
        slots_ = opened->ReplaySlots(cancel);
        if ((opened->formatName == "AVIF" || !slots_.empty()) && count >= 16 && count <= 4096 && pixels >= 262144 &&
            capacity >= 6 && cores >= 12) {
            Groups groups;
            for (size_t i = 0; i < slots_.size(); ++i)
                if (slots_[i] == groups.distinct.size()) groups.distinct.push_back(i);
            const auto jobs = slots_.empty() ? count : groups.distinct.size();
            const auto* cache = opened->snapshot;
            // A cached APNG canvas may be a later occurrence of the same
            // independent frame. ReplaySlots has verified all compressed bytes.
            if (cache && !slots_.empty() && cache->canvases.size() == slots_.size()) {
                for (size_t i = 0; i < slots_.size(); ++i)
                    if (cache->canvases[i]) groups.distinct[slots_[i]] = i;
            }
            const bool complete = !slots_.empty() || (cache && cache->planes && cache->planes->ready == count);
            // Leave room for the player's decoder and texture uploads while
            // the user is watching. Two slots overlap read and compression.
            const size_t lanes = cache ? 2u : 3u;
            const size_t maxGroups = std::min<size_t>({complete && !cache ? 5u : 3u,
                                                       cores / (cache ? 5 : 4), capacity / lanes, jobs / 5});
            std::vector<size_t> boundaries{0};
            for (size_t part = 1; part < maxGroups; ++part) {
                const size_t target = jobs * part / maxGroups;
                for (size_t radius = 0; radius <= jobs / (maxGroups * 3); ++radius) {
                    if (complete || opened->IsKeyframe(target + radius)) { boundaries.push_back(target + radius); break; }
                    if (radius && opened->IsKeyframe(target - radius)) { boundaries.push_back(target - radius); break; }
                }
            }
            if (boundaries.size() > 1) {
                boundaries.push_back(jobs);
                groups.frames.resize(jobs);
                std::vector<std::future<void>> tasks;
                for (size_t i = 1; i < boundaries.size(); ++i) {
                    tasks.push_back(std::async(std::launch::async, [&, i] {
                        ExportPriority priority;
                        core::ScopedDecodeThreadLimit limit(cache || complete ? 2 : 3);
                        native::AnimationSourceResult part{core::DecodeStatus::Unsupported, nullptr};
#if defined(YAIV_HAVE_LIBAVIF)
                        if (slots_.empty()) part = native::OpenAvifAnimation(path, cancel);
#endif
#if defined(YAIV_HAVE_LIBPNG)
                        if (!slots_.empty()) part = native::OpenPngAnimation(path, cancel);
#endif
                        if (part.source) part.source->snapshot = cache;
                        if (!part.source || part.source->width != width_ || part.source->height != height_ ||
                            part.source->delays != opened->delays ||
                            !Stream(std::move(part.source), cancel, boundaries[i - 1], boundaries[i], lanes, &groups))
                            groups.failed = true;
                    }));
                }
                for (auto& task : tasks) task.get();
                if (groups.failed || cancel.IsCancelled()) return false;
                output_.bytes.reserve(std::min(kMaxBytes, groups.bytes.load() + count * 8 + 64));
                for (size_t i = 0; i < count; ++i) {
                    const auto position = slots_.empty() ? i : slots_[i];
                    if (cancel.IsCancelled() || !Append(opened->delays[i], groups.frames[position], position)) return false;
                }
                return true;
            }
        }
        const size_t lanes = pixels < 65536 ? 1 : std::clamp<size_t>(capacity, 1, std::clamp(cores / 4, 1u, 6u));
        return Stream(std::move(opened), cancel, 0, count, lanes);
    }

    void* Finish() {
        if (EGifCloseFile(gif_.release(), nullptr) == GIF_ERROR || output_.failed) return nullptr;
        return Transfer(output_.bytes.data(), output_.bytes.size());
    }
};
#endif
} // namespace

yaiv_image* YAIV_CALL yaiv_clipboard_rotate(const yaiv_image* image, int32_t turns) {
    if (!image || !image->image || turns < 1 || turns > 3) return nullptr;
    try {
        const auto& src = *image->image;
        auto copy = std::make_shared<core::DecodedImage>();
        constexpr int orientations[]{1, 6, 3, 8};
        copy->frame = core::ApplyExifOrientation(src.frame, orientations[turns]);
        if (!copy->frame.Valid()) return nullptr;
        copy->sourceWidth = copy->frame.Width();
        copy->sourceHeight = copy->frame.Height();
        copy->flags = src.flags;
        copy->contentPeakNits = src.contentPeakNits;
        copy->formatName = src.formatName;
        return new yaiv_image{std::move(copy)};
    } catch (...) { return nullptr; }
}

void* YAIV_CALL yaiv_clipboard_raw(const yaiv_image* image, void** dib) {
    if (!dib) return nullptr;
    *dib = nullptr;
#if defined(YAIV_HAVE_TURBOJPEG)
    if (!image || !image->image) return nullptr;
    const auto& src = *image->image;
    if (!src.rawCopy.Valid() || src.sdrBase || src.directHdrSdr) return nullptr;
    const auto w = src.frame.Width(), h = src.frame.Height();
    const size_t size = size_t(w) * h * 4;
    if (w > 65500 || h > 65500 || size < 4'000'000 || size > INT_MAX - sizeof(BITMAPINFOHEADER))
        return nullptr;
    auto handle = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + size);
    if (!handle) return nullptr;
    void* jpeg = nullptr;
    if (auto* header = static_cast<BITMAPINFOHEADER*>(GlobalLock(handle))) {
        *header = {sizeof(BITMAPINFOHEADER), LONG(w), LONG(h), 1, 32, BI_RGB, DWORD(size)};
        auto* pixels = reinterpret_cast<unsigned char*>(header + 1);
        try {
            // Exact SDR pixels go straight into CF_DIB. Encode from that same
            // buffer before either handle becomes visible to the clipboard.
            if (core::RestoreRawBgra8Into(src, {pixels, size}, true))
                jpeg = native::jpeg_strips::Encode(pixels, w, h, w * 4, true);
        } catch (...) { /* Let the regular copy path retry. */ }
        GlobalUnlock(handle);
    }
    if (jpeg) *dib = handle;
    else GlobalFree(handle);
    return jpeg;
#else
    return nullptr;
#endif
}

void* YAIV_CALL yaiv_clipboard_jpeg(const yaiv_image* image) {
#if defined(YAIV_HAVE_TURBOJPEG)
    if (!image || !image->image) return nullptr;
    const auto& frame = image->image->frame;
    if (!frame.Valid() || frame.Format() != core::PixelFormat::Bgra8Premultiplied) return nullptr;
    if (auto* encoded = yaiv::native::TryClipboardJpegStrips(frame)) return encoded;
    const auto tj = tj3Init(TJINIT_COMPRESS);
    if (!tj) return nullptr;
    unsigned char* data = nullptr;
    size_t length = 0;
    void* result = nullptr;
    if (!tj3Set(tj, TJPARAM_QUALITY, 100) && !tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_444) &&
        !tj3Compress8(tj, reinterpret_cast<const unsigned char*>(frame.Data()), frame.Width(), frame.Stride(),
                      frame.Height(), TJPF_BGRA, &data, &length)) result = Transfer(data, length);
    tj3Free(data);
    tj3Destroy(tj);
    return result;
#else
    return nullptr;
#endif
}

void* YAIV_CALL yaiv_clipboard_png(const yaiv_image* image) {
#if defined(YAIV_HAVE_PNG_LIBDEFLATE)
    if (!image || !image->image) return nullptr;
    try {
        return EncodePng(image->image->frame);
    } catch (...) { return nullptr; }
#else
    return nullptr;
#endif
}

void* YAIV_CALL yaiv_clipboard_gif(const char* path, int32_t turns, int32_t* flag, const yaiv_image* snapshot) {
#if defined(YAIV_HAVE_GIFLIB)
    if (!path || turns < 0 || turns > 3) return nullptr;
    try {
        ExportPriority priority;
        native::wic::ThreadComScope com;
        if (!com.Usable()) return nullptr;
        const core::CancellationToken cancel(flag);
        const auto ext = core::ExtractExtension(path);
        native::AnimationSourceResult opened{core::DecodeStatus::Unsupported, nullptr};
#if defined(YAIV_HAVE_LIBPNG)
        if (ext == "apng" || ext == "png") opened = native::OpenPngAnimation(path, cancel);
#endif
#if defined(YAIV_HAVE_LIBAVIF)
        if (ext == "avif") opened = native::OpenAvifAnimation(path, cancel);
#endif
        GifWriter writer(turns);
        if (!opened.source) {
            core::AnimationRequest request;
            request.cancel = cancel;
            request.maxRawBytes = 1ull << 30;
            auto decoded = native::Registry().DecodeAnimation(path, request);
            if (decoded.status != core::DecodeStatus::Ok) return nullptr;
            opened.source = std::make_unique<RectangleSource>(std::move(decoded.animation));
        }
        if (snapshot) opened.source->snapshot = snapshot->exportCache.get();
        const auto& source = *opened.source;
        if (source.delays.size() < 2 || !writer.Begin(source.width, source.height, source.totalPlays)) return nullptr;
        if (!writer.Convert(std::move(opened.source), path, cancel)) return nullptr;
        return writer.Finish();
    } catch (...) {
        return nullptr;
    }
#else
    return nullptr;
#endif
}
