// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD instructions on x86-64 (see simd_x64.h). Original NEXUS code: the
// guest's operations from the Arm Architecture Reference Manual, as cpu/a64_simd.cpp has them; the host's from the
// Intel SDM.
#include "jit/simd_x64.h"

#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace nexus::jit {

namespace {
using namespace x64;
using cpu::Inst;
using cpu::Op;
using cpu::VClass;
using VOp = Emitter::VOp;

enum Const : unsigned { kAbs32, kAbs64, kSign32, kSign64, kTwoTo31, kIntMin, kThree32, kThree64, kTwo32, kTwo64, kHalf32, kHalf64, kPopLow, kNibble, kTbl, kRev8, kBig32, kBig64 };

// opcode tables by element size (B, H, S, D)
constexpr VOp kAdd[4] = {{1, 1, 0xFC}, {1, 1, 0xFD}, {1, 1, 0xFE}, {1, 1, 0xD4}}, kSub[4] = {{1, 1, 0xF8}, {1, 1, 0xF9}, {1, 1, 0xFA}, {1, 1, 0xFB}};
constexpr VOp kCmpEq[4] = {{1, 1, 0x74}, {1, 1, 0x75}, {1, 1, 0x76}, {1, 2, 0x29}}, kCmpGt[4] = {{1, 1, 0x64}, {1, 1, 0x65}, {1, 1, 0x66}, {1, 2, 0x37}};
constexpr VOp kMaxS[3] = {{1, 2, 0x3C}, {1, 1, 0xEE}, {1, 2, 0x3D}}, kMinS[3] = {{1, 2, 0x38}, {1, 1, 0xEA}, {1, 2, 0x39}};
constexpr VOp kMaxU[3] = {{1, 1, 0xDE}, {1, 2, 0x3E}, {1, 2, 0x3F}}, kMinU[3] = {{1, 1, 0xDA}, {1, 2, 0x3A}, {1, 2, 0x3B}};
constexpr VOp kUnpackLow[4] = {{1, 1, 0x60}, {1, 1, 0x61}, {1, 1, 0x62}, {1, 1, 0x6C}}, kUnpackHigh[4] = {{1, 1, 0x68}, {1, 1, 0x69}, {1, 1, 0x6A}, {1, 1, 0x6D}};
constexpr VOp kBroadcast[4] = {{1, 2, 0x78}, {1, 2, 0x79}, {1, 2, 0x58}, {1, 2, 0x59}};
constexpr VOp kExtendS[3] = {{1, 2, 0x20}, {1, 2, 0x23}, {1, 2, 0x25}}, kExtendU[3] = {{1, 2, 0x30}, {1, 2, 0x33}, {1, 2, 0x35}};
constexpr VOp kAnd{1, 1, 0xDB}, kAndNot{1, 1, 0xDF}, kOr{1, 1, 0xEB}, kXor{1, 1, 0xEF};
constexpr VOp kLoadU{0, 1, 0x10}, kStoreU{0, 1, 0x11}, kMovQ{2, 1, 0x7E}, kLoadSS{2, 1, 0x10}, kLoadSD{3, 1, 0x10};
constexpr VOp kPshufd{1, 1, 0x70}, kPshuflw{3, 1, 0x70}, kPshufhw{2, 1, 0x70}, kPshufb{1, 2, 0x00}, kShufps{0, 1, 0xC6};
constexpr VOp kPackUsWB{1, 1, 0x67}, kPackUsDW{1, 2, 0x2B}, kByteShift{1, 1, 0x73}, kAlign{1, 3, 0x0F};

// One instruction being generated (or, without an emitter, only recognised).
struct S {
    const Inst& i;
    Emitter* e;
    Reg gpr;
    Label* slow;
    i32 v, consts;

    Mem R(unsigned r, i32 byte = 0) const { return Mem{RBX, v + 16 * static_cast<i32>(r) + byte}; }
    Mem K(Const c) const { return Mem{R12, consts + 16 * static_cast<i32>(c)}; }
    void Load(unsigned x, unsigned r) { e->V(kLoadU, x, 0, R(r)); }
    void LoadLow(unsigned x, unsigned r) { e->V(kMovQ, x, 0, R(r)); }                     // 8 bytes, the rest 0
    void LoadFp(unsigned x, unsigned r, bool d) { e->V(d ? kLoadSD : kLoadSS, x, 0, R(r)); } // 4 or 8 bytes, the rest 0
    void Store(unsigned x) { e->V(kStoreU, x, 0, R(i.rd)); }
    void StoreQ(unsigned x, bool q) { if (!q) e->V(kMovQ, x, 0, x); Store(x); }           // without q the upper half is cleared
    void StoreNarrow(unsigned x, bool q) { // 8 bytes: alone, or into the upper half (the "2" forms)
        if (!q) { StoreQ(x, false); return; }
        Load(5, i.rd);
        e->V(kUnpackLow[3], 5, 5, x);
        Store(5);
    }
    void Zero(unsigned x) { e->V(kXor, x, x, x); }
    void Shift(VOp o, unsigned group, unsigned d, unsigned s, unsigned n) { e->VI(o, group, d, s, static_cast<u8>(n)); } // (the destination is in vvvv)
    void Srl(unsigned es, unsigned d, unsigned s, unsigned n) { Shift({1, 1, static_cast<u8>(0x70 + es)}, 2, d, s, n); } // es 1..3
    void Sll(unsigned es, unsigned d, unsigned s, unsigned n) { Shift({1, 1, static_cast<u8>(0x70 + es)}, 6, d, s, n); }
    void Sra(unsigned es, unsigned d, unsigned s, unsigned n) { Shift({1, 1, static_cast<u8>(0x70 + es)}, 4, d, s, n); } // es 1..2
    void BytesRight(unsigned d, unsigned s, unsigned n) { Shift(kByteShift, 3, d, s, n); }
    void BytesLeft(unsigned d, unsigned s, unsigned n) { Shift(kByteShift, 7, d, s, n); }
    void Not(unsigned x, unsigned t) { e->V(kCmpEq[2], t, t, t); e->V(kXor, x, x, t); }
    void Splat64(unsigned x, u64 k) { // both halves k (RAX used)
        if (!k) { Zero(x); return; }
        e->MovRI(RAX, k);
        e->V({1, 1, 0x6E, true}, x, 0, RAX);
        e->V(kUnpackLow[3], x, x, x);
    }
    // to the interpreter when any lane the operation used is a NaN
    void SlowIfNaN(unsigned x, bool d, bool scalar) {
        if (scalar) { e->V({static_cast<u8>(d), 1, 0x2E}, x, 0, x); e->Jcc(Cond::P, *slow); return; }
        e->VI({static_cast<u8>(d), 1, 0xC2}, 4, x, x, 3); // unordered
        SlowIfAny(4);
    }
    void SlowIfAny(unsigned x) { e->V({0, 1, 0x50}, RAX, 0, x); e->Test(RAX, RAX, false); e->Jcc(Cond::NE, *slow); }
    static VOp Fp(u8 op, bool d, bool scalar) { return {static_cast<u8>(scalar ? (d ? 3 : 2) : d), 1, op}; }
    static VOp Fma(u8 op, bool d) { return {1, 2, op, d}; }

    bool FpScalar();
    bool Vector();
    bool ThreeSame(bool q, bool u, unsigned size, bool scalar);
    bool ThreeSameFp(bool q, bool u, unsigned size, unsigned opcode, bool scalar);
    bool TwoReg(bool q, bool u, unsigned size, bool scalar);
    bool ShiftImm(bool q, bool u, bool scalar);
    bool Indexed(bool q, bool u, unsigned size, bool scalar);
    bool Different(bool q, bool u, unsigned size);
    bool Permute(bool q, unsigned size);
    bool MinMax(unsigned a, unsigned b, bool mn, bool d, bool scalar);
    bool ToInt(bool d, bool wide, bool uns, unsigned mode);
    void Narrow(unsigned x, unsigned es); // the low halves of the wide lanes, packed into the low 8 bytes (XMM4 used)
};

// x = the larger or smaller of a and b in each lane, a NaN going to the interpreter. (x86 returns its second operand
// for two zeros: both orders combined give +0 for the maximum and -0 for the minimum.)
bool S::MinMax(unsigned a, unsigned b, bool mn, bool d, bool scalar) {
    if (scalar) { e->V({static_cast<u8>(d), 1, 0x2E}, a, 0, b); e->Jcc(Cond::P, *slow); }
    else { e->VI({static_cast<u8>(d), 1, 0xC2}, 4, a, b, 3); SlowIfAny(4); }
    const VOp o = Fp(mn ? 0x5D : 0x5F, d, scalar);
    e->V(o, 2, a, b);
    e->V(o, 3, b, a);
    e->V(mn ? kOr : kAnd, 0, 2, 3);
    return true;
}

// XMM0 (scalar) to an integer in RAX with ROUNDSS mode 0 nearest, 1 down, 2 up, 3 to zero. What does not fit goes to the
// interpreter, before anything raised a wrong flag.
bool S::ToInt(bool d, bool wide, bool uns, unsigned mode) {
    if (mode != 3 && d && !wide) return false; // (rounding would raise inexact for a value that does not fit)
    if (mode != 3 && uns) return false;
    if (!e) return true;
    const VOp ucomi{static_cast<u8>(d), 1, 0x2E};
    if (uns) { // 0 <= x < 2^32 or 2^63
        Zero(1);
        e->V(ucomi, 0, 0, 1);
        e->Jcc(Cond::B, *slow); // (NaN, too)
        e->MovRI(RAX, d ? (wide ? 0x43E0000000000000u : 0x41F0000000000000u) : (wide ? 0x5F000000u : 0x4F800000u));
        e->V({1, 1, 0x6E, d}, 1, 0, RAX);
        e->V(ucomi, 0, 0, 1);
        e->Jcc(Cond::AE, *slow);
        e->V({static_cast<u8>(d ? 3 : 2), 1, 0x2C, true}, RAX, 0, 0u);
        return true;
    }
    if (mode != 3) e->VI({1, 3, static_cast<u8>(d ? 0x0B : 0x0A)}, 0, 0, 0u, static_cast<u8>(mode)); // raises inexact itself
    e->V({static_cast<u8>(d ? 3 : 2), 1, 0x2C, wide}, RAX, 0, 0u);
    e->AluRI(Alu::Cmp, RAX, 1, wide); // overflows only for the smallest integer: x86's answer to what does not fit
    e->Jcc(Cond::O, *slow);
    return true;
}

bool S::FpScalar() {
    if (i.ftype > 1) return false;
    const bool d = i.ftype == 1;
    const auto fp = [&](u8 op) { return Fp(op, d, true); };
    switch (i.op) {
    case Op::FpData1:
        switch (i.opc) {
        case 1: case 2: // FABS, FNEG
            if (!e) return true;
            LoadFp(0, i.rn, d);
            if (i.opc == 1) e->V(kAnd, 0, 0, K(d ? kAbs64 : kAbs32));
            else { e->V(d ? kMovQ : kLoadSS, 1, 0, K(d ? kSign64 : kSign32)); e->V(kXor, 0, 0, 1u); }
            Store(0);
            return true;
        case 3: // FSQRT
            if (!e) return true;
            Zero(5);
            e->V(fp(0x51), 0, 5, R(i.rn));
            SlowIfNaN(0, d, true);
            Store(0);
            return true;
        case 4: case 5: // FCVT between single and double
            if ((i.opc == 5) == d) return false;
            if (!e) return true;
            Zero(5);
            e->V(fp(0x5A), 0, 5, R(i.rn));
            SlowIfNaN(0, !d, true);
            Store(0);
            return true;
        case 8: case 9: case 10: case 11: case 14: case 15: { // FRINTN, P, M, Z, X, I (the mode is "nearest")
            static constexpr u8 mode[8] = {8, 10, 9, 11, 0, 0, 0, 8};
            if (!e) return true;
            LoadFp(0, i.rn, d);
            e->VI({1, 3, static_cast<u8>(d ? 0x0B : 0x0A)}, 0, 0, 0u, mode[i.opc - 8]);
            SlowIfNaN(0, d, true);
            Store(0);
            return true;
        }
        default: return false;
        }
    case Op::FpCompare: { // packed N Z C V: less 1000, equal 0110, greater 0010, unordered 0011
        if (!e) return true;
        LoadFp(0, i.rn, d);
        if (i.sub) Zero(1); else LoadFp(1, i.rm, d);
        e->V({static_cast<u8>(d), 1, static_cast<u8>(i.n ? 0x2F : 0x2E)}, 0, 0, 1u); // ZF PF CF: less 001, equal 100, greater 000, unordered 111
        Label done;
        e->MovRI(gpr, 3); // (MOV keeps the flags)
        e->Jcc(Cond::P, done);
        e->MovRI(gpr, 2);
        e->MovRI(RCX, 8);
        e->Cmov(Cond::B, gpr, RCX, false);
        e->MovRI(RCX, 6);
        e->Cmov(Cond::E, gpr, RCX, false);
        e->Bind(done);
        return true;
    }
    case Op::FpData2:
        if (!e) return true;
        if (i.opc >= 4 && i.opc <= 7) { LoadFp(0, i.rn, d); LoadFp(1, i.rm, d); MinMax(0, 1, i.opc & 1, d, true); Store(0); return true; }
        LoadFp(0, i.rn, d);
        {
            static constexpr u8 op[4] = {0x59, 0x5E, 0x58, 0x5C};
            e->V(fp(i.opc < 4 ? op[i.opc] : 0x59), 0, 0, R(i.rm));
            SlowIfNaN(0, d, true);
            if (i.opc >= 4) { e->V(d ? kMovQ : kLoadSS, 1, 0, K(d ? kSign64 : kSign32)); e->V(kXor, 0, 0, 1u); } // FNMUL
        }
        Store(0);
        return true;
    case Op::FpData3: { // a + n*m, a - n*m, -a - n*m, -a + n*m
        if (!e) return true;
        static constexpr u8 op[4] = {0x99, 0x9D, 0x9F, 0x9B}; // the 132 forms: x0 = +-(x0 * m) +- x1
        LoadFp(0, i.rn, d);
        LoadFp(1, i.ra, d);
        e->V(Fma(op[i.opc & 3], d), 0, 1, R(i.rm));
        SlowIfNaN(0, d, true);
        Store(0);
        return true;
    }
    case Op::FpConv: {
        if (i.sub) return false; // fixed point
        const unsigned rmode = i.opc >> 3, opcode = i.opc & 7;
        if (rmode == 0 && (opcode == 2 || opcode == 3)) { // SCVTF, UCVTF
            if (!e) return true;
            const VOp cvt{static_cast<u8>(d ? 3 : 2), 1, 0x2A, i.sf || opcode == 3};
            Reg s = gpr;
            if (opcode == 3) {
                if (i.sf) { e->Test(s, s); e->Jcc(Cond::S, *slow); }
                else { e->MovRR(RAX, s, false); s = RAX; }
            }
            Zero(0);
            e->V(cvt, 0, 0, s);
            Store(0);
            return true;
        }
        if (opcode > 1) return false; // (FCVTA)
        static constexpr unsigned mode[4] = {0, 2, 1, 3}; // N, P, M, Z
        if (!e) return ToInt(d, i.sf, opcode == 1, mode[rmode]);
        LoadFp(0, i.rn, d);
        ToInt(d, i.sf, opcode == 1, mode[rmode]);
        e->MovRR(gpr, RAX, i.sf); // (32 bits clear the upper half)
        return true;
    }
    default: return false;
    }
}

bool S::ThreeSameFp(bool q, bool u, unsigned size, unsigned opcode, bool scalar) {
    const bool d = size & 1, hi = size >> 1;
    const auto fp = [&](u8 op) { return Fp(op, d, scalar); };
    const auto load = [&](unsigned x, unsigned r) { if (scalar) LoadFp(x, r, d); else if (q) Load(x, r); else LoadLow(x, r); };
    const auto finish = [&](unsigned x) { SlowIfNaN(x, d, scalar); if (scalar) Store(x); else StoreQ(x, q); return true; };
    const auto compare = [&](u8 pred, bool absolute) { // n pred m; the predicates signal as ARM's do
        load(0, i.rn);
        load(1, i.rm);
        if (absolute) { e->V(kAnd, 0, 0, K(d ? kAbs64 : kAbs32)); e->V(kAnd, 1, 1, K(d ? kAbs64 : kAbs32)); }
        e->VI(fp(0xC2), 0, 0, 1u, pred);
        if (scalar) Store(0); else StoreQ(0, q); // (scalar: the rest is n's, 0)
        return true;
    };
    switch (opcode) {
    case 24: case 30: // FMAXNM, FMINNM, FMAX, FMIN (numbers: the same)
        if (u || scalar) return false; // pairwise
        if (!e) return true;
        load(0, i.rn); load(1, i.rm);
        MinMax(0, 1, hi, d, false);
        StoreQ(0, q);
        return true;
    case 25: // FMLA, FMLS
        if (u || scalar) return false;
        if (!e) return true;
        load(0, i.rn); load(1, i.rd); load(2, i.rm);
        e->V(Fma(hi ? 0x9C : 0x98, d), 0, 1, 2u);
        return finish(0);
    case 26:
        if (scalar && !(u && hi)) return false;
        if (!e) return true;
        load(0, i.rn);
        load(1, i.rm);
        if (u && !hi) { // FADDP
            if (!q) { e->V(kUnpackLow[3], 0, 0, 1u); e->VI(kPshufd, 1, 0, 0u, 0xF5); e->VI(kPshufd, 0, 0, 0u, 0xE8); e->VI(kPshufd, 1, 0, 1u, 0xE8); e->V(kMovQ, 0, 0, 0u); e->V(kMovQ, 1, 0, 1u); e->V(fp(0x58), 0, 0, 1u); }
            else if (d) { e->V(kUnpackLow[3], 2, 0, 1u); e->V(kUnpackHigh[3], 3, 0, 1u); e->V(fp(0x58), 0, 2, 3u); }
            else { e->VI(kShufps, 2, 0, 1u, 0x88); e->VI(kShufps, 3, 0, 1u, 0xDD); e->V(fp(0x58), 0, 2, 3u); }
            return finish(0);
        }
        e->V(fp(hi ? 0x5C : 0x58), 0, 0, 1u); // FADD, FSUB, FABD
        SlowIfNaN(0, d, scalar);
        if (u) e->V(kAnd, 0, 0, K(d ? kAbs64 : kAbs32));
        if (scalar) Store(0); else StoreQ(0, q);
        return true;
    case 27: // FMUL
        if (!u || scalar) return false;
        if (!e) return true;
        load(0, i.rn); load(1, i.rm);
        e->V(fp(0x59), 0, 0, 1u);
        return finish(0);
    case 28: if (!e) return true; return compare(u ? (hi ? 0x0E : 0x0D) : 0x00, false); // FCMEQ, FCMGE, FCMGT
    case 29: if (!u) return false; if (!e) return true; return compare(hi ? 0x0E : 0x0D, true); // FACGE, FACGT
    case 31:
        if (u) { // FDIV
            if (scalar) return false;
            if (!e) return true;
            load(0, i.rn); load(1, i.rm);
            if (!q) e->V(kUnpackLow[3], 1, 1, 1u), e->V(kUnpackLow[3], 0, 0, 0u); // (no 0 / 0 in the unused lanes)
            e->V(fp(0x5E), 0, 0, 1u);
            return finish(0);
        }
        // FRECPS: 2 - n*m, FRSQRTS: (3 - n*m) / 2, with one rounding
        if (!e) return true;
        load(0, i.rn); load(2, i.rm);
        // infinities (infinity * 0 is no error here), NaNs and products near the largest number: the interpreter
        e->V(kAnd, 3, 0, K(d ? kAbs64 : kAbs32));
        e->V(kAnd, 4, 2, K(d ? kAbs64 : kAbs32));
        e->VI(Fp(0xC2, d, false), 3, 3, K(d ? kBig64 : kBig32), 0x15); // not less, quiet
        e->VI(Fp(0xC2, d, false), 4, 4, K(d ? kBig64 : kBig32), 0x15);
        e->V(kOr, 3, 3, 4u);
        SlowIfAny(3);
        e->V(kLoadU, 1, 0, K(hi ? (d ? kThree64 : kThree32) : (d ? kTwo64 : kTwo32))); // (scalar: only its lowest lane counts)
        e->V(Fma(scalar ? 0x9D : 0x9C, d), 0, 1, 2u);
        if (hi) e->V(fp(0x59), 0, 0, K(d ? kHalf64 : kHalf32));
        if (scalar) Store(0); else StoreQ(0, q);
        return true;
    default: return false;
    }
}

bool S::ThreeSame(bool q, bool u, unsigned size, bool scalar) {
    const unsigned opcode = i.raw >> 11 & 31;
    if (opcode >= 24) return ThreeSameFp(q, u, size, opcode, scalar);
    if (scalar) { // D only below; the saturating ones set QC
        if (size != 3 || (opcode != 16 && opcode != 6 && opcode != 7 && opcode != 17)) return false;
    }
    const auto two = [&] { Load(0, i.rn); Load(1, i.rm); };
    const auto done = [&](unsigned x) { StoreQ(x, q); return true; };
    if (opcode == 3) { // logical
        if (!e) return true;
        if (!u && size == 2 && i.rn == i.rm) { if (q) Load(0, i.rn); else LoadLow(0, i.rn); Store(0); return true; } // MOV
        two();
        if (!u) {
            if (size == 0) e->V(kAnd, 0, 0, 1u);
            else if (size == 1) e->V(kAndNot, 0, 1, 0u);
            else if (size == 2) e->V(kOr, 0, 0, 1u);
            else { Not(1, 2); e->V(kOr, 0, 0, 1u); }
        } else if (size == 0) e->V(kXor, 0, 0, 1u);
        else {
            Load(2, i.rd);
            if (size == 1) { e->V(kXor, 0, 0, 1u); e->V(kAnd, 0, 0, 2u); e->V(kXor, 0, 0, 1u); }                                  // BSL: m ^ ((n ^ m) & d)
            else { e->V(kXor, 0, 0, 2u); e->V(size == 2 ? kAnd : kAndNot, 0, size == 2 ? 0 : 1, size == 2 ? 1u : 0u); e->V(kXor, 0, 0, 2u); } // BIT, BIF: d ^ ((n ^ d) & (~)m)
        }
        return done(0);
    }
    switch (opcode) {
    case 2: // URHADD
        if (!u || size > 1) return false;
        if (!e) return true;
        two();
        e->V({1, 1, static_cast<u8>(size ? 0xE3 : 0xE0)}, 0, 0, 1u);
        return done(0);
    case 6: case 7: // CMGT, CMGE, CMHI, CMHS
        if (!e) return true;
        two();
        if (u && size < 3) { // unsigned: n >= m where the larger is n; n > m where not m >= n
            e->V(kMaxU[size], 2, 0, 1u);
            e->V(kCmpEq[size], 0, 2, opcode == 7 ? 0u : 1u);
            if (opcode == 6) Not(0, 2);
            return done(0);
        }
        if (u) { e->V(kXor, 0, 0, K(kSign64)); e->V(kXor, 1, 1, K(kSign64)); }
        if (opcode == 6) e->V(kCmpGt[size], 0, 0, 1u); else { e->V(kCmpGt[size], 0, 1, 0u); Not(0, 2); }
        return done(0);
    case 8: // SSHL, USHL: by the signed low byte
        if (size != 2) return false;
        if (!e) return true;
        two();
        Sll(2, 1, 1, 24); Sra(2, 1, 1, 24);
        Zero(2);
        e->V(kSub[2], 2, 2, 1u);
        e->V({1, 2, 0x47}, 3, 0, 1u);                              // left; counts from 32 give 0
        if (u) { e->V({1, 2, 0x45}, 0, 0, 2u); e->V(kOr, 0, 0, 3u); }
        else { e->V({1, 2, 0x46}, 0, 0, 2u); e->VI({1, 3, 0x4A}, 0, 3, 0u, 1 << 4); } // right, where the count's sign says so
        return done(0);
    case 12: case 13: // max, min
        if (size == 3) return false;
        if (!e) return true;
        two();
        e->V((opcode == 12 ? (u ? kMaxU : kMaxS) : (u ? kMinU : kMinS))[size], 0, 0, 1u);
        return done(0);
    case 14: case 15: // ABD, ABA
        if (size == 3) return false;
        if (!e) return true;
        two();
        e->V((u ? kMaxU : kMaxS)[size], 2, 0, 1u);
        e->V((u ? kMinU : kMinS)[size], 3, 0, 1u);
        e->V(kSub[size], 0, 2, 3u);
        if (opcode == 15) e->V(kAdd[size], 0, 0, R(i.rd));
        return done(0);
    case 16: if (!e) return true; two(); e->V((u ? kSub : kAdd)[size], 0, 0, 1u); return done(0);
    case 17: // CMEQ, CMTST
        if (!e) return true;
        two();
        if (u) e->V(kCmpEq[size], 0, 0, 1u);
        else { e->V(kAnd, 0, 0, 1u); Zero(1); e->V(kCmpEq[size], 0, 0, 1u); Not(0, 1); }
        return done(0);
    case 18: case 19: // MLA, MLS, MUL
        if (size != 1 && size != 2) return false;
        if (opcode == 19 && u) return false;
        if (!e) return true;
        two();
        e->V(size == 1 ? VOp{1, 1, 0xD5} : VOp{1, 2, 0x40}, 0, 0, 1u);
        if (opcode == 18) { Load(1, i.rd); e->V((u ? kSub : kAdd)[size], 0, 1, 0u); }
        return done(0);
    case 23: // ADDP
        if (size == 0) return false;
        if (!e) return true;
        two();
        if (!q) e->V(kUnpackLow[3], 0, 0, 1u);
        if (size == 3) { e->V(kUnpackLow[3], 2, 0, 1u); e->V(kUnpackHigh[3], 3, 0, 1u); e->V(kAdd[3], 0, 2, 3u); }
        else e->V({1, 2, static_cast<u8>(size == 1 ? 0x01 : 0x02)}, 0, 0, q ? 1u : 0u);
        return done(0);
    default: return false;
    }
}

void S::Narrow(unsigned x, unsigned es) {
    if (es == 2) { e->VI(kPshufd, x, 0, x, 0x88); return; }
    if (es == 1) { Sll(2, x, x, 16); Srl(2, x, x, 16); e->V(kPackUsDW, x, x, x); }
    else { Sll(1, x, x, 8); Srl(1, x, x, 8); e->V(kPackUsWB, x, x, x); }
}

bool S::TwoReg(bool q, bool u, unsigned size, bool scalar) {
    const unsigned opcode = i.raw >> 12 & 31;
    const bool d = size & 1, hi = size >> 1;
    const auto load = [&](unsigned x) { if (scalar) LoadFp(x, i.rn, d); else if (q) Load(x, i.rn); else LoadLow(x, i.rn); };
    const auto fp = [&](u8 op) { return Fp(op, d, scalar); };
    if (scalar) switch (opcode) {
        case 8: case 9: case 10: case 11: if (opcode == 11 && !u) return false; break;
        case 12: case 13: case 14: break;
        case 26: case 27: { // FCVT[NPMZ][SU]
            const unsigned mode = opcode == 26 ? (hi ? 2 : 0) : (hi ? 3 : 1);
            if (!e) return ToInt(d, d, u, mode);
            LoadFp(0, i.rn, d);
            ToInt(d, d, u, mode);
            if (!d) e->MovRR(RAX, RAX, false);
            e->V({1, 1, 0x6E, true}, 0, 0, RAX);
            Store(0);
            return true;
        }
        case 29: { // SCVTF, UCVTF
            if (hi) return false;
            if (!e) return true;
            e->Load(RAX, R(i.rn), d ? 8 : 4);
            if (u && d) { e->Test(RAX, RAX); e->Jcc(Cond::S, *slow); }
            Zero(0);
            e->V({static_cast<u8>(d ? 3 : 2), 1, 0x2A, d || u}, 0, 0, RAX);
            Store(0);
            return true;
        }
        default: return false;
    }
    switch (opcode) {
    case 0: // REV64, REV32
        if (size == 0) { // bytes
            if (!e) return true;
            Load(0, i.rn);
            e->V(kPshufb, 0, 0, K(kRev8));               // within 8 bytes
            if (u) e->VI(kPshufd, 0, 0, 0u, 0xB1);       // words back in place: within 4
        } else {
            if (!e) return true;
            Load(0, i.rn);
            if (size == 2) e->VI(kPshufd, 0, 0, 0u, 0xB1);
            else { const u8 k = u ? 0xB1 : 0x1B; e->VI(kPshuflw, 0, 0, 0u, k); e->VI(kPshufhw, 0, 0, 0u, k); }
        }
        StoreQ(0, q);
        return true;
    case 1: // REV16
        if (!e) return true;
        Load(0, i.rn);
        Srl(1, 1, 0, 8); Sll(1, 0, 0, 8); e->V(kOr, 0, 0, 1u);
        StoreQ(0, q);
        return true;
    case 5:
        if (u && size) return false; // RBIT
        if (!e) return true;
        Load(0, i.rn);
        if (u) Not(0, 1);
        else { // CNT: a table of the nibbles
            e->V(kLoadU, 2, 0, K(kNibble));
            e->V(kLoadU, 3, 0, K(kPopLow));
            Srl(1, 1, 0, 4);
            e->V(kAnd, 0, 0, 2u); e->V(kAnd, 1, 1, 2u);
            e->V(kPshufb, 0, 3, 0u); e->V(kPshufb, 1, 3, 1u);
            e->V(kAdd[0], 0, 0, 1u);
        }
        StoreQ(0, q);
        return true;
    case 8: case 9: case 10: case 11: // compares with 0, ABS, NEG
        if (opcode == 11 && !u && size == 3) return false;
        if (!e) return true;
        Load(0, i.rn);
        if (opcode == 11 && !u) e->V({1, 2, static_cast<u8>(0x1C + size)}, 0, 0, 0u);
        else {
            Zero(1);
            if (opcode == 11) e->V(kSub[size], 0, 1, 0u);
            else if (opcode == 9 && !u) e->V(kCmpEq[size], 0, 0, 1u);
            else if (opcode == 10 || (opcode == 8 && u)) { e->V(kCmpGt[size], 0, 1, 0u); if (opcode == 8) Not(0, 2); } // < 0, >= 0
            else { e->V(kCmpGt[size], 0, 0, 1u); if (opcode == 9) Not(0, 2); }                                          // > 0, <= 0
        }
        StoreQ(0, q);
        return true;
    case 12: case 13: case 14: { // floating-point compares with 0
        if (!hi) return false;
        if (!e) return true;
        load(0);
        Zero(1);
        const u8 pred = opcode == 12 ? (u ? 0x0D : 0x0E) : opcode == 13 ? (u ? 0x02 : 0x00) : 0x01;
        e->VI(fp(0xC2), 0, 0, 1u, pred);
        StoreQ(0, q);
        return true;
    }
    case 15: // FABS, FNEG
        if (!hi || scalar) return false;
        if (!e) return true;
        load(0);
        e->V(u ? kXor : kAnd, 0, 0, K(u ? (d ? kSign64 : kSign32) : (d ? kAbs64 : kAbs32)));
        StoreQ(0, q);
        return true;
    case 18: // XTN
        if (u || scalar) return false;
        if (!e) return true;
        Load(0, i.rn);
        Narrow(0, size);
        StoreNarrow(0, q);
        return true;
    case 22: // FCVTN: double to single
        if (u || !d || scalar) return false;
        if (!e) return true;
        e->V({1, 1, 0x5A}, 0, 0, R(i.rn));
        SlowIfNaN(0, false, false);
        StoreNarrow(0, q);
        return true;
    case 23: // FCVTL: single to double
        if (!d || scalar) return false;
        if (!e) return true;
        e->V({0, 1, 0x5A}, 0, 0, R(i.rn, q ? 8 : 0));
        SlowIfNaN(0, true, false);
        Store(0);
        return true;
    case 24: case 25: { // FRINTN, P, M, Z, X, I
        if (scalar || (opcode == 24 && u)) return false;
        if (!e) return true;
        load(0);
        const u8 mode = opcode == 24 ? (hi ? 10 : 8) : !u ? (hi ? 11 : 9) : (hi ? 8 : 0);
        e->VI({1, 3, static_cast<u8>(d ? 0x09 : 0x08)}, 0, 0, 0u, mode);
        SlowIfNaN(0, d, false);
        StoreQ(0, q);
        return true;
    }
    case 26: case 27: { // FCVT[NPMZ][SU], single: everything must be below 2^31 (and not negative for U)
        if (d) return false;
        const unsigned mode = opcode == 26 ? (hi ? 2 : 0) : (hi ? 3 : 1);
        if (u && mode != 3) return false;
        if (!e) return true;
        load(0);
        if (u) {
            Zero(1);
            e->VI(fp(0xC2), 1, 0, 1u, 0x19);                          // not >= 0 (quiet; NaN, too)
            e->VI(fp(0xC2), 2, 0, K(kTwoTo31), 0x15);                 // not < 2^31
            e->V(kOr, 1, 1, 2u);
            SlowIfAny(1);
        }
        if (mode != 3) e->VI({1, 3, 0x08}, 0, 0, 0u, static_cast<u8>(mode));
        e->V({2, 1, 0x5B}, 0, 0, 0u);
        e->V(kCmpEq[2], 1, 0, K(kIntMin));
        SlowIfAny(1);
        StoreQ(0, q);
        return true;
    }
    case 29: // SCVTF, UCVTF, 32-bit
        if (hi || d) return false;
        if (!e) return true;
        load(0);
        if (u) SlowIfAny(0); // (from 2^31: the interpreter)
        e->V({0, 1, 0x5B}, 0, 0, 0u);
        StoreQ(0, q);
        return true;
    case 31: // FSQRT
        if (!u || scalar) return false;
        if (!e) return true;
        load(0);
        e->V(fp(0x51), 0, 0, 0u);
        SlowIfNaN(0, d, false);
        StoreQ(0, q);
        return true;
    default: return false;
    }
}

bool S::ShiftImm(bool q, bool u, bool scalar) {
    const u32 w = i.raw;
    const unsigned opcode = w >> 11 & 31, immh = w >> 19 & 15, immhb = w >> 16 & 127;
    const unsigned es = 31 - static_cast<unsigned>(__builtin_clz(immh)), bits = 8u << es;
    const unsigned right = 2 * bits - immhb, left = immhb - bits;
    const auto lanes = [&](u64 k) { for (unsigned n = bits; n < 64; n *= 2) k |= k << n; return k; };
    const u64 all = bits == 64 ? ~u64{0} : (u64{1} << bits) - 1;
    const auto srl = [&](unsigned d, unsigned s, unsigned n) { // any element size (XMM3 and RAX used for bytes)
        if (es) { Srl(es, d, s, n); return; }
        Srl(1, d, s, n);
        Splat64(3, lanes(n >= 8 ? 0 : all >> n));
        e->V(kAnd, d, d, 3u);
    };
    const auto sll = [&](unsigned d, unsigned s, unsigned n) {
        if (es) { Sll(es, d, s, n); return; }
        Sll(1, d, s, n);
        Splat64(3, lanes(all << n & all));
        e->V(kAnd, d, d, 3u);
    };
    switch (opcode) {
    case 0x00: case 0x02: // SHR, SRA
        if (!u && (es == 0 || es == 3)) {
            if (es == 0) return false;
            // D: the sign spread over the bits the logical shift clears
            if (!e) return true;
            Load(0, i.rn);
            Zero(1);
            e->V(kCmpGt[3], 1, 1, 0u);
            if (right < 64) { Srl(3, 0, 0, right); Sll(3, 1, 1, 64 - right); e->V(kOr, 0, 0, 1u); } else e->V(kLoadU, 0, 0, 1u);
        } else {
            if (!e) return true;
            Load(0, i.rn);
            if (u) srl(0, 0, right); else Sra(es, 0, 0, right);
        }
        if (opcode == 2) e->V(kAdd[es], 0, 0, R(i.rd));
        StoreQ(0, q);
        return true;
    case 0x08: // SRI
        if (!e) return true;
        Load(0, i.rn);
        srl(0, 0, right);
        Splat64(1, lanes(right >= bits ? 0 : all >> right));
        e->V(kAndNot, 1, 1, R(i.rd));
        e->V(kOr, 0, 0, 1u);
        StoreQ(0, q);
        return true;
    case 0x0A: // SHL, SLI
        if (!e) return true;
        Load(0, i.rn);
        sll(0, 0, left);
        if (u) { Splat64(1, lanes(all << left & all)); e->V(kAndNot, 1, 1, R(i.rd)); e->V(kOr, 0, 0, 1u); }
        StoreQ(0, q);
        return true;
    case 0x10: // SHRN
        if (u || scalar) return false;
        if (!e) return true;
        Load(0, i.rn);
        Srl(es + 1, 0, 0, right);
        Narrow(0, es);
        StoreNarrow(0, q);
        return true;
    case 0x14: // SSHLL, USHLL
        if (scalar) return false;
        if (!e) return true;
        e->V((u ? kExtendU : kExtendS)[es], 0, 0, R(i.rn, q ? 8 : 0));
        if (left) Sll(es + 1, 0, 0, left);
        Store(0);
        return true;
    case 0x1C: // SCVTF, UCVTF from fixed point, 32-bit: one rounding, then an exact division by a power of two
        if (es != 2 || scalar) return false;
        if (!e) return true;
        if (q) Load(0, i.rn); else LoadLow(0, i.rn);
        if (u) SlowIfAny(0);
        e->V({0, 1, 0x5B}, 0, 0, 0u);
        Splat64(1, lanes(u64{127 - right} << 23));
        e->V(Fp(0x59, false, false), 0, 0, 1u);
        StoreQ(0, q);
        return true;
    default: return false;
    }
}

bool S::Indexed(bool q, bool u, unsigned size, bool scalar) {
    const u32 w = i.raw;
    const unsigned opcode = w >> 12 & 15, h = w >> 11 & 1, l = w >> 21 & 1, m = w >> 20 & 1;
    const unsigned idx = size == 1 ? h << 2 | l << 1 | m : size == 2 ? h << 1 | l : h;
    const unsigned rm = size == 1 ? w >> 16 & 15 : m << 4 | (w >> 16 & 15);
    const Mem element = R(rm, static_cast<i32>(idx << size));
    if (opcode == 1 || opcode == 5 || opcode == 9) { // FMLA, FMLS, FMUL
        if (u || size < 2) return false;
        if (!e) return true;
        const bool d = size == 3;
        if (scalar) {
            LoadFp(0, i.rn, d);
            if (opcode == 9) e->V(Fp(0x59, d, true), 0, 0, element);
            else { LoadFp(1, i.rd, d); e->V(Fma(opcode == 5 ? 0x9D : 0x99, d), 0, 1, element); }
            SlowIfNaN(0, d, true);
            Store(0);
            return true;
        }
        if (q) Load(0, i.rn); else LoadLow(0, i.rn);
        if (q) e->V(kBroadcast[size], 2, 0, element); else { e->V(kLoadSS, 2, 0, element); e->VI(kPshufd, 2, 0, 2u, 0xF0); } // (two lanes, the others 0: no infinity * 0)
        if (opcode == 9) e->V(Fp(0x59, d, false), 0, 0, 2u);
        else { if (q) Load(1, i.rd); else LoadLow(1, i.rd); e->V(Fma(opcode == 5 ? 0x9C : 0x98, d), 0, 1, 2u); }
        SlowIfNaN(0, d, false);
        StoreQ(0, q);
        return true;
    }
    if (scalar || size == 0 || size == 3 || !((opcode == 8 && !u) || ((opcode == 0 || opcode == 4) && u))) return false; // MUL, MLA, MLS
    if (!e) return true;
    Load(0, i.rn);
    e->V(kBroadcast[size], 1, 0, element);
    e->V(size == 1 ? VOp{1, 1, 0xD5} : VOp{1, 2, 0x40}, 0, 0, 1u);
    if (opcode != 8) { Load(1, i.rd); e->V((opcode == 4 ? kSub : kAdd)[size], 0, 1, 0u); }
    StoreQ(0, q);
    return true;
}

bool S::Different(bool q, bool u, unsigned size) {
    const unsigned opcode = i.raw >> 12 & 15;
    if (size > 2 || !(opcode <= 3 || opcode == 8 || opcode == 10 || opcode == 12)) return false;
    if (!e) return true;
    const VOp ext = (u ? kExtendU : kExtendS)[size];
    const i32 half = q ? 8 : 0;
    if (opcode == 1 || opcode == 3) Load(0, i.rn); else e->V(ext, 0, 0, R(i.rn, half));
    e->V(ext, 1, 0, R(i.rm, half));
    if (opcode < 4) { e->V((opcode < 2 ? kAdd : kSub)[size + 1], 0, 0, 1u); Store(0); return true; } // ADDL, ADDW, SUBL, SUBW
    if (size == 0) e->V({1, 1, 0xD5}, 0, 0, 1u);
    else if (size == 1) e->V({1, 2, 0x40}, 0, 0, 1u);
    else if (u) e->V({1, 1, 0xF4}, 0, 0, 1u);
    else e->V({1, 2, 0x28}, 0, 0, 1u);
    if (opcode != 12) { Load(1, i.rd); e->V((opcode == 8 ? kAdd : kSub)[size + 1], 0, 1, 0u); } // MLAL, MLSL
    Store(0);
    return true;
}

bool S::Permute(bool q, unsigned size) {
    if (!e) return true;
    const unsigned opcode = i.raw >> 12 & 7, kind = opcode & 3;
    const bool part = opcode >> 2;
    Load(0, i.rn);
    Load(1, i.rm);
    if (kind == 3) { // ZIP
        if (q) e->V((part ? kUnpackHigh : kUnpackLow)[size], 0, 0, 1u);
        else { e->V(kUnpackLow[size], 0, 0, 1u); if (part) BytesRight(0, 0, 8); }
    } else if (size == 3) e->V((part ? kUnpackHigh : kUnpackLow)[3], 0, 0, 1u);
    else if (kind == 1) { // UZP
        unsigned b = 1;
        if (!q) { e->V(kUnpackLow[3], 0, 0, 1u); b = 0; }
        if (size == 2) e->VI(kShufps, 0, 0, b, part ? 0xDD : 0x88);
        else {
            const unsigned wide = size + 1, half = 8u << size;
            for (unsigned x = 0; x <= b; ++x) { if (!part) Sll(wide, x, x, half); Srl(wide, x, x, half); }
            e->V(size ? kPackUsDW : kPackUsWB, 0, 0, b);
        }
    } else { // TRN: the even (odd) elements of both, m's one place up
        const unsigned wide = size + 1, half = 8u << size;
        if (part) { Srl(wide, 0, 0, half); Srl(wide, 1, 1, half); Sll(wide, 1, 1, half); }
        else { Sll(wide, 0, 0, half); Srl(wide, 0, 0, half); Sll(wide, 1, 1, half); }
        e->V(kOr, 0, 0, 1u);
    }
    StoreQ(0, q);
    return true;
}

bool S::Vector() {
    const u32 w = i.raw;
    const bool q = w >> 30 & 1, u = w >> 29 & 1;
    const unsigned size = w >> 22 & 3;
    switch (i.vclass) {
    case VClass::ThreeSame: return ThreeSame(q, u, size, false);
    case VClass::ScalarThreeSame: return ThreeSame(false, u, size, true);
    case VClass::TwoRegMisc: return TwoReg(q, u, size, false);
    case VClass::ScalarTwoRegMisc: return TwoReg(false, u, size, true);
    case VClass::ShiftImm: return ShiftImm(q, u, false);
    case VClass::ScalarShiftImm: return ShiftImm(false, u, true);
    case VClass::IndexedElem: return Indexed(q, u, size, false);
    case VClass::ScalarIndexed: return Indexed(false, u, size, true);
    case VClass::ThreeDifferent: return Different(q, u, size);
    case VClass::Permute: return Permute(q, size);
    case VClass::Copy: {
        const u32 imm5 = w >> 16 & 31, imm4 = w >> 11 & 15;
        const unsigned es = static_cast<unsigned>(__builtin_ctz(imm5)), idx = imm5 >> (es + 1);
        const auto insert = [&](auto src) { // element idx of XMM0
            const u8 at = static_cast<u8>(idx);
            if (es == 0) e->VI({1, 3, 0x20}, 0, 0, src, at);
            else if (es == 1) e->VI({1, 1, 0xC4}, 0, 0, src, at);
            else e->VI({1, 3, 0x22, es == 3}, 0, 0, src, at);
        };
        if (u) { if (!e) return true; Load(0, i.rd); insert(R(i.rn, static_cast<i32>(imm4 >> es << es))); Store(0); return true; } // INS (element)
        if (imm4 == 0) { if (!e) return true; e->V(kBroadcast[es], 0, 0, R(i.rn, static_cast<i32>(idx << es))); StoreQ(0, q); return true; } // DUP (element)
        if (imm4 == 1) { if (!e) return true; e->V({1, 1, 0x6E, true}, 0, 0, gpr); e->V(kBroadcast[es], 0, 0, 0u); StoreQ(0, q); return true; } // DUP (general)
        if (imm4 == 3) { if (!e) return true; Load(0, i.rd); insert(static_cast<unsigned>(gpr)); Store(0); return true; } // INS (general)
        return false;
    }
    case VClass::ModImm: {
        const bool op = u, o2 = w >> 11 & 1;
        const u32 cmode = w >> 12 & 15, imm8 = (w >> 16 & 7) << 5 | (w >> 5 & 31);
        if (o2) return false;
        if (!e) return true;
        u64 imm = 0;
        unsigned lane = 32;
        bool merge = false, invert = false;
        if (cmode < 8) { imm = u64{imm8} << (8 * (cmode >> 1 & 3)); merge = cmode & 1; invert = op; }
        else if (cmode < 12) { lane = 16; imm = u64{imm8} << (8 * (cmode >> 1 & 1)); merge = cmode & 1; invert = op; }
        else if (cmode < 14) { imm = cmode & 1 ? u64{imm8} << 16 | 0xFFFF : u64{imm8} << 8 | 0xFF; invert = op; }
        else if (cmode == 14) { if (!op) { lane = 8; imm = imm8; } else { lane = 64; for (unsigned k = 0; k < 8; ++k) if (imm8 >> k & 1) imm |= u64{0xFF} << (8 * k); } }
        else {
            const u64 b6 = imm8 >> 6 & 1, sign = imm8 >> 7;
            if (!op) imm = sign << 31 | (b6 ^ 1) << 30 | (b6 ? u64{0x1F} << 25 : 0) | u64{imm8 & 63} << 19;
            else { lane = 64; imm = sign << 63 | (b6 ^ 1) << 62 | (b6 ? u64{0xFF} << 54 : 0) | u64{imm8 & 63} << 48; }
        }
        for (unsigned n = lane; n < 64; n *= 2) imm |= imm << n;
        if (!merge) Splat64(0, invert ? ~imm : imm);
        else { Splat64(0, imm); if (invert) e->V(kAndNot, 0, 0, R(i.rd)); else e->V(kOr, 0, 0, R(i.rd)); }
        StoreQ(0, q);
        return true;
    }
    case VClass::Extract: {
        if (!e) return true;
        const u8 pos = static_cast<u8>(w >> 11 & 15);
        Load(0, i.rn);
        Load(1, i.rm);
        if (q) e->VI(kAlign, 0, 1, 0u, pos); else { e->V(kUnpackLow[3], 0, 0, 1u); BytesRight(0, 0, pos); }
        StoreQ(0, q);
        return true;
    }
    case VClass::TableLookup: { // TBL: indices from 16 upwards give 0, in each register's turn
        if (w >> 12 & 1) return false; // TBX
        const unsigned regs = (w >> 13 & 3) + 1;
        if (!e) return true;
        Load(1, i.rm);
        Zero(0);
        for (unsigned k = 0; k < regs; ++k) {
            if (k) { e->MovRI(RAX, 0x1010101010101010u); e->V({1, 1, 0x6E, true}, 4, 0, RAX); e->V(kUnpackLow[3], 4, 4, 4u); e->V(kSub[0], 1, 1, 4u); }
            e->V({1, 1, 0xDC}, 2, 1, K(kTbl)); // unsigned saturating + 0x70: from 16 the top bit is set, which gives 0
            Load(3, (i.rn + k) & 31);
            e->V(kPshufb, 3, 3, 2u);
            e->V(kOr, 0, 0, 3u);
        }
        StoreQ(0, q);
        return true;
    }
    case VClass::ScalarPairwise: {
        const unsigned opcode = w >> 12 & 31;
        const bool d = size & 1;
        if (opcode == 0x1B) { // ADDP
            if (!e) return true;
            Load(0, i.rn);
            BytesRight(1, 0, 8);
            e->V(kAdd[3], 0, 0, 1u);
            StoreQ(0, false);
            return true;
        }
        if (opcode != 0x0D) return false;
        if (!e) return true;
        LoadFp(0, i.rn, d); // FADDP
        e->V(Fp(0x58, d, true), 0, 0, R(i.rn, d ? 8 : 4));
        SlowIfNaN(0, d, true);
        Store(0);
        return true;
    }
    default: return false;
    }
}

SimdKind KindOf(const Inst& i) {
    if (i.op == Op::FpCompare) return SimdKind::Flags;
    if (i.op == Op::FpConv) return (i.opc >> 3) == 0 && ((i.opc & 7) == 2 || (i.opc & 7) == 3) ? SimdKind::In : SimdKind::Out;
    if (i.vclass == VClass::Copy && !(i.raw >> 29 & 1) && ((i.raw >> 11 & 15) == 1 || (i.raw >> 11 & 15) == 3)) return SimdKind::In;
    return SimdKind::Plain;
}
} // namespace

bool HostHasAvx2Fma() {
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

void FillSimdConsts(u64 (&c)[kSimdConsts][2]) {
    const auto set = [&](Const k, u64 lo, u64 hi) { c[k][0] = lo; c[k][1] = hi; };
    const auto both = [&](Const k, u64 v) { set(k, v, v); };
    both(kAbs32, 0x7FFFFFFF7FFFFFFFu); both(kAbs64, 0x7FFFFFFFFFFFFFFFu);
    both(kSign32, 0x8000000080000000u); both(kSign64, 0x8000000000000000u);
    both(kTwoTo31, 0x4F0000004F000000u); both(kIntMin, 0x8000000080000000u);
    both(kThree32, 0x4040000040400000u); both(kThree64, 0x4008000000000000u);
    both(kTwo32, 0x4000000040000000u); both(kTwo64, 0x4000000000000000u);
    both(kHalf32, 0x3F0000003F000000u); both(kHalf64, 0x3FE0000000000000u);
    set(kPopLow, 0x0302020102010100u, 0x0403030203020201u); both(kNibble, 0x0F0F0F0F0F0F0F0Fu);
    both(kBig32, 0x5E8000005E800000u); both(kBig64, 0x5F30000000000000u); // 2^62, 2^500
    both(kTbl, 0x7070707070707070u); set(kRev8, 0x0001020304050607u, 0x08090A0B0C0D0E0Fu);
}

bool GenerateSimdX64(const Inst& i, Emitter* e, Reg gpr, Label* slow, i32 v, i32 consts) {
    S s{i, e, gpr, slow, v, consts};
    return i.op == Op::Simd ? s.Vector() : s.FpScalar();
}

SimdKind SimdSupportX64(const Inst& i) {
    if (!HostHasAvx2Fma() || !GenerateSimdX64(i, nullptr, RAX, nullptr, 0, 0)) return SimdKind::None;
    return KindOf(i);
}

} // namespace nexus::jit
