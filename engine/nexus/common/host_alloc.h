// SPDX-License-Identifier: GPL-3.0-or-later
// Host allocations that back guest memory. They are aligned to, and padded to a multiple of,
// kHostAllocationAlign (64 KiB), so that a GPU driver can use them in place: Vulkan's
// VK_EXT_external_memory_host requires the pointer and size to be multiples of the device's
// minImportedHostPointerAlignment, which drivers report as 4 KiB or 64 KiB. Original NEXUS code.
//
// The memory comes from the system directly: it is zero without being written, and takes room in the
// computer's memory only where the guest uses it (a game's heap is several GB, much of it never touched).
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#ifdef _WIN32
extern "C" __declspec(dllimport) void* __stdcall VirtualAlloc(void*, std::size_t, unsigned long, unsigned long); // (without all of windows.h)
extern "C" __declspec(dllimport) int __stdcall VirtualFree(void*, std::size_t, unsigned long);
#else
#include <sys/mman.h>
#endif

#include "common/types.h"

namespace nexus {

constexpr u64 kHostAllocationAlign = u64{64} << 10;

inline u64 HostAllocationSize(u64 size) { return (size + kHostAllocationAlign - 1) & ~(kHostAllocationAlign - 1); }

struct HostAllocationFree {
    u64 size = 0;
    void operator()(u8* p) const {
#ifdef _WIN32
        VirtualFree(p, 0, 0x8000); // MEM_RELEASE
#else
        munmap(p, static_cast<size_t>(size));
#endif
    }
};
using HostAllocation = std::unique_ptr<u8[], HostAllocationFree>;

// `size` bytes (at least one alignment unit), zero; throws std::bad_alloc on failure.
inline HostAllocation AllocateHost(u64 size) {
    const u64 n = HostAllocationSize(size ? size : 1);
#ifdef _WIN32
    void* p = VirtualAlloc(nullptr, static_cast<size_t>(n), 0x3000, 4); // MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE; always 64 KiB aligned
    if (!p) throw std::bad_alloc();
#else
    // pages are 4 KiB or 16 KiB: take one alignment more and give back what is too much
    void* const all = mmap(nullptr, static_cast<size_t>(n + kHostAllocationAlign), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (all == MAP_FAILED) throw std::bad_alloc();
    u8* const from = static_cast<u8*>(all);
    const size_t before = static_cast<size_t>(-reinterpret_cast<std::uintptr_t>(from) & (kHostAllocationAlign - 1));
    u8* const p = from + before;
    if (before) munmap(from, before);
    munmap(p + n, static_cast<size_t>(kHostAllocationAlign) - before);
#endif
    return HostAllocation(static_cast<u8*>(p), HostAllocationFree{n});
}

} // namespace nexus
