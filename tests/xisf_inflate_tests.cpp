// SPDX-License-Identifier: GPL-3.0-or-later
#include "codecs/xisf_inflate.h"
#include "test_harness.h"

#include <libdeflate.h>
#include <cstring>
#include <thread>
#include <vector>

using yaiv::native::codecs::TryInflateXisf;

TEST_CASE("XISF: a complete zlib stream must match every source byte, including cross-block references") {
    // 7-bit samples give dynamic blocks and leave the compressed stream
    // over the Shell fast-path threshold. No external fixtures required.
    std::vector<std::uint8_t> input(80u << 20);
    std::uint32_t seed = 79;
    for (auto& value : input) {
        seed = 1664525u * seed + 1013904223u;
        value = static_cast<std::uint8_t>(seed >> 25);
    }
    std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)> compressor(
        libdeflate_alloc_compressor(1), libdeflate_free_compressor);
    REQUIRE(compressor != nullptr);
    std::vector<std::uint8_t> packed(libdeflate_zlib_compress_bound(compressor.get(), input.size()));
    const auto length = libdeflate_zlib_compress(compressor.get(), input.data(), input.size(),
                                                 packed.data(), packed.size());
    REQUIRE(length >= (64u << 20));
    packed.resize(length);

    std::unique_ptr<std::uint8_t[]> output;
    if (std::thread::hardware_concurrency() < 8) {
        CHECK(!TryInflateXisf(packed, input.size(), output));
        CHECK(!output);
        return;
    }
    REQUIRE(TryInflateXisf(packed, input.size(), output));
    CHECK(std::memcmp(output.get(), input.data(), input.size()) == 0);
    output.reset();

    CHECK(!TryInflateXisf(packed, input.size() - 1, output));
    packed.back() ^= 1;
    CHECK(!TryInflateXisf(packed, input.size(), output));
    packed.resize(packed.size() - 13);
    CHECK(!TryInflateXisf(packed, input.size(), output));
    CHECK(!output);
}

YAIV_TEST_MAIN()
