// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/xisf_inflate.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <thread>

namespace yaiv::native::codecs {
namespace {

using Data = std::span<const std::uint8_t>;
using Buffer = std::span<std::uint8_t>;
constexpr std::size_t kWindow = 32768;
constexpr unsigned kMaxParts = 6;
constexpr std::array<std::uint8_t, kWindow> kZeros{};
std::atomic_flag busy = ATOMIC_FLAG_INIT;

struct Inflater {
    z_stream z{};
    bool ok = inflateInit2(&z, -15) == Z_OK;
    ~Inflater() {
        if (ok) inflateEnd(&z);
    }

    bool Start(Data src, std::size_t bit, Data dictionary) {
        if (!ok || inflateReset(&z) != Z_OK) return false;
        auto offset = bit / 8;
        const int skip = static_cast<int>(bit % 8);
        if (skip && inflatePrime(&z, 8 - skip, src[offset++] >> skip) != Z_OK) return false;
        z.next_in = const_cast<std::uint8_t*>(src.data() + offset);
        z.avail_in = static_cast<uInt>(src.size() - offset);
        return dictionary.empty() ||
               inflateSetDictionary(&z, dictionary.data(), static_cast<uInt>(dictionary.size())) == Z_OK;
    }

    bool ReadWindow(Buffer out) {
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(out.size());
        return inflate(&z, Z_NO_FLUSH) == Z_OK && z.avail_out == 0;
    }
};

// Look for a dynamic DEFLATE block near the requested split. This only
// proposes candidates. The preceding decoder must independently finish
// a block at exactly the proposed bit position or the entire plan is rejected.
std::size_t FindSplit(Data src, std::size_t start) {
    Inflater decoder;
    std::array<std::uint8_t, kWindow> trial;
    unsigned tries = 0;
    for (auto b = start; b < start + (128u << 10) && b + 11 <= src.size(); ++b) {
        std::uint32_t header;
        std::memcpy(&header, src.data() + b, sizeof(header));
        for (unsigned bit = 0; bit < 8; ++bit, header >>= 1) {
            if ((header & 7) != 4) continue;  // non-final dynamic block
            // Quickly discard incomplete or overfull code-length trees.
            const unsigned count = 4 + ((header >> 13) & 15);
            std::uint64_t codes;
            std::memcpy(&codes, src.data() + b + (bit + 17) / 8, sizeof(codes));
            codes >>= (bit + 17) % 8;
            int space = 128;
            for (unsigned i = 0; i < count && space >= 0; ++i, codes >>= 3) {
                if (codes & 7) space -= 128 >> (codes & 7);
            }
            if (space != 0) continue;
            if (++tries > 512) return 0;
            const auto position = b * 8 + bit;
            if (decoder.Start(src, position, kZeros) && decoder.ReadWindow(trial)) return position;
        }
    }
    return 0;
}

std::size_t InflatePart(Data src, std::size_t begin, std::size_t end, Buffer out) {
    Inflater decoder;
    if (!decoder.Start(src, begin, begin ? Data(kZeros) : Data{})) return 0;
    auto& z = decoder.z;
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    const bool last = end == src.size() * 8;
    while (z.avail_out) {
        // Z_BLOCK reports bit 7 at a complete block, bit 6 on the final
        // block and the number of unused input bits in the low six bits.
        if (inflate(&z, Z_BLOCK) != Z_OK || !(z.data_type & 128)) return 0;
        const auto bit = static_cast<std::size_t>(z.next_in - src.data()) * 8 - (z.data_type & 63);
        if (z.data_type & 64) return last && (bit + 7) / 8 == src.size() ? z.total_out : 0;
        if (bit >= end) return !last && bit == end ? z.total_out : 0;
    }
    return 0;
}

// Every non-first part starts with placeholder history. Replay its prefix
// with the previous part's corrected 32 KiB. Once a whole history window
// agrees, subsequent matches can only refer to identical bytes. Bound the
// replay even for inputs with very long chains of back references.
bool RepairPrefix(Data src, std::size_t begin, Data history, Buffer bytes) {
    Inflater decoder;
    if (!decoder.Start(src, begin, history)) return false;
    std::array<std::uint8_t, kWindow> exact;
    for (std::size_t pos = 0; pos + kWindow <= bytes.size() && pos < (2u << 20); pos += kWindow) {
        if (!decoder.ReadWindow(exact)) return false;
        if (!std::memcmp(exact.data(), bytes.data() + pos, kWindow)) return true;
        std::memcpy(bytes.data() + pos, exact.data(), kWindow);
    }
    return false;
}

bool DecodeParts(Data input, Buffer dst, std::size_t target, unsigned count) {
    const auto src = input.subspan(2, input.size() - 6);
    std::array<std::size_t, kMaxParts + 1> bits{};
    std::array<std::size_t, kMaxParts> sizes{};
    const auto capacity = dst.size() / count;
    for (unsigned i = 1; i < count; ++i) {
        bits[i] = FindSplit(src, src.size() * i / count);
        if (bits[i] <= bits[i - 1]) return false;
    }
    bits[count] = src.size() * 8;
    auto work = [&](unsigned i) {
        sizes[i] = InflatePart(src, bits[i], bits[i + 1], dst.subspan(i * capacity, capacity));
    };
    {
        std::array<std::jthread, kMaxParts - 1> jobs;
        for (unsigned i = 1; i < count; ++i) jobs[i - 1] = std::jthread(work, i);
        work(0);
    }
    std::size_t offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (sizes[i] < kWindow || sizes[i] > target - offset) return false;
        if (i) {
            auto bytes = dst.subspan(i * capacity, sizes[i]);
            if (!RepairPrefix(src, bits[i], dst.subspan(offset - kWindow, kWindow), bytes)) return false;
            std::memmove(dst.data() + offset, bytes.data(), bytes.size());
        }
        offset += sizes[i];
    }
    const auto s = input.last(4);
    const auto checksum = (std::uint32_t{s[0]} << 24) | (s[1] << 16) | (s[2] << 8) | s[3];
    return offset == target && libdeflate_adler32(1, dst.data(), target) == checksum;
}

}  // namespace

bool TryInflateXisf(Data input, std::size_t expectedSize, std::unique_ptr<std::uint8_t[]>& output) noexcept {
    // Only the usual 32 KiB zlib wrapper, no preset dictionary. Leave small
    // blocks, limited machines and concurrent requests on libdeflate.
    if (input.size() < (64u << 20) || input.size() > (512u << 20) || expectedSize > (512u << 20) ||
        expectedSize < (64u << 20) || input[0] != 0x78 || (input[1] & 32) ||
        (input[0] * 256 + input[1]) % 31 != 0) return false;
    const auto count = std::min(kMaxParts, std::thread::hardware_concurrency() / 2);
    // Allow uneven compression while retaining the Shell's 768 MiB limit.
    const auto total = expectedSize + expectedSize / 6;
    if (count < 4 || input.size() + total > (750u << 20) || busy.test_and_set()) return false;
    struct Release {
        ~Release() { busy.clear(); }
    } release;
    try {
        auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(total);
        if (!DecodeParts(input, {buffer.get(), total}, expectedSize, count)) return false;
        output = std::move(buffer);
        return true;
    } catch (...) {
        // Includes a failed allocation or thread creation. All workers join
        // before the buffer is discarded and normal decoding resumes.
        return false;
    }
}

}  // namespace yaiv::native::codecs
