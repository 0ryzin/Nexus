// SPDX-License-Identifier: GPL-3.0-or-later
// Tracing global memory addresses to constant-buffer base pointers. Original NEXUS code; see
// global_bases.h.
#include "gpu/shader/global_bases.h"

#include <map>
#include <utility>
#include <vector>

namespace nexus::gpu::shader {

namespace {

using ir::Opcode;

// What a 32-bit value is, as far as base pointers go: not known yet (while iterating), a word read
// from a constant buffer (plus anything that is not itself such a word), or nothing of the kind.
struct Base {
    enum Kind : u8 { Top, Known, None, Multiple } kind = Top;
    u32 slot = 0, offset = 0;
    u32 limit = 0; // Multiple (for handles only): offset + n * slot, n unknown but below limit (0: not known either)
    bool operator==(const Base& o) const { return kind == o.kind && (kind == Top || kind == None || (slot == o.slot && offset == o.offset && limit == o.limit)); }
};
constexpr Base kNone{Base::None, 0, 0};
constexpr u32 kImageSlot = 0x100; // slots from here: storage image records
constexpr u32 kDescriptor = GlobalBases::kDescriptor;
constexpr u32 kExprSlot = 0x10000; // this slot: `offset` numbers an expression of several words (Tracer::exprs)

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
        entry_.assign(p.blocks.size(), std::vector<Base>(ir::kRegisters, Base{}));
        if (!p.blocks.empty()) entry_[0].assign(ir::kRegisters, kNone); // the first block: registers hold nothing known
    }

    void Solve() {
        for (int round = 0; round < 64; ++round) {
            memo_.clear();
            std::vector<std::vector<Base>> exit(p_.blocks.size());
            for (u32 b = 0; b < p_.blocks.size(); ++b) {
                exit[b] = entry_[b];
                for (u32 v : p_.blocks[b].code) {
                    const ir::Inst& in = p_.insts[v];
                    if (in.op == Opcode::SetReg && in.imm < ir::kRegisters) exit[b][in.imm] = Of(in.args[0]);
                }
            }
            bool changed = false;
            for (u32 b = 1; b < p_.blocks.size(); ++b) {
                std::vector<Base> e(ir::kRegisters, Base{});
                for (u32 pr : preds_[b])
                    for (u32 r = 0; r < ir::kRegisters; ++r) e[r] = Meet(e[r], exit[pr][r]);
                if (preds_[b].empty()) e.assign(ir::kRegisters, kNone);
                for (u32 r = 0; r < ir::kRegisters; ++r)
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
            if (in.nargs == 1 && exact_ && p_.insts[in.args[0]].op != Opcode::Imm) { // an element of an array of words
                const Base at = AsMultiple(Of(in.args[0]));
                if (at.kind == Base::Top) { r = at; break; }
                const u32 stride = at.slot < 4 ? 4 : at.slot;
                if (stride % 4) break;
                ir::HandleExpr x;
                x.terms = {{in.imm, at.offset & 0xFFFC, ~0u, 0, stride}};
                x.count = at.slot < 4 ? 0 : at.limit;
                r = Intern(x);
            } else if (in.nargs == 1 && p_.insts[in.args[0]].op == Opcode::Imm) r = Base{Base::Known, in.imm, p_.insts[in.args[0]].imm & ~3u};
            break;
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: r = Of(in.args[0]); break;
        case Opcode::ImageParam: // an image's address: a base of its own
            if ((in.imm & 15) <= ir::ImgAddrHi && !exact_) r = Base{Base::Known, kImageSlot + (in.imm >> 4), 4 * (in.imm & 15)};
            break;
        case Opcode::Or: case Opcode::And: case Opcode::Shl: case Opcode::ShrU: {
            if (!exact_) { r = Descriptor(in); break; }
            const Base a = Of(in.args[0]), b = Of(in.args[1]);
            if (a.kind == Base::Top || b.kind == Base::Top) { r = Base{}; break; }
            ir::HandleExpr x, y;
            if (!Expr(in.args[0], a, x) || !Expr(in.args[1], b, y)) { // a word's offset, perhaps: what it is a multiple of
                const u32 k = p_.insts[in.args[1]].imm;
                if (p_.insts[in.args[1]].op != Opcode::Imm) break;
                Base m = AsMultiple(a);
                if (in.op == Opcode::Shl && k < 16) r = Base{Base::Multiple, m.slot << k, m.offset << k, m.limit};
                else if (in.op == Opcode::And && k && m.slot == 1 && !m.offset) { // a mask bounds the index
                    const u32 low = k & (~k + 1);
                    r = Base{Base::Multiple, low, 0, k / low + 1};
                } else if (in.op == Opcode::And && !((m.slot - 1) & ~k) && !(~k & 0xFFFF & (~0u << 2))) r = m; // (alignment, or the low 16 bits)
                break;
            }
            if (in.op == Opcode::Or) {
                x.terms.insert(x.terms.end(), y.terms.begin(), y.terms.end());
                x.constant |= y.constant;
                if (x.count && y.count) break;
                x.count |= y.count;
                u32 indexed = 0;
                for (const ir::HandleExpr::Term& t : x.terms) indexed += t.stride != 0;
                if (indexed > 1) break; // by two indices, perhaps
                if (x.terms.size() > 4) break;
            } else {
                if (in.op == Opcode::And && x.terms.empty()) std::swap(x, y);
                if (!y.terms.empty()) break; // by a value that is not a constant
                const u32 k = y.constant;
                if (in.op != Opcode::And && k > 31) break;
                bool ok = true;
                for (ir::HandleExpr::Term& t : x.terms) { // (word & mask) << shift
                    if (in.op == Opcode::And) t.mask &= t.shift >= 0 ? k >> t.shift : k << -t.shift;
                    else if (in.op == Opcode::Shl) { ok &= t.shift >= 0; t.mask &= ~0u >> k; t.shift += static_cast<i32>(k); }
                    else {
                        ok &= t.shift <= 0 || (t.mask << t.shift >> t.shift) == t.mask; // no bits lost on the way up
                        t.shift -= static_cast<i32>(k);
                    }
                    ok &= t.shift > -32 && t.shift < 32;
                }
                if (!ok) break;
                x.constant = in.op == Opcode::And ? x.constant & k : in.op == Opcode::Shl ? x.constant << k : x.constant >> k;
            }
            if (x.terms.empty()) break; // (a constant alone)
            r = Intern(x);
            break;
        }
        case Opcode::IAdd: {
            if (exact_) { // of an offset
                const auto imm = [&](u32 k) { const ir::Inst& i = p_.insts[in.args[k]]; return i.op == Opcode::Imm ? Base{Base::Multiple, 1u << 16, i.imm, 0} : AsMultiple(Of(in.args[k])); };
                const Base a = imm(0), b = imm(1);
                if (a.kind == Base::Top || b.kind == Base::Top) { r = Base{}; break; }
                r = Base{Base::Multiple, a.slot < b.slot ? a.slot : b.slot, a.offset + b.offset, 0};
                if (a.slot == 1u << 16) r.limit = b.limit; else if (b.slot == 1u << 16) r.limit = a.limit;
                break;
            }
            const Base a = Of(in.args[0]), b = Of(in.args[1]);
            if (a.kind == Base::Top || b.kind == Base::Top) r = Base{};
            else if (a.kind == Base::Known && b.kind == Base::None) r = a;
            else if (b.kind == Base::Known && a.kind == Base::None) r = b;
            break; // both bases, or neither: not a base pointer
        }
        case Opcode::GetReg:
            if (auto it = source_.find(v); it != source_.end()) r = Of(it->second);
            else if (in.imm < ir::kRegisters && block_of_[v] != ~0u) r = entry_[block_of_[v]][in.imm];
            break;
        default: break;
        }
        memo_[v] = r;
        return r;
    }

    // The words a value known to be made of some is made of; also a constant.
    bool Expr(u32 v, const Base& b, ir::HandleExpr& out) const {
        const ir::Inst& in = p_.insts[v];
        if (in.op == Opcode::Imm) { out.constant = in.imm; return true; }
        if (b.kind != Base::Known) return false;
        if (b.slot >= kImageSlot && b.slot != kExprSlot) return false;
        if (b.slot == kExprSlot) out = exprs_[b.offset]; else out.terms = {{b.slot, b.offset, ~0u, 0}};
        return true;
    }

private:
    // The address in an Ampere constant buffer descriptor (two words, bits 44:0 address / 16), as the translator
    // takes it out: low << 4, and (high & 0x1FFF) << 4 | low >> 28.
    Base Descriptor(const ir::Inst& in) {
        const auto arg = [&](const ir::Inst& i, u32 k) -> const ir::Inst& { return p_.insts[i.args[k]]; };
        const auto imm = [&](const ir::Inst& i, u32 v) { return arg(i, 1).op == Opcode::Imm && arg(i, 1).imm == v; };
        const auto word = [&](u32 v) { const Base b = Of(v); return b.kind == Base::Known && b.slot >= kDescriptor ? kNone : b; };
        if (in.op == Opcode::Shl && imm(in, 4)) {
            if (arg(in, 0).op == Opcode::And) return kNone;
            Base b = word(in.args[0]);
            if (b.kind == Base::Known) b.slot += kDescriptor;
            return b;
        }
        if (in.op != Opcode::Or) return kNone;
        const ir::Inst &up = arg(in, 0), &down = arg(in, 1);
        if (up.op != Opcode::Shl || !imm(up, 4) || arg(up, 0).op != Opcode::And || !imm(arg(up, 0), 0x1FFF) || down.op != Opcode::ShrU || !imm(down, 28)) return kNone;
        const Base hi = word(arg(up, 0).args[0]), lo = word(down.args[0]);
        if (hi.kind == Base::Top || lo.kind == Base::Top) return Base{};
        if (hi.kind != Base::Known || lo.kind != Base::Known || hi.slot != lo.slot || hi.offset != lo.offset + 4) return kNone;
        return Base{Base::Known, hi.slot + kDescriptor, hi.offset};
    }
    // Any value as a multiple of something plus a constant (at worst a multiple of 1).
    Base AsMultiple(const Base& b) const {
        if (b.kind == Base::Top || b.kind == Base::Multiple) return b;
        if (b.kind == Base::Known && b.slot == kExprSlot) {
            const ir::HandleExpr& x = exprs_[b.offset];
            u32 bits = 0; // that can be set
            for (const ir::HandleExpr::Term& t : x.terms) bits |= t.shift >= 0 ? t.mask << t.shift : t.mask >> -t.shift;
            if (bits && !(x.constant & bits)) {
                const u32 low = bits & (~bits + 1);
                return Base{Base::Multiple, low, x.constant, bits / low < 4096 ? bits / low + 1 : 0};
            }
        }
        return Base{Base::Multiple, 1, 0, 0};
    }
    Base Intern(const ir::HandleExpr& x) {
        if (x.terms.size() == 1 && !x.terms[0].stride && x.terms[0].mask == ~0u && !x.terms[0].shift && !x.constant) return Base{Base::Known, x.terms[0].slot, x.terms[0].offset};
        for (u32 i = 0; i < exprs_.size(); ++i) if (exprs_[i] == x) return Base{Base::Known, kExprSlot, i};
        exprs_.push_back(x);
        return Base{Base::Known, kExprSlot, static_cast<u32>(exprs_.size() - 1)};
    }
    std::vector<ir::HandleExpr> exprs_;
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

std::map<u32, ir::HandleExpr> TraceCbufWords(const ir::Program& p, const std::set<u32>& values) {
    std::map<u32, ir::HandleExpr> out;
    if (values.empty()) return out;
    Tracer t(p, true);
    t.Solve();
    for (u32 v : values)
        if (const Base b = t.Of(v); b.kind == Base::Known && b.slot != kImageSlot) t.Expr(v, b, out[v]);
    return out;
}

} // namespace nexus::gpu::shader
