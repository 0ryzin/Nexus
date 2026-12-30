// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: the host's floating-point status and control registers around generated code, whose
// floating-point instructions run on the host's unit (simd.h). The host's sticky flags are the guest's while it runs.
#pragma once
#include "common/types.h"

#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

namespace nexus::jit {

#if defined(__x86_64__) || defined(_M_X64)
constexpr u32 kDefaultMxcsr = 0x1F80; // every exception masked, round to nearest, no flush to zero, no flags
// The flags raised since they were last taken, as FPSR has them (IOC, DZC, OFC, UFC, IXC); clears them.
inline u32 TakeHostFpFlags() {
    const u32 m = _mm_getcsr();
    if (!(m & 0x3F)) return 0;
    _mm_setcsr(m & ~0x3Fu);
    return (m & 1) | (m >> 2 & 1) << 1 | (m >> 3 & 1) << 2 | (m >> 4 & 1) << 3 | (m >> 5 & 1) << 4; // (DE has no counterpart)
}
class KeepHostFpFlags {
public:
    KeepHostFpFlags() : was_(_mm_getcsr()) {}
    ~KeepHostFpFlags() { if (_mm_getcsr() != was_) _mm_setcsr(was_); }
private:
    u32 was_;
};
class ClearHostFpFlags {
public:
    ~ClearHostFpFlags() { if (const u32 m = _mm_getcsr(); m & 0x3F) _mm_setcsr(m & ~0x3Fu); }
};
// From entering generated code for the first time until the Jit returns to its caller. FPCR.FZ is MXCSR's DAZ and FZ; what else FPCR
// can say has no host floating point, or needs none (default NaNs: the interpreter makes all NaNs).
class GuestFpMode {
public:
    GuestFpMode() : was_(_mm_getcsr()) { _mm_setcsr(kDefaultMxcsr); }
    void Set(u32 fpcr) {
        const bool flush = fpcr >> 24 & 1;
        if (flush == flush_) return;
        flush_ = flush;
        _mm_setcsr(kDefaultMxcsr | (flush ? 0x8040u : 0u)); // (its flags are taken after each run)
    }
    ~GuestFpMode() { _mm_setcsr(was_); }
private:
    u32 was_;
    bool flush_ = false;
};
#elif defined(__aarch64__)
inline u64 ReadFpsr() { u64 v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)); return v; }
inline void WriteFpsr(u64 v) { __asm__ volatile("msr fpsr, %0" : : "r"(v)); }
constexpr u32 kFpsrFlags = 0x0800009F; // QC, IDC, IXC, UFC, OFC, DZC, IOC
inline u32 TakeHostFpFlags() {
    const u64 v = ReadFpsr();
    if (v & kFpsrFlags) WriteFpsr(0);
    return static_cast<u32>(v) & kFpsrFlags;
}
class KeepHostFpFlags {
public:
    KeepHostFpFlags() : was_(ReadFpsr()) {}
    ~KeepHostFpFlags() { WriteFpsr(was_); }
private:
    u64 was_;
};
class ClearHostFpFlags {
public:
    ~ClearHostFpFlags() { WriteFpsr(0); }
};
// The guest's own FPCR (its trap enables are never set; cpu/a64_interp.cpp keeps them 0). It only changes
// between blocks that leave generated code.
class GuestFpMode {
public:
    GuestFpMode() : fpsr_(ReadFpsr()) {
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_));
        now_ = fpcr_;
        WriteFpsr(0);
    }
    void Set(u32 fpcr) {
        if (now_ == fpcr) return;
        now_ = fpcr;
        __asm__ volatile("msr fpcr, %0" : : "r"(now_));
    }
    ~GuestFpMode() { __asm__ volatile("msr fpcr, %0" : : "r"(fpcr_)); WriteFpsr(fpsr_); }
private:
    u64 fpsr_, fpcr_ = 0, now_ = 0;
};
#else
inline u32 TakeHostFpFlags() { return 0; }
struct KeepHostFpFlags { ~KeepHostFpFlags() {} };
struct ClearHostFpFlags { ~ClearHostFpFlags() {} };
struct GuestFpMode { ~GuestFpMode() {} void Set(u32) {} };
#endif

} // namespace nexus::jit
