// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader IR optimisation and data-flow analysis. Original NEXUS code.
//
// Passes, in order:
//   1. Forwarding within a block: a register or predicate read after a write (or after an
//      earlier read) uses the value already known, instead of reading the variable again.
//   2. Liveness over the control-flow graph (backward data flow) for registers and predicates,
//      then removal of writes whose value is overwritten before any read on every path.
//   3. Removal of values nothing uses.
// The result computes exactly what the input computes (tools/shader_fuzz checks this on random
// programs with the IR interpreter).
#pragma once

#include <array>

#include "gpu/shader/ir.h"

namespace nexus::gpu::shader::ir {

struct LiveAtExit {
    std::array<bool, 256> regs{}; // registers the stage reads after the program (outputs)
    std::array<bool, 8> preds{};
    static LiveAtExit All() { LiveAtExit l; l.regs.fill(true); l.preds.fill(true); return l; }
};

struct OptStats {
    u32 forwarded = 0, dead_writes = 0, dead_values = 0;
};

// Puts `first` in front of p: where it would end, p begins, with the registers and outputs it leaves (vertex
// programs A and B, which the hardware runs one after the other). Returns why it cannot, or "".
std::string Join(const Program& first, Program& p);
OptStats Optimize(Program& p, const LiveAtExit& live_at_exit);

} // namespace nexus::gpu::shader::ir
