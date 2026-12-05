// SPDX-License-Identifier: GPL-3.0-or-later
// PageAlignedBuffer (OS page allocation / immediate release), FrameBuffer on
// top of it, and the MemoryBudget policy (no fixed 16 GiB burst ceiling).
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

#include "test_harness.h"
#include "yaiv/core/frame_buffer.h"
#include "yaiv/core/memory_budget.h"
#include "yaiv/core/page_aligned_buffer.h"

using namespace yaiv::core;

namespace {

#if defined(__linux__)
// Resident set size of this process in bytes (from /proc/self/statm).
std::uint64_t ResidentBytes() {
    std::ifstream statm("/proc/self/statm");
    std::uint64_t pages = 0;
    std::uint64_t resident = 0;
    statm >> pages >> resident;
    return resident * PageAlignedBuffer::PageSize();
}
#endif

}  // namespace

// ------------------------------------------------------- PageAlignedBuffer --

TEST_CASE("page buffer: allocation is page aligned, rounded and zeroed") {
    const std::size_t page = PageAlignedBuffer::PageSize();
    CHECK(page >= 4096);
    CHECK((page & (page - 1)) == 0);

    const std::uint64_t liveBytes = PageAlignedBuffer::LiveCommittedBytes();
    const std::uint64_t liveBlocks = PageAlignedBuffer::LiveAllocations();
    {
        PageAlignedBuffer b = PageAlignedBuffer::Allocate(page + 1);
        REQUIRE(b.Valid());
        CHECK_EQ(b.Size(), page + 1);
        CHECK_EQ(b.CommittedBytes(), 2 * page);
        CHECK_EQ(reinterpret_cast<std::uintptr_t>(b.Data()) % page, 0u);
        bool zero = true;
        for (std::size_t i = 0; i < b.CommittedBytes(); ++i) {
            zero = zero && b.Data()[i] == std::byte{0};
        }
        CHECK(zero);
        std::memset(b.Data(), 0xAB, b.CommittedBytes());  // whole committed range is writable
        CHECK_EQ(PageAlignedBuffer::LiveCommittedBytes(), liveBytes + 2 * page);
        CHECK_EQ(PageAlignedBuffer::LiveAllocations(), liveBlocks + 1);
    }
    CHECK_EQ(PageAlignedBuffer::LiveCommittedBytes(), liveBytes);
    CHECK_EQ(PageAlignedBuffer::LiveAllocations(), liveBlocks);
}

TEST_CASE("page buffer: zero / overflowing sizes, move semantics and idempotent reset") {
    CHECK(!PageAlignedBuffer::Allocate(0).Valid());
    CHECK(!PageAlignedBuffer::Allocate(SIZE_MAX).Valid());
    CHECK(!PageAlignedBuffer::Allocate(SIZE_MAX - 10).Valid());

    const std::uint64_t live = PageAlignedBuffer::LiveCommittedBytes();
    PageAlignedBuffer a = PageAlignedBuffer::Allocate(100);
    REQUIRE(a.Valid());
    std::byte* p = a.Data();
    PageAlignedBuffer b(std::move(a));
    CHECK(!a.Valid());  // NOLINT(bugprone-use-after-move): moved-from state is specified
    CHECK_EQ(a.CommittedBytes(), 0u);
    CHECK(b.Data() == p);
    PageAlignedBuffer c = PageAlignedBuffer::Allocate(10);
    c = std::move(b);  // releases c's old pages
    CHECK(c.Data() == p);
    CHECK_EQ(PageAlignedBuffer::LiveCommittedBytes(), live + PageAlignedBuffer::PageSize());
    c.Reset();
    c.Reset();
    CHECK(!c.Valid());
    CHECK_EQ(PageAlignedBuffer::LiveCommittedBytes(), live);
}

#if defined(__linux__)
TEST_CASE("page buffer: freeing returns physical pages to the OS immediately (RSS drops)") {
    constexpr std::size_t kSize = 96u * 1024u * 1024u;
    PageAlignedBuffer big = PageAlignedBuffer::Allocate(kSize);
    REQUIRE(big.Valid());
    std::memset(big.Data(), 0x5A, kSize);  // fault every page in
    const std::uint64_t before = ResidentBytes();
    big.Reset();
    const std::uint64_t after = ResidentBytes();
    CHECK(before > after);
    CHECK(before - after >= kSize * 3 / 4);  // munmap: no heap free-list retention
}
#endif

TEST_CASE("frame buffer: pixels live in OS pages and are released with the frame") {
    const std::uint64_t live = PageAlignedBuffer::LiveCommittedBytes();
    {
        FrameBuffer fb = FrameBuffer::Allocate(1000, 3, PixelFormat::Bgra8Premultiplied);
        REQUIRE(fb.Valid());
        CHECK_EQ(fb.SizeBytes(), 12000u);
        CHECK_EQ(fb.CommittedBytes() % PageAlignedBuffer::PageSize(), 0u);
        CHECK(fb.CommittedBytes() >= fb.SizeBytes());
        CHECK_EQ(reinterpret_cast<std::uintptr_t>(fb.Data()) % PageAlignedBuffer::PageSize(), 0u);
        fb.Row(2)[3999] = std::byte{7};
        FrameBuffer moved = std::move(fb);
        CHECK(moved.Valid());
        CHECK(moved.Row(2)[3999] == std::byte{7});
        CHECK(PageAlignedBuffer::LiveCommittedBytes() > live);
    }
    CHECK_EQ(PageAlignedBuffer::LiveCommittedBytes(), live);
}

// ------------------------------------------------------------ MemoryBudget --

TEST_CASE("memory budget: /proc/meminfo parsing") {
    const auto info = ParseProcMeminfo(
        "MemTotal:       131072000 kB\n"
        "MemFree:         1000000 kB\n"
        "MemAvailable:   120000000 kB\n"
        "Buffers:          123 kB\n");
    REQUIRE(info.has_value());
    CHECK_EQ(info->totalPhysical, 131072000ull * 1024);
    CHECK_EQ(info->availablePhysical, 120000000ull * 1024);

    // Old kernels: no MemAvailable -> MemFree + Buffers + Cached.
    const auto old = ParseProcMeminfo("MemTotal: 1000 kB\nMemFree: 100 kB\nBuffers: 20 kB\nCached: 30 kB\n");
    REQUIRE(old.has_value());
    CHECK_EQ(old->availablePhysical, 150ull * 1024);

    CHECK(!ParseProcMeminfo("").has_value());
    CHECK(!ParseProcMeminfo("MemFree: 5 kB\n").has_value());
    CHECK(!ParseProcMeminfo("MemTotal: abc kB\n").has_value());
    CHECK(!ParseProcMeminfo("MemTotal: 99999999999999999999999999 kB\n").has_value());
    // "MemTotalX" must not match "MemTotal".
    CHECK(!ParseProcMeminfo("MemTotalX: 5 kB\n").has_value());
}

TEST_CASE("memory budget: live system query is sane") {
    const auto info = QuerySystemMemory();
    REQUIRE(info.has_value());
    CHECK(info->totalPhysical > 64ull * kMiB);
    CHECK(info->availablePhysical <= info->totalPhysical);
}

TEST_CASE("memory budget: auto burst = 50 % of RAM, no 16 GiB ceiling") {
    const MemoryPolicy policy;  // defaults: 1.5 GiB normal, Auto burst
    CHECK_EQ(policy.normalBudgetBytes, 3 * kGiB / 2);

    // 128 GiB machine with plenty available -> 64 GiB burst (above 16 GiB).
    const SystemMemoryInfo big{128 * kGiB, 120 * kGiB};
    CHECK_EQ(ComputeBurstBudget(policy, big, 0), 64 * kGiB);
    CHECK_EQ(ComputeNormalBudget(policy, big, 0), 3 * kGiB / 2);

    // 32 GiB machine -> 16 GiB.
    const SystemMemoryInfo mid{32 * kGiB, 28 * kGiB};
    CHECK_EQ(ComputeBurstBudget(policy, mid, 0), 16 * kGiB);

    // Little available: 80 % of (available + what the cache already holds).
    const SystemMemoryInfo tight{32 * kGiB, 10 * kGiB};
    CHECK_EQ(ComputeBurstBudget(policy, tight, 0), 8 * kGiB);
    CHECK_EQ(ComputeBurstBudget(policy, tight, 5 * kGiB), 12 * kGiB);  // (10 + 5) * 0.8
}

TEST_CASE("memory budget: fixed and unlimited modes, red line, fallbacks") {
    MemoryPolicy policy;
    policy.burstPolicy = BurstPolicy::Fixed;
    policy.burstFixedBytes = 64 * kGiB;
    const SystemMemoryInfo big{128 * kGiB, 120 * kGiB};
    CHECK_EQ(ComputeBurstBudget(policy, big, 0), 64 * kGiB);  // any user value is honoured...
    const SystemMemoryInfo small{16 * kGiB, 10 * kGiB};
    CHECK_EQ(ComputeBurstBudget(policy, small, 0), AvailableCeiling(small, 0, 0.85));  // ...under the red line

    policy.burstPolicy = BurstPolicy::Unlimited;
    CHECK_EQ(ComputeBurstBudget(policy, big, 0), AvailableCeiling(big, 0, 0.85));
    CHECK(ComputeBurstBudget(policy, big, 0) > 100 * kGiB);

    // Burst never below normal; normal also respects the red line.
    policy.burstPolicy = BurstPolicy::Fixed;
    policy.burstFixedBytes = kMiB;
    CHECK_EQ(ComputeBurstBudget(policy, big, 0), 3 * kGiB / 2);
    const SystemMemoryInfo starving{8 * kGiB, kGiB};
    CHECK_EQ(ComputeNormalBudget(MemoryPolicy{}, starving, 0), AvailableCeiling(starving, 0, 0.85));

    // Unknown system memory.
    const std::optional<SystemMemoryInfo> none;
    CHECK_EQ(ComputeNormalBudget(MemoryPolicy{}, none, 0), 3 * kGiB / 2);
    CHECK_EQ(ComputeBurstBudget(MemoryPolicy{}, none, 0), 3 * kGiB);
    MemoryPolicy fixed;
    fixed.burstPolicy = BurstPolicy::Fixed;
    fixed.burstFixedBytes = 20 * kGiB;
    CHECK_EQ(ComputeBurstBudget(fixed, none, 0), 20 * kGiB);

    // Saturation instead of overflow.
    const SystemMemoryInfo huge{UINT64_MAX, UINT64_MAX};
    CHECK(ComputeBurstBudget(MemoryPolicy{}, huge, UINT64_MAX) > 0);
}

YAIV_TEST_MAIN()
