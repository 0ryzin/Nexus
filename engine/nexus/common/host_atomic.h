// SPDX-License-Identifier: GPL-3.0-or-later
// Atomic access to host bytes that hold guest memory, for emulated cores that run on several host threads.
// Original NEXUS code.
//
//  * HostLoad and HostStore copy like memcpy, but an aligned value of 1, 2, 4 or 8 bytes in one access (what
//    the architecture calls single-copy atomic), so that another core never sees half of it.
//  * HostCas is a store-exclusive: it stores `desired` if the bytes still are `expected` (1 to 16 bytes, aligned).
//    It is a full barrier.
#pragma once
#include <atomic>
#include <cstring>

#include "common/types.h"

namespace nexus {

namespace detail {
template <typename T> void LoadOne(void* to, const u8* p) { const T v = __atomic_load_n(reinterpret_cast<const T*>(p), __ATOMIC_ACQUIRE); std::memcpy(to, &v, sizeof v); }
template <typename T> void StoreOne(u8* p, const void* from) { T v; std::memcpy(&v, from, sizeof v); __atomic_store_n(reinterpret_cast<T*>(p), v, __ATOMIC_RELEASE); }
template <typename T> bool CasOne(u8* p, const void* expected, const void* desired) {
    T e, d;
    std::memcpy(&e, expected, sizeof e);
    std::memcpy(&d, desired, sizeof d);
    return __atomic_compare_exchange_n(reinterpret_cast<T*>(p), &e, d, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
#if defined(__x86_64__) || defined(_M_X64)
inline bool Cas16(u8* p, const u64 (&e)[2], const u64 (&d)[2]) {
    bool ok;
    u64 lo = e[0], hi = e[1];
    __asm__ __volatile__("lock cmpxchg16b %1\n\tsete %0" : "=q"(ok), "+m"(*reinterpret_cast<u64(*)[2]>(p)), "+a"(lo), "+d"(hi) : "b"(d[0]), "c"(d[1]) : "cc", "memory");
    return ok;
}
#elif defined(__aarch64__)
inline bool Cas16(u8* p, const u64 (&e)[2], const u64 (&d)[2]) {
    u64 a, b;
    u32 failed;
    // (when the bytes differ, what was read is written back: only then was the pair read in one piece)
    __asm__ __volatile__("dmb ish\n1: ldaxp %0, %1, [%3]\n\tcmp %0, %4\n\tccmp %1, %5, #0, eq\n\tb.ne 2f\n\tstlxp %w2, %6, %7, [%3]\n\tcbnz %w2, 1b\n\tb 3f\n"
                         "2: stlxp %w2, %0, %1, [%3]\n\tcbnz %w2, 1b\n\tmov %w2, #1\n3: dmb ish"
                         : "=&r"(a), "=&r"(b), "=&r"(failed) : "r"(p), "r"(e[0]), "r"(e[1]), "r"(d[0]), "r"(d[1]) : "cc", "memory");
    return !failed;
}
#endif
} // namespace detail

inline void HostLoad(void* to, const u8* p, size_t n) {
    if (!(reinterpret_cast<uintptr_t>(p) & (n - 1))) switch (n) {
        case 1: return detail::LoadOne<u8>(to, p);
        case 2: return detail::LoadOne<u16>(to, p);
        case 4: return detail::LoadOne<u32>(to, p);
        case 8: return detail::LoadOne<u64>(to, p);
        case 16: detail::LoadOne<u64>(to, p); return detail::LoadOne<u64>(static_cast<u8*>(to) + 8, p + 8);
    }
    std::memcpy(to, p, n);
}
inline void HostStore(u8* p, const void* from, size_t n) {
    if (!(reinterpret_cast<uintptr_t>(p) & (n - 1))) switch (n) {
        case 1: return detail::StoreOne<u8>(p, from);
        case 2: return detail::StoreOne<u16>(p, from);
        case 4: return detail::StoreOne<u32>(p, from);
        case 8: return detail::StoreOne<u64>(p, from);
        case 16: detail::StoreOne<u64>(p, from); return detail::StoreOne<u64>(p + 8, static_cast<const u8*>(from) + 8);
    }
    std::memcpy(p, from, n);
}
inline bool HostCas(u8* p, const void* expected, const void* desired, size_t n) {
    switch (n) {
    case 1: return detail::CasOne<u8>(p, expected, desired);
    case 2: return detail::CasOne<u16>(p, expected, desired);
    case 4: return detail::CasOne<u32>(p, expected, desired);
    case 8: return detail::CasOne<u64>(p, expected, desired);
    default: {
        u64 e[2], d[2];
        std::memcpy(e, expected, 16);
        std::memcpy(d, desired, 16);
        return detail::Cas16(p, e, d);
    }
    }
}
inline void HostFence() { std::atomic_thread_fence(std::memory_order_seq_cst); }

} // namespace nexus
