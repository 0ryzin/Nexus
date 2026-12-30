// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: AArch64 guest instructions -> NEXUS IR. Each instruction is translated from the
// same decoded form (cpu::Inst) the interpreter executes; instructions without a native
// translation become an Interp of that one instruction, so every block is complete.
#pragma once
#include "common/guest_memory.h"
#include "jit/ir.h"
#include "jit/simd.h"

namespace nexus::jit {

struct TranslateOptions {
    u32 max_insts = 32;       // block length limit
    bool interp_only = false; // translate every instruction as Interp (for testing the plumbing)
    bool a78c = false;       // the Switch 2's processor (cpu::Features::a78c)
    SimdSupport simd = nullptr; // the floating-point and SIMD instructions the back end takes (none: all interpreted)
    SimdFormSupport simd32 = nullptr; // the same for AArch32
    bool crc = false;           // the back end has Opc::Crc32
    bool vfp = true;            // AArch32: the back end does FPSCR's mode (Advanced SIMD arithmetic has its own)
    bool nearest = true;        // AArch32: FPSCR is known to round to nearest
};

// Translates the block starting at `pc`. The block never crosses a 4 KiB page boundary (code
// invalidation is per page). Fetch failures end the block before the failing instruction; a block
// whose first instruction cannot be fetched is a single Interp, which reports the fetch fault.
Block TranslateA64(GuestMemory& mem, u64 pc, const TranslateOptions& opt = {});

} // namespace nexus::jit
