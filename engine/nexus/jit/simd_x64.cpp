// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD instructions on x86-64 (see simd_x64.h). Original NEXUS code: the
// guest's operations from the Arm Architecture Reference Manual, as cpu/a64_simd.cpp has them; the host's from the
// Intel SDM.
#include "jit/simd_x64.h"

#include "common/host_cpu.h"
#include "cpu/softfloat.h"

namespace nexus::jit {

namespace {
using namespace x64;
using cpu::Inst;
using cpu::Op;
using cpu::VClass;
using VOp = Emitter::VOp;

enum Const : unsigned { kAbs32, kAbs64, kSign32, kSign64, kTwoTo31, kIntMin, kThree32, kThree64, kTwo32, kTwo64, kHalf32, kHalf64, kPopLow, kNibble, kTbl, kRev8, kBig32, kBig64, kSubnormal, kSmall, kLeast32, kLeast64 };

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
struct V { i32 at; u8 bytes; }; // a guest register: where in the State, and how much of it
struct S {
    Inst i;
    Emitter* e;
    Reg gpr;
    Label* slow;
    i32 v, consts;
    V rd{}, rn{}, rm{}, ra{};
    bool standard = false, odd_table = false, flush = false;
    int keep = -1; // the result goes to this XMM register, not to the guest's

    void Registers(const SimdForm& f) {
        const auto at = [&](unsigned r, u8 unit) { return V{v + unit * static_cast<i32>(r), unit}; };
        rd = at(i.rd, f.d); rn = at(i.rn, f.n); rm = at(i.rm, f.m); ra = at(i.ra, f.a);
    }
    static Mem R(V r, i32 byte = 0) { return Mem{RBX, r.at + byte}; }
    Mem K(Const c) const { return Mem{R12, consts + 16 * static_cast<i32>(c)}; }
    void Load(unsigned x, V r) { e->V(r.bytes == 16 ? kLoadU : r.bytes == 8 ? kMovQ : kLoadSS, x, 0, R(r)); }
    void LoadLow(unsigned x, V r) { e->V(kMovQ, x, 0, R(r)); }                     // 8 bytes, the rest 0
    void LoadFp(unsigned x, V r, bool d) { e->V(d ? kLoadSD : kLoadSS, x, 0, R(r)); } // 4 or 8 bytes, the rest 0
    void StoreTo(V r, unsigned x) { e->V(r.bytes == 16 ? kStoreU : r.bytes == 8 ? VOp{1, 1, 0xD6} : VOp{2, 1, 0x11}, x, 0, R(r)); }
    void Store(unsigned x) { if (keep >= 0) e->V(kLoadU, static_cast<unsigned>(keep), 0, x); else StoreTo(rd, x); }
    void StoreQ(unsigned x, bool q) { if (!q && rd.bytes == 16) e->V(kMovQ, x, 0, x); Store(x); }           // without q the upper half is cleared
    void StoreNarrow(unsigned x, bool q) { // 8 bytes: alone, or into the upper half (the "2" forms)
        if (!q) { StoreQ(x, false); return; }
        Load(5, rd);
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
    // (Every result that was rounded comes by here.) With `flush` to the interpreter, too, when one is the smallest normal number: x86
    // gives that for what was tiny and became it by rounding, where ARM, which looks before it rounds, gives a zero.
    void SlowIfNaN(unsigned x, bool d, bool scalar) {
        if (flush) {
            e->V(kAnd, 4, x, K(d ? kAbs64 : kAbs32));
            e->V(kCmpEq[d ? 3 : 2], 4, 4, K(d ? kLeast64 : kLeast32));
            SlowIfAny(4);
        }
        if (scalar) { e->V({static_cast<u8>(d), 1, 0x2E}, x, 0, x); e->Jcc(Cond::P, *slow); return; }
        e->VI({static_cast<u8>(d), 1, 0xC2}, 4, x, x, 3); // unordered
        SlowIfAny(4);
    }
    void SlowIfAny(unsigned x) { e->V({0, 1, 0x50}, RAX, 0, x); e->Test(RAX, RAX, false); e->Jcc(Cond::NE, *slow); }
    static VOp Fp(u8 op, bool d, bool scalar) { return {static_cast<u8>(scalar ? (d ? 3 : 2) : d), 1, op}; }
    static VOp Fma(u8 op, bool d) { return {1, 2, op, d}; }

    // to the interpreter when a lane is a subnormal number (single precision; XMM4 and XMM5 used)
    void SlowIfSubnormal(unsigned x) {
        e->V(kAnd, 4, x, K(kAbs32));
        e->V(kCmpEq[2], 5, 5, 5u);
        e->V(kAdd[2], 4, 4, 5u);
        e->V({1, 2, 0x3B}, 5, 4, K(kSubnormal)); // (unsigned minimum: x - 1 <= the largest one - 1)
        e->V(kCmpEq[2], 5, 5, 4u);
        SlowIfAny(5);
    }
    // Before a * b: to the interpreter when the product may be tiny, by the sum of the exponents, and neither factor is
    // zero (XMM3-XMM5 used). fused: also when it is so small that a sum with it could be tiny and inexact.
    void SlowIfTiny(unsigned a, unsigned b, bool q, bool fused) {
        Label fine;
        e->V(kAnd, 3, a, K(kAbs32));
        e->V(kAnd, 4, b, K(kAbs32));
        Srl(2, 3, 3, 1);
        Srl(2, 4, 4, 1);
        e->V(kAdd[2], 3, 3, 4u);
        Mem limit = K(kSmall);
        if (fused) limit.disp += 4;
        e->V(kBroadcast[2], 5, 0, limit);
        e->V(kCmpGt[2], 4, 5, 3u);
        e->V({0, 1, 0x50}, RAX, 0, 4u);
        e->TestI(RAX, q ? 15 : 3, false);
        e->Jcc(Cond::E, fine);
        Zero(5);
        e->VI({0, 1, 0xC2}, 3, 5, a, 0);
        e->VI({0, 1, 0xC2}, 5, 5, b, 0);
        e->V(kOr, 3, 3, 5u);
        e->V(kAndNot, 4, 3, 4u);
        if (!q) e->V(kMovQ, 4, 0, 4u);
        SlowIfAny(4);
        e->Bind(fine);
    }
    bool Standard(const SimdForm& f);

    // Lanes of any size (es: log2 bytes). XMM3-XMM5 and RAX used.
    static u64 Lanes(u64 k, unsigned es) { for (unsigned n = 8u << es; n < 64; n *= 2) k |= k << n; return k; }
    void ShiftRight(unsigned es, unsigned x, unsigned n, bool sign) { // n: 1 to the lane's width
        const unsigned bits = 8u << es;
        if (n >= bits) { if (!sign) { Zero(x); return; } n = bits - 1; }
        if (es && (!sign || es < 3)) { if (sign) Sra(es, x, x, n); else Srl(es, x, x, n); return; }
        if (es == 3) { // the sign spread over the bits the logical shift clears
            Zero(4);
            e->V(kCmpGt[3], 4, 4, unsigned{x});
            Srl(3, x, x, n);
            Sll(3, 4, 4, 64 - n);
            e->V(kOr, x, x, 4u);
            return;
        }
        Srl(1, x, x, n);
        Splat64(3, Lanes(0xFFu >> n, 0));
        e->V(kAnd, x, x, 3u);
        if (sign) { Splat64(3, Lanes(0x80u >> n, 0)); e->V(kXor, x, x, 3u); e->V(kSub[0], x, x, 3u); }
    }
    void ShiftLeft(unsigned es, unsigned x, unsigned n) {
        if (es) { Sll(es, x, x, n); return; }
        Sll(1, x, x, n);
        Splat64(3, Lanes(0xFFu << n & 0xFF, 0));
        e->V(kAnd, x, x, 3u);
    }
    // to the interpreter when any of the lanes that count (all with q, else the lower half) is set in x
    void SlowIfAnyLane(unsigned x, bool q) { if (!q) e->V(kMovQ, x, 0, unsigned{x}); e->V({1, 2, 0x17}, x, 0, unsigned{x}); e->Jcc(Cond::NE, *slow); } // VPTEST
    void SlowIfDifferent(unsigned a, unsigned b, bool q) { e->V(kXor, 4, a, unsigned{b}); SlowIfAnyLane(4, q); }
    // d = the even (part 0) or odd elements of XMM0 and XMM1, which may be d (XMM4 used)
    void Unzip(unsigned d, bool q, unsigned es, unsigned part) {
        if (!q) { e->V(kUnpackLow[3], d, 0, 1u); if (es == 3) return; e->V(kLoadU, 4, 0, unsigned{d}); }
        else {
            if (es == 3) { e->V((part ? kUnpackHigh : kUnpackLow)[3], d, 0, 1u); return; }
            e->V(kLoadU, 4, 0, 1u);
            e->V(kLoadU, d, 0, 0u);
        }
        if (es == 2) { e->VI(kShufps, d, d, 4u, part ? 0xDD : 0x88); }
        else {
            const unsigned wide = es + 1, half = 8u << es;
            for (unsigned x : {d, 4u}) { if (!part) Sll(wide, x, x, half); Srl(wide, x, x, half); }
            e->V(es ? kPackUsDW : kPackUsWB, d, d, 4u);
        }
        if (!q) e->V(kMovQ, d, 0, unsigned{d});
    }
    // XMM0 = the high half of 2 * XMM0 * XMM1, rounded or not (16- or 32-bit lanes; XMM2-XMM5 used)
    void MulHigh(unsigned es, bool round, bool q) {
        Splat64(5, Lanes(u64{1} << ((8u << es) - 1), es));
        e->V(kCmpEq[es], 3, 0, 5u);
        e->V(kCmpEq[es], 4, 1, 5u);
        e->V(kAnd, 4, 3, 4u);
        SlowIfAnyLane(4, q);
        if (es == 1) {
            e->V({1, 1, 0xE5}, 2, 0, 1u); // PMULHW
            e->V({1, 1, 0xD5}, 3, 0, 1u); // PMULLW
            if (round) { Splat64(4, Lanes(0x4000, 1)); e->V(kAdd[1], 4, 3, 4u); // (2p + 2^15) >> 16 = high(p + 2^14) * 2 + its bit 15
                e->V(kAndNot, 5, 4, 3u); // a carry out of the low half: it was negative before and is not now
                Srl(1, 5, 5, 15);
                e->V(kAdd[1], 2, 2, 5u);
                e->V(kLoadU, 3, 0, 4u);
            }
            Sll(1, 2, 2, 1);
            Srl(1, 3, 3, 15);
            e->V(kOr, 0, 2, 3u);
            return;
        }
        Srl(3, 2, 0, 32); // the odd lanes
        Srl(3, 3, 1, 32);
        e->V({1, 2, 0x28}, 2, 2, 3u); // PMULDQ
        e->V({1, 2, 0x28}, 0, 0, 1u);
        if (round) { Splat64(4, 0x40000000u); e->V(kAdd[3], 0, 0, 4u); e->V(kAdd[3], 2, 2, 4u); }
        Sll(3, 0, 0, 1);
        Sll(3, 2, 2, 1);
        Srl(3, 0, 0, 32);
        e->VI({1, 3, 0x02}, 0, 0, 2u, 0x0A); // PBLENDD: the odd lanes from XMM2
    }
    bool Estimate(bool q, bool root, bool scalar);
    // XMM0 rounded to integers, halves away from zero, which the host has no mode for; no flag is raised (XMM1-XMM5, RAX used). What
    // has no fraction any more (an infinity, a NaN, a large number) takes no part: it would raise flags.
    void RoundAway(bool d) {
        const VOp cmp{static_cast<u8>(d), 1, 0xC2};
        e->V(kAnd, 1, 0, K(d ? kSign64 : kSign32));                    // the sign
        e->V(kAnd, 2, 0, K(d ? kAbs64 : kAbs32));                      // the magnitude
        Splat64(3, d ? 0x4330000000000000u : 0x4B0000004B000000u);     // 2^52, 2^23
        e->VI(cmp, 3, 2, 3u, 0x11);                                    // below that (quiet)
        e->V(kAnd, 2, 2, 3u);
        e->VI({1, 3, static_cast<u8>(d ? 0x09 : 0x08)}, 4, 0, 2u, 11); // without its fraction
        e->V(Fp(0x5C, d, false), 2, 2, 4u);                            // the fraction, exactly
        e->VI(cmp, 2, 2, K(d ? kHalf64 : kHalf32), 0x1D);              // a half or more
        Splat64(5, d ? 0x3FF0000000000000u : 0x3F8000003F800000u);
        e->V(kAnd, 2, 2, 5u);
        e->V(Fp(0x58, d, false), 4, 4, 2u);
        e->V(kOr, 4, 4, 1u);
        e->V(kAnd, 4, 4, 3u);                                          // where there was one,
        e->V(kAndNot, 0, 3, 0u);                                       // else as it was
        e->V(kOr, 0, 0, 4u);
    }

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
    // XMM0's wide lanes narrowed to lanes of size es: to the interpreter when one of them (all count) does not fit a
    // signed or unsigned narrow lane (for an unsigned one the upper bits must be 0, whether the wide lane is signed
    // or not). XMM1-XMM4 used.
    void NarrowExactly(unsigned es, bool sign) {
        e->V(kLoadU, 1, 0, 0u);
        if (sign) {
            const unsigned half = 8u << es;
            Sll(es + 1, 2, 0, half);
            if (es == 2) ShiftRight(3, 2, half, true); else Sra(es + 1, 2, 2, half);
        } else { Splat64(2, Lanes((u64{1} << (8u << es)) - 1, es + 1)); e->V(kAnd, 2, 2, 0u); }
        SlowIfDifferent(1, 2, true);
        Narrow(0, es);
    }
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

// FRECPE, FRSQRTE (single precision) of ordinary numbers whose result is one: the architecture's 8-bit tables.
struct EstimateTables {
    u32 recip[256], root[512];
    EstimateTables() {
        cpu::fp::Ctx c;
        for (u32 k = 0; k < 256; ++k) recip[k] = static_cast<u32>(cpu::fp::RecipEstimate(cpu::fp::Fmt::Single, 0x3F800000u | k << 15, c)) & 0x007FFFFF;
        for (u32 k = 0; k < 512; ++k) root[k] = static_cast<u32>(cpu::fp::RSqrtEstimate(cpu::fp::Fmt::Single, (k >> 8 ? 0x3F800000u : 0x40000000u) | (k & 255) << 15, c)) & 0x007FFFFF;
    }
};
const EstimateTables& Tables() { static const EstimateTables t; return t; }
bool S::Estimate(bool q, bool root, bool scalar) {
    if (!e) return true;
    if (scalar) LoadFp(0, rn, false); else if (q) Load(0, rn); else LoadLow(0, rn);
    if (scalar || !q) e->VI(kPshufd, 0, 0, 0u, scalar ? 0 : 0x44); // (the unused lanes repeat a used one)
    Srl(2, 1, 0, 23);
    if (root) e->V(kLoadU, 2, 0, 1u);                    // sign and exponent: 1 to 254
    else { Splat64(3, Lanes(0xFF, 2)); e->V(kAnd, 2, 1, 3u); } // 1 to 252
    e->V(kCmpEq[2], 5, 5, 5u);
    e->V(kAdd[2], 3, 2, 5u);
    Splat64(4, Lanes(root ? 253 : 251, 2));
    e->V(kMinU[2], 4, 4, 3u);
    e->V(kCmpEq[2], 4, 4, 3u);
    e->V(kXor, 4, 4, 5u);
    SlowIfAnyLane(4, true);
    // the table's index: the fraction's top 8 bits, below the exponent's lowest bit for the root
    Srl(2, 3, 0, 15);
    Splat64(4, Lanes(root ? 511 : 255, 2));
    e->V(kAnd, 3, 3, 4u);
    e->MovRI(RAX, reinterpret_cast<u64>(root ? Tables().root : Tables().recip));
    e->V({1, 2, 0x90}, 4, 5, Mem{RAX, 0, static_cast<Reg>(3), 2}); // VPGATHERDD (its mask, XMM5, is all ones)
    if (root) { Splat64(3, Lanes(380, 2)); e->V(kSub[2], 3, 3, 2u); Srl(2, 3, 3, 1); }
    else { Splat64(3, Lanes(253, 2)); e->V(kSub[2], 3, 3, 2u); }
    Sll(2, 3, 3, 23);
    e->V(kOr, 4, 4, 3u);
    if (!root) e->V(kAnd, 0, 0, K(kSign32)), e->V(kOr, 4, 4, 0u);
    if (scalar) { e->VI({1, 3, 0x21}, 4, 4, 4u, 0x0E); Store(4); } else StoreQ(4, q); // (INSERTPS clears the others)
    return true;
}

// Advanced SIMD arithmetic of AArch32 (single precision). Subnormal numbers, which it takes and gives as zeros, and
// NaNs go to the interpreter; everything else is the host's.
bool S::Standard(const SimdForm& f) {
    const u32 w = i.raw;
    const bool q = w >> 30 & 1, u = w >> 29 & 1, hi = w >> 23 & 1;
    const auto load = [&](unsigned x, V r) { Load(x, r); SlowIfSubnormal(x); };
    const auto finish = [&](unsigned x) { StoreQ(x, q); return true; };
    if (i.vclass == VClass::TwoRegMisc || i.vclass == VClass::ShiftImm) return Vector(); // (they check their operand)
    bool element = false;
    unsigned opcode = w >> 11 & 31;
    if (i.vclass == VClass::IndexedElem) { if ((w >> 12 & 15) != 9) return false; element = true; opcode = 27; }
    else if (i.vclass != VClass::ThreeSame) return false;
    const VOp mul{0, 1, 0x59}, add{0, 1, 0x58}, subtract{0, 1, 0x5C};
    switch (opcode) {
    case 24: case 30: // VMAXNM, VMINNM, VMAX, VMIN
        if (!e) return true;
        load(0, rn); load(1, rm);
        if (u) { Unzip(2, q, 2, 0); Unzip(3, q, 2, 1); e->V(kLoadU, 0, 0, 2u); e->V(kLoadU, 1, 0, 3u); } // VPMAX, VPMIN
        MinMax(0, 1, hi, false, false);
        return finish(0);
    case 25: // VFMA, VFMS
        if (!e) return true;
        load(0, rn); load(1, rm); load(2, rd);
        SlowIfTiny(0, 1, q, true);
        e->V(Fma(hi ? 0x9C : 0x98, false), 0, 2, 1u);
        SlowIfNaN(0, false, false);
        SlowIfSubnormal(0);
        return finish(0);
    case 26: // VADD, VSUB, VABD
        if (!e) return true;
        load(0, rn); load(1, rm);
        if (u && !hi) { Unzip(2, q, 2, 0); Unzip(3, q, 2, 1); e->V(add, 0, 2, 3u); SlowIfNaN(0, false, false); SlowIfSubnormal(0); return finish(0); } // VPADD
        e->V(hi ? subtract : add, 0, 0, 1u);
        SlowIfNaN(0, false, false);
        SlowIfSubnormal(0);
        if (u) e->V(kAnd, 0, 0, K(kAbs32));
        return finish(0);
    case 27: case 31: { // VMUL, VMLA, VMLS, VRECPS, VRSQRTS
        if (opcode == 31 && f.extra != SimdForm::RecipStep && f.extra != SimdForm::RSqrtStep) return false;
        if (!e) return true;
        load(0, rn);
        if (element) {
            const unsigned l = w >> 21 & 1, h = w >> 11 & 1;
            e->V(q ? kBroadcast[2] : kLoadSS, 1, 0, R({v + 16 * static_cast<i32>(w >> 16 & 31), 16}, static_cast<i32>((h << 1 | l) << 2)));
            if (!q) e->VI(kPshufd, 1, 0, 1u, 0xF0); // (two lanes: no infinity times the unused lanes' zeros)
            SlowIfSubnormal(1);
        } else load(1, rm);
        if (opcode == 31) { // (infinity times 0 is no error here)
            e->V(kAnd, 3, 0, K(kAbs32));
            e->V(kAnd, 4, 1, K(kAbs32));
            e->VI({0, 1, 0xC2}, 3, 3, K(kBig32), 0x15); // (quiet)
            e->VI({0, 1, 0xC2}, 4, 4, K(kBig32), 0x15);
            e->V(kOr, 3, 3, 4u);
            SlowIfAny(3);
        }
        SlowIfTiny(0, 1, q, false);
        e->V(mul, 2, 0, 1u);
        SlowIfNaN(2, false, false);
        if (f.extra == SimdForm::None) return finish(2);
        if (f.extra == SimdForm::RecipStep) { Splat64(0, 0x4000000040000000u); e->V(subtract, 0, 0, 2u); return finish(0); }
        if (f.extra == SimdForm::RSqrtStep) { Splat64(0, 0x3FC000003FC00000u); Splat64(1, 0x3F0000003F000000u); e->V(Fma(0x9C, false), 2, 0, 1u); return finish(2); }
        load(0, rd);
        if (f.neg_product) e->V(kXor, 2, 2, K(kSign32));
        e->V(add, 0, 0, 2u);
        SlowIfNaN(0, false, false);
        SlowIfSubnormal(0);
        return finish(0);
    }
    case 28: case 29: // VCEQ, VCGE, VCGT, VACGE, VACGT
        if (!e) return true;
        load(0, rn); load(1, rm);
        if (opcode == 29) { e->V(kAnd, 0, 0, K(kAbs32)); e->V(kAnd, 1, 1, K(kAbs32)); }
        e->VI({0, 1, 0xC2}, 0, 0, 1u, u ? (hi ? 0x0E : 0x0D) : 0x00);
        return finish(0);
    default: return false;
    }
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
            LoadFp(0, rn, d);
            if (i.opc == 1) e->V(kAnd, 0, 0, K(d ? kAbs64 : kAbs32));
            else { e->V(d ? kMovQ : kLoadSS, 1, 0, K(d ? kSign64 : kSign32)); e->V(kXor, 0, 0, 1u); }
            Store(0);
            return true;
        case 3: // FSQRT
            if (!e) return true;
            Zero(5);
            e->V(fp(0x51), 0, 5, R(rn));
            SlowIfNaN(0, d, true);
            Store(0);
            return true;
        case 4: case 5: // FCVT between single and double
            if ((i.opc == 5) == d) return false;
            if (!e) return true;
            Zero(5);
            e->V(fp(0x5A), 0, 5, R(rn));
            SlowIfNaN(0, !d, true);
            Store(0);
            return true;
        case 8: case 9: case 10: case 11: case 14: case 15: { // FRINTN, P, M, Z, X, I (the mode is "nearest")
            static constexpr u8 mode[8] = {8, 10, 9, 11, 0, 0, 0, 8};
            if (!e) return true;
            LoadFp(0, rn, d);
            e->VI({1, 3, static_cast<u8>(d ? 0x0B : 0x0A)}, 0, 0, 0u, mode[i.opc - 8]);
            SlowIfNaN(0, d, true);
            Store(0);
            return true;
        }
        case 12: // FRINTA
            if (!e) return true;
            LoadFp(0, rn, d);
            RoundAway(d);
            SlowIfNaN(0, d, true);
            Store(0);
            return true;
        default: return false;
        }
    case Op::FpCompare: { // packed N Z C V: less 1000, equal 0110, greater 0010, unordered 0011
        if (!e) return true;
        LoadFp(0, rn, d);
        if (i.sub) Zero(1); else LoadFp(1, rm, d);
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
        if (i.opc >= 4 && i.opc <= 7) { LoadFp(0, rn, d); LoadFp(1, rm, d); MinMax(0, 1, i.opc & 1, d, true); Store(0); return true; }
        LoadFp(0, rn, d);
        {
            static constexpr u8 op[4] = {0x59, 0x5E, 0x58, 0x5C};
            e->V(fp(i.opc < 4 ? op[i.opc] : 0x59), 0, 0, R(rm));
            SlowIfNaN(0, d, true);
            if (i.opc >= 4) { e->V(d ? kMovQ : kLoadSS, 1, 0, K(d ? kSign64 : kSign32)); e->V(kXor, 0, 0, 1u); } // FNMUL
        }
        Store(0);
        return true;
    case Op::FpData3: { // a + n*m, a - n*m, -a - n*m, -a + n*m
        if (!e) return true;
        static constexpr u8 op[4] = {0x99, 0x9D, 0x9F, 0x9B}; // the 132 forms: x0 = +-(x0 * m) +- x1
        LoadFp(0, rn, d);
        LoadFp(1, ra, d);
        e->V(Fma(op[i.opc & 3], d), 0, 1, R(rm));
        SlowIfNaN(0, d, true);
        Store(0);
        return true;
    }
    case Op::FpConv: {
        const unsigned rmode = i.opc >> 3, opcode = i.opc & 7;
        if (i.sub && !(opcode == 2 || opcode == 3)) { // FCVTZS, FCVTZU to fixed point: scaled in double precision, which is exact
            if (rmode != 3 || opcode > 1) return false;
            if (!e) return true;
            LoadFp(0, rn, d);
            if (d) { // (what would not fit in any case is not scaled: it could become an infinity)
                e->V({1, 1, 0x7E, true}, 0, 0, RAX);
                e->ShiftI(Shift::Shr, RAX, 52);
                e->AluRI(Alu::And, RAX, 0x7FF, false);
                e->AluRI(Alu::Cmp, RAX, 1023 + 64, false);
                e->Jcc(Cond::AE, *slow);
            } else {
                e->V({0, 1, 0x2E}, 0, 0, 0u); // (a NaN, before it is converted)
                e->Jcc(Cond::P, *slow);
                e->V({2, 1, 0x5A}, 0, 0, 0u);
            }
            e->MovRI(RAX, u64{1023u + i.fbits} << 52);
            e->V({1, 1, 0x6E, true}, 1, 0, RAX);
            e->V({3, 1, 0x59}, 0, 0, 1u);
            ToInt(true, i.sf, opcode == 1, 3);
            e->MovRR(gpr, RAX, i.sf);
            return true;
        }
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
            if (i.sub) { // from fixed point: one rounding, then an exact division
                e->MovRI(RAX, d ? u64{1023u - i.fbits} << 52 : u64{127u - i.fbits} << 23);
                e->V({1, 1, 0x6E, d}, 1, 0, RAX);
                e->V(Fp(0x59, d, true), 0, 0, 1u);
            }
            Store(0);
            return true;
        }
        if (opcode > 1) return false; // (FCVTA)
        static constexpr unsigned mode[4] = {0, 2, 1, 3}; // N, P, M, Z
        if (!e) return ToInt(d, i.sf, opcode == 1, mode[rmode]);
        LoadFp(0, rn, d);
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
    const auto load = [&](unsigned x, V r) { if (scalar) LoadFp(x, r, d); else if (q) Load(x, r); else LoadLow(x, r); };
    const auto finish = [&](unsigned x) { SlowIfNaN(x, d, scalar); if (scalar) Store(x); else StoreQ(x, q); return true; };
    const auto compare = [&](u8 pred, bool absolute) { // n pred m; the predicates signal as ARM's do
        load(0, rn);
        load(1, rm);
        if (absolute) { e->V(kAnd, 0, 0, K(d ? kAbs64 : kAbs32)); e->V(kAnd, 1, 1, K(d ? kAbs64 : kAbs32)); }
        e->VI(fp(0xC2), 0, 0, 1u, pred);
        if (scalar) Store(0); else StoreQ(0, q); // (scalar: the rest is n's, 0)
        return true;
    };
    switch (opcode) {
    case 24: case 30: // FMAXNM, FMINNM, FMAX, FMIN (numbers: the same)
        if (scalar) return false;
        if (!e) return true;
        load(0, rn); load(1, rm);
        if (u) { Unzip(2, q, 2 + d, 0); Unzip(3, q, 2 + d, 1); e->V(kLoadU, 0, 0, 2u); e->V(kLoadU, 1, 0, 3u); } // pairwise
        MinMax(0, 1, hi, d, false);
        StoreQ(0, q);
        return true;
    case 25: // FMLA, FMLS
        if (u || scalar) return false;
        if (!e) return true;
        load(0, rn); load(1, rd); load(2, rm);
        e->V(Fma(hi ? 0x9C : 0x98, d), 0, 1, 2u);
        return finish(0);
    case 26:
        if (scalar && !(u && hi)) return false;
        if (!e) return true;
        load(0, rn);
        load(1, rm);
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
        load(0, rn); load(1, rm);
        e->V(fp(0x59), 0, 0, 1u);
        return finish(0);
    case 28: if (!e) return true; return compare(u ? (hi ? 0x0E : 0x0D) : 0x00, false); // FCMEQ, FCMGE, FCMGT
    case 29: if (!u) return false; if (!e) return true; return compare(hi ? 0x0E : 0x0D, true); // FACGE, FACGT
    case 31:
        if (u) { // FDIV
            if (scalar) return false;
            if (!e) return true;
            load(0, rn); load(1, rm);
            if (!q) e->V(kUnpackLow[3], 1, 1, 1u), e->V(kUnpackLow[3], 0, 0, 0u); // (no 0 / 0 in the unused lanes)
            e->V(fp(0x5E), 0, 0, 1u);
            return finish(0);
        }
        // FRECPS: 2 - n*m, FRSQRTS: (3 - n*m) / 2, with one rounding
        if (!e) return true;
        load(0, rn); load(2, rm);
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
    const auto two = [&] { Load(0, rn); Load(1, rm); };
    const auto done = [&](unsigned x) { StoreQ(x, q); return true; };
    if (opcode == 3) { // logical
        if (!e) return true;
        if (!u && size == 2 && i.rn == i.rm) { if (q) Load(0, rn); else LoadLow(0, rn); Store(0); return true; } // MOV
        two();
        if (!u) {
            if (size == 0) e->V(kAnd, 0, 0, 1u);
            else if (size == 1) e->V(kAndNot, 0, 1, 0u);
            else if (size == 2) e->V(kOr, 0, 0, 1u);
            else { Not(1, 2); e->V(kOr, 0, 0, 1u); }
        } else if (size == 0) e->V(kXor, 0, 0, 1u);
        else {
            Load(2, rd);
            if (size == 1) { e->V(kXor, 0, 0, 1u); e->V(kAnd, 0, 0, 2u); e->V(kXor, 0, 0, 1u); }                                  // BSL: m ^ ((n ^ m) & d)
            else { e->V(kXor, 0, 0, 2u); e->V(size == 2 ? kAnd : kAndNot, 0, size == 2 ? 0 : 1, size == 2 ? 1u : 0u); e->V(kXor, 0, 0, 2u); } // BIT, BIF: d ^ ((n ^ d) & (~)m)
        }
        return done(0);
    }
    switch (opcode) {
    case 0: case 2: case 4: // HADD, RHADD, HSUB
        if (size == 3) return false;
        if (!e) return true;
        two();
        if (opcode == 2 && u && size < 2) { e->V({1, 1, static_cast<u8>(size ? 0xE3 : 0xE0)}, 0, 0, 1u); return done(0); }
        e->V(kXor, 2, 0, 1u);
        if (opcode == 4) e->V(kAndNot, 0, 0, 1u); else e->V(opcode ? kOr : kAnd, 0, 0, 1u); // the carries (the borrows)
        ShiftRight(size, 2, 1, !u);
        if (opcode == 0) e->V(kAdd[size], 0, 0, 2u);
        else if (opcode == 2) e->V(kSub[size], 0, 0, 2u);
        else e->V(kSub[size], 0, 2, 0u);
        return done(0);
    case 1: case 5: { // QADD, QSUB: what saturates sets QC, so it is the interpreter's
        if (!e) return true;
        two();
        const bool subtract = opcode == 5;
        e->V((subtract ? kSub : kAdd)[size], 2, 0, 1u);
        if (size < 2) {
            const u8 op = static_cast<u8>((subtract ? (u ? 0xD8 : 0xE8) : (u ? 0xDC : 0xEC)) + size);
            e->V({1, 1, op}, 3, 0, 1u);
            SlowIfDifferent(2, 3, q);
            return done(2);
        }
        if (u) { // the carry out: a & b | (a | b) & ~r; the borrow: ~a & b | (~a | b) & r
            if (subtract) Not(0, 4);
            e->V(kAnd, 3, 0, 1u);
            e->V(kOr, 4, 0, 1u);
            if (subtract) e->V(kAnd, 4, 4, 2u); else e->V(kAndNot, 4, 2, 4u);
            e->V(kOr, 3, 3, 4u);
        } else {
            e->V(kXor, 3, 0, 1u);
            e->V(kXor, 4, 0, 2u);
            if (subtract) e->V(kAnd, 3, 3, 4u); else e->V(kAndNot, 3, 3, 4u);
        }
        ShiftRight(size, 3, (8u << size) - 1, false);
        SlowIfAnyLane(3, q);
        return done(2);
    }
    case 20: case 21: case 23: { // MAXP, MINP, ADDP
        if (size == 3 && (opcode != 23 || !q)) return false;
        if (!e) return true;
        two();
        Unzip(2, q, size, 0);
        Unzip(3, q, size, 1);
        e->V((opcode == 23 ? kAdd : opcode == 20 ? (u ? kMaxU : kMaxS) : (u ? kMinU : kMinS))[size], 0, 2, 3u);
        return done(0);
    }
    case 22: { // QDMULH, QRDMULH: only the smallest number squared saturates
        if (size == 0 || size == 3) return false;
        if (!e) return true;
        two();
        MulHigh(size, u, q);
        return done(0);
    }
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
        if (size == 3) {
            if (!u) return false;
            if (!e) return true;
            two();
            Splat64(4, 0xFF);
            Zero(2);
            e->V(kSub[3], 2, 2, 1u);
            e->V(kAnd, 1, 1, 4u);
            e->V(kAnd, 2, 2, 4u);
            e->V({1, 2, 0x47, true}, 3, 0, 1u); // (one of the two counts is above 63, or both are 0)
            e->V({1, 2, 0x45, true}, 0, 0, 2u);
            e->V(kOr, 0, 0, 3u);
            return done(0);
        }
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
        if (opcode == 15) e->V(kAdd[size], 0, 0, R(rd));
        return done(0);
    case 16: if (!e) return true; two(); e->V((u ? kSub : kAdd)[size], 0, 0, 1u); return done(0);
    case 17: // CMEQ, CMTST
        if (!e) return true;
        two();
        if (u) e->V(kCmpEq[size], 0, 0, 1u);
        else { e->V(kAnd, 0, 0, 1u); Zero(1); e->V(kCmpEq[size], 0, 0, 1u); Not(0, 1); }
        return done(0);
    case 18: case 19: // MLA, MLS, MUL
        if (size == 3) return false;
        if (opcode == 19 && u) return false;
        if (!e) return true;
        two();
        if (size == 0) { // bytes: the even and the odd ones as halfwords
            Srl(1, 2, 0, 8);
            Srl(1, 3, 1, 8);
            e->V({1, 1, 0xD5}, 2, 2, 3u);
            e->V({1, 1, 0xD5}, 0, 0, 1u);
            Sll(1, 2, 2, 8);
            Sll(1, 0, 0, 8);
            Srl(1, 0, 0, 8);
            e->V(kOr, 0, 0, 2u);
        } else e->V(size == 1 ? VOp{1, 1, 0xD5} : VOp{1, 2, 0x40}, 0, 0, 1u);
        if (opcode == 18) { Load(1, rd); e->V((u ? kSub : kAdd)[size], 0, 1, 0u); }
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
    const auto load = [&](unsigned x) {
        if (scalar) LoadFp(x, rn, d); else if (q) Load(x, rn); else LoadLow(x, rn);
        if (standard && opcode != 15 && opcode != 29) SlowIfSubnormal(x);
    };
    const auto fp = [&](u8 op) { return Fp(op, d, scalar); };
    if (scalar) switch (opcode) {
        case 8: case 9: case 10: case 11: if (opcode == 11 && !u) return false; break;
        case 12: case 13: case 14: break;
        case 26: case 27: { // FCVT[NPMZ][SU]
            const unsigned mode = opcode == 26 ? (hi ? 2 : 0) : (hi ? 3 : 1);
            if (!e) return ToInt(d, d, u, mode);
            LoadFp(0, rn, d);
            ToInt(d, d, u, mode);
            if (!d) e->MovRR(RAX, RAX, false);
            e->V({1, 1, 0x6E, true}, 0, 0, RAX);
            Store(0);
            return true;
        }
        case 29: { // SCVTF, UCVTF
            if (hi) { if (d) return false; break; }
            if (!e) return true;
            e->Load(RAX, R(rn), d ? 8 : 4);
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
            Load(0, rn);
            e->V(kPshufb, 0, 0, K(kRev8));               // within 8 bytes
            if (u) e->VI(kPshufd, 0, 0, 0u, 0xB1);       // words back in place: within 4
        } else {
            if (!e) return true;
            Load(0, rn);
            if (size == 2) e->VI(kPshufd, 0, 0, 0u, 0xB1);
            else { const u8 k = u ? 0xB1 : 0x1B; e->VI(kPshuflw, 0, 0, 0u, k); e->VI(kPshufhw, 0, 0, 0u, k); }
        }
        StoreQ(0, q);
        return true;
    case 1: // REV16
        if (!e) return true;
        Load(0, rn);
        Srl(1, 1, 0, 8); Sll(1, 0, 0, 8); e->V(kOr, 0, 0, 1u);
        StoreQ(0, q);
        return true;
    case 2: case 6: // ADDLP, ADALP: neighbours added
        if (scalar || size == 3) return false;
        if (!e) return true;
        Load(0, rn);
        e->V(kLoadU, 1, 0, 0u);
        if (size == 2 && !u) { // (64 bits have no arithmetic shift)
            Sll(3, 0, 0, 32);
            ShiftRight(3, 0, 32, true);
            ShiftRight(3, 1, 32, true);
        } else {
            const unsigned half = 8u << size;
            Sll(size + 1, 0, 0, half);
            if (u) { Srl(size + 1, 0, 0, half); Srl(size + 1, 1, 1, half); } else { Sra(size + 1, 0, 0, half); Sra(size + 1, 1, 1, half); }
        }
        e->V(kAdd[size + 1], 0, 0, 1u);
        if (opcode == 6) e->V(kAdd[size + 1], 0, 0, R(rd));
        StoreQ(0, q);
        return true;
    case 7: { // SQABS, SQNEG: the smallest number saturates
        if (scalar || size == 3) return false;
        if (!e) return true;
        if (q) Load(0, rn); else LoadLow(0, rn);
        Splat64(1, Lanes(u64{1} << ((8u << size) - 1), size));
        e->V(kCmpEq[size], 1, 1, 0u);
        SlowIfAnyLane(1, q);
        Zero(1);
        if (u) e->V(kSub[size], 0, 1, 0u); else e->V({1, 2, static_cast<u8>(0x1C + size)}, 0, 0, 0u);
        StoreQ(0, q);
        return true;
    }
    case 20: // SQXTN, UQXTN (and SQXTUN, 18 with U): exact, or the interpreter's
        if (scalar) return false;
        if (!e) return true;
        Load(0, rn);
        NarrowExactly(size, !u);
        StoreNarrow(0, q);
        return true;
    case 19: // SHLL
        if (!u || scalar || size == 3) return false;
        if (!e) return true;
        e->V(kExtendU[size], 0, 0, R(rn, q ? 8 : 0));
        Sll(size + 1, 0, 0, 8u << size);
        Store(0);
        return true;
    case 5:
        if (u && size) return false; // RBIT
        if (!e) return true;
        Load(0, rn);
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
        Load(0, rn);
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
        if (scalar || size == 3) return false;
        if (!e) return true;
        Load(0, rn);
        if (u) NarrowExactly(size, false); else Narrow(0, size);
        StoreNarrow(0, q);
        return true;
    case 22: // FCVTN: double to single
        if (u || !d || scalar) return false;
        if (!e) return true;
        e->V({1, 1, 0x5A}, 0, 0, R(rn));
        SlowIfNaN(0, false, false);
        StoreNarrow(0, q);
        return true;
    case 23: // FCVTL: single to double
        if (!d || scalar) return false;
        if (!e) return true;
        e->V({0, 1, 0x5A}, 0, 0, R(rn, q ? 8 : 0));
        SlowIfNaN(0, true, false);
        Store(0);
        return true;
    case 24: case 25: { // FRINTN, P, M, Z, X, I
        if (scalar) return false;
        if (opcode == 24 && u) { // FRINTA
            if (hi) return false;
            if (!e) return true;
            load(0);
            RoundAway(d);
            SlowIfNaN(0, d, false);
            StoreQ(0, q);
            return true;
        }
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
    case 29: // SCVTF, UCVTF, 32-bit; FRECPE, FRSQRTE
        if (hi && !d) return Estimate(q, u, scalar);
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
            Load(0, rn);
            Zero(1);
            e->V(kCmpGt[3], 1, 1, 0u);
            if (right < 64) { Srl(3, 0, 0, right); Sll(3, 1, 1, 64 - right); e->V(kOr, 0, 0, 1u); } else e->V(kLoadU, 0, 0, 1u);
        } else {
            if (!e) return true;
            Load(0, rn);
            if (u) srl(0, 0, right); else Sra(es, 0, 0, right);
        }
        if (opcode == 2) e->V(kAdd[es], 0, 0, R(rd));
        StoreQ(0, q);
        return true;
    case 0x04: case 0x06: // RSHR, RSRA: the shift, plus the last bit shifted out
        if (!e) return true;
        Load(0, rn);
        e->V(kLoadU, 2, 0, 0u);
        if (right > 1) ShiftRight(es, 2, right - 1, !u); // (up to all but one bit)
        Splat64(1, Lanes(1, es));
        e->V(kAnd, 2, 2, 1u);
        ShiftRight(es, 0, right, !u);
        e->V(kAdd[es], 0, 0, 2u);
        if (opcode == 6) e->V(kAdd[es], 0, 0, R(rd));
        StoreQ(0, q);
        return true;
    case 0x0C: case 0x0E: // SQSHLU, SQSHL, UQSHL: exact, or the interpreter's
        if (scalar || (opcode == 0x0C && !u)) return false;
        if (!e) return true;
        if (q) Load(0, rn); else LoadLow(0, rn);
        e->V(kLoadU, 1, 0, 0u);
        if (opcode == 0x0C) { Zero(2); e->V(kCmpGt[es], 2, 2, 0u); SlowIfAnyLane(2, true); } // (negative: 0)
        if (left) {
            ShiftLeft(es, 1, left);
            e->V(kLoadU, 2, 0, 1u);
            ShiftRight(es, 2, left, !u);
            SlowIfDifferent(0, 2, true);
        }
        StoreQ(1, q);
        return true;
    case 0x11: case 0x12: case 0x13: // RSHRN (SQRSHRUN), SQSHRN, UQSHRN, SQRSHRN, UQRSHRN
    narrowing: {
        if (scalar) return false;
        if (!e) return true;
        const bool exact = opcode >= 0x12 || u, sign_in = opcode < 0x12 || !u, round = opcode & 1;
        Load(0, rn);
        if (round) { // the last bit shifted out is added after the shift, where nothing overflows
            e->V(kLoadU, 2, 0, 0u);
            if (right > 1) ShiftRight(es + 1, 2, right - 1, sign_in);
            Splat64(1, Lanes(1, es + 1));
            e->V(kAnd, 2, 2, 1u);
        }
        ShiftRight(es + 1, 0, right, sign_in);
        if (round) e->V(kAdd[es + 1], 0, 0, 2u);
        if (exact) NarrowExactly(es, opcode >= 0x12 && !u); else Narrow(0, es);
        StoreNarrow(0, q);
        return true;
    }
    case 0x1F: { // FCVTZS, FCVTZU to fixed point, 32-bit: scaled exactly, then as from any number
        if (es != 2 || scalar) return false;
        if (!e) return true;
        if (q) Load(0, rn); else LoadLow(0, rn);
        if (standard) SlowIfSubnormal(0);
        if (u) SlowIfAny(0);                                    // negative
        Splat64(2, Lanes((u64{158 - right} << 23) - 1, 2));     // from 2^31 when scaled; NaN and infinity, too
        e->V(kAnd, 1, 0, K(kAbs32));
        e->V(kCmpGt[2], 1, 1, 2u);
        SlowIfAny(1);
        Splat64(1, Lanes(u64{127 + right} << 23, 2));
        e->V(Fp(0x59, false, false), 0, 0, 1u);
        e->V({2, 1, 0x5B}, 0, 0, 0u);
        StoreQ(0, q);
        return true;
    }
    case 0x08: // SRI
        if (!e) return true;
        Load(0, rn);
        srl(0, 0, right);
        Splat64(1, lanes(right >= bits ? 0 : all >> right));
        e->V(kAndNot, 1, 1, R(rd));
        e->V(kOr, 0, 0, 1u);
        StoreQ(0, q);
        return true;
    case 0x0A: // SHL, SLI
        if (!e) return true;
        Load(0, rn);
        sll(0, 0, left);
        if (u) { Splat64(1, lanes(all << left & all)); e->V(kAndNot, 1, 1, R(rd)); e->V(kOr, 0, 0, 1u); }
        StoreQ(0, q);
        return true;
    case 0x10: // SHRN (SQSHRUN)
        if (u) goto narrowing;
        if (scalar) return false;
        if (!e) return true;
        Load(0, rn);
        Srl(es + 1, 0, 0, right);
        Narrow(0, es);
        StoreNarrow(0, q);
        return true;
    case 0x14: // SSHLL, USHLL
        if (scalar) return false;
        if (!e) return true;
        e->V((u ? kExtendU : kExtendS)[es], 0, 0, R(rn, q ? 8 : 0));
        if (left) Sll(es + 1, 0, 0, left);
        Store(0);
        return true;
    case 0x1C: // SCVTF, UCVTF from fixed point, 32-bit: one rounding, then an exact division by a power of two
        if (es != 2 || scalar) return false;
        if (!e) return true;
        if (q) Load(0, rn); else LoadLow(0, rn);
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
    const unsigned vm = size == 1 ? w >> 16 & 15 : m << 4 | (w >> 16 & 15);
    const Mem element = R({v + 16 * static_cast<i32>(vm), 16}, static_cast<i32>(idx << size));
    if (opcode == 1 || opcode == 5 || opcode == 9) { // FMLA, FMLS, FMUL
        if (u || size < 2) return false;
        if (!e) return true;
        const bool d = size == 3;
        if (scalar) {
            LoadFp(0, rn, d);
            if (opcode == 9) e->V(Fp(0x59, d, true), 0, 0, element);
            else { LoadFp(1, rd, d); e->V(Fma(opcode == 5 ? 0x9D : 0x99, d), 0, 1, element); }
            SlowIfNaN(0, d, true);
            Store(0);
            return true;
        }
        if (q) Load(0, rn); else LoadLow(0, rn);
        if (q) e->V(kBroadcast[size], 2, 0, element); else { e->V(kLoadSS, 2, 0, element); e->VI(kPshufd, 2, 0, 2u, 0xF0); } // (two lanes, the others 0: no infinity * 0)
        if (opcode == 9) e->V(Fp(0x59, d, false), 0, 0, 2u);
        else { if (q) Load(1, rd); else LoadLow(1, rd); e->V(Fma(opcode == 5 ? 0x9C : 0x98, d), 0, 1, 2u); }
        SlowIfNaN(0, d, false);
        StoreQ(0, q);
        return true;
    }
    if (!scalar && (size == 1 || size == 2) && (opcode == 2 || opcode == 6 || opcode == 10)) { // MLAL, MLSL, MULL
        if (!e) return true;
        const VOp ext = (u ? kExtendU : kExtendS)[size];
        e->V(ext, 0, 0, R(rn, q ? 8 : 0));
        e->V(kBroadcast[size], 1, 0, element);
        if (size == 1) { e->V(ext, 1, 0, 1u); e->V({1, 2, 0x40}, 0, 0, 1u); }
        else if (u) e->V({1, 1, 0xF4}, 0, 0, 1u);
        else e->V({1, 2, 0x28}, 0, 0, 1u);
        if (opcode != 10) { Load(1, rd); e->V((opcode == 6 ? kSub : kAdd)[size + 1], 0, 1, 0u); }
        Store(0);
        return true;
    }
    if (!scalar && !u && (size == 1 || size == 2) && opcode >= 12) { // SQDMULH, SQRDMULH
        if (!e) return true;
        Load(0, rn);
        e->V(kBroadcast[size], 1, 0, element);
        MulHigh(size, opcode & 1, q);
        StoreQ(0, q);
        return true;
    }
    if (scalar || size == 0 || size == 3 || !((opcode == 8 && !u) || ((opcode == 0 || opcode == 4) && u))) return false; // MUL, MLA, MLS
    if (!e) return true;
    Load(0, rn);
    e->V(kBroadcast[size], 1, 0, element);
    e->V(size == 1 ? VOp{1, 1, 0xD5} : VOp{1, 2, 0x40}, 0, 0, 1u);
    if (opcode != 8) { Load(1, rd); e->V((opcode == 4 ? kSub : kAdd)[size], 0, 1, 0u); }
    StoreQ(0, q);
    return true;
}

bool S::Different(bool q, bool u, unsigned size) {
    const unsigned opcode = i.raw >> 12 & 15;
    if (size < 3 && (opcode == 4 || opcode == 6)) { // ADDHN, SUBHN, RADDHN, RSUBHN: the upper half of each sum
        if (!e) return true;
        Load(0, rn);
        Load(1, rm);
        e->V((opcode == 4 ? kAdd : kSub)[size + 1], 0, 0, 1u);
        if (u) { Splat64(1, Lanes(u64{1} << ((8u << size) - 1), size + 1)); e->V(kAdd[size + 1], 0, 0, 1u); }
        Srl(size + 1, 0, 0, 8u << size);
        Narrow(0, size);
        StoreNarrow(0, q);
        return true;
    }
    if (size > 2 || !(opcode <= 3 || opcode == 5 || opcode == 7 || opcode == 8 || opcode == 10 || opcode == 12)) return false;
    if (!e) return true;
    const VOp ext = (u ? kExtendU : kExtendS)[size];
    const i32 half = q ? 8 : 0;
    if (opcode == 1 || opcode == 3) Load(0, rn); else e->V(ext, 0, 0, R(rn, half));
    e->V(ext, 1, 0, R(rm, half));
    if (opcode < 4) { e->V((opcode < 2 ? kAdd : kSub)[size + 1], 0, 0, 1u); Store(0); return true; } // ADDL, ADDW, SUBL, SUBW
    if (opcode == 5 || opcode == 7) { // ABAL, ABDL: the difference, negated where it is negative
        e->V(kSub[size + 1], 2, 0, 1u);
        e->V(kCmpGt[size + 1], 3, 1, 0u);
        e->V(kXor, 2, 2, 3u);
        e->V(kSub[size + 1], 0, 2, 3u);
        if (opcode == 5) e->V(kAdd[size + 1], 0, 0, R(rd));
        Store(0);
        return true;
    }
    if (size == 0) e->V({1, 1, 0xD5}, 0, 0, 1u);
    else if (size == 1) e->V({1, 2, 0x40}, 0, 0, 1u);
    else if (u) e->V({1, 1, 0xF4}, 0, 0, 1u);
    else e->V({1, 2, 0x28}, 0, 0, 1u);
    if (opcode != 12) { Load(1, rd); e->V((opcode == 8 ? kAdd : kSub)[size + 1], 0, 1, 0u); } // MLAL, MLSL
    Store(0);
    return true;
}

bool S::Permute(bool q, unsigned size) {
    if (!e) return true;
    const unsigned opcode = i.raw >> 12 & 7, kind = opcode & 3;
    const bool part = opcode >> 2;
    Load(0, rn);
    Load(1, rm);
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
        if (u) { if (!e) return true; Load(0, rd); insert(R(rn, static_cast<i32>(imm4 >> es << es))); Store(0); return true; } // INS (element)
        if (imm4 == 0) { if (!e) return true; e->V(kBroadcast[es], 0, 0, R(rn, static_cast<i32>(idx << es))); StoreQ(0, q); return true; } // DUP (element)
        if (imm4 == 1) { if (!e) return true; e->V({1, 1, 0x6E, true}, 0, 0, gpr); e->V(kBroadcast[es], 0, 0, 0u); StoreQ(0, q); return true; } // DUP (general)
        if (imm4 == 3) { if (!e) return true; Load(0, rd); insert(static_cast<unsigned>(gpr)); Store(0); return true; } // INS (general)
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
        else { Splat64(0, imm); if (invert) e->V(kAndNot, 0, 0, R(rd)); else e->V(kOr, 0, 0, R(rd)); }
        StoreQ(0, q);
        return true;
    }
    case VClass::Extract: {
        if (!e) return true;
        const u8 pos = static_cast<u8>(w >> 11 & 15);
        Load(0, rn);
        Load(1, rm);
        if (q) e->VI(kAlign, 0, 1, 0u, pos); else { e->V(kUnpackLow[3], 0, 0, 1u); BytesRight(0, 0, pos); }
        StoreQ(0, q);
        return true;
    }
    case VClass::TableLookup: { // TBL: indices from 16 upwards give 0, in each register's turn
        const bool merge = w >> 12 & 1; // TBX: other indices leave the lane
        const unsigned regs = (w >> 13 & 3) + 1;
        if (!e) return true;
        Load(1, rm);
        Zero(0);
        for (unsigned k = 0; k < regs; ++k) {
            if (k) { e->MovRI(RAX, 0x1010101010101010u); e->V({1, 1, 0x6E, true}, 4, 0, RAX); e->V(kUnpackLow[3], 4, 4, 4u); e->V(kSub[0], 1, 1, 4u); }
            e->V({1, 1, 0xDC}, 2, 1, K(kTbl)); // unsigned saturating + 0x70: from 16 the top bit is set, which gives 0
            const V part{rn.bytes == 16 ? v + 16 * static_cast<i32>((i.rn + k) & 31) : rn.at + 16 * static_cast<i32>(k), 16};
            if (odd_table && k + 1 == regs) LoadLow(3, part); else Load(3, part);
            e->V(kPshufb, 3, 3, 2u);
            e->V(kOr, 0, 0, 3u);
        }
        if (merge) { // the indices the tables have: unsigned <= the last one
            Load(1, rm);
            Splat64(2, Lanes(16 * regs - 1 - (odd_table ? 8 : 0), 0));
            e->V(kMinU[0], 2, 2, 1u);
            e->V(kCmpEq[0], 2, 2, 1u);
            e->V(kAndNot, 2, 2, R(rd));
            e->V(kOr, 0, 0, 2u);
        }
        StoreQ(0, q);
        return true;
    }
    case VClass::AcrossLanes: { // ADDV, [SU]MAXV, [SU]MINV, FMAXV, FMINV and FMAXNMV, FMINNMV: halves on each other
        const unsigned opcode = w >> 12 & 31;
        const bool fp = u && (opcode == 0x0C || opcode == 0x0F), mn = fp ? size >> 1 : opcode == 0x1A;
        if (!fp && opcode != 0x1B && opcode != 0x0A && opcode != 0x1A) return false;
        if (!e) return true;
        if (q) Load(0, rn); else LoadLow(0, rn);
        const unsigned es = fp ? 2 : size;
        for (unsigned half = q ? 8 : 4; half >= 1u << es; half /= 2) {
            BytesRight(1, 0, half);
            if (!fp) { e->V((opcode == 0x1B ? kAdd : mn ? (u ? kMinU : kMinS) : (u ? kMaxU : kMaxS))[es], 0, 0, 1u); continue; }
            e->V(kMovQ, 0, 0, 0u); // (only the lanes that count)
            MinMax(0, 1, mn, false, half == 4);
        }
        Splat64(1, es == 2 ? 0xFFFFFFFFu : (u64{1} << (8u << es)) - 1);
        e->V(kAnd, 0, 0, 1u);
        StoreQ(0, false);
        return true;
    }
    case VClass::ScalarPairwise: {
        const unsigned opcode = w >> 12 & 31;
        const bool d = size & 1;
        if (opcode == 0x1B) { // ADDP
            if (!e) return true;
            Load(0, rn);
            BytesRight(1, 0, 8);
            e->V(kAdd[3], 0, 0, 1u);
            StoreQ(0, false);
            return true;
        }
        if (opcode != 0x0D) return false;
        if (!e) return true;
        LoadFp(0, rn, d); // FADDP
        e->V(Fp(0x58, d, true), 0, 0, R(rn, d ? 8 : 4));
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

bool HostHasAvx2Fma() { return nexus::HostHasAvx2Fma(); }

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
    both(kSubnormal, 0x007FFFFE007FFFFEu); both(kSmall, u64{155} << 54 | 129u << 22); // sums of two exponents (halved): 2^-125, 2^-99
    both(kBig32, 0x5E8000005E800000u); both(kBig64, 0x5F30000000000000u); // 2^62, 2^500
    both(kTbl, 0x7070707070707070u); both(kLeast32, 0x0080000000800000u); both(kLeast64, 0x0010000000000000u); set(kRev8, 0x0001020304050607u, 0x08090A0B0C0D0E0Fu);
}

bool GenerateSimdX64(const SimdForm& f, Emitter* e, Reg gpr, Label* slow, i32 v, i32 consts, bool flush) {
    if (cpu::IsNewSimd(f.inst)) return false;
    S s{f.inst, e, gpr, slow, v, consts};
    s.Registers(f);
    s.standard = f.standard;
    s.flush = flush;
    s.odd_table = f.extra == SimdForm::OddTable;
    if (f.standard) return s.Standard(f);
    if (f.extra == SimdForm::MulAdd) { // scalar, with the product rounded
        if (!e) return true;
        const bool d = f.inst.ftype == 1;
        const auto negate = [&](unsigned x) { e->V(d ? kMovQ : kLoadSS, 2, 0, s.K(d ? kSign64 : kSign32)); e->V(kXor, x, x, 2u); };
        s.LoadFp(0, s.rn, d);
        e->V(S::Fp(0x59, d, true), 0, 0, S::R(s.rm));
        s.SlowIfNaN(0, d, true);
        if (f.neg_product) negate(0);
        s.LoadFp(1, s.rd, d);
        if (f.neg_d) negate(1);
        e->V(S::Fp(0x58, d, true), 0, 1, 0u);
        s.SlowIfNaN(0, d, true);
        s.Store(0);
        return true;
    }
    if (f.extra == SimdForm::Both) {
        if (!e) return true;
        const V second = s.rm;
        s.keep = 5;
        s.Vector();
        s.i.raw |= 1u << 14;
        s.keep = 2;
        s.Vector();
        s.keep = -1;
        s.StoreTo(second, 2);
        s.Store(5);
        return true;
    }
    return f.inst.op == Op::Simd ? s.Vector() : s.FpScalar();
}

SimdKind SimdFormSupportX64(const SimdForm& f) {
    if (!HostHasAvx2Fma() || !GenerateSimdX64(f, nullptr, RAX, nullptr, 0, 0)) return SimdKind::None;
    return KindOf(f.inst);
}

SimdKind SimdSupportX64(const Inst& i) {
    if (!HostHasAvx2Fma() || !GenerateSimdX64(SimdForm{i}, nullptr, RAX, nullptr, 0, 0)) return SimdKind::None;
    return KindOf(i);
}

} // namespace nexus::jit
