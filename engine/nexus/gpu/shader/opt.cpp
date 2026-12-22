// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader IR optimisation (see opt.h). Original NEXUS code.
#include "gpu/shader/opt.h"

#include <bitset>
#include <unordered_map>
#include <vector>

namespace nexus::gpu::shader::ir {

namespace {

// Guest state slots: registers 0..255, then predicates and condition codes from 256.
constexpr u32 kSlots = 256 + kPredicates;
using Slots = std::bitset<kSlots>;
u32 SlotOf(const Inst& in) {
    switch (in.op) {
    case Opcode::GetReg: case Opcode::SetReg: return in.imm;
    case Opcode::GetPred: case Opcode::SetPred: return 256 + in.imm;
    default: return kSlots;
    }
}
bool IsGet(Opcode op) { return op == Opcode::GetReg || op == Opcode::GetPred; }
bool IsSet(Opcode op) { return op == Opcode::SetReg || op == Opcode::SetPred; }
bool HasEffect(Opcode op) { return IsSet(op) || op == Opcode::SetOutput || op == Opcode::StoreLocal || op == Opcode::EmitVertex || op == Opcode::EndPrimitive || op == Opcode::Barrier || op == Opcode::GlobalStore || op == Opcode::GlobalAtomic || op == Opcode::StoreShared || op == Opcode::SharedAtomic || op == Opcode::MemoryBarrier; }

u32 Forward(Program& p) {
    u32 n = 0;
    for (Block& b : p.blocks) {
        std::unordered_map<u32, u32> known; // slot -> value
        std::unordered_map<u32, u32> repl;  // value -> replacement
        for (u32 id : b.code) {
            Inst& in = p.insts[id];
            for (u8 k = 0; k < in.nargs; ++k)
                if (auto it = repl.find(in.args[k]); it != repl.end()) in.args[k] = it->second;
            const u32 slot = SlotOf(in);
            if (slot == kSlots) continue; // (the translator never reads or writes RZ or PT)
            if (IsGet(in.op)) {
                if (auto it = known.find(slot); it != known.end() && p.insts[it->second].type == in.type) { repl[id] = it->second; ++n; }
                else known[slot] = id;
            } else {
                known[slot] = in.args[0];
            }
        }
        if (auto it = repl.find(b.cond); it != repl.end()) b.cond = it->second;
    }
    return n;
}

std::vector<int> Successors(const Program& p, const Block& b, const std::unordered_map<u32, int>& index) {
    using E = shader::Block::End;
    std::vector<int> s;
    auto add = [&](u32 off) { if (auto it = index.find(off); it != index.end()) s.push_back(it->second); };
    switch (b.end) {
    case E::Jump: add(b.target); break;
    case E::CondJump: add(b.target); add(b.fallthrough); break;
    case E::Fallthrough: case E::CondExit: case E::CondKill: add(b.fallthrough); break;
    case E::Switch:
        for (auto [v, to] : b.cases) add(to);
        if (b.has_fallthrough) add(b.fallthrough);
        break;
    default: break;
    }
    (void)p;
    return s;
}

u32 DeadWrites(Program& p, const LiveAtExit& exit) {
    const size_t nb = p.blocks.size();
    std::unordered_map<u32, int> index;
    for (size_t k = 0; k < nb; ++k) index[p.blocks[k].begin] = static_cast<int>(k);
    Slots at_exit;
    for (u32 r = 0; r < 256; ++r) at_exit[r] = exit.regs[r];
    for (u32 q = 0; q < 8; ++q) at_exit[256 + q] = exit.preds[q];
    // per block: slots read before written (use) and slots written (def)
    std::vector<Slots> use(nb), def(nb), live_in(nb), live_out(nb);
    std::vector<std::vector<int>> succ(nb);
    for (size_t k = 0; k < nb; ++k) {
        for (u32 id : p.blocks[k].code) {
            const Inst& in = p.insts[id];
            const u32 s = SlotOf(in);
            if (s == kSlots) continue;
            if (IsGet(in.op) && !def[k][s]) use[k][s] = true;
            if (IsSet(in.op)) def[k][s] = true;
        }
        succ[k] = Successors(p, p.blocks[k], index);
    }
    // backward fixed point; a block that can leave the program (exit, kill) has the exit outputs live
    using E = shader::Block::End;
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = nb; k-- > 0;) {
            const Block& b = p.blocks[k];
            Slots out;
            // a killed thread's outputs are discarded, but keeping them live is always correct
            // (and the test entry point writes the registers back after a kill too)
            if (b.end == E::Exit || b.end == E::CondExit || b.end == E::Kill || b.end == E::CondKill || (b.end == E::Switch && !b.has_fallthrough)) out |= at_exit;
            for (int s : succ[k]) out |= live_in[s];
            const Slots in = use[k] | (out & ~def[k]);
            if (out != live_out[k] || in != live_in[k]) { live_out[k] = out; live_in[k] = in; changed = true; }
        }
    }
    // remove writes not live afterwards, walking each block backwards
    u32 n = 0;
    for (size_t k = 0; k < nb; ++k) {
        Block& b = p.blocks[k];
        Slots live = live_out[k];
        std::vector<u32> kept;
        kept.reserve(b.code.size());
        for (size_t i = b.code.size(); i-- > 0;) {
            const u32 id = b.code[i];
            const Inst& in = p.insts[id];
            const u32 s = SlotOf(in);
            if (s != kSlots && IsSet(in.op)) {
                if (!live[s]) { ++n; continue; }
                live[s] = false;
            } else if (s != kSlots && IsGet(in.op)) {
                live[s] = true;
            }
            kept.push_back(id);
        }
        b.code.assign(kept.rbegin(), kept.rend());
    }
    return n;
}

u32 DeadValues(Program& p) {
    std::vector<u32> uses(p.insts.size(), 0);
    for (const Block& b : p.blocks) {
        for (u32 id : b.code) {
            const Inst& in = p.insts[id];
            for (u8 k = 0; k < in.nargs; ++k) ++uses[in.args[k]];
        }
        if (b.end == shader::Block::End::CondJump || b.end == shader::Block::End::CondExit || b.end == shader::Block::End::CondKill || b.end == shader::Block::End::Switch) ++uses[b.cond];
    }
    u32 n = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (Block& b : p.blocks) {
            std::vector<u32> kept;
            for (u32 id : b.code) {
                const Inst& in = p.insts[id];
                if (!HasEffect(in.op) && uses[id] == 0) {
                    for (u8 k = 0; k < in.nargs; ++k) --uses[in.args[k]];
                    ++n;
                    changed = true;
                    continue;
                }
                kept.push_back(id);
            }
            b.code.swap(kept);
        }
    }
    return n;
}

} // namespace

OptStats Optimize(Program& p, const LiveAtExit& live_at_exit) {
    OptStats s;
    if (!p.Translated()) return s;
    s.forwarded = Forward(p);
    s.dead_writes = DeadWrites(p, live_at_exit);
    s.dead_values = DeadValues(p);
    return s;
}

} // namespace nexus::gpu::shader::ir
