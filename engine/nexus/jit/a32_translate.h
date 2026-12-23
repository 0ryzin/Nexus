// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: AArch32 (A32 and T32) guest instructions -> NEXUS IR, the shared IR the AArch64
// front end also produces, so the passes, the x86-64 back end, the block cache and the TLB are
// common. Original NEXUS code; the semantics mirror cpu/a32_interp.cpp and cpu/a32_thumb.cpp.
//
// Every instruction is first classified by the reference interpreter (A32Interpreter::ClassifyArm /
// ClassifyThumb); only encodings it accepts are considered for native translation, so UNDEFINED and
// UNPREDICTABLE handling is exactly the interpreter's. Anything without a native translation ) becomes an Interp of that one instruction, run by the A32 interpreter from
// inside the block. Blocks are only entered outside IT blocks (CPSR.IT == 0); an IT instruction and
// what it governs are translated together, or it ends the block.
#pragma once
#include "common/guest_memory.h"
#include "jit/a64_translate.h"
#include "jit/ir.h"

namespace nexus::jit {

// Interp immediates of AArch32 blocks: the instruction size in bits 7..0, the execution state (1 = Thumb) in bit 8 and
// CPSR.IT after the instruction in bits 23..16; the Jit's fallback helper uses them to tell whether execution simply
// continued with the next instruction.
constexpr u64 kA32InterpThumb = 0x100;
constexpr u64 A32InterpArg(unsigned size, bool thumb, u8 it_after) { return size | (thumb ? kA32InterpThumb : 0) | u64{it_after} << 16; }

Block TranslateA32(GuestMemory& mem, u32 pc, bool thumb, const TranslateOptions& opt = {});

} // namespace nexus::jit
