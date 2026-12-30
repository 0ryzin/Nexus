// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: what every back end shares: the generated function's signature, the helpers it calls
// and the context it works on.
//
// A block has no frame of its own. The Jit enters generated code through one stub, made once:
//   void enter(cpu::State* state, JitContext* ctx, const void* block)
// which saves the registers the host's convention wants kept, makes the frame every block shares and jumps to
// the block. A block that finds its guest instructions exceed ctx->left leaves at once, with nothing done. One that
// ends subtracts what it retired from ctx->left, has stored the guest's PC, and goes on in the next block
// directly where that is known: through a Link for a constant target, through ctx->fast for a computed one.
// Otherwise it leaves through ctx->leave, the stub's end. If it stopped early, ctx->halt says why
// (ctx->halt.reason == None: the Jit looks up the block at the PC and goes on).
#pragma once
#include <functional>

#include "cpu/a64_interp.h"
#include "jit/ir.h"

namespace nexus::jit {

struct JitContext;
using EnterFn = void (*)(cpu::State*, JitContext*, const void* block);

// Where a jump from one block to another goes: the target's code, or ctx->leave while it has none (not translated
// yet, or dropped). Generated code jumps through it, so dropping a block never changes code.
struct Link { const void* code = nullptr; };

// Helpers called by generated code (implemented by the Jit, jit.cpp).
struct Helpers {
    u64 (*load)(JitContext*, u64 addr, u64 log2);              // sets ctx->stop on a fault
    void (*store)(JitContext*, u64 addr, u64 value, u64 log2); // sets ctx->stop on a fault
    void (*load_v)(JitContext*, u64 addr, u64* to);            // 16 bytes, all or nothing; ctx->stop on a fault
    void (*store_v)(JitContext*, u64 addr, const u64* from);
    u64 (*store_excl)(JitContext*, u64 addr, u64 value, u64 log2); // over State::excl_value; 1 if it stored; ctx->stop on a fault
    u64 (*interp)(JitContext*);                                // 0: continue; n > 0: stop, n - 1 more retired
};

// What a back end asks the Jit for while it generates a block.
struct BlockEnv {
    Helpers helpers;
    std::function<const Link*(u64 pc)> link; // the Link for a constant target in the block's execution state
    // a computed target is looked up in ctx->fast at (pc >> 2) % kFastEntries with the PC as its key
    bool link_computed = true;
    // AArch32: the key is (4 | Thumb << 1 | key_low) << 60 | pc, at (pc >> 1) % kFastEntries
    bool aarch32 = false;
    u8 key_low = 0;
    u64 key_high = 0;   // AArch64 (x86-64 host): bits of the key above the PC
    bool flush = false; // the guest's arithmetic takes and gives subnormal numbers as zeros (FPCR.FZ), and the host is told so
};
constexpr u32 kFrameSlots = 256; // 8-byte stack slots a block may use

// Software TLB: guest page -> host page, filled by the load/store helpers. A write entry is never
// created for a page that holds translated code, so stores to code always take the watched path.
struct TlbEntry {
    u64 page = ~u64{0}; // guest page address (4 KiB aligned); ~0 = empty
    u64 offset = 0;     // host address = guest address + offset
};
// The blocks by guest PC, for computed branches: direct-mapped by the PC.
struct FastEntry {
    u64 key = ~u64{0};
    const void* code = nullptr;
};
constexpr unsigned kFastBits = 15, kFastEntries = 1u << kFastBits; // (with 4096 a large game had its cores look up a tenth of their time)
constexpr unsigned kTlbBits = 13, kTlbEntries = 1u << kTlbBits; // 32 MiB of pages (with 256 of them, a game that used more than 1 MiB was in the helpers most of the time)

// The calls of the helpers, with what surrounds them: a block that has 40 loads would have it 40 times.
enum Thunk : unsigned { kThunkLoad, kThunkStore = 4, kThunkInterpKeep = 8, kThunkLoadV, kThunkStoreV, kThunkInterp, kThunkStoreExcl, kThunks };

struct JitContext {
    void* owner = nullptr;      // the Jit
    u64 cur_pc = 0;             // guest PC of the instruction running a helper
    const cpu::Inst* cur_inst = nullptr; // Interp: the decoded instruction, or null to fetch it
    u8 stop = 0;                // set by load/store helpers when the block must stop
    u8 code_written = 0;        // a write hit a page with translated code: leave at the next instruction boundary
    u64 left = 0;               // guest instructions that may still run
    const void* leave = nullptr; // the way out of generated code
    FastEntry* fast = nullptr;  // kFastEntries of them
    const void* thunks[kThunks] = {}; // x86-64: what the slow ways of all blocks have in common (Thunk); near the start, where they are reached with few bytes
    alignas(16) u64 vtmp[2][2] = {};        // temporaries 32 and 33 of LoadV and MoveV
    cpu::HaltInfo halt;         // why it stopped
    TlbEntry tlb_read[kTlbEntries];
    TlbEntry tlb_write[kTlbEntries];
    alignas(16) u64 consts[22][2] = {}; // the back end's constants (simd_x64.h)
    u32 crc[2][256] = {};       // what a byte does to CRC-32 and CRC-32C
};

} // namespace nexus::jit
