// SPDX-License-Identifier: GPL-3.0-or-later
// Internal to the AArch32 interpreter (a32_interp.cpp, a32_thumb.cpp): the per-instruction execution
// context and the bit helpers. Original NEXUS code.
#pragma once
#include <cstring>

#include "cpu/a32_interp.h"

namespace nexus::cpu {

namespace a32 {

constexpr u32 Bits(u32 w, unsigned hi, unsigned lo) { return (w >> lo) & ((hi - lo == 31) ? ~0u : ((1u << (hi - lo + 1)) - 1)); }
constexpr bool Bit(u32 w, unsigned b) { return (w >> b) & 1; }
// Pattern over the 32 instruction bits, most significant first ('0', '1', 'x'); spaces ignored.
constexpr bool P(u32 w, const char* pat) {
    int b = 31;
    for (const char* c = pat; *c; ++c) {
        if (*c == ' ') continue;
        if (*c != 'x' && static_cast<u32>(*c - '0') != ((w >> b) & 1)) return false;
        --b;
    }
    return true;
}
constexpr u32 Ror32(u32 v, unsigned r) { r &= 31; return r ? (v >> r) | (v << (32 - r)) : v; }
inline u32 Sat(i64 v, unsigned bits, bool& sat) { // signed saturate to `bits`
    const i64 hi = (i64{1} << (bits - 1)) - 1, lo = -(i64{1} << (bits - 1));
    if (v > hi) { sat = true; return static_cast<u32>(hi); }
    if (v < lo) { sat = true; return static_cast<u32>(lo); }
    return static_cast<u32>(v);
}
inline u32 USat(i64 v, unsigned bits, bool& sat) {
    const i64 hi = bits >= 32 ? 0xFFFFFFFFll : (i64{1} << bits) - 1;
    if (v > hi) { sat = true; return static_cast<u32>(hi); }
    if (v < 0) { sat = true; return 0; }
    return static_cast<u32>(v);
}

} // namespace a32
using namespace a32;

struct A32Exec {
    A32Interpreter& I;
    State& s;
    GuestMemory& m;
    const u32 w;       // A32 word, or a T32 instruction (16-bit: the halfword; 32-bit: hw1 << 16 | hw2)
    const bool exec;
    const u32 pc;      // address of this instruction
    u32 next;          // address of the next instruction (changed by branches)
    const bool thumb;  // executing in T32 state

    A32Exec(A32Interpreter& in, u32 word, unsigned size = 4)
        : I(in), s(in.s_), m(in.mem_), w(word), exec(in.exec_), pc(static_cast<u32>(in.s_.pc)), next(pc + size), thumb(in.s_.thumb) {}

    // ---------------- results ----------------
    HaltInfo Ok(const char* name) { HaltInfo h; h.reason = Halt::None; h.word = w; h.what = name; return h; }
    HaltInfo Undef() { HaltInfo h; h.reason = Halt::Undefined; h.word = w; h.what = "undefined"; return h; }
    // UNPREDICTABLE encodings (register 15 where not allowed, should-be-zero/one fields, overlapping
    // writeback): reported as undefined; "what" says which, so tests can tell them from UNDEFINED.
    HaltInfo Unpred() { HaltInfo h; h.reason = Halt::Undefined; h.word = w; h.what = "unpredictable"; return h; }
    HaltInfo Unsup(const char* what) { HaltInfo h; h.reason = Halt::Unsupported; h.word = w; h.what = what; return h; }
    HaltInfo Fault(MemFault f, u32 addr, Access a) {
        HaltInfo h;
        h.reason = Halt::MemoryFault; h.word = w; h.addr = addr; h.fault = f; h.access = a;
        h.what = a == Access::Write ? "store" : "load";
        return h;
    }

    // ---------------- registers and flags ----------------
    u32 R(unsigned n) const { return n == 15 ? pc + (thumb ? 4 : 8) : static_cast<u32>(s.x[n]); }
    void W(unsigned n, u32 v) { s.x[n] = v; } // n != 15 (callers handle the PC)
    void SetNZ(u32 r) { s.n = r >> 31; s.z = r == 0; }
    // PC writes
    void BranchWritePC(u32 a) { next = thumb ? a & ~1u : a & ~3u; }
    bool BXWritePC(u32 a) { // false: UNPREDICTABLE target (ARM state with bit 1 set)
        if (a & 1) { s.thumb = true; next = a & ~1u; return true; }
        if (a & 2) return false;
        s.thumb = false;
        next = a;
        return true;
    }

    bool CondPassed(u32 cond) const {
        bool r;
        switch (cond >> 1) {
        case 0: r = s.z; break;
        case 1: r = s.c; break;
        case 2: r = s.n; break;
        case 3: r = s.v; break;
        case 4: r = s.c && !s.z; break;
        case 5: r = s.n == s.v; break;
        case 6: r = s.n == s.v && !s.z; break;
        default: r = true; break;
        }
        return (cond & 1) && cond != 15 ? !r : r;
    }

    // Shift_C (A8.4.3). type: 0 LSL, 1 LSR, 2 ASR, 3 ROR (amount 0 with RRX handled by caller).
    static u32 ShiftC(u32 v, unsigned type, unsigned amount, bool cin, bool& cout) {
        cout = cin;
        if (amount == 0) return v;
        switch (type) {
        case 0:
            if (amount >= 33) { cout = false; return 0; }
            if (amount == 32) { cout = v & 1; return 0; }
            cout = (v >> (32 - amount)) & 1;
            return v << amount;
        case 1:
            if (amount >= 33) { cout = false; return 0; }
            if (amount == 32) { cout = v >> 31; return 0; }
            cout = (v >> (amount - 1)) & 1;
            return v >> amount;
        case 2:
            if (amount >= 32) { cout = v >> 31; return (v >> 31) ? ~0u : 0; }
            cout = (v >> (amount - 1)) & 1;
            return static_cast<u32>(static_cast<i32>(v) >> amount);
        default: {
            const u32 r = Ror32(v, amount);
            cout = r >> 31;
            return r;
        }
        }
    }
    // Immediate shift (DecodeImmShift): LSR/ASR #0 mean 32, ROR #0 is RRX.
    u32 ImmShiftC(u32 v, unsigned type, unsigned imm5, bool& cout) const {
        if (type == 3 && imm5 == 0) { cout = v & 1; return (v >> 1) | (u32{s.c} << 31); }
        const unsigned amount = (type == 1 || type == 2) && imm5 == 0 ? 32 : imm5;
        return ShiftC(v, type, amount, s.c, cout);
    }
    // A32ExpandImm_C
    u32 ExpandImmC(u32 imm12, bool& cout) const {
        const u32 v = Ror32(imm12 & 0xFF, 2 * (imm12 >> 8));
        cout = (imm12 >> 8) ? (v >> 31) : s.c;
        return v;
    }
    static u32 AddWithCarry(u32 x, u32 y, bool cin, bool& c, bool& v) {
        const u64 us = u64{x} + y + cin;
        const i64 ss = i64{static_cast<i32>(x)} + static_cast<i32>(y) + cin;
        const u32 r = static_cast<u32>(us);
        c = (us >> 32) & 1;
        v = ss != static_cast<i32>(r);
        return r;
    }

    // ---------------- memory ----------------
    template <typename T> MemFault Ld(u32 a, T& v) { return m.ReadValue(a, v); }
    template <typename T> MemFault St(u32 a, T v) { return m.WriteValue(a, v); }

    // ---------------- dispatch ----------------
    HaltInfo Exec();
    HaltInfo DataProc();
    HaltInfo DataProcImm();
    HaltInfo Misc();
    HaltInfo HalfMul();
    HaltInfo Multiply();
    HaltInfo Sync();
    HaltInfo ExtraLoadStore();
    HaltInfo LoadStore();
    HaltInfo Media();
    HaltInfo BlockTransfer();
    HaltInfo Branch();
    HaltInfo Coproc();
    HaltInfo Unconditional();
    // T32 (a32_thumb.cpp)
    HaltInfo Thumb16();
    HaltInfo Thumb32();
    bool InIT() const { return (s.itstate & 0xF) != 0; }
    bool LastInIT() const { return (s.itstate & 0xF) == 8; }
    HaltInfo LoadWritePC(u32 v);
    HaltInfo Coproc32();
    HaltInfo Sub(u32 a32word, HaltInfo (A32Exec::*fn)()); // run an A32 handler on an equivalent A32 encoding
    HaltInfo SubRaw(u32 a32word, HaltInfo (A32Exec::*fn)()); // same, keeping the word's condition field
    // VFP (a32_vfp.cpp): coprocessor 10/11 instructions, conditional and ARMv8 unconditional forms
    HaltInfo Vfp();
    HaltInfo VfpUncond();
    HaltInfo VfpDataProc();
    HaltInfo VfpTransfer();
    HaltInfo VfpLoadStore();
    // Advanced SIMD (a32_neon.cpp, a32_neon_ldst.cpp)
    HaltInfo Neon();
    HaltInfo NeonOther();
    HaltInfo NeonMisc();
    HaltInfo NeonLdSt();
};


HaltInfo DoDp(A32Exec& e, unsigned op, bool S, unsigned rn, unsigned rd, u32 shifted, bool shifter_c, bool reg_shift);

} // namespace nexus::cpu
