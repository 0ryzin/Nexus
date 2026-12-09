// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS floating-point core: IEEE 754 binary16/32/64 arithmetic with exactly the behaviour the Arm
// architecture specifies for A64 (rounding modes, NaN propagation and default NaN, flush-to-zero,
// tininess detected before rounding, the cumulative exception flags). Implemented in integer
// arithmetic only, so results never depend on the host FPU, its rounding mode or its NaN rules.
// Original NEXUS code written from the Arm Architecture Reference Manual's FP pseudocode rules.
//
// Values are raw bit patterns in the low bits of a u64. Exception flags accumulate in Ctx::flags in
// FPSR layout; the caller merges them into FPSR. Trapped exceptions are not implemented (the
// Switch's Cortex-A57 does not implement the trap-enable bits).
#pragma once
#include "common/types.h"

namespace nexus::cpu::fp {

enum class Fmt : u8 { Half, Single, Double };
enum class Rnd : u8 { Nearest, PlusInf, MinusInf, Zero, TieAway, Odd };

// FPSR cumulative exception bits
constexpr u32 kIOC = 1u << 0, kDZC = 1u << 1, kOFC = 1u << 2, kUFC = 1u << 3, kIXC = 1u << 4,
              kIDC = 1u << 7;
// FPCR bits used here
constexpr u32 kAHP = 1u << 26, kDN = 1u << 25, kFZ = 1u << 24, kFZ16 = 1u << 19;

struct Ctx {
    u32 fpcr = 0;
    u32 flags = 0;
    Rnd rmode() const { return static_cast<Rnd>((fpcr >> 22) & 3); }
    bool dn() const { return fpcr & kDN; }
    bool ahp() const { return fpcr & kAHP; }
    bool fz(Fmt f) const { return fpcr & (f == Fmt::Half ? kFZ16 : kFZ); }
};

inline unsigned FracBits(Fmt f) { return f == Fmt::Half ? 10 : f == Fmt::Single ? 23 : 52; }
inline unsigned ExpBits(Fmt f) { return f == Fmt::Half ? 5 : f == Fmt::Single ? 8 : 11; }
inline unsigned TotalBits(Fmt f) { return f == Fmt::Half ? 16 : f == Fmt::Single ? 32 : 64; }

u64 DefaultNaN(Fmt f);
u64 Abs(Fmt f, u64 v);
u64 Neg(Fmt f, u64 v);

u64 Add(Fmt f, u64 a, u64 b, Ctx& c);
u64 Sub(Fmt f, u64 a, u64 b, Ctx& c);
u64 Mul(Fmt f, u64 a, u64 b, Ctx& c);
u64 Div(Fmt f, u64 a, u64 b, Ctx& c);
// FMULX: multiply, except infinity * zero gives +/-2.0
u64 MulX(Fmt f, u64 a, u64 b, Ctx& c);
// addend + a * b with a single rounding
u64 MulAdd(Fmt f, u64 addend, u64 a, u64 b, Ctx& c);
u64 Sqrt(Fmt f, u64 a, Ctx& c);
u64 Max(Fmt f, u64 a, u64 b, Ctx& c);
u64 Min(Fmt f, u64 a, u64 b, Ctx& c);
u64 MaxNum(Fmt f, u64 a, u64 b, Ctx& c);
u64 MinNum(Fmt f, u64 a, u64 b, Ctx& c);
// FCMP/FCMPE: returns NZCV as bits 3..0 (N=8, Z=4, C=2, V=1). `signalling` = FCMPE.
u8 Compare(Fmt f, u64 a, u64 b, bool signalling, Ctx& c);
// FRINT*: round to an integral value in the same format. `exact` raises Inexact (FRINTX).
u64 RoundInt(Fmt f, u64 a, Rnd mode, bool exact, Ctx& c);
// FCVT between formats (observes FPCR.AHP for half precision, and FPCR rounding).
u64 Convert(Fmt from, Fmt to, u64 a, Ctx& c);
// FCVTZS/FCVTZU/FCVT[AMNP][SU]: float to a 32- or 64-bit integer (fbits for the fixed-point forms),
// saturating; the result is the two's complement pattern truncated to `intbits`.
u64 ToFixed(Fmt f, u64 a, unsigned fbits, bool is_unsigned, unsigned intbits, Rnd mode, Ctx& c);
// SCVTF/UCVTF: integer (the low `intbits` bits of `raw`) to float.
u64 FromFixed(Fmt f, u64 raw, unsigned fbits, bool is_unsigned, unsigned intbits, Rnd mode, Ctx& c);

// FCVTXN: double to single with round-to-odd
u64 ConvertOdd(Fmt from, Fmt to, u64 a, Ctx& c);
// FRECPS / FRSQRTS: fused Newton-Raphson steps (2 - a*b) and (3 - a*b) / 2
u64 RecipStep(Fmt f, u64 a, u64 b, Ctx& c);
u64 RSqrtStep(Fmt f, u64 a, u64 b, Ctx& c);
// FRECPE / FRSQRTE (single and double precision only) and the integer URECPE / URSQRTE
u64 RecipEstimate(Fmt f, u64 a, Ctx& c);
// FRECPX: reciprocal exponent (Arm ARM FPRecpX): NaNs processed, otherwise sign kept, fraction zero,
// exponent field inverted (or the largest finite exponent when the field is zero).
u64 RecipExponent(Fmt f, u64 a, Ctx& c);
u64 RSqrtEstimate(Fmt f, u64 a, Ctx& c);
u32 URecipEstimate(u32 v);
u32 URSqrtEstimate(u32 v);

} // namespace nexus::cpu::fp
