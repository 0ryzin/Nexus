// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD guest instructions run by the host's own SIMD unit.
//
// Each back end says which instructions it takes (SimdSupport) and generates their code in place: the
// operands come from the guest's V registers in the State and the result goes back there. Results are exactly
// the interpreter's:
//  * x86-64 (AVX2 and FMA hosts): where x86 differs from ARM (which NaN is returned, saturating conversions,
//    minus zero in minimum and maximum), the code finds out with a comparison and lets the interpreter do that
//    instruction. This is for the default floating-point mode, and for flush to zero and default NaNs (FPCR.FZ, DN); a block entered
//    with any other FPCR has its floating-point instructions interpreted (Jit::Key keeps such blocks apart).
//  * ARM64: the instruction itself, with its registers renamed.
// The cumulative exception flags collect in the host's status register while generated code runs; the Jit moves
// them to FPSR. One known difference on x86-64: the underflow flag (FPSR.UFC) is not set when a result that is
// tiny before rounding becomes the smallest normal number, because x86 looks after rounding. With FPCR.FZ the flags of subnormal
// numbers differ, never the results: FPSR.IDC is not set for operands, and IXC comes with UFC.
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

// An AArch32 instruction as the AArch64 one that computes the same, and where it differs: a register field r names
// the bytes from r * unit of the register file, and `unit` bytes of the destination are written, no more.
struct SimdForm {
    cpu::Inst inst;
    u8 d = 16, n = 16, m = 16, a = 16; // units: 4 (S registers), 8 (D), 16 (Q, or an AArch64 register)
    bool standard = false; // Advanced SIMD arithmetic: AArch32's "standard FPSCR", which flushes subnormals to zero
    enum Extra : u8 {
        None,
        MulAdd,    // inst multiplies; the product (negated: neg_product) is added to the destination (negated: neg_d)
        Both,      // inst is TRN1, UZP1 or ZIP1 of the destination and Rm; the second half of the result replaces Rm
        OddTable,  // TBL whose last register only has its lower half
        RecipStep, // 2 - n * m and
        RSqrtStep, // (3 - n * m) / 2, with the product rounded
    } extra = None;
    bool neg_product = false, neg_d = false;
    u8 out = 0;     // SimdOut: the S register that gets the result
    u64 interp = 0; // Opc::Interp's immediate for the instruction
};
using SimdFormSupport = SimdKind (*)(const SimdForm&);
SimdKind SimdFormSupportX64(const SimdForm& f);
SimdKind SimdFormSupportA64(const SimdForm& f);

} // namespace nexus::jit
