// SPDX-License-Identifier: GPL-3.0-or-later
// Tracing global memory addresses to constant-buffer base pointers. Original NEXUS code; see
// global_bases.h.
#include "gpu/shader/global_bases.h"

#include <map>
#include <vector>

namespace nexus::gpu::shader {

namespace {

using ir::Opcode;

// What a 32-bit value is, as far as base pointers go: not known yet (while iterating), a word read
// from a constant buffer (plus anything that is not itself such a word), or nothing of the kind.
struct Base {
    enum Kind : u8 { Top, Known, None } kind = Top;
    u32 slot = 0, offset = 0;
    bool operator==(const Base& o) const { return kind == o.kind && (kind != Known || (slot == o.slot && offset == o.offset)); }
};
constexpr Base kNone{Base::None, 0, 0};
constexpr u32 kImageSlot = 0x100; // slots from here: storage image records

Base Meet(const Base& a, const Base& b) {
    if (a.kind == Base::Top) return b;
    if (b.kind == Base::Top) return a;
    return a == b ? a : kNone;
}

class Tracer {
public:
    explicit Tracer(const ir::Program& p, bool exact = false) : p_(p), exact_(exact), block_of_(p.insts.size(), ~0u) {
        for (u32 b = 0; b < p.blocks.size(); ++b) {
            index_[p.blocks[b].begin] = b;
            std::map<u32, u32> written; // registers written earlier in the block (programs not yet optimised read them back)
            for (u32 v : p.blocks[b].code) {
                block_of_[v] = b;
                const ir::Inst& in = p.insts[v];
                if (in.op == Opcode::SetReg) written[in.imm] = in.args[0];
                else if (in.op == Opcode::GetReg)
                    if (auto it = written.find(in.imm); it != written.end()) source_[v] = it->second;
            }
        }
        preds_.resize(p.blocks.size());
        for (u32 b = 0; b < p.blocks.size(); ++b)
            for (u32 s : Successors(p.blocks[b])) preds_[s].push_back(b);
        entry_.assign(p.blocks.size(), std::vector<Base>(256, Base{}));
        if (!p.blocks.empty()) entry_[0].assign(256, kNone); // the first block: registers hold nothing known
    }

    void Solve() {
        for (int round = 0; round < 64; ++round) {
            memo_.clear();
            std::vector<std::vector<Base>> exit(p_.blocks.size());
            for (u32 b = 0; b < p_.blocks.size(); ++b) {
                exit[b] = entry_[b];
                for (u32 v : p_.blocks[b].code) {
                    const ir::Inst& in = p_.insts[v];
                    if (in.op == Opcode::SetReg && in.imm < 256) exit[b][in.imm] = Of(in.args[0]);
                }
            }
            bool changed = false;
            for (u32 b = 1; b < p_.blocks.size(); ++b) {
                std::vector<Base> e(256, Base{});
                for (u32 pr : preds_[b])
                    for (u32 r = 0; r < 256; ++r) e[r] = Meet(e[r], exit[pr][r]);
                if (preds_[b].empty()) e.assign(256, kNone);
                for (u32 r = 0; r < 256; ++r)
                    if (!(e[r] == entry_[b][r])) { entry_[b][r] = e[r]; changed = true; }
            }
            if (!changed) { memo_.clear(); return; }
        }
        memo_.clear();
    }

    Base Of(u32 v) {
        if (auto it = memo_.find(v); it != memo_.end()) return it->second;
        memo_[v] = Base{}; // a cycle within one block cannot happen (SSA), but stay safe
        const ir::Inst& in = p_.insts[v];
        Base r = kNone;
        switch (in.op) {
        case Opcode::GetCbuf:
            if (in.nargs > 1) break; // a computed slot
            if (in.nargs == 1 && p_.insts[in.args[0]].op == Opcode::Imm) r = Base{Base::Known, in.imm, p_.insts[in.args[0]].imm & ~3u};
            break;
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: r = Of(in.args[0]); break;
        case Opcode::ImageParam: // an image's address: a base of its own
            if ((in.imm & 15) <= ir::ImgAddrHi && !exact_) r = Base{Base::Known, kImageSlot + (in.imm >> 4), 4 * (in.imm & 15)};
            break;
        case Opcode::IAdd: {
            if (exact_) break;
            const Base a = Of(in.args[0]), b = Of(in.args[1]);
            if (a.kind == Base::Top || b.kind == Base::Top) r = Base{};
            else if (a.kind == Base::Known && b.kind == Base::None) r = a;
            else if (b.kind == Base::Known && a.kind == Base::None) r = b;
            break; // both bases, or neither: not a base pointer
        }
        case Opcode::GetReg:
            if (auto it = source_.find(v); it != source_.end()) r = Of(it->second);
            else if (in.imm < 256 && block_of_[v] != ~0u) r = entry_[block_of_[v]][in.imm];
            break;
        default: break;
        }
        memo_[v] = r;
        return r;
    }

private:
    std::vector<u32> Successors(const ir::Block& b) const {
        std::vector<u32> s;
        auto add = [&](u32 off) { if (auto it = index_.find(off); it != index_.end()) s.push_back(it->second); };
        using E = shader::Block::End;
        switch (b.end) {
        case E::Fallthrough: add(b.fallthrough); break;
        case E::Jump: add(b.target); break;
        case E::CondJump: add(b.target); add(b.fallthrough); break;
        case E::CondExit: case E::CondKill: add(b.fallthrough); break;
        case E::Switch:
            for (auto [v, to] : b.cases) add(to);
            if (b.has_fallthrough) add(b.fallthrough);
            break;
        case E::Exit: case E::Kill: break;
        }
        return s;
    }

    const ir::Program& p_;
    const bool exact_; // copies of a word only, not sums
    std::vector<u32> block_of_;
    std::map<u32, u32> index_;
    std::vector<std::vector<u32>> preds_;
    std::vector<std::vector<Base>> entry_;
    std::map<u32, Base> memo_;
    std::map<u32, u32> source_; // a register read -> the value written to it earlier in its block
};

} // namespace

GlobalBases FindGlobalBases(const ir::Program& p) {
    GlobalBases out;
    if (!p.uses_global) return out;
    Tracer t(p);
    t.Solve();
    for (u32 v = 0; v < p.insts.size(); ++v) {
        const ir::Inst& in = p.insts[v];
        if (in.op != Opcode::GlobalLoad && in.op != Opcode::GlobalStore && in.op != Opcode::GlobalAtomic) continue;
        const Base lo = t.Of(in.args[0]), hi = t.Of(in.args[1]);
        if (lo.kind != Base::Known) {
            out.unresolved = "a global memory address that is not a constant-buffer base pointer plus offsets (instruction at 0x" +
                             [&] { char b[16]; std::snprintf(b, sizeof b, "%x", in.guest_offset); return std::string(b); }() + ")";
            continue;
        }
        if (!(hi.kind == Base::Known && hi.slot == lo.slot && hi.offset == lo.offset + 4)) {
            out.unresolved = "a global memory address whose high word is not the base pointer's (c[" + std::to_string(lo.slot) + "][0x" +
                             [&] { char b[16]; std::snprintf(b, sizeof b, "%x", lo.offset + 4); return std::string(b); }() + "])";
            continue;
        }
        if (lo.slot >= kImageSlot) out.images.insert(lo.slot - kImageSlot);
        else out.bases.insert({lo.slot, lo.offset});
    }
    return out;
}

std::map<u32, std::pair<u32, u32>> TraceCbufWords(const ir::Program& p, const std::set<u32>& values) {
    std::map<u32, std::pair<u32, u32>> out;
    if (values.empty()) return out;
    Tracer t(p, true);
    t.Solve();
    for (u32 v : values)
        if (const Base b = t.Of(v); b.kind == Base::Known) out[v] = {b.slot, b.offset};
    return out;
}

} // namespace nexus::gpu::shader
