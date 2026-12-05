// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/page_aligned_buffer.h"

#include <atomic>
#include <limits>
#include <utility>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#endif

namespace yaiv::core {

namespace {

std::atomic<std::uint64_t> g_liveBytes{0};
std::atomic<std::uint64_t> g_liveBlocks{0};

std::size_t QueryPageSize() noexcept {
#if defined(_WIN32)
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    return info.dwPageSize != 0 ? static_cast<std::size_t>(info.dwPageSize) : 4096u;
#else
    const long size = ::sysconf(_SC_PAGESIZE);
    return size > 0 ? static_cast<std::size_t>(size) : 4096u;
#endif
}

void* OsAllocate(std::size_t bytes) noexcept {
#if defined(_WIN32)
    return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

void OsFree(void* p, std::size_t bytes) noexcept {
#if defined(_WIN32)
    (void)bytes;
    ::VirtualFree(p, 0, MEM_RELEASE);
#else
    ::munmap(p, bytes);
#endif
}

}  // namespace

std::size_t PageAlignedBuffer::PageSize() noexcept {
    static const std::size_t size = QueryPageSize();
    return size;
}

PageAlignedBuffer::PageAlignedBuffer(PageAlignedBuffer&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      committed_(std::exchange(other.committed_, 0)) {}

PageAlignedBuffer& PageAlignedBuffer::operator=(PageAlignedBuffer&& other) noexcept {
    if (this != &other) {
        Reset();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        committed_ = std::exchange(other.committed_, 0);
    }
    return *this;
}

PageAlignedBuffer PageAlignedBuffer::Allocate(std::size_t bytes) noexcept {
    PageAlignedBuffer buffer;
    if (bytes == 0) {
        return buffer;
    }
    const std::size_t page = PageSize();
    if (bytes > std::numeric_limits<std::size_t>::max() - (page - 1)) {
        return buffer;
    }
    const std::size_t rounded = (bytes + page - 1) / page * page;
    void* p = OsAllocate(rounded);
    if (p == nullptr) {
        return buffer;
    }
    buffer.data_ = static_cast<std::byte*>(p);
    buffer.size_ = bytes;
    buffer.committed_ = rounded;
    g_liveBytes.fetch_add(rounded, std::memory_order_relaxed);
    g_liveBlocks.fetch_add(1, std::memory_order_relaxed);
    return buffer;
}

void PageAlignedBuffer::Reset() noexcept {
    if (data_ == nullptr) {
        return;
    }
    OsFree(data_, committed_);
    g_liveBytes.fetch_sub(committed_, std::memory_order_relaxed);
    g_liveBlocks.fetch_sub(1, std::memory_order_relaxed);
    data_ = nullptr;
    size_ = 0;
    committed_ = 0;
}

std::uint64_t PageAlignedBuffer::LiveCommittedBytes() noexcept {
    return g_liveBytes.load(std::memory_order_relaxed);
}

std::uint64_t PageAlignedBuffer::LiveAllocations() noexcept {
    return g_liveBlocks.load(std::memory_order_relaxed);
}

}  // namespace yaiv::core
