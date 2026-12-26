// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS JIT executable memory (see exec_mem.h).
#include "jit/exec_mem.h"

#include <algorithm>
#include <cstring>

#include "common/memory_use.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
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

// One piece of memory seen twice, where the system allows it: code is written through one view and run through the
// other, so adding a block changes no page's protection (which costs two system calls and an interruption of every other
// thread). Otherwise one view, whose pages change from writable to executable.
ExecArena::ExecArena(size_t capacity) {
    const size_t page = PageSize();
    capacity_ = (capacity + page - 1) & ~(page - 1);
#if defined(_WIN32)
    const u64 size = capacity_;
    if (HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE | SEC_RESERVE, static_cast<DWORD>(size >> 32), static_cast<DWORD>(size), nullptr)) {
        write_ = static_cast<u8*>(MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
        base_ = static_cast<u8*>(MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0));
        CloseHandle(h); // (the views keep it)
        if (write_ && base_ && Need(1)) return;
        if (write_) UnmapViewOfFile(write_);
        if (base_) UnmapViewOfFile(base_);
        write_ = base_ = nullptr;
    }
    base_ = static_cast<u8*>(VirtualAlloc(nullptr, capacity_, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY));
#else
#if defined(__linux__)
    if (const int fd = memfd_create("nexus-jit", MFD_CLOEXEC); fd >= 0) {
        if (ftruncate(fd, static_cast<off_t>(capacity_)) == 0) {
            void* w = mmap(nullptr, capacity_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            void* x = w == MAP_FAILED ? MAP_FAILED : mmap(nullptr, capacity_, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
            if (x != MAP_FAILED) { write_ = static_cast<u8*>(w); base_ = static_cast<u8*>(x); }
            else if (w != MAP_FAILED) munmap(w, capacity_);
        }
        close(fd);
        if (base_) return;
    }
#endif
    void* p = mmap(nullptr, capacity_, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    base_ = p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
#endif
    if (!base_) capacity_ = 0;
}

ExecArena::~ExecArena() {
    if (!base_) return;
    MemoryUse::Of().code -= used_;
#if defined(_WIN32)
    if (write_) { UnmapViewOfFile(write_); UnmapViewOfFile(base_); } else VirtualFree(base_, 0, MEM_RELEASE);
#else
    if (write_) munmap(write_, capacity_);
    munmap(base_, capacity_);
#endif
}

// Memory for the first n bytes (Windows counts what is committed, so it is not all taken at once).
bool ExecArena::Need(size_t n) {
#if defined(_WIN32)
    constexpr size_t step = 1u << 20;
    if (!write_ || n <= committed_) return true;
    const size_t to = std::min(capacity_, (n + step - 1) & ~(step - 1));
    if (!VirtualAlloc(write_ + committed_, to - committed_, MEM_COMMIT, PAGE_READWRITE)) return false;
    committed_ = to;
#else
    (void)n;
#endif
    return true;
}

bool ExecArena::Protect(size_t offset, size_t n, bool writable) {
    if (write_) {
#if defined(_WIN32)
        if (!writable) FlushInstructionCache(GetCurrentProcess(), base_ + offset, n);
#endif
        return true;
    }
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
    if (off + n > capacity_ || !Need(off + n)) return nullptr;
    if (!Protect(off, n, true)) return nullptr;
    std::memcpy((write_ ? write_ : base_) + off, code, n);
    if (!Protect(off, n, false)) return nullptr;
#if defined(__aarch64__) && !defined(_WIN32)
    // the instruction cache does not see the data cache's writes by itself on ARM (data caches are physically tagged there:
    // cleaning by either view's address does)
    __builtin___clear_cache(reinterpret_cast<char*>(base_ + off), reinterpret_cast<char*>(base_ + off + n));
#endif
    MemoryUse::Of().code += off + n - used_;
    used_ = off + n;
    return base_ + off;
}

void ExecArena::Reset() {
    if (!base_ || !used_) return;
    MemoryUse::Of().code -= used_;
    Protect(0, used_, true);
    u8* const w = write_ ? write_ : base_;
#if defined(__aarch64__)
    std::memset(w, 0, used_);    // UDF #0
#else
    std::memset(w, 0xCC, used_); // int3: stale entry points trap instead of running old code
#endif
    Protect(0, used_, false);
#if defined(__aarch64__) && !defined(_WIN32)
    __builtin___clear_cache(reinterpret_cast<char*>(base_), reinterpret_cast<char*>(base_ + used_));
#endif
    used_ = 0;
}

} // namespace nexus::jit
