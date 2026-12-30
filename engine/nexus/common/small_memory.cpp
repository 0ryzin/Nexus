// SPDX-License-Identifier: GPL-3.0-or-later
// operator new and delete for small objects, for the engine alone. Every draw of a game makes and drops dozens of them (lists of
// textures, keys, functions), and the system's heap took 6 % of the graphics thread's time for it on Windows (Final Fantasy
// Resonance, build 32). Here each thread keeps those it dropped for the next ones of their size; what it has too many of, others may
// have. Memory that was small objects once stays that. Larger ones are the system's. Original NEXUS code.
//
// Only where all that the engine calls is linked into it (the Windows build): what one library makes with the usual `new`, another may
// drop. NEXUS_SMALL_MEMORY: for a program of its own, as its test.
#if defined(__MINGW32__) && !defined(NEXUS_SMALL_MEMORY)
#define NEXUS_SMALL_MEMORY 1
#endif

#include "common/small_memory.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <new>

#if NEXUS_SMALL_MEMORY

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace {

constexpr std::size_t kLargest = 1024, kUnit = 16, kKinds = kLargest / kUnit; // one kind for each 16 bytes
constexpr std::size_t kRegion = std::size_t{4} << 30, kStep = std::size_t{1} << 20, kPart = std::size_t{64} << 10; // address space for all; how much memory is asked for, and cut up for a kind, at once
constexpr unsigned Several(std::size_t kind) { const std::size_t n = 4096 / ((kind + 1) * kUnit); return static_cast<unsigned>(n < 4 ? 4 : n > 64 ? 64 : n); } // that go from hand to hand

struct Free { Free* next; Free* list; }; // (`list`: of the first of several, the first of the next several)

// Shared by all threads.
struct Kind {
    std::mutex lock;
    Free* lists = nullptr;                // several each
    char* fresh = nullptr; char* end = nullptr; // never used so far
};
Kind kinds[kKinds];
std::atomic<char*> region{nullptr};
std::mutex region_lock;
std::size_t used = 0, there = 0; // of the region
bool refused = false;
unsigned char kind_of[kRegion / kPart]; // each part's

char* Part(std::size_t kind) { // 64 KiB more, or null
    const std::lock_guard<std::mutex> g(region_lock);
    if (refused) return nullptr;
    char* base = region.load(std::memory_order_relaxed);
    if (!base) {
#if defined(_WIN32)
        base = static_cast<char*>(VirtualAlloc(nullptr, kRegion, MEM_RESERVE, PAGE_READWRITE));
#else
        void* const p = mmap(nullptr, kRegion, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        base = p == MAP_FAILED ? nullptr : static_cast<char*>(p);
#endif
        if (!base) { refused = true; return nullptr; }
        region.store(base, std::memory_order_release);
    }
    if (used == there) {
        if (there == kRegion) return nullptr;
#if defined(_WIN32)
        if (!VirtualAlloc(base + there, kStep, MEM_COMMIT, PAGE_READWRITE)) return nullptr;
#else
        if (mprotect(base + there, kStep, PROT_READ | PROT_WRITE)) return nullptr;
#endif
        there += kStep;
    }
    char* const p = base + used;
    kind_of[used / kPart] = static_cast<unsigned char>(kind);
    used += kPart;
    return p;
}

struct Mine { Free* first[kKinds]; unsigned count[kKinds]; Mine* next; };
struct AtEnd { ~AtEnd(); void Here() {} };
thread_local AtEnd at_end;
Mine* left = nullptr; // of threads that ended (region_lock)
Mine* New() {
    { const std::lock_guard<std::mutex> g(region_lock); if (Mine* const m = left) { left = m->next; m->next = nullptr; return m; } }
    void* const p = std::calloc(1, sizeof(Mine));
    if (!p) std::abort();
    return static_cast<Mine*>(p);
}
#if defined(_WIN32) && defined(__x86_64__) && !defined(_MSC_VER)
// Where a thread's own are: in a slot of its block, as in common/thread_block.h (a thread_local is a library call here, half of the time).
unsigned slot = 0;
constexpr unsigned kMore = 0x10000;
inline Mine* At(unsigned at) {
    if (at < kMore) [[likely]] { Mine* p; __asm__("movq %%gs:(%1), %0" : "=r"(p) : "r"(static_cast<unsigned long long>(at))); return p; }
    Mine** table;
    __asm__("movq %%gs:0x1780, %0" : "=r"(table));
    return table ? table[at - kMore] : nullptr;
}
DWORD Index() { static const DWORD index = TlsAlloc(); return index; }
[[gnu::noinline]] Mine& Slow() {
    const DWORD index = Index();
    if (index == TLS_OUT_OF_INDEXES) std::abort(); // (1,088 are there)
    Mine* m = static_cast<Mine*>(TlsGetValue(index));
    if (!m) { m = New(); TlsSetValue(index, m); at_end.Here(); }
    const unsigned at = index < 64 ? 0x1480u + 8 * index : kMore + index - 64;
    if (At(at) == m) __atomic_store_n(&slot, at, __ATOMIC_RELEASE);
    return *m;
}
inline Mine& My() {
    if (const unsigned at = slot) [[likely]] if (Mine* const m = At(at)) [[likely]] return *m;
    return Slow();
}
void Gone() { TlsSetValue(Index(), nullptr); }
#else
thread_local Mine* mine = nullptr;
[[gnu::noinline]] Mine& Slow() { mine = New(); at_end.Here(); return *mine; }
inline Mine& My() { return mine ? *mine : Slow(); }
void Gone() { mine = nullptr; }
#endif

Free* Take(Mine& mine, std::size_t kind) { // several from the others: one to use, the rest are mine
    Kind& k = kinds[kind];
    const std::size_t size = (kind + 1) * kUnit;
    const unsigned n = Several(kind);
    const std::lock_guard<std::mutex> g(k.lock);
    if (Free* const f = k.lists) {
        k.lists = f->list;
        mine.first[kind] = f->next;
        mine.count[kind] = n - 1;
        return f;
    }
    if (k.fresh == k.end) {
        if (!(k.fresh = Part(kind))) { k.end = nullptr; return nullptr; }
        k.end = k.fresh + kPart / size * size;
    }
    Free* const f = reinterpret_cast<Free*>(k.fresh);
    k.fresh += size;
    unsigned got = 0;
    Free* list = nullptr;
    for (; got + 1 < n && k.fresh != k.end; ++got, k.fresh += size) { Free* const q = reinterpret_cast<Free*>(k.fresh); q->next = list; list = q; }
    mine.first[kind] = list;
    mine.count[kind] = got;
    return f;
}
void Give(Mine& mine, std::size_t kind) { // several of mine to the others
    Free* const f = mine.first[kind];
    Free* last = f;
    const unsigned n = Several(kind);
    for (unsigned i = 1; i < n; ++i) last = last->next;
    mine.first[kind] = last->next;
    mine.count[kind] -= n;
    last->next = nullptr;
    Kind& k = kinds[kind];
    const std::lock_guard<std::mutex> g(k.lock);
    f->list = k.lists;
    k.lists = f;
}
AtEnd::~AtEnd() { // what the thread kept goes to the next thread that begins (and what it still drops from here on to one of its own again)
    Mine& m = My();
    for (std::size_t k = 0; k < kKinds; ++k) while (m.count[k] >= Several(k)) Give(m, k);
    Gone();
    const std::lock_guard<std::mutex> g(region_lock);
    m.next = left;
    left = &m;
}

void* System(std::size_t n) {
    for (;;) {
        if (void* const p = std::malloc(n ? n : 1)) return p;
        if (const std::new_handler h = std::get_new_handler()) h(); else throw std::bad_alloc();
    }
}

} // namespace

namespace nexus {
std::size_t SmallMemory() { const std::lock_guard<std::mutex> g(region_lock); return there; }
} // namespace nexus

void* operator new(std::size_t n) {
    if (n > kLargest) return System(n);
    const std::size_t kind = n ? (n - 1) / kUnit : 0;
    Mine& mine = My();
    if (Free* const f = mine.first[kind]) [[likely]] { mine.first[kind] = f->next; --mine.count[kind]; return f; }
    if (Free* const f = Take(mine, kind)) return f;
    return System(n);
}
void operator delete(void* p) noexcept {
    if (!p) return;
    const char* const base = region.load(std::memory_order_acquire);
    const std::size_t at = static_cast<std::size_t>(static_cast<char*>(p) - base);
    if (!base || at >= kRegion) { std::free(p); return; }
    const std::size_t kind = kind_of[at / kPart];
    Mine& mine = My();
    Free* const f = static_cast<Free*>(p);
    f->next = mine.first[kind];
    mine.first[kind] = f;
    if (++mine.count[kind] >= 2 * Several(kind)) Give(mine, kind);
}
void operator delete(void* p, std::size_t) noexcept { operator delete(p); }

#else
namespace nexus {
std::size_t SmallMemory() { return 0; }
} // namespace nexus
#endif
