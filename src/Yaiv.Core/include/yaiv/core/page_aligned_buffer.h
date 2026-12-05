// SPDX-License-Identifier: GPL-3.0-or-later
// Pixel storage allocated directly from the operating system's virtual memory
// manager instead of the CRT heap:
//   Windows : VirtualAlloc(MEM_RESERVE | MEM_COMMIT) / VirtualFree(MEM_RELEASE)
//   POSIX   : mmap(MAP_PRIVATE | MAP_ANONYMOUS) / munmap
// Releasing a buffer therefore returns its physical pages (working set) and its
// commit charge to the OS immediately — they never linger in a heap free list.
// This is what makes "burst cache released -> Task Manager drops at once" work.
#pragma once

#include <cstddef>
#include <cstdint>

namespace yaiv::core {

class PageAlignedBuffer {
public:
    PageAlignedBuffer() noexcept = default;
    ~PageAlignedBuffer() { Reset(); }
    PageAlignedBuffer(PageAlignedBuffer&& other) noexcept;
    PageAlignedBuffer& operator=(PageAlignedBuffer&& other) noexcept;
    PageAlignedBuffer(const PageAlignedBuffer&) = delete;
    PageAlignedBuffer& operator=(const PageAlignedBuffer&) = delete;

    // Returns an empty buffer for 0 bytes, on size overflow or when the OS
    // refuses the allocation. The memory is zero-initialised by the OS.
    static PageAlignedBuffer Allocate(std::size_t bytes) noexcept;

    // Frees the pages back to the OS (idempotent).
    void Reset() noexcept;

    bool Valid() const noexcept { return data_ != nullptr; }
    std::byte* Data() noexcept { return data_; }
    const std::byte* Data() const noexcept { return data_; }
    // Bytes requested by the caller.
    std::size_t Size() const noexcept { return size_; }
    // Bytes actually committed (rounded up to whole pages).
    std::size_t CommittedBytes() const noexcept { return committed_; }

    static std::size_t PageSize() noexcept;

    // Process-wide diagnostics: bytes / blocks currently held by live buffers.
    static std::uint64_t LiveCommittedBytes() noexcept;
    static std::uint64_t LiveAllocations() noexcept;

private:
    std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t committed_ = 0;
};

}  // namespace yaiv::core
