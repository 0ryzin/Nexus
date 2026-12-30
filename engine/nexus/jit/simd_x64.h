// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD instructions on x86-64 (simd.h). XMM0-XMM5 are scratch: both calling
// conventions let a function change them, and no guest value lives in one between instructions.
#pragma once
#include "jit/simd.h"
#include "jit/x64_emit.h"

namespace nexus::jit {

// 16-byte constants the generated code reads from the JitContext.
constexpr unsigned kSimdConsts = 22;
void FillSimdConsts(u64 (&c)[kSimdConsts][2]);

// Whether this processor (and operating system) runs what the generated code uses.
bool HostHasAvx2Fma();

// Generates the instruction, or, with e == nullptr, only says whether it is taken. `gpr`: the general register
// operand (In), or where the result goes (Out, Flags). RAX, RCX and RDX are scratch, too; a result may be made
// in one of them. Jumps to `slow` with the State unchanged when the interpreter must do it. `v` and `consts` are the
// offsets of the V registers from RBX and of the constants from R12. `flush`: FPCR.FZ is set, and MXCSR.FZ and DAZ are.
bool GenerateSimdX64(const SimdForm& f, x64::Emitter* e, x64::Reg gpr, x64::Label* slow, i32 v, i32 consts, bool flush = false);

} // namespace nexus::jit
