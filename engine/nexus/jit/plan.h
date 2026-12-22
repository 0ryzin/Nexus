// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: what the back ends decide about a block before generating code. A comparison and
// the conditions read from it are usually one host comparison and a conditional instruction, and a
// block's last branch is usually a jump to one or two known blocks; the plan says where that holds, which
// instructions then have nothing to do at their own place, and how long each value is needed.
#pragma once
#include <vector>

#include "jit/ir.h"

namespace nexus::jit {

struct Plan {
    // The instruction generates nothing where it stands: its users do its work, or nobody needs it.
    std::vector<bool> skip;
    // The position of the last instruction that reads the value (its own position: none does).
    std::vector<u32> last;
    // How many helper calls happen before position i.
    std::vector<u32> calls_before;

    enum Leave : u8 { Unknown /* the interpreter set the PC */, Direct, Either /* a condition chooses */, Indirect } leave = Unknown;
    u32 exit_select = 0;                    // Either: the Select
    u32 exit_target = 0;                    // Indirect: the PC's value
    u64 target = 0, target_else = 0;        // Direct and Either

    // A value read across a helper call must survive it.
    bool CrossesCall(u32 v) const { return calls_before[last[v]] != calls_before[v + 1]; }
};

// `cond_ok(op, cond)`: whether the host can test `cond` after repeating the flag-producing operation `op`
// (AddF, SubF or LogicF).
Plan MakePlan(const Block& b, bool (*cond_ok)(Opc op, unsigned cond));

// A condition to be tested by its user: either the flags of `flags` (a skipped AddF/SubF/LogicF's operation is
// repeated), or packed NZCV in the value `packed`, or, if neither, the value `value` itself (not zero: holds).
struct CondSource {
    enum Kind : u8 { Flags, Packed, Value } kind;
    u32 v;         // the flag producer, the packed flags, or the I1 value
    unsigned cond; // Flags, Packed
};
CondSource SourceOf(const Block& b, const Plan& p, u32 cond_value);

} // namespace nexus::jit
