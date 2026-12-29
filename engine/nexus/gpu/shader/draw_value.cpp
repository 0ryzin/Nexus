// SPDX-License-Identifier: GPL-3.0-or-later
// See draw_value.h. Original NEXUS code.
#include "gpu/shader/draw_value.h"

#include <array>
#include <map>
#include <tuple>

namespace nexus::gpu::shader {
namespace {

using ir::Opcode;
using ir::ValueStep;
constexpr size_t kMostSteps = 64;

int Arguments(Opcode op) { // of the operations that are done here; -1: any other
    switch (op) {
    case Opcode::Imm: return 0;
    case Opcode::GetCbuf: case Opcode::INeg: case Opcode::Not: case Opcode::LNot: return 1;
    case Opcode::IAdd: case Opcode::And: case Opcode::Or: case Opcode::Xor: case Opcode::Shl: case Opcode::ShrU: case Opcode::ShrS:
    case Opcode::ICmp: case Opcode::IMul: case Opcode::IMulHi: case Opcode::LAnd: case Opcode::LOr: case Opcode::LXor: case Opcode::GlobalLoad: return 2;
    case Opcode::Select: return 3;
    default: return -1;
    }
}

// Every value gets a number, equal computations the same one; what a register holds where a block begins is the number
// that all ways into it agree on.
class Values {
public:
    explicit Values(const ir::Program& p) : p_(p), block_(p.insts.size(), 0) {
        Number({Opcode::Barrier, 0, {}}); // kUnknown
        for (u32 b = 0; b < p.blocks.size(); ++b) {
            at_[p.blocks[b].begin] = b;
            std::array<u32, kSlots> now;
            now.fill(~0u);
            for (u32 v : p.blocks[b].code) {
                const ir::Inst& in = p.insts[v];
                block_[v] = b;
                const u32 slot = Slot(in);
                if (slot >= kSlots) continue;
                if (in.op == Opcode::SetReg || in.op == Opcode::SetPred) now[slot] = in.args[0];
                else if (now[slot] != ~0u) written_[v] = now[slot];
            }
            last_.push_back(now);
        }
        in_.resize(p.blocks.size());
        for (auto& e : in_) e.fill(kOpen);
        if (!in_.empty()) in_[0].fill(kUnknown);
        std::vector<std::vector<u32>> from(p.blocks.size());
        for (u32 b = 0; b < p.blocks.size(); ++b) Successors(p.blocks[b], [&](u32 to) { from[to].push_back(b); });
        for (int round = 0; round < 64; ++round) {
            bool changed = false;
            memo_.clear();
            std::vector<std::array<u32, kSlots>> out(in_);
            for (u32 b = 0; b < out.size(); ++b)
                for (u32 s = 0; s < kSlots; ++s) if (last_[b][s] != ~0u) out[b][s] = Of(last_[b][s]);
            for (u32 b = 1; b < in_.size(); ++b)
                for (u32 s = 0; s < kSlots; ++s) {
                    u32 all = from[b].empty() ? kUnknown : kOpen;
                    for (u32 f : from[b]) all = all == kOpen || all == out[f][s] ? out[f][s] : out[f][s] == kOpen ? all : kUnknown;
                    if (in_[b][s] == kUnknown) all = kUnknown; // (never back: this ends)
                    if (all != in_[b][s]) { in_[b][s] = all; changed = true; }
                }
            if (!changed) { settled_ = true; break; }
        }
        memo_.clear();
    }
    std::vector<ValueStep> Steps(u32 value) {
        std::vector<ValueStep> out;
        std::map<u32, u32> placed;
        const u32 n = settled_ ? Of(value) : kUnknown;
        if (n == kUnknown || n == kOpen || !Place(n, placed, out)) return {};
        return out;
    }

private:
    static constexpr u32 kUnknown = 0, kOpen = ~0u, kSlots = ir::kRegisters + ir::kPredicates;
    struct Node { Opcode op; u32 imm; std::array<u32, 3> args; auto operator<=>(const Node&) const = default; };

    static u32 Slot(const ir::Inst& in) {
        if (in.op == Opcode::GetReg || in.op == Opcode::SetReg) return in.imm != 255 && in.imm < ir::kRegisters ? in.imm : ~0u;
        if (in.op == Opcode::GetPred || in.op == Opcode::SetPred) return in.imm != 7 && in.imm < ir::kPredicates ? ir::kRegisters + in.imm : ~0u;
        return ~0u;
    }
    template <typename F> void Successors(const ir::Block& b, F&& f) const {
        const auto add = [&](u32 off) { if (auto it = at_.find(off); it != at_.end()) f(it->second); };
        using E = shader::Block::End;
        switch (b.end) {
        case E::Fallthrough: case E::CondExit: case E::CondKill: add(b.fallthrough); break;
        case E::Jump: add(b.target); break;
        case E::CondJump: add(b.target); add(b.fallthrough); break;
        case E::Switch:
            for (const auto& [v, to] : b.cases) add(to);
            if (b.has_fallthrough) add(b.fallthrough);
            break;
        case E::Exit: case E::Kill: break;
        }
    }
    u32 Number(const Node& n) {
        const auto [it, fresh] = numbers_.try_emplace(n, static_cast<u32>(nodes_.size()));
        if (fresh) nodes_.push_back(n);
        return it->second;
    }
    u32 Of(u32 v) {
        if (const auto it = memo_.find(v); it != memo_.end()) return it->second;
        const ir::Inst& in = p_.insts[v];
        u32 r = kUnknown;
        if (in.op == Opcode::BitcastToF32 || in.op == Opcode::BitcastToU32) r = Of(in.args[0]);
        else if (in.op == Opcode::GetReg || in.op == Opcode::GetPred) {
            const u32 slot = Slot(in);
            if (slot >= kSlots) r = Number({Opcode::Imm, in.op == Opcode::GetPred, {}}); // RZ, PT
            else if (const auto it = written_.find(v); it != written_.end()) r = Of(it->second);
            else r = in_[block_[v]][slot];
        } else if (const int n = Arguments(in.op); n == in.nargs && !(in.op == Opcode::GlobalLoad && in.aux)) {
            Node node{in.op, in.op == Opcode::Imm || in.op == Opcode::GetCbuf || in.op == Opcode::ICmp || in.op == Opcode::IMulHi ? in.imm : 0, {}};
            bool open = false, unknown = false;
            for (int k = 0; k < n; ++k) {
                node.args[static_cast<size_t>(k)] = Of(in.args[k]);
                open |= node.args[static_cast<size_t>(k)] == kOpen;
                unknown |= node.args[static_cast<size_t>(k)] == kUnknown;
            }
            if (in.op == Opcode::Select) unknown = node.args[0] == kUnknown || (node.args[1] == kUnknown && node.args[2] == kUnknown); // (one of the two may never be wanted)
            r = unknown ? kUnknown : open ? kOpen : Number(node);
        }
        return memo_[v] = r;
    }
    bool Place(u32 n, std::map<u32, u32>& placed, std::vector<ValueStep>& out) {
        if (placed.count(n)) return true;
        if (n == kOpen) return false;
        const Node node = nodes_[n];
        ValueStep s;
        s.op = node.op;
        s.imm = node.imm;
        for (int k = 0; k < Arguments(node.op); ++k) {
            const u32 a = node.args[static_cast<size_t>(k)];
            if (!Place(a, placed, out)) return false;
            s.args[static_cast<size_t>(k)] = placed[a];
        }
        if (out.size() >= kMostSteps) return false;
        placed[n] = static_cast<u32>(out.size());
        out.push_back(s);
        return true;
    }

    const ir::Program& p_;
    std::vector<u32> block_;                       // of each instruction
    std::map<u32, u32> at_;                        // a block's address -> its number
    std::map<u32, u32> written_;                   // a register read -> the value written to it earlier in its block
    std::vector<std::array<u32, kSlots>> last_;    // the last value written in each block
    std::vector<std::array<u32, kSlots>> in_;      // the number each register holds where a block begins
    std::map<u32, u32> memo_;
    std::map<Node, u32> numbers_;
    std::vector<Node> nodes_;
    bool settled_ = false;
};

bool Compare(u32 cond, u32 a, u32 b) {
    const bool less = cond & ir::kIcmpSigned ? static_cast<i32>(a) < static_cast<i32>(b) : a < b;
    return (cond & ir::I_Lt && less) || (cond & ir::I_Eq && a == b) || (cond & ir::I_Gt && !less && a != b);
}

} // namespace

std::vector<ValueStep> TraceDrawValue(const ir::Program& p, u32 value) { return Values(p).Steps(value); }

bool ValidSteps(const std::vector<ValueStep>& steps) {
    if (steps.size() > kMostSteps) return false;
    for (size_t i = 0; i < steps.size(); ++i) {
        if (steps[i].op == Opcode::Barrier) continue; // not known
        const int n = Arguments(steps[i].op);
        if (n < 0) return false;
        for (int k = 0; k < n; ++k) if (steps[i].args[static_cast<size_t>(k)] >= i) return false;
    }
    return true;
}

bool DrawValue(const std::vector<ValueStep>& steps, const ReadCbufWord& cbuf, const ReadMemoryWord& memory, u32& out) {
    std::array<u32, kMostSteps> v{};
    std::array<u8, kMostSteps> state{}; // 0 not done, 1 done, 2 cannot be
    if (steps.empty() || steps.size() > kMostSteps) return false;
    // Only what the result needs is read: the way not taken may point nowhere.
    const std::function<bool(u32)> at = [&](u32 i) -> bool {
        if (state[i]) return state[i] == 1;
        const ValueStep& s = steps[i];
        const auto arg = [&](size_t k) { return at(s.args[k]); };
        const auto value = [&](size_t k) { return v[s.args[k]]; };
        state[i] = 2;
        if (s.op == Opcode::Barrier) return false;
        if (s.op == Opcode::Select) {
            if (!arg(0)) return false;
            const size_t way = value(0) ? 1 : 2;
            if (!arg(way)) return false;
            v[i] = value(way);
            state[i] = 1;
            return true;
        }
        for (int k = 0; k < Arguments(s.op); ++k) if (!arg(static_cast<size_t>(k))) return false;
        const u32 a = value(0), b = value(1); // (step 0's for those that have none)
        switch (s.op) {
        case Opcode::Imm: v[i] = s.imm; break;
        case Opcode::GetCbuf: if (a >= 0x10000) v[i] = 0; else if (!cbuf(s.imm, a & ~3u, v[i])) return false; break;
        case Opcode::GlobalLoad: if (!memory((u64{b} << 32 | a) & ~u64{3}, v[i])) return false; break;
        case Opcode::IAdd: v[i] = a + b; break;
        case Opcode::INeg: v[i] = 0u - a; break;
        case Opcode::IMul: v[i] = a * b; break;
        case Opcode::IMulHi: v[i] = s.imm ? static_cast<u32>(static_cast<u64>(i64{static_cast<i32>(a)} * static_cast<i32>(b)) >> 32) : static_cast<u32>(u64{a} * b >> 32); break;
        case Opcode::And: v[i] = a & b; break;
        case Opcode::Or: v[i] = a | b; break;
        case Opcode::Xor: v[i] = a ^ b; break;
        case Opcode::Not: v[i] = ~a; break;
        case Opcode::Shl: v[i] = b >= 32 ? 0 : a << b; break;
        case Opcode::ShrU: v[i] = b >= 32 ? 0 : a >> b; break;
        case Opcode::ShrS: v[i] = static_cast<u32>(static_cast<i32>(a) >> (b >= 32 ? 31 : b)); break;
        case Opcode::ICmp: v[i] = Compare(s.imm, a, b); break;
        case Opcode::LAnd: v[i] = a && b; break;
        case Opcode::LOr: v[i] = a || b; break;
        case Opcode::LXor: v[i] = !a != !b; break;
        case Opcode::LNot: v[i] = !a; break;
        default: return false;
        }
        state[i] = 1;
        return true;
    };
    if (!at(static_cast<u32>(steps.size() - 1))) return false;
    out = v[steps.size() - 1];
    return true;
}

} // namespace nexus::gpu::shader
