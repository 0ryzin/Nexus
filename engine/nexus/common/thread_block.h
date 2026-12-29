// SPDX-License-Identifier: GPL-3.0-or-later
// What each thread keeps for itself on paths that run for every access to guest memory. An ordinary thread_local, but in Windows
// builds made with GCC those are looked up by a library call each time (emulated TLS); there it is a slot of the thread's own
// block, which one instruction reads. Original NEXUS code.
#pragma once

#include <atomic>

#include "common/types.h"

namespace nexus {

struct ThreadBlock {
    unsigned number = Next(); // threads count from 0
    struct Found { u64 generation = 0, lo = 0, hi = 0; const void* what = nullptr; } found[64]; // gpu::AddressSpace::Find

private:
    static unsigned Next() { static std::atomic<unsigned> next{0}; return next.fetch_add(1, std::memory_order_relaxed); }
};

#if defined(_WIN32) && defined(__x86_64__) && !defined(_MSC_VER)
namespace thread_block {
extern unsigned slot;     // where the slot is from the start of the thread's block (0: not known yet, or too far)
ThreadBlock& Slow();
}
inline ThreadBlock& MyThread() {
    if (const unsigned at = thread_block::slot) [[likely]] {
        ThreadBlock* p;
        __asm__("movq %%gs:(%1), %0" : "=r"(p) : "r"(static_cast<u64>(at)));
        if (p) [[likely]] return *p;
    }
    return thread_block::Slow();
}
#else
inline ThreadBlock& MyThread() {
    static thread_local ThreadBlock mine;
    return mine;
}
#endif

} // namespace nexus
