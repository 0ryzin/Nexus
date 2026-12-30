// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader IR optimisation (see opt.h). Original NEXUS code.
#include "gpu/shader/opt.h"

#include <bitset>
#include <unordered_map>
#include <vector>

namespace nexus::gpu::shader::ir {

namespace {

// Guest state slots: registers, then predicates and condition codes from kRegisters.
constexpr u32 kSlots = kRegisters + kPredicates;
using Slots = std::bitset<kSlots>;
u32 SlotOf(const Inst& in) {
    switch (in.op) {
    case Opcode::GetReg: case Opcode::SetReg: return in.imm;
    case Opcode::GetPred: case Opcode::SetPred: return kRegisters + in.imm;
    default: return kSlots;
    }
}
bool IsGet(Opcode op) { return op == Opcode::GetReg || op == Opcode::GetPred; }
bool IsSet(Opcode op) { return op == Opcode::SetReg || op == Opcode::SetPred; }
bool HasEffect(Opcode op) { return IsSet(op) || op == Opcode::SetOutput || op == Opcode::StoreLocal || op == Opcode::StageStore || op == Opcode::EmitVertex || op == Opcode::EndPrimitive || op == Opcode::Barrier || op == Opcode::GlobalStore || op == Opcode::GlobalAtomic || op == Opcode::StoreShared || op == Opcode::SharedAtomic || op == Opcode::MemoryBarrier; }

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
    for (u32 q = 0; q < 8; ++q) at_exit[kRegisters + q] = exit.preds[q];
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

std::string Join(const Program& first, Program& p) {
    using E = shader::Block::End;
    if (first.blocks.empty() || p.blocks.empty()) return "an empty program";
    if (!first.images.empty() || !first.handle_exprs.empty()) return "storage images or combined texture handles in A";
    constexpr u32 kSecond = 0x40000000; // guest offsets of p's blocks, out of the way of the first program's
    const u32 values = static_cast<u32>(first.insts.size()), textures = static_cast<u32>(first.tex.size());
    Program out = first;
    const u32 entry = p.blocks[0].begin | kSecond;
    for (Block& b : out.blocks) {
        if (b.end == E::Exit) { b.end = E::Jump; b.target = entry; }
        else if (b.end == E::CondExit) { b.end = E::CondJump; b.target = entry; }
        else if (b.end == E::Switch && !b.has_fallthrough) { b.has_fallthrough = true; b.fallthrough = entry; }
    }
    for (Inst in : p.insts) {
        for (u32 k = 0; k < in.nargs; ++k) in.args[k] += values;
        if (in.op == Opcode::Tex) in.imm += textures;
        out.insts.push_back(in);
    }
    for (Block b : p.blocks) {
        b.begin |= kSecond;
        b.target |= kSecond;
        b.fallthrough |= kSecond;
        for (u32& v : b.code) v += values;
        if (b.end == E::CondJump || b.end == E::CondExit || b.end == E::CondKill || b.end == E::Switch) b.cond += values;
        for (auto& [v, to] : b.cases) to |= kSecond;
        out.blocks.push_back(std::move(b));
    }
    for (u32 r = 0; r < out.regs_used.size(); ++r) out.regs_used[r] |= p.regs_used[r];
    for (u32 r = 0; r < out.preds_used.size(); ++r) out.preds_used[r] |= p.preds_used[r];
    for (u32 r = 0; r < out.cbufs_used.size(); ++r) out.cbufs_used[r] |= p.cbufs_used[r];
    out.notes.insert(out.notes.end(), p.notes.begin(), p.notes.end());
    out.header = p.header;
    out.inputs.insert(p.inputs.begin(), p.inputs.end());
    out.outputs.insert(p.outputs.begin(), p.outputs.end());
    out.local_bytes = std::max(out.local_bytes, p.local_bytes);
    out.uses_global |= p.uses_global;
    out.specials.insert(p.specials.begin(), p.specials.end());
    out.tex.insert(out.tex.end(), p.tex.begin(), p.tex.end());
    for (const auto& [handle, use] : p.textures) {
        const auto [it, fresh] = out.textures.emplace(handle, use);
        if (!fresh && (it->second.dim != use.dim || it->second.array != use.array || it->second.shadow != use.shadow || it->second.ms != use.ms))
            return "texture " + std::to_string(handle) + " used as two different image types";
    }
    out.images = p.images;
    out.array_handles = p.array_handles;
    out.handle_exprs = p.handle_exprs;
    p = std::move(out);
    return {};
}

OptStats Optimize(Program& p, const LiveAtExit& live_at_exit) {
    OptStats s;
    if (!p.Translated()) return s;
    s.forwarded = Forward(p);
    s.dead_writes = DeadWrites(p, live_at_exit);
    s.dead_values = DeadValues(p);
    return s;
}

} // namespace nexus::gpu::shader::ir
