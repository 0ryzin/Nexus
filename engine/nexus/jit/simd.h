// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD guest instructions run by the host's own SIMD unit.
//
// Each back end says which instructions it takes (SimdSupport) and generates their code in place: the
// operands come from the guest's V registers in the State and the result goes back there. Results are exactly
// the interpreter's:
//  * x86-64 (AVX2 and FMA hosts): where x86 differs from ARM (which NaN is returned, saturating conversions,
//    minus zero in minimum and maximum), the code finds out with a comparison and lets the interpreter do that
//    instruction. This is only for the default floating-point mode: a block entered with any other FPCR has its
//    floating-point instructions interpreted (Jit::Key keeps such blocks apart).
//  * ARM64: the instruction itself, with its registers renamed.
// The cumulative exception flags collect in the host's status register while generated code runs; the Jit moves
// them to FPSR. One known difference on x86-64: the underflow flag (FPSR.UFC) is not set when a result that is
// tiny before rounding becomes the smallest normal number, because x86 looks after rounding.
#pragma once
#include "cpu/a64_decode.h"

namespace nexus::jit {

enum class SimdKind : u8 {
    None,  // not taken: the interpreter runs it
    Plain, // V registers only
    In,    // reads one general register (Rn)
    Out,   // writes one general register (Rd)
    Flags, // writes NZCV
};
using SimdSupport = SimdKind (*)(const cpu::Inst&);

SimdKind SimdSupportX64(const cpu::Inst& i); // None for everything without AVX2 and FMA
SimdKind SimdSupportA64(const cpu::Inst& i);

} // namespace nexus::jit
