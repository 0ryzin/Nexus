// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Ampere (T239, Switch 2) shaders: 128-bit instructions of NVIDIA's shader model 8.x. Original NEXUS code.
//
// Encodings and what the instructions do: Mesa's NAK compiler (MIT), src/nouveau/compiler/nak/sm70_encode.rs and
// ir.rs, read as documentation. Instructions NVIDIA's compiler writes and NAK does not (uniform forms, FCHK, CALL and
// RET, BRX, bound images) and their fields: found with games by the Lichii engine (docs/stage2/SWITCH2.md, "Shaders").
//
// Each instruction is 16 bytes: the operation in bits 11:0 (11:9: where the operands are), the guard predicate in
// 15:12, operands and modifiers up to bit 104, and what the scheduler needs above. There are uniform registers
// (UR0..UR62) and uniform predicates (UP0..UP6) beside the ordinary ones; here each thread has its own copy.
#pragma once
#include "gpu/shader/cfg.h"
#include "gpu/shader/ir.h"
#include "gpu/shader/shader_header.h"
#include "gpu/shader/translate.h"

namespace nexus::gpu::shader {

constexpr u32 kAmpereHeader = 128;     // bytes from a graphics program's header to its code
constexpr u32 kRootTableSlot = 17;     // constant buffers 24..31 (256 bytes each, SET_ROOT_TABLE_SELECTOR) stand one after another in this slot

struct AmpereInsn {
    u64 lo = 0, hi = 0;
    u32 Bits(unsigned at, unsigned n) const {
        const u64 v = at >= 64 ? hi >> (at - 64) : at ? lo >> at | hi << (64 - at) : lo;
        return static_cast<u32>(v & (n >= 32 ? 0xFFFFFFFFull : (1ull << n) - 1));
    }
    bool Bit(unsigned at) const { return Bits(at, 1); }
    u32 Op() const { return Bits(0, 12); }
    // The 50-bit distance of a branch or call, from the next instruction, in bytes.
    i64 Distance() const { return static_cast<i64>((lo >> 32 | (hi & 0x3FFFF) << 32) << 14) >> 14 & ~i64{3}; }
};
inline bool ReadAmpere(const CodeReader& read, u32 offset, AmpereInsn& i) { return read(offset, i.lo) && read(offset + 8, i.hi); }
// Whether an instruction computes with uniform registers (and has a uniform predicate as its guard).
bool AmpereUniform(u32 op);

// The code from offset 0 (after the header).
Cfg BuildAmpereCfg(const CodeReader& read, u32 max_bytes = 0x100000, const ConstantReader& constants = {});
void TranslateAmpere(ir::Program& p, const Cfg& cfg, const CodeReader& read, const ShaderHeader* header, u32 local_bytes, u32 shared_bytes, const ImageShapes& images);

} // namespace nexus::gpu::shader
