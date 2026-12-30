// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell shader control flow: decodes a program into basic blocks and resolves the
// reconvergence stack statically. Original NEXUS code.
//
// Maxwell programs branch with BRA and also through a per-warp call/reconvergence stack: SSY
// pushes a reconvergence address that SYNC jumps to, PBK pushes a loop exit that BRK jumps to,
// PCNT pushes a loop continue point that CONT jumps to (popping what is above it and the entry).
// For one thread these are plain jumps whose targets depend on what was pushed on the path that
// led there, so the analysis walks the program carrying the stack and gives every block the
// stack it starts with. SPIR-V invocations are single threads, so the resolved jumps are exact.
//
// What is not resolved is reported, never approximated: unknown instruction words, indirect
// jumps (JMX; BRX other than through a table), calls and returns (CAL, JCAL, RET, PRET and the long jumps),
// SYNC, BRK or CONT with no matching entry, and targets outside the program.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "gpu/shader/maxwell_isa.h"

namespace nexus::gpu::shader {

struct StackEntry {
    enum Kind : u8 { Ssy, Pbk, Pcnt, Call } kind; // Call: a return address (CAL, PRET)
    u32 target; // code offset
    bool operator==(const StackEntry&) const = default;
    bool operator<(const StackEntry& o) const { return kind != o.kind ? kind < o.kind : target < o.target; }
};

// Offsets in blocks are code offsets plus kCopy times a copy number: code reached with several
// reconvergence stacks (a function called from several places, for example) has one copy of its
// blocks for each. CodeOffset gives the place in the program.
constexpr u32 kCopy = 1u << 24, kMaxCopies = 128;
constexpr u32 CodeOffset(u32 offset) { return offset % kCopy; }

struct Block {
    u32 begin = 0, end = 0;   // byte offsets of the first instruction and one past the last word
    std::vector<u32> insns;   // offsets of the block's instructions (scheduling words skipped)
    // How the block ends. Conditional ends test the guard predicate of the last instruction
    // (pred, pred_not): taken when it holds, otherwise the block continues at `fallthrough`.
    enum class End : u8 { Fallthrough, Jump, CondJump, Exit, CondExit, Kill, CondKill, Switch } end_kind = End::Fallthrough;
    u32 target = 0;           // Jump, CondJump: where it goes (BRA, SYNC and BRK resolved)
    // Switch (BRX): the register's value for each entry of its jump table and the block it leads to; any
    // other value (and a false predicate) goes to `fallthrough` when there is one, else nowhere (exit).
    std::vector<std::pair<u32, u32>> cases;
    bool has_fallthrough = false;
    u32 fallthrough = 0;      // Fallthrough and the conditional ends: the next instruction
    u8 pred = 7;
    bool pred_not = false;
    u8 cc = 0xF;              // the condition-code test of the end as well (0xF: always)
    std::vector<StackEntry> stack;    // reconvergence stack on entry
    std::vector<StackEntry> stack_out_taken, stack_out_next; // after the end, on each edge
};

struct Cfg {
    bool ampere = false;              // 128-bit instructions (ampere.h), else Maxwell's
    std::vector<Block> blocks;        // sorted by begin (Find(entry) is the entry block)
    std::string error;                // empty when the whole program was resolved
    u32 error_offset = 0;
    u32 instruction_count = 0;
    bool texture_pool = false;        // StageInterface::texture_pool, for the translation
    int Find(u32 offset) const;       // index of the block starting at offset, or -1
};

// Reads the 64-bit word at a byte offset of the code (offset 0 is the first scheduling word,
// the one after the shader program header for graphics programs). Returns false outside the
// readable range.
using CodeReader = std::function<bool(u32 offset, u64& word)>;

// Next instruction offset after `offset`, skipping the scheduling word of the next group.
inline u32 NextInsn(u32 offset) { u32 n = offset + 8; if ((n / 8) % 4 == 0) n += 8; return n; }

// Reads a word of a constant buffer: jump tables (BRX) are there. Without one, or when it gives false,
// a program with a jump table is refused.
using ConstantReader = std::function<bool(u32 slot, u32 offset, u32& word)>;

Cfg BuildCfg(const CodeReader& read, u32 entry = 8, u32 max_bytes = 0x100000, const ConstantReader& constants = {});

} // namespace nexus::gpu::shader
