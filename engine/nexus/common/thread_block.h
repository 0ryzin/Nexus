// SPDX-License-Identifier: GPL-3.0-or-later
// What each thread keeps for itself on paths that run for every access to guest memory. An ordinary thread_local, but in Windows
// builds made with GCC those are looked up by a library call each time (emulated TLS); there it is a slot of the thread's own
// block, which one instruction reads. Original NEXUS code.
#pragma once

#include <atomic>
#include <memory>

#include "common/types.h"

namespace nexus {

struct ThreadBlock {
    unsigned number = Next(); // threads count from 0
    // A page of GPU memory that this thread read lately and that no work of the graphics card is in the way of (gpu::AddressSpace::Read).
    struct Lens {
        u64 page = ~u64{0}, generation = 0, changes = 0, memory_generation = 0, cpu = 0;
        const void* memory = nullptr; // GuestMemory
        const u8* host = nullptr;     // null: the page cannot be read this way, `again` counts down to the next try
        std::shared_ptr<const void> owner;
        unsigned again = 0;
    } lenses[64];
    struct Found { u64 generation = 0, lo = 0, hi = 0; const void* what = nullptr; } found[64]; // gpu::AddressSpace::Find

private:
    static unsigned Next() { static std::atomic<unsigned> next{0}; return next.fetch_add(1, std::memory_order_relaxed); }
};

#if defined(_WIN32) && defined(__x86_64__) && !defined(_MSC_VER)
namespace thread_block {
// Where the slot is: from the start of the thread's block for the first 64 of a process; kMore and up: its number among the later ones,
// which are in a table that the block points to; 0: not known yet.
extern unsigned slot;
constexpr unsigned kMore = 0x10000;
inline ThreadBlock* At(unsigned at) {
    if (at < kMore) [[likely]] {
        ThreadBlock* p;
        __asm__("movq %%gs:(%1), %0" : "=r"(p) : "r"(static_cast<u64>(at)));
        return p;
    }
    ThreadBlock** table;
    __asm__("movq %%gs:0x1780, %0" : "=r"(table)); // (no table: the thread has not used any of them)
    return table ? table[at - kMore] : nullptr;
}
ThreadBlock& Slow();
}
inline ThreadBlock& MyThread() {
    if (const unsigned at = thread_block::slot) [[likely]] {
        if (ThreadBlock* const p = thread_block::At(at)) [[likely]] return *p;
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
