// SPDX-License-Identifier: GPL-3.0-or-later
// Host allocations that back guest memory. They are aligned to, and padded to a multiple of,
// kHostAllocationAlign (64 KiB), so that a GPU driver can use them in place: Vulkan's
// VK_EXT_external_memory_host requires the pointer and size to be multiples of the device's
// minImportedHostPointerAlignment, which drivers report as 4 KiB or 64 KiB. Zero-filled.
// Original NEXUS code.
#pragma once
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <malloc.h> // _aligned_malloc, _aligned_free
#endif
#include <memory>
#include <new>

#include "common/types.h"

namespace nexus {

constexpr u64 kHostAllocationAlign = u64{64} << 10;

inline u64 HostAllocationSize(u64 size) { return (size + kHostAllocationAlign - 1) & ~(kHostAllocationAlign - 1); }

struct HostAllocationFree {
    void operator()(u8* p) const {
#ifdef _WIN32
        _aligned_free(p);
#else
        std::free(p);
#endif
    }
};
using HostAllocation = std::unique_ptr<u8[], HostAllocationFree>;

// `size` bytes (at least one alignment unit), zeroed; throws std::bad_alloc on failure.
inline HostAllocation AllocateHost(u64 size) {
    const u64 n = HostAllocationSize(size ? size : 1);
#ifdef _WIN32
    void* p = _aligned_malloc(static_cast<size_t>(n), static_cast<size_t>(kHostAllocationAlign));
#else
    void* p = std::aligned_alloc(static_cast<size_t>(kHostAllocationAlign), static_cast<size_t>(n));
#endif
    if (!p) throw std::bad_alloc();
    std::memset(p, 0, static_cast<size_t>(n));
    return HostAllocation(static_cast<u8*>(p));
}

} // namespace nexus
