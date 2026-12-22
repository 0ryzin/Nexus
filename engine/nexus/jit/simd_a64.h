// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD instructions on ARM64 hosts (simd.h).
#pragma once
#include "jit/a64_emit.h"
#include "jit/simd.h"

namespace nexus::jit {

// Generates the instruction with its registers renamed: V0-V7 are scratch (AAPCS64), `state` holds the State, whose
// V registers are at offset `v`. `gpr`: the general register operand or result.
void GenerateSimdA64(const cpu::Inst& i, a64::Emitter& e, a64::Reg gpr, a64::Reg state, u32 v);

} // namespace nexus::jit
