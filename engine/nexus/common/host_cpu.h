// SPDX-License-Identifier: GPL-3.0-or-later
// What the host's processor can do. Original NEXUS code.
#pragma once

#include "common/types.h"

#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

#if defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#endif

namespace nexus {

// AVX2 and FMA, and the system keeps their registers.
inline bool HostHasAvx2Fma() {
#if defined(__x86_64__) || defined(_M_X64)
    static const bool has = [] {
        u32 r[4] = {};
#if defined(_MSC_VER)
        int t[4];
        __cpuid(t, 1); for (int k = 0; k < 4; ++k) r[k] = static_cast<u32>(t[k]);
#else
        if (!__get_cpuid(1, &r[0], &r[1], &r[2], &r[3])) return false;
#endif
        if (!(r[2] >> 12 & 1) || !(r[2] >> 27 & 1) || !(r[2] >> 28 & 1)) return false; // FMA, OSXSAVE, AVX
        u32 xcr0;
#if defined(_MSC_VER)
        xcr0 = static_cast<u32>(_xgetbv(0));
        __cpuidex(t, 7, 0); for (int k = 0; k < 4; ++k) r[k] = static_cast<u32>(t[k]);
#else
        u32 high;
        __asm__ volatile("xgetbv" : "=a"(xcr0), "=d"(high) : "c"(0));
        if (!__get_cpuid_count(7, 0, &r[0], &r[1], &r[2], &r[3])) return false;
#endif
        return (xcr0 & 6) == 6 && (r[1] >> 5 & 1); // XMM and YMM state kept; AVX2
    }();
    return has;
#else
    return false;
#endif
}

// The processor's own AES instructions (AES-NI; the ARMv8 cryptographic extension).
inline bool HostHasAes() {
#if defined(__x86_64__) || defined(_M_X64)
    static const bool has = [] {
        u32 r[4] = {};
#if defined(_MSC_VER)
        int t[4];
        __cpuid(t, 1); for (int k = 0; k < 4; ++k) r[k] = static_cast<u32>(t[k]);
#else
        if (!__get_cpuid(1, &r[0], &r[1], &r[2], &r[3])) return false;
#endif
        return (r[2] >> 25 & 1) && (r[2] >> 19 & 1); // AES, SSE4.1
    }();
    return has;
#elif defined(__aarch64__) && defined(__linux__)
    static const bool has = getauxval(AT_HWCAP) >> 3 & 1; // HWCAP_AES
    return has;
#else
    return false;
#endif
}

} // namespace nexus
