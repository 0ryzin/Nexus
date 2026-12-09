// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: NEXUS IR -> x86-64 machine code (Windows x64 and System V calling conventions).
// The generated function is  u64 block(cpu::State* state, JitContext* ctx)  and returns the number of
// guest instructions retired; if it stopped early, ctx->halt says why (ctx->halt.reason == None means
// an interpreted instruction changed the PC and the block simply left).
#pragma once
#include "cpu/a64_interp.h"
#include "jit/ir.h"
#include "jit/x64_emit.h"

namespace nexus::jit {

struct JitContext;
using BlockFn = u64 (*)(cpu::State*, JitContext*);

// Helpers called by generated code (implemented by the Jit, jit.cpp).
struct Helpers {
    u64 (*load)(JitContext*, u64 addr, u64 log2);              // sets ctx->stop on a fault
    void (*store)(JitContext*, u64 addr, u64 value, u64 log2); // sets ctx->stop on a fault
    u64 (*interp)(JitContext*);                                // 0: continue; n > 0: stop, n - 1 more retired
};

// Software TLB: guest page -> host page, filled by the load/store helpers. A write entry is never
// created for a page that holds translated code, so stores to code always take the watched path.
struct TlbEntry {
    u64 page = ~u64{0}; // guest page address (4 KiB aligned); ~0 = empty
    u8* host = nullptr;
};
constexpr unsigned kTlbEntries = 256;

struct JitContext {
    void* owner = nullptr;      // the Jit
    u64 cur_pc = 0;             // guest PC of the instruction running a helper
    const cpu::Inst* cur_inst = nullptr; // Interp: the decoded instruction, or null to fetch it
    u8 stop = 0;                // set by load/store helpers when the block must stop
    u8 code_written = 0;        // a write hit a page with translated code: leave at the next instruction boundary
    cpu::HaltInfo halt;         // why it stopped
    TlbEntry tlb_read[kTlbEntries];
    TlbEntry tlb_write[kTlbEntries];
};

// Generates code for `b` into `e`. Returns "" or why it could not.
std::string CompileX64(const Block& b, const Helpers& h, x64::Emitter& e);

} // namespace nexus::jit
