// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS JIT executable memory (see exec_mem.h).
#include "jit/exec_mem.h"

#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace nexus::jit {

size_t ExecArena::PageSize() {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwPageSize;
#else
    return static_cast<size_t>(sysconf(_SC_PAGESIZE));
#endif
}

ExecArena::ExecArena(size_t capacity) {
    const size_t page = PageSize();
    capacity_ = (capacity + page - 1) & ~(page - 1);
#if defined(_WIN32)
    base_ = static_cast<u8*>(VirtualAlloc(nullptr, capacity_, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY));
#else
    void* p = mmap(nullptr, capacity_, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    base_ = p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
#endif
    if (!base_) capacity_ = 0;
}

ExecArena::~ExecArena() {
    if (!base_) return;
#if defined(_WIN32)
    VirtualFree(base_, 0, MEM_RELEASE);
#else
    munmap(base_, capacity_);
#endif
}

bool ExecArena::Protect(size_t offset, size_t n, bool writable) {
    const size_t page = PageSize();
    const size_t start = offset & ~(page - 1), end = (offset + n + page - 1) & ~(page - 1);
#if defined(_WIN32)
    DWORD old;
    if (!VirtualProtect(base_ + start, end - start, writable ? PAGE_READWRITE : PAGE_EXECUTE_READ, &old)) return false;
    if (!writable) FlushInstructionCache(GetCurrentProcess(), base_ + start, end - start);
    return true;
#else
    return mprotect(base_ + start, end - start, writable ? (PROT_READ | PROT_WRITE) : (PROT_READ | PROT_EXEC)) == 0;
#endif
}

const void* ExecArena::Commit(const u8* code, size_t n) {
    if (!base_ || n == 0) return nullptr;
    const size_t off = (used_ + 15) & ~size_t{15};
    if (off + n > capacity_) return nullptr;
    if (!Protect(off, n, true)) return nullptr;
    std::memcpy(base_ + off, code, n);
    if (!Protect(off, n, false)) return nullptr;
#if defined(__aarch64__) && !defined(_WIN32)
    // the instruction cache does not see the data cache's writes by itself on ARM
    __builtin___clear_cache(reinterpret_cast<char*>(base_ + off), reinterpret_cast<char*>(base_ + off + n));
#endif
    used_ = off + n;
    return base_ + off;
}

void ExecArena::Reset() {
    if (!base_) return;
    Protect(0, capacity_, true);
#if defined(__aarch64__)
    std::memset(base_, 0, used_);    // UDF #0
#else
    std::memset(base_, 0xCC, used_); // int3: stale entry points trap instead of running old code
#endif
    Protect(0, capacity_, false);
#if defined(__aarch64__) && !defined(_WIN32)
    __builtin___clear_cache(reinterpret_cast<char*>(base_), reinterpret_cast<char*>(base_ + used_));
#endif
    used_ = 0;
}

} // namespace nexus::jit
