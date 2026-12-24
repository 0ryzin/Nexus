// SPDX-License-Identifier: GPL-3.0-or-later
// A small assembler for Ampere shaders (gpu/shader/ampere.h), for NEXUS's tests: fields as Mesa's NAK encodes them
// (sm70_encode.rs, MIT, read as documentation).
#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace ampere_asm {
using u32 = std::uint32_t;
using u64 = std::uint64_t;
constexpr u32 RZ = 255, URZ = 63, PT = 7;

struct I { // one instruction, built field by field
    u64 lo = 0, hi = 0;
    I& F(unsigned at, unsigned n, u64 v) {
        v &= n == 64 ? ~u64{0} : (u64{1} << n) - 1;
        if (at < 64) { lo |= v << at; if (at + n > 64) hi |= v >> (64 - at); } else hi |= v << (at - 64);
        return *this;
    }
    I& If(u32 pred, bool neg = false) { lo = (lo & ~(u64{0xF} << 12)) | u64{pred | (neg ? 8u : 0u)} << 12; return *this; }
};
struct S { // a source: a register, a uniform one, an immediate, a constant buffer word
    enum K { Reg, UReg, Imm, Cbuf } k = Reg;
    u32 v = RZ, slot = 0;
    bool neg = false, abs = false;
    S operator-() const { S s = *this; s.neg = !s.neg; return s; }
    S Abs() const { S s = *this; s.abs = true; return s; }
};
inline S r(u32 n) { return {S::Reg, n}; }
inline S ur(u32 n) { return {S::UReg, n}; }
inline S imm(u32 v) { return {S::Imm, v}; }
inline S f(float x) { u32 v; std::memcpy(&v, &x, 4); return imm(v); }
inline S cb(u32 slot, u32 offset) { return {S::Cbuf, offset, slot}; }

inline I Raw(u32 op) { return I{}.F(0, 12, op).F(12, 3, PT); }
// The operand in bits 63:32.
inline void Wide(I& i, const S& s) {
    if (s.k == S::Reg) i.F(32, 8, s.v);
    else if (s.k == S::UReg) i.F(32, 6, s.v).F(91, 1, 1);
    else if (s.k == S::Imm) { i.F(32, 32, s.v); return; }
    else i.F(38, 16, s.v).F(54, 5, s.slot);
    i.F(62, 1, s.abs).F(63, 1, s.neg);
}
inline I Alu(u32 op, u32 rd, const S* a, const S* b, const S* c) {
    I i;
    i.F(0, 9, op).F(12, 3, PT).F(16, 8, rd);
    if (a) i.F(24, 8, a->v).F(73, 1, a->abs).F(72, 1, a->neg);
    const auto third = [&](const S& s) { i.F(64, 8, s.v).F(74, 1, s.abs).F(75, 1, s.neg); };
    if (!c || c->k == S::Reg) {
        if (c) third(*c);
        if (b) Wide(i, *b);
        i.F(9, 3, !b || b->k == S::Reg ? 1 : b->k == S::UReg ? 6 : b->k == S::Imm ? 4 : 5);
    } else {
        Wide(i, *c);
        if (b) third(*b);
        i.F(9, 3, c->k == S::UReg ? 7 : c->k == S::Imm ? 2 : 3);
    }
    return i;
}
inline I A3(u32 op, u32 rd, S a, S b, S c) { return Alu(op, rd, &a, &b, &c); }
inline I A2(u32 op, u32 rd, S a, S b) { return Alu(op, rd, &a, &b, nullptr); }
inline I A1(u32 op, u32 rd, S b) { return Alu(op, rd, nullptr, &b, nullptr); }

inline I Mov(u32 rd, S s) { return A1(0x02, rd, s).F(72, 4, 0xF); }
inline I Fadd(u32 rd, S a, S b) { return b.k == S::Reg ? A2(0x21, rd, a, b) : A3(0x21, rd, a, r(RZ), b); }
inline I Fmul(u32 rd, S a, S b) { return A2(0x20, rd, a, b).F(84, 3, 4); }
inline I Ffma(u32 rd, S a, S b, S c) { return A3(0x23, rd, a, b, c); }
inline I Mufu(u32 rd, u32 fn, S s) { return A1(0x108, rd, s).F(74, 6, fn); }
inline I NoCarry(I i) { return i.F(81, 3, PT).F(84, 3, PT).F(87, 4, 15).F(77, 4, 15); }
inline I Iadd3(u32 rd, S a, S b, S c) { return NoCarry(A3(0x10, rd, a, b, c)); }
inline I Lop3(u32 rd, S a, S b, S c, u32 lut) { return A3(0x12, rd, a, b, c).F(72, 8, lut).F(81, 3, PT).F(87, 4, 15); }
inline I Shf(u32 rd, S low, S n, S high, u32 type, bool right, bool hi, bool wrap = false) { return A3(0x19, rd, low, n, high).F(73, 2, type).F(75, 1, wrap).F(76, 1, right).F(80, 1, hi); }
inline I Isetp(u32 pd, S a, S b, u32 cond, bool sign) { return A2(0x0C, 0, a, b).F(73, 1, sign).F(76, 3, cond).F(81, 3, pd).F(84, 3, PT).F(87, 3, PT).F(68, 3, PT); }
inline I Fsetp(u32 pd, S a, S b, u32 cond) { return A2(0x0B, 0, a, b).F(76, 4, cond).F(81, 3, pd).F(84, 3, PT).F(87, 3, PT); }
inline I Imad(u32 rd, S a, S b, S c) { return A3(0x24, rd, a, b, c).F(81, 3, PT); }
// Attributes and varyings.
inline I Ald(u32 rd, u32 address, u32 n) { return Raw(0x321).F(16, 8, rd).F(24, 8, RZ).F(32, 8, RZ).F(40, 10, address).F(74, 2, n - 1); }
inline I Ast(u32 rs, u32 address, u32 n) { return Raw(0x322).F(32, 8, rs).F(24, 8, RZ).F(64, 8, RZ).F(40, 10, address).F(74, 2, n - 1); }
inline I Ipa(u32 rd, u32 address, u32 freq = 0) { return Raw(0x326).F(16, 8, rd).F(24, 8, RZ).F(32, 8, RZ).F(64, 8, address / 4).F(78, 2, freq).F(81, 3, PT); }
// TEX 2D with a constant buffer handle: the coordinates packed (.SCR).
inline I Tex2d(u32 rd, u32 rd2, u32 x, u32 y, u32 slot, u32 offset, u32 mask, u32 lod = 0) {
    return Raw(0xB60).F(16, 8, rd).F(24, 8, x).F(32, 8, y).F(40, 14, offset / 4).F(54, 5, slot).F(60, 1, 1).F(61, 3, 1).F(64, 8, rd2).F(72, 4, mask).F(81, 3, PT).F(87, 3, lod);
}
inline I Exit() { return Raw(0x94D).F(87, 3, PT); }
inline I Kill() { return Raw(0x95B).F(87, 3, PT); }

struct Asm {
    std::vector<u64> words;
    std::map<std::string, size_t> labels;
    std::vector<std::pair<size_t, std::string>> fixups;
    Asm& operator<<(const I& i) { words.push_back(i.lo); words.push_back(i.hi); return *this; }
    Asm& Label(const std::string& l) { labels[l] = words.size() * 8; return *this; }
    Asm& Branch(u32 op, const std::string& l, u32 pred = PT, bool neg = false) {
        fixups.push_back({words.size() * 8, l});
        return *this << Raw(op).F(87, 3, op == 0x947 ? PT : 0).If(pred, neg);
    }
    Asm& Bra(const std::string& l, u32 pred = PT, bool neg = false) { return Branch(0x947, l, pred, neg); }
    Asm& MovLabel(u32 rd, const std::string& l) { fixups.push_back({words.size() * 8 | 1, l}); return *this << Mov(rd, imm(0)); }
    std::vector<u64> Finish() {
        for (auto [at, l] : fixups) {
            I i;
            if (at & 1) { words[at / 8] |= labels.at(l) << 32; continue; }
            i.F(32, 50, labels.at(l) - (at + 16));
            words[at / 8] |= i.lo;
            words[at / 8 + 1] |= i.hi;
        }
        fixups.clear();
        const size_t end = words.size() * 8; // a branch to itself, as compilers end a program
        (void)end;
        return words;
    }
};
} // namespace ampere_asm
