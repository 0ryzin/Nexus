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
    switch (Rand(16)) {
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
    default: return 0x50b0000000070f00ull; // NOP
    }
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
            a.Emit(RandInsn());
        }
    }
}


} // namespace shader_fuzz_gen
