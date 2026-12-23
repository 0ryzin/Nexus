// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch32 reference interpreter (A32 and T32 at EL0), the 32-bit counterpart of a64_interp.
// Original NEXUS code written from the Arm Architecture Reference Manual (A32/T32 encoding tables and
// pseudocode). It shares cpu::State with the A64 interpreter (the architectural register mapping), so
// the kernel saves and restores one kind of thread context for both execution states.
//
// Like the A64 interpreter, it stops with a precise reason on anything it does not implement and
// never skips an instruction. Classify() runs the same decode path without side effects, which is
// what the decoder differential test against LLVM exercises.
#pragma once
#include <functional>

#include "common/guest_memory.h"
#include "cpu/a64_interp.h"

namespace nexus::cpu {

class A32Interpreter {
public:
    explicit A32Interpreter(GuestMemory& mem) : mem_(mem) { s_.aarch32 = true; }
    // Runs on a State owned elsewhere (the recompiler shares one State between its A64 and A32
    // interpreters); the caller sets aarch32.
    A32Interpreter(GuestMemory& mem, State& external) : mem_(mem), s_(external) {}
    A32Interpreter(const A32Interpreter&) = delete;
    A32Interpreter& operator=(const A32Interpreter&) = delete;
    std::function<void(u64 addr)> on_icache_invalidate;
    std::function<u64()> read_counter; // CNTVCT (MRRC p15, 1, c14)
    State& state() { return s_; }
    const State& state() const { return s_; }
    u64 instructions() const { return count_; }

    HaltInfo Step();
    HaltInfo Run(u64 max_steps);

    // Decode-only classification of an A32 word: reason None if NEXUS implements it (h.what is the
    // mnemonic), Undefined or Unsupported otherwise. No state or memory is touched.
    static HaltInfo ClassifyArm(u32 word);
    // Same for T32: a 16-bit instruction in the low halfword (high halfword zero), or a 32-bit one as
    // hw1 << 16 | hw2. Classified outside an IT block.
    static HaltInfo ClassifyThumb(u32 insn, u8 itstate = 0);

private:
    friend struct A32Exec;
    HaltInfo ExecArm(u32 w);
    HaltInfo ExecThumb(u32 w, unsigned size);

    GuestMemory& mem_;
    State own_;
    State& s_ = own_;
    u64 count_ = 0;
    bool exec_ = true; // false while classifying
};

} // namespace nexus::cpu
