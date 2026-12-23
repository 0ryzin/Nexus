// SPDX-License-Identifier: GPL-3.0-or-later
// Random Maxwell instruction generator shared by NEXUS's shader fuzzing tools: instructions from the
// translatable set with random modifiers, guard predicates, nested if/else regions and
// conditional exits. The same seed gives the same programs with the same compiler (CI and the
// workspace's GCC build); expressions here draw several numbers in an unspecified order, so other
// compilers may give other programs.
#pragma once

#include <bit>
#include <random>
#include <string>

#include "shader_asm.h"

namespace shader_fuzz_gen {

using nexus::u32;
using nexus::u64;


inline std::mt19937_64 rng;
inline u32 Rand(u32 n) { return static_cast<u32>(rng() % n); }
inline bool Coin(u32 percent) { return Rand(100) < percent; }
inline u64 Top(u32 t) { return u64{t} << 48; }
inline u64 Bit(unsigned b) { return u64{1} << b; }

constexpr u32 kRegs = 12; // r0..r11 (RZ sometimes)
inline u32 Reg() { return Coin(5) ? 255 : Rand(kRegs); }
inline u32 Pred() { return Coin(15) ? 7 : Rand(7); }

inline float RandFloat() {
    static const float special[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 1e30f, -1e30f,
                                    std::bit_cast<float>(0x7F800000u), std::bit_cast<float>(0xFF800000u), std::bit_cast<float>(0x7FC00000u)};
    if (Coin(20)) return special[Rand(sizeof special / sizeof special[0])];
    // (-100, 100) from 53 random bits; defined bit for bit on every platform, unlike
    // std::uniform_real_distribution, so a case seen in CI can be rebuilt anywhere
    const double unit = static_cast<double>(rng() >> 11) * 0x1.0p-53;
    return static_cast<float>(unit * 200.0 - 100.0);
}
inline u32 RandWord() { return Coin(60) ? std::bit_cast<u32>(RandFloat()) : Coin(50) ? Rand(64) - 32 : static_cast<u32>(rng()); }

inline u64 Guard() { return Coin(20) ? (u64{Rand(7)} << 16) | (Coin(50) ? Bit(19) : 0) : u64{7} << 16; }
inline u64 R3(u32 rd, u32 ra, u32 rb) { return rd | (u64{ra} << 8) | (u64{rb} << 20) | Guard(); }

// Second operand of a two-source form; returns the form bits to OR into the top.
inline u64 SrcB(u32 reg_top, u32 cb_top, u32 imm_top, bool is_float, u64& top) {
    const u32 f = Rand(3);
    if (f == 0) { top = Top(reg_top); return u64{Reg()} << 20; }
    if (f == 1) { top = Top(cb_top); return (u64{Rand(2)} << 34) | (u64{Rand(64)} << 20); }
    top = Top(imm_top);
    const u32 v = is_float ? std::bit_cast<u32>(RandFloat()) >> 12 : static_cast<u32>(Rand(1u << 20));
    return (u64{v & 0x7FFFF} << 20) | ((v >> 19) & 1 ? Bit(56) : 0);
}

inline u64 RandInsn() {
    u64 top = 0, w = 0;
    switch (Rand(57)) {
    case 0: // FADD
        w = SrcB(0x5c58, 0x4c58, 0x3858, true, top) | Reg() | (u64{Reg()} << 8) | Guard();
        for (unsigned b : {45u, 46u, 48u, 49u, 50u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 1: { // FADD32I
        w = Top(0x0800) | Reg() | (u64{Reg()} << 8) | (u64{std::bit_cast<u32>(RandFloat())} << 20) | Guard();
        for (unsigned b : {53u, 54u, 56u, 57u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 2: // FMUL
        w = SrcB(0x5c68, 0x4c68, 0x3868, true, top) | Reg() | (u64{Reg()} << 8) | Guard();
        for (unsigned b : {48u, 50u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 3: return Top(0x1e00) | Reg() | (u64{Reg()} << 8) | (u64{std::bit_cast<u32>(RandFloat())} << 20) | Guard() | (Coin(25) ? Bit(55) : 0);
    case 4: { // FFMA in four forms
        const u32 f = Rand(4);
        const u32 tops[] = {0x5980, 0x4980, 0x3280, 0x5180};
        w = Top(tops[f]) | Reg() | (u64{Reg()} << 8) | Guard();
        if (f == 0) w |= (u64{Reg()} << 20) | (u64{Reg()} << 39);
        if (f == 1 || f == 3) w |= (u64{Rand(2)} << 34) | (u64{Rand(64)} << 20) | (u64{Reg()} << 39);
        if (f == 2) { const u32 v = std::bit_cast<u32>(RandFloat()) >> 12; w |= (u64{v & 0x7FFFF} << 20) | ((v >> 19) & 1 ? Bit(56) : 0) | (u64{Reg()} << 39); }
        for (unsigned b : {48u, 49u, 50u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 5: { // FFMA32I
        w = Top(0x0c00) | Reg() | (u64{Reg()} << 8) | (u64{std::bit_cast<u32>(RandFloat())} << 20) | Guard();
        for (unsigned b : {55u, 56u, 57u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 6: // FMNMX
        w = SrcB(0x5c60, 0x4c60, 0x3860, true, top) | Reg() | (u64{Reg()} << 8) | Guard() | (u64{Pred()} << 39) | (Coin(50) ? Bit(42) : 0);
        for (unsigned b : {45u, 46u, 48u, 49u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 7: // FSETP
        w = SrcB(0x5bb0, 0x4bb0, 0x36b0, true, top) | (u64{Rand(7)} << 3) | Rand(8) | (u64{Reg()} << 8) | Guard() |
            (u64{Rand(16)} << 48) | (u64{Rand(3)} << 45) | (u64{Pred()} << 39) | (Coin(30) ? Bit(42) : 0);
        for (unsigned b : {6u, 7u, 43u, 44u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 8: // ISETP
        return (SrcB(0x5b60, 0x4b60, 0x3660, false, top) | (u64{Rand(7)} << 3) | Rand(8) | (u64{Reg()} << 8) | Guard() |
                (u64{Rand(8)} << 49) | (u64{Rand(2)} << 48) | (u64{Rand(3)} << 45) | (u64{Pred()} << 39) | (Coin(30) ? Bit(42) : 0)) | top;
    case 9: // IADD
        w = SrcB(0x5c10, 0x4c10, 0x3810, false, top) | Reg() | (u64{Reg()} << 8) | Guard();
        if (Coin(30)) w |= Bit(Coin(50) ? 48 : 49);
        return top | w;
    case 10: return Top(0x1c00) | Reg() | (u64{Reg()} << 8) | (u64{static_cast<u32>(rng())} << 20) | Guard() | (Coin(25) ? Bit(56) : 0);
    case 11: return SrcB(0x5c98, 0x4c98, 0x3898, false, top) | Reg() | (u64{0xF} << 39) | Guard() | top;
    case 12: return Top(0x0100) | Reg() | (u64{0xF} << 12) | (u64{RandWord()} << 20) | Guard();
    case 13: return SrcB(0x5ca0, 0x4ca0, 0x38a0, false, top) | Reg() | (u64{Reg()} << 8) | Guard() | (u64{Pred()} << 39) | (Coin(50) ? Bit(42) : 0) | top;
    case 14: return Top(0x0400) | Reg() | (u64{Reg()} << 8) | (u64{static_cast<u32>(rng())} << 20) | Guard() | (u64{Rand(4)} << 53) |
                    (Coin(25) ? Bit(55) : 0) | (Coin(25) ? Bit(56) : 0);
    // integer, logic and conversion instructions (each field drawn in its own statement)
    case 16: case 17: { // SHL / SHR
        const bool shl = Rand(2);
        w = shl ? SrcB(0x5c48, 0x4c48, 0x3848, false, top) : SrcB(0x5c28, 0x4c28, 0x3828, false, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        if (Coin(30)) w |= Bit(39);
        if (!shl && Coin(50)) w |= Bit(48);
        return top | w;
    }
    case 18: { // LOP with an optional predicate result
        w = SrcB(0x5c40, 0x4c40, 0x3840, false, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        w |= u64{Rand(4)} << 41;
        if (Coin(25)) w |= Bit(39);
        if (Coin(25)) w |= Bit(40);
        if (Coin(30)) { w |= u64{1 + Rand(3)} << 44; w |= u64{Rand(7)} << 48; }
        return top | w;
    }
    case 19: { // LOP3, register form
        w = Top(0x5be0); w |= Reg(); w |= u64{Reg()} << 8; w |= u64{Reg()} << 20; w |= u64{Reg()} << 39; w |= Guard();
        w |= u64{Rand(256)} << 28;
        if (Coin(30)) { w |= u64{1 + Rand(3)} << 36; w |= u64{Rand(7)} << 48; }
        return w;
    }
    case 20: { // ISCADD
        w = SrcB(0x5c18, 0x4c18, 0x3818, false, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        w |= u64{Rand(32)} << 39;
        if (Coin(25)) w |= Bit(Coin(50) ? 48 : 49);
        return top | w;
    }
    case 21: { // IMNMX
        w = SrcB(0x5c20, 0x4c20, 0x3820, false, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        w |= u64{Pred()} << 39;
        if (Coin(50)) w |= Bit(42);
        if (Coin(50)) w |= Bit(48);
        return top | w;
    }
    case 22: { // BFE (bit-field from a register: random positions and lengths)
        w = SrcB(0x5c00, 0x4c00, 0x3800, false, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        if (Coin(50)) w |= Bit(48);
        return top | w;
    }
    case 23: { // BFI, register form
        w = Top(0x5bf0); w |= Reg(); w |= u64{Reg()} << 8; w |= u64{Reg()} << 20; w |= u64{Reg()} << 39; w |= Guard();
        return w;
    }
    case 24: { // POPC, FLO
        const bool popc = Rand(2);
        w = popc ? SrcB(0x5c08, 0x4c08, 0x3808, false, top) : SrcB(0x5c30, 0x4c30, 0x3830, false, top);
        w |= Reg(); w |= Guard();
        if (Coin(30)) w |= Bit(40);
        if (!popc && Coin(50)) w |= Bit(48);
        if (!popc && Coin(30)) w |= Bit(41);
        return top | w;
    }
    case 25: { // I2F to f32
        w = SrcB(0x5cb8, 0x4cb8, 0x38b8, false, top);
        w |= Reg(); w |= Guard();
        w |= u64{2} << 8;
        const u32 size = Rand(3);
        w |= u64{size} << 10;
        const bool sign = Rand(2);
        if (sign) w |= Bit(13);
        if (size == 0) w |= u64{Rand(4)} << 41;
        if (size == 1) w |= u64{2 * Rand(2)} << 41;
        if (sign && Coin(20)) w |= Bit(45);
        if (sign && Coin(20)) w |= Bit(49);
        return top | w;
    }
    case 26: case 27: { // F2I from f32
        w = SrcB(0x5cb0, 0x4cb0, 0x38b0, true, top);
        w |= Reg(); w |= Guard();
        w |= u64{2} << 10;
        w |= u64{Rand(3)} << 8;
        if (Coin(50)) w |= Bit(12);
        w |= u64{Rand(4)} << 39;
        if (Coin(20)) w |= Bit(45);
        if (Coin(20)) w |= Bit(49);
        return top | w;
    }
    case 28: { // I2I: 32-bit destination, or saturated
        w = SrcB(0x5ce0, 0x4ce0, 0x38e0, false, top);
        w |= Reg(); w |= Guard();
        const u32 dsize = Rand(3), ssize = Rand(3);
        w |= u64{dsize} << 8;
        w |= u64{ssize} << 10;
        if (Coin(50)) w |= Bit(12);
        const bool ssign = Rand(2);
        if (ssign) w |= Bit(13);
        if (dsize != 2 || Coin(50)) w |= Bit(50);
        if (ssize == 0) w |= u64{Rand(4)} << 41;
        if (ssize == 1) w |= u64{2 * Rand(2)} << 41;
        if (ssign && Coin(20)) w |= Bit(45);
        return top | w;
    }
    case 29: { // F2F f32 -> f32 with rounding
        w = SrcB(0x5ca8, 0x4ca8, 0x38a8, true, top);
        w |= Reg(); w |= Guard();
        w |= u64{2} << 8;
        w |= u64{2} << 10;
        if (Coin(70)) { w |= Bit(42); w |= u64{Rand(4)} << 39; }
        if (Coin(20)) w |= Bit(50);
        if (Coin(20)) w |= Bit(45);
        if (Coin(20)) w |= Bit(49);
        return top | w;
    }
    case 30: { // FSET
        w = SrcB(0x5800, 0x4800, 0x3000, true, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        w |= u64{Rand(16)} << 48;
        w |= u64{Rand(3)} << 45;
        w |= u64{Pred()} << 39;
        if (Coin(30)) w |= Bit(42);
        if (Coin(50)) w |= Bit(52);
        for (unsigned b : {43u, 44u, 53u, 54u}) if (Coin(20)) w |= Bit(b);
        return top | w;
    }
    case 31: { // ISET
        w = SrcB(0x5b50, 0x4b50, 0x3650, false, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        w |= u64{Rand(8)} << 49;
        if (Coin(50)) w |= Bit(48);
        w |= u64{Rand(3)} << 45;
        w |= u64{Pred()} << 39;
        if (Coin(30)) w |= Bit(42);
        if (Coin(50)) w |= Bit(44);
        return top | w;
    }
    case 32: { // PSETP
        w = Top(0x5090); w |= u64{Rand(7)} << 3; w |= Rand(8); w |= Guard();
        w |= u64{Pred()} << 12;
        if (Coin(30)) w |= Bit(15);
        w |= u64{Pred()} << 29;
        if (Coin(30)) w |= Bit(32);
        w |= u64{Rand(3)} << 24;
        w |= u64{Rand(3)} << 45;
        w |= u64{Pred()} << 39;
        if (Coin(30)) w |= Bit(42);
        return w;
    }
    case 33: { // FMUL / FFMA with .FMZ
        if (Coin(50)) {
            w = SrcB(0x5c68, 0x4c68, 0x3868, true, top) | Reg() | (u64{Reg()} << 8) | Guard() | (u64{2} << 44);
            for (unsigned b : {48u, 50u}) if (Coin(25)) w |= Bit(b);
            return top | w;
        }
        w = Top(0x5980) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 20) | (u64{Reg()} << 39) | Guard() | (u64{2} << 53);
        for (unsigned b : {48u, 49u, 50u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 34: { // F2F to and from half
        w = Top(0x5ca8) | Reg() | (u64{Reg()} << 20) | Guard();
        if (Coin(50)) { w |= (u64{2} << 8) | (u64{1} << 10); if (Coin(50)) w |= Bit(41); }
        else w |= (u64{1} << 8) | (u64{2} << 10);
        for (unsigned b : {45u, 49u, 50u}) if (Coin(20)) w |= Bit(b);
        return w;
    }
    case 35: { // IMAD: register, constant buffer, immediate; .HI with equal signedness
        const u32 f = Rand(3);
        const u32 tops[] = {0x5a00, 0x4a00, 0x3400};
        w = Top(tops[f]) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 39) | Guard();
        if (f == 0) w |= u64{Reg()} << 20;
        if (f == 1) w |= (u64{Rand(2)} << 34) | (u64{Rand(64)} << 20);
        if (f == 2) { const u32 v = Rand(1u << 20); w |= (u64{v & 0x7FFFF} << 20) | ((v >> 19) & 1 ? Bit(56) : 0); }
        const bool hi = Coin(30), sg = Coin(50);
        if (hi) w |= Bit(54);
        if (sg) w |= Bit(48) | Bit(53);
        else if (!hi && Coin(30)) w |= Bit(48);
        return w;
    }
    case 36: { // XMAD: register or 16-bit immediate form
        if (Coin(70)) {
            w = Top(0x5b00) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 20) | (u64{Reg()} << 39) | Guard();
            for (unsigned b : {35u, 36u, 37u, 48u, 49u, 53u}) if (Coin(30)) w |= Bit(b);
            const u32 modes[] = {0, 1, 2, 4};
            w |= u64{modes[Rand(4)]} << 50;
            return w;
        }
        w = Top(0x3600) | Reg() | (u64{Reg()} << 8) | (u64{Rand(1u << 16)} << 20) | (u64{Reg()} << 39) | Guard();
        for (unsigned b : {36u, 37u, 48u, 49u, 53u}) if (Coin(30)) w |= Bit(b);
        const u32 modes[] = {0, 1, 2, 4};
        w |= u64{modes[Rand(4)]} << 50;
        return w;
    }
    case 37: { // MUFU: reciprocal, reciprocal square root, logarithm, square root
        const u32 fns[] = {3, 4, 5, 8};
        w = Top(0x5080) | Reg() | (u64{Reg()} << 8) | (u64{fns[Rand(4)]} << 20) | Guard();
        for (unsigned b : {46u, 48u, 50u}) if (Coin(20)) w |= Bit(b);
        return w;
    }
    case 39: { // IADD, IADD32I with .CC, .X, .PO, saturation
        w = SrcB(0x5c10, 0x4c10, 0x3810, false, top) | Reg() | (u64{Reg()} << 8) | Guard();
        const u32 how = Rand(4);
        if (how == 1) w |= Bit(48); else if (how == 2) w |= Bit(49); else if (how == 3) return top | w | Bit(48) | Bit(49) | (Coin(50) ? Bit(47) : 0);
        for (unsigned b : {43u, 47u}) if (Coin(50)) w |= Bit(b);
        return top | w | (Coin(15) ? Bit(50) : 0);
    }
    case 40: // ISETP.X
        w = SrcB(0x5b60, 0x4b60, 0x3660, false, top) | (u64{Reg()} << 8) | Guard() | Rand(7) | (u64{Rand(7)} << 3);
        return top | w | Bit(43) | (u64{Rand(8)} << 49) | (Coin(50) ? Bit(48) : 0) | (u64{Rand(3)} << 45) | (u64{Pred()} << 39) | (Coin(50) ? Bit(42) : 0);
    case 41: { // IADD3
        w = SrcB(0x5cc0, 0x4cc0, 0x38c0, false, top) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 39) | Guard();
        for (unsigned b : {49u, 50u, 51u}) if (Coin(30)) w |= Bit(b);
        if (top == Top(0x5cc0)) w |= (u64{Rand(3)} << 35) | (u64{Rand(3)} << 33) | (u64{Rand(3)} << 31) | (Coin(30) ? Bit(38) : 0);
        return top | w;
    }
    case 42: // IMUL
        w = SrcB(0x5c38, 0x4c38, 0x3838, false, top) | Reg() | (u64{Reg()} << 8) | Guard();
        for (unsigned b : {39u, 40u, 41u}) if (Coin(50)) w |= Bit(b);
        return top | w;
    case 43: { // IMUL32I, IMAD32I, ISCADD32I
        w = Reg() | (u64{Reg()} << 8) | (u64{static_cast<u32>(rng())} << 20) | Guard();
        const u32 f = Rand(3);
        if (f == 0) { for (unsigned b : {53u, 54u, 55u}) if (Coin(50)) w |= Bit(b); return Top(0x1f00) | w; }
        if (f == 1) { for (unsigned b : {53u, 54u, 55u, 56u, 57u}) if (Coin(30)) w |= Bit(b); return Top(0x1000) | w; }
        return Top(0x1400) | w | (u64{Rand(32)} << 53);
    }
    case 44: { // LEA and LEA.HI, register forms
        const bool hi = Coin(50), x = Coin(40), cc = Coin(40);
        w = Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 20) | (u64{7} << 48) | Guard() | (cc ? Bit(47) : 0);
        if (hi) return Top(0x5bd8) | w | (u64{Reg()} << 39) | (u64{Rand(32)} << 28) | (x ? Bit(38) | (Coin(40) ? Bit(37) : 0) : 0);
        return Top(0x5bd0) | w | (u64{Rand(32)} << 39) | (x ? Bit(46) : 0) | (Coin(30) ? Bit(45) : 0);
    }
    case 45: { // SHF
        const bool left = Coin(50);
        const u32 types[] = {0, 2, 3};
        w = Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 39) | Guard() | (u64{types[Rand(3)]} << 37) | (Coin(40) ? Bit(50) : 0) | (!left && Coin(40) ? Bit(48) : 0);
        if (Coin(50)) return Top(left ? 0x5bf8 : 0x5cf8) | w | (u64{Reg()} << 20);
        return Top(left ? 0x36f8 : 0x38f8) | w | (u64{Rand(64)} << 20);
    }
    case 46: // PRMT
        w = SrcB(0x5bc0, 0x4bc0, 0x36c0, false, top) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 39) | Guard();
        return top | w | (u64{Rand(7)} << 48);
    case 47: // ICMP
        w = SrcB(0x5b40, 0x4b40, 0x3640, false, top) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 39) | Guard();
        return top | w | (u64{Rand(16)} << 48);
    case 48: // FCMP
        w = SrcB(0x5ba0, 0x4ba0, 0x36a0, true, top) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 39) | Guard();
        return top | w | (u64{Rand(16)} << 48);
    case 49: { // P2R, R2P
        const bool p2r = Coin(50);
        w = p2r ? SrcB(0x5ce8, 0x4ce8, 0x38e8, false, top) | Reg() : SrcB(0x5cf0, 0x4cf0, 0x38f0, false, top);
        return top | w | (u64{Reg()} << 8) | Guard() | (u64{Rand(4)} << 41);
    }
    case 50: // PSET
        return Top(0x5088) | Reg() | Guard() | (u64{Rand(3)} << 24) | (u64{Rand(3)} << 45) | (u64{Pred()} << 12) | (u64{Pred()} << 29) | (u64{Pred()} << 39) |
               (Coin(50) ? Bit(15) : 0) | (Coin(50) ? Bit(32) : 0) | (Coin(50) ? Bit(42) : 0) | (Coin(50) ? Bit(44) : 0);
    case 51: { // CSET, CSETP on the condition codes
        const u32 codes[] = {1, 2, 3, 4, 5, 6, 15, 16, 17, 18, 19, 20, 21, 22, 23, 30, 31};
        w = Guard() | (u64{codes[Rand(17)]} << 8) | (u64{Rand(3)} << 45) | (u64{Pred()} << 39) | (Coin(50) ? Bit(42) : 0);
        if (Coin(50)) return Top(0x5098) | w | Reg() | (Coin(50) ? Bit(44) : 0);
        return Top(0x50a0) | w | Rand(7) | (u64{Rand(7)} << 3);
    }
    case 53: { // doubles: DADD, DMUL, DMNMX
        const u32 which = Rand(3);
        w = which == 0 ? SrcB(0x5c70, 0x4c70, 0x3870, true, top) : which == 1 ? SrcB(0x5c80, 0x4c80, 0x3880, true, top) : SrcB(0x5c50, 0x4c50, 0x3850, true, top);
        w |= Reg(); w |= u64{Reg()} << 8; w |= Guard();
        for (unsigned b : {45u, 46u, 48u, 49u}) if (Coin(25) && (which != 1 || b == 48)) w |= Bit(b);
        if (which == 2) { w |= u64{Pred()} << 39; if (Coin(50)) w |= Bit(42); }
        return top | w;
    }
    case 54: { // DFMA in four forms
        const u32 k = Rand(4);
        const u32 tops[] = {0x5b70, 0x4b70, 0x3670, 0x5370};
        w = Top(tops[k]) | Reg(); w |= u64{Reg()} << 8; w |= Guard(); w |= u64{Reg()} << 39;
        if (k == 0) w |= u64{Reg()} << 20;
        else if (k == 2) w |= u64{std::bit_cast<u32>(RandFloat()) >> 13} << 20;
        else { w |= u64{Rand(2)} << 34; w |= u64{Rand(64)} << 20; }
        for (unsigned b : {48u, 49u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 55: { // DSETP, DSET
        const bool to_register = Coin(50);
        w = to_register ? SrcB(0x5900, 0x4900, 0x3200, true, top) : SrcB(0x5b80, 0x4b80, 0x3680, true, top);
        w |= u64{Reg()} << 8; w |= Guard(); w |= u64{Rand(16)} << 48; w |= u64{Rand(3)} << 45; w |= u64{Pred()} << 39;
        if (to_register) w |= Reg(); else { w |= Pred(); w |= u64{Pred()} << 3; }
        for (unsigned b : {42u, 43u, 44u}) if (Coin(25)) w |= Bit(b);
        if (Coin(25)) w |= Bit(to_register ? 53 : 6);
        if (Coin(25)) w |= Bit(to_register ? 54 : 7);
        if (to_register && Coin(50)) w |= Bit(52);
        return top | w;
    }
    case 56: { // conversions with a double or a 64-bit integer on one side or both
        const u32 which = Rand(3);
        w = Reg(); w |= Guard();
        if (which == 0) { // F2F
            w |= SrcB(0x5ca8, 0x4ca8, 0x38a8, true, top);
            const u32 k = Rand(3);
            w |= u64{k == 0 ? 2u : 3u} << 8; w |= u64{k == 1 ? 2u : 3u} << 10;
            if (k == 2 && Coin(70)) { w |= Bit(42); w |= u64{Rand(4)} << 39; }
        } else if (which == 1) { // F2I
            w |= SrcB(0x5cb0, 0x4cb0, 0x38b0, true, top);
            const u32 k = Rand(3);
            w |= u64{k == 0 ? Rand(3) : 3u} << 8; w |= u64{k == 1 ? 2u : 3u} << 10; w |= u64{Rand(4)} << 39;
            if (Coin(50)) w |= Bit(12);
        } else { // I2F
            w |= SrcB(0x5cb8, 0x4cb8, 0x38b8, false, top);
            const u32 k = Rand(3);
            const bool sign = Coin(50);
            w |= u64{k == 0 ? 2u : 3u} << 8; w |= u64{k == 1 ? 2u : 3u} << 10;
            if (sign) w |= Bit(13);
            if (sign && Coin(20)) w |= Bit(45);
            if (sign && Coin(20)) w |= Bit(49);
            return top | w;
        }
        if (Coin(20)) w |= Bit(45);
        if (Coin(20)) w |= Bit(49);
        return top | w;
    }
    case 52: { // IMADSP: register form
        w = Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 20) | (u64{Reg()} << 39) | Guard() | (u64{Rand(8)} << 48) | (u64{Rand(4)} << 53) | (u64{Rand(3)} << 51);
        return Top(0x5a80) | w;
    }
    case 38: { // HADD2 / HMUL2 / HFMA2, register forms (operand selections other than F32)
        const u32 kind = Rand(3), sels[] = {0, 2, 3};
        const u32 tops[] = {0x5d10, 0x5d08, 0x5d00};
        w = Top(tops[kind]) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 20) | Guard();
        w |= u64{sels[Rand(3)]} << 47;
        w |= u64{sels[Rand(3)]} << 28;
        w |= u64{Rand(4)} << 49; // result mode
        if (Coin(20)) w |= Bit(32); // sat
        if (Coin(25)) w |= Bit(31); // neg b
        if (kind == 0 && Coin(25)) w |= Bit(43);
        if (kind != 2 && Coin(20)) w |= Bit(44);
        if (kind != 2 && Coin(20)) w |= Bit(30);
        if (kind == 2) { w |= u64{Reg()} << 39; w |= u64{sels[Rand(3)]} << 35; if (Coin(25)) w |= Bit(30); }
        return w;
    }
    default: return 0x50b0000000070f00ull; // NOP
    }
}

// Compute-only instructions (the compute fuzzer declares 64 bytes of local memory; the test
// dispatch is one invocation, so thread and block indices are 0).
inline bool g_compute = false;
inline u64 ComputeInsn() {
    if (Coin(40)) { // S2R: thread or block index
        const u32 srs[] = {0x21, 0x22, 0x23, 0x25, 0x26, 0x27};
        return Top(0xf0c8) | Reg() | (u64{srs[Rand(6)]} << 20) | Guard();
    }
    const u32 sizes[] = {0, 1, 2, 3, 4, 4, 5, 6};
    const u32 size = sizes[Rand(8)];
    const u32 align = size >= 4 ? (size == 4 ? 4u : size == 5 ? 8u : 16u) : size >= 2 ? 2u : 1u;
    const u32 off = Rand(80 / align) * align; // some beyond the 64 bytes
    u32 r = Reg();
    if (size == 5 && r != 255) r &= ~1u;
    if (size == 6 && r != 255) r &= ~3u;
    if (Coin(50)) return Top(0xef40) | r | (u64{0xFF} << 8) | (u64{off} << 20) | (u64{size} << 48) | Guard();
    return Top(0xef50) | r | (u64{0xFF} << 8) | (u64{off} << 20) | (u64{size} << 48) | (u64{7} << 16); // STL: unpredicated
}

// Global memory (compute fuzzer): 64 words at kGlobalBase; an address pair set just before
// each access (registers r, r+1, r even), then LDG / STG / ATOM / RED on it.
inline constexpr u64 kGlobalBase = 0x0000000123400000ull;
inline constexpr u32 kGlobalWords = 64;
inline void GlobalAccess(shader_asm::Asm& a) {
    const u32 r = Rand(kRegs / 2 - 1) * 2;
    const u32 kind = Rand(4);
    const u32 size_sel = Rand(8); // LDG: u8 s8 u16 s16 b32 b32 b64 b128
    const u32 sizes[] = {0, 1, 2, 3, 4, 4, 5, 6};
    const u32 size = kind == 0 ? sizes[size_sel] : kind == 1 ? (Coin(50) ? 4u : 5u) : 4u;
    const u32 align = size >= 4 ? (size == 4 ? 4u : size == 5 ? 8u : 16u) : size >= 2 ? 2u : 1u;
    const u32 off = Rand((kGlobalWords * 4 - 16) / align) * align;
    a.Mov32i(r, static_cast<u32>(kGlobalBase) + off);
    a.Mov32i(r + 1, static_cast<u32>(kGlobalBase >> 32));
    u32 d = Reg();
    if (size == 5 && d != 255) d &= ~1u;
    if (size == 6 && d != 255) d &= ~3u;
    if (d != 255 && (d == r || d == r + 1)) d = 255; // keep the address for nothing else, simply
    switch (kind) {
    case 0: a.Emit(Top(0xeed0) | d | (u64{r} << 8) | Bit(45) | (u64{size} << 48) | Guard()); break;
    case 1: a.Emit(Top(0xeed8) | d | (u64{r} << 8) | Bit(45) | (u64{size} << 48) | (u64{7} << 16)); break;
    case 2: { const u32 ops[] = {0, 1, 2, 5, 6, 7, 8}; a.Emit(Top(0xed00) | d | (u64{r} << 8) | (u64{Reg()} << 20) | Bit(48) | (u64{Rand(2)} << 49) | (u64{ops[Rand(7)]} << 52) | (u64{7} << 16)); break; }
    default: { const u32 ops[] = {0, 1, 2, 5, 6, 7}; a.Emit(Top(0xebf8) | Reg() | (u64{r} << 8) | Bit(48) | (u64{Rand(2)} << 20) | (u64{ops[Rand(6)]} << 23) | (u64{7} << 16)); break; }
    }
}

// IADD.CC then IADD.X (64-bit add or subtract), unpredicated .CC
inline void AddCarryPair(shader_asm::Asm& a) {
    const u64 neg = Coin(50) ? Bit(48) : 0;
    a.Emit(Top(0x5c10) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 20) | Bit(47) | neg | (u64{7} << 16));
    a.Emit(Top(0x5c10) | Reg() | (u64{Reg()} << 8) | (u64{Reg()} << 20) | Bit(43) | neg | (Coin(30) ? Bit(47) : 0) | Guard());
}

// RRO then MUFU SIN/COS/EX2 on the same register (the pair compilers emit), unpredicated
inline void RroMufu(shader_asm::Asm& a) {
    const u32 r = Rand(kRegs), fn = Rand(3); // 0 cos, 1 sin, 2 ex2 (r not RZ: the pair needs a register)
    a.Emit(Top(0x5c90) | r | (u64{Reg()} << 20) | (fn == 2 ? Bit(39) : 0) | (Coin(20) ? Bit(45) : 0) | (Coin(20) ? Bit(49) : 0) | (u64{7} << 16));
    a.Emit(Top(0x5080) | r | (u64{r} << 8) | (u64{fn} << 20) | (Coin(20) ? Bit(50) : 0) | (u64{7} << 16));
}

inline void Body(shader_asm::Asm& a, int depth, int& label, bool exits = true) {
    const int n = 2 + Rand(6);
    for (int k = 0; k < n; ++k) {
        if (depth < 2 && Coin(15)) { // if / else
            const std::string j = "j" + std::to_string(label++), e = "e" + std::to_string(label++);
            a.Ssy(j);
            a.Bra(e, Rand(7), Coin(50));
            Body(a, depth + 1, label, exits);
            a.Sync();
            a.Label(e);
            Body(a, depth + 1, label, exits);
            a.Sync();
            a.Label(j);
        } else if (exits && Coin(3)) {
            a.Exit(Rand(7), Coin(50));
        } else {
            if (Coin(4)) RroMufu(a); else if (Coin(4)) AddCarryPair(a); else if (g_compute && Coin(10)) a.Emit(ComputeInsn()); else if (g_compute && Coin(8)) GlobalAccess(a); else a.Emit(RandInsn());
        }
    }
}


} // namespace shader_fuzz_gen
