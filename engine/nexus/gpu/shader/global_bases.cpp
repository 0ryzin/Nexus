// SPDX-License-Identifier: GPL-3.0-or-later
// Tracing global memory addresses to constant-buffer base pointers. Original NEXUS code; see
// global_bases.h.
#include "gpu/shader/global_bases.h"

#include <algorithm>
#include <deque>
#include <map>
#include <numeric>
#include <optional>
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
constexpr u32 kExprSlot = 0x10000; // this slot: `offset` numbers an expression of several words, or a constant (Tracer::exprs)
constexpr u32 kSetSlot = 0x10001;  // this slot: `offset` numbers a set of them, one of which the value is (Tracer::sets)
constexpr size_t kAlternatives = 16;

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
            std::map<u32, u32> flags;   // predicates, in the same way
            std::map<u32, u32> written; // registers written earlier in the block (programs not yet optimised read them back)
            for (u32 v : p.blocks[b].code) {
                block_of_[v] = b;
                const ir::Inst& in = p.insts[v];
                if (in.op == Opcode::SetReg) written[in.imm] = in.args[0];
                else if (in.op == Opcode::SetPred) flags[in.imm] = in.args[0];
                else if (in.op == Opcode::GetReg) {
                    if (auto it = written.find(in.imm); it != written.end()) source_[v] = it->second;
                } else if (in.op == Opcode::GetPred)
                    if (auto it = flags.find(in.imm); it != flags.end()) source_[v] = it->second;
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
                    for (u32 r = 0; r < ir::kRegisters; ++r) e[r] = exact_ ? Join(e[r], exit[pr][r]) : Meet(e[r], exit[pr][r]);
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
            if (in.nargs > 1 && !exact_) break; // a computed slot
            if (in.nargs >= 1 && exact_ && (in.nargs > 1 || p_.insts[in.args[0]].op != Opcode::Imm)) { // an element of an array of words
                const Base of = Of(in.args[0]);
                if (of.kind == Base::Top) { r = Base{}; break; }
                u32 slot = in.imm;
                if (in.nargs > 1) { // (a slot that is not a constant: no more than the low half of the register is taken to be used)
                    const Base s = Of(in.args[1]);
                    if (s.kind == Base::Top) { r = Base{}; break; }
                    if (const auto k = Constant(s)) slot += *k;
                    if (slot >= 18) break;
                }
                if (const Set* set = Alternatives(of); set && std::all_of(set->exprs.begin(), set->exprs.end(), [](const auto& x) { return x.terms.empty(); })) {
                    Set words; // at one of some offsets
                    words.partial = set->partial;
                    for (const ir::HandleExpr& k : set->exprs) { ir::HandleExpr x; x.terms = {{slot, k.constant & 0xFFFC}}; words.exprs.push_back(x); }
                    r = Intern(std::move(words));
                    break;
                }
                const Base at = AsMultiple(of);
                if (at.kind == Base::Top) { r = at; break; }
                const u32 stride = at.slot < 4 ? 4 : at.slot;
                if (stride % 4) break;
                ir::HandleExpr x;
                x.terms = {{slot, at.offset & 0xFFFC, ~0u, 0, stride}};
                x.index = Root(in.args[0]);
                x.count = at.slot < 4 ? 0 : at.limit;
                r = Intern(x);
            } else if (in.nargs == 1 && p_.insts[in.args[0]].op != Opcode::Imm) {
                if (const auto k = Added(in.args[0])) r = Base{Base::Known, in.imm + GlobalBases::kTable, *k & 0xC};
            } else if (in.nargs == 1) r = Base{Base::Known, in.imm, p_.insts[in.args[0]].imm & ~3u};
            break;
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: r = Of(in.args[0]); break;
        case Opcode::Imm: if (exact_) { ir::HandleExpr x; x.constant = in.imm; r = Intern(x); } break;
        case Opcode::Select: // one or the other
            if (exact_) {
                const Base c = Of(in.args[0]);
                if (const auto k = Constant(c)) r = Of(in.args[*k ? 1 : 2]);
                else r = Join(Of(in.args[1]), Of(in.args[2]));
            }
            break;
        case Opcode::ICmp: case Opcode::Not: // (of constants: the masks of a bit field)
            if (exact_) {
                const Base a = Of(in.args[0]), b = in.nargs > 1 ? Of(in.args[1]) : a;
                if (a.kind == Base::Top || b.kind == Base::Top) { r = Base{}; break; }
                const auto x = Constant(a), y = Constant(b);
                if (!x || !y) break;
                ir::HandleExpr v;
                if (in.op == Opcode::Not) v.constant = ~*x;
                else {
                    const bool less = in.imm & ir::kIcmpSigned ? static_cast<i32>(*x) < static_cast<i32>(*y) : *x < *y;
                    v.constant = ((in.imm & ir::I_Lt) && less) || ((in.imm & ir::I_Eq) && *x == *y) || ((in.imm & ir::I_Gt) && !less && *x != *y);
                }
                r = Intern(v);
            }
            break;
        case Opcode::IMul:
            if (exact_) { // of an index
                const Base a = Of(in.args[0]), b = Of(in.args[1]);
                if (a.kind == Base::Top || b.kind == Base::Top) { r = Base{}; break; }
                const auto ka = Constant(a), kb = Constant(b);
                if (ka && kb) { ir::HandleExpr x; x.constant = *ka * *kb; r = Intern(x); break; }
                const u32 k = ka ? *ka : kb ? *kb : 0;
                if (!k || k >= 1u << 16) break;
                const Base m = AsMultiple(ka ? b : a);
                r = Base{Base::Multiple, std::min(m.slot * k, 1u << 16), m.offset * k, m.limit};
            }
            break;
        case Opcode::ImageParam: // an image's address: a base of its own
            if ((in.imm & 15) <= ir::ImgAddrHi && !exact_) r = Base{Base::Known, kImageSlot + (in.imm >> 4), 4 * (in.imm & 15)};
            break;
        case Opcode::Or: case Opcode::And: case Opcode::Shl: case Opcode::ShrU: {
            if (!exact_) { r = Descriptor(in); break; }
            const Base a = Of(in.args[0]), b = Of(in.args[1]);
            if (a.kind == Base::Top || b.kind == Base::Top) { r = Base{}; break; }
            const Set *x = Alternatives(a), *y = Alternatives(b);
            if (x && y) {
                Set all;
                all.partial = x->partial || y->partial;
                for (const ir::HandleExpr& p : x->exprs)
                    for (const ir::HandleExpr& q : y->exprs) {
                        ir::HandleExpr z;
                        if (Combine(in.op, p, q, z)) all.exprs.push_back(z);
                        else all.partial = true;
                        if (all.exprs.size() > kAlternatives) break;
                    }
                if (!all.exprs.empty() && all.exprs.size() <= kAlternatives) { r = Intern(std::move(all)); break; }
            }
            const auto kb = Constant(b), ka = Constant(a);
            if (!kb && !(ka && in.op == Opcode::And)) break;
            const u32 k = kb ? *kb : *ka; // a word's offset, perhaps: what it is a multiple of
            const Base m = AsMultiple(kb ? a : b);
            if (in.op == Opcode::Shl && k < 16) r = Base{Base::Multiple, m.slot << k, m.offset << k, m.limit};
            else if (in.op == Opcode::And && k && m.slot == 1 && !m.offset) { // a mask bounds the index
                const u32 low = k & (~k + 1);
                r = Base{Base::Multiple, low, 0, k / low + 1};
            } else if (in.op == Opcode::And && !((m.slot - 1) & ~k) && !(~k & 0xFFFF & (~0u << 2))) r = m; // (alignment, or the low 16 bits)
            break;
        }
        case Opcode::IAdd: {
            if (exact_) { // of an offset
                const Base p = Of(in.args[0]), q = Of(in.args[1]);
                if (p.kind == Base::Top || q.kind == Base::Top) { r = Base{}; break; }
                if (const Base s = Plus(p, q); s.kind == Base::Known) { r = s; break; }
                const Base a = AsMultiple(p), b = AsMultiple(q);
                if (const Base s = Sum(Of(in.args[0]), Of(in.args[1])); s.kind == Base::Known) { r = s; break; }
                if (const auto ka = Constant(Of(in.args[0])), kb = Constant(Of(in.args[1])); ka && kb) { ir::HandleExpr x; x.constant = *ka + *kb; r = Intern(x); break; }
                r = Base{Base::Multiple, std::gcd(a.slot, b.slot), a.offset + b.offset, 0};
                if (!a.slot) r.limit = b.limit; else if (!b.slot) r.limit = a.limit;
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

    // The base pointer that an access goes through. What Of finds in the two words, when that agrees. Else the pointer whose
    // high word is part of one and whose low word is part of the other: an index can come from a constant buffer too, and a
    // register can have been given the pointer under the condition that the access has as well.
    Base Address(const ir::Inst& in, bool* agrees = nullptr) {
        if (agrees) *agrees = true;
        const Base lo = Of(in.args[0]), hi = Of(in.args[1]);
        if (lo.kind == Base::Known && hi.kind == Base::Known && hi.slot == lo.slot && hi.offset == lo.offset + 4) return lo;
        guard_ = in.guarded ? in.args[in.nargs - 1] : ~0u;
        std::set<std::pair<u32, u32>> words, found;
        std::set<u32> seen;
        Words(in.args[1], words, seen, 0);
        for (const auto& [slot, offset] : words) {
            if (offset < 4) continue;
            seen.clear();
            if (!Adds(in.args[1], slot, offset, seen, 0)) continue;
            seen.clear();
            if (Adds(in.args[0], slot, offset - 4, seen, 0)) found.insert({slot, offset - 4});
        }
        if (found.size() == 1) return Base{Base::Known, found.begin()->first, found.begin()->second};
        if (agrees) *agrees = false;
        return lo;
    }

    // The same for an access whose pointer depends on the way the program came (a list and another one, or none: 0): all that it can
    // be. Empty: on some way it is something else.
    std::vector<Base> Addresses(const ir::Inst& in) {
        guard_ = in.guarded ? in.args[in.nargs - 1] : ~0u;
        std::set<std::pair<u32, u32>> high, low, his, los;
        std::set<u32> seen;
        Words(in.args[1], high, seen, 0);
        seen.clear();
        Words(in.args[0], low, seen, 0);
        std::vector<Base> all;
        for (const auto& [slot, offset] : high)
            if (offset >= 4 && low.count({slot, offset - 4})) { his.insert({slot, offset}); los.insert({slot, offset - 4}); all.push_back({Base::Known, slot, offset - 4}); }
        if (all.empty()) return {};
        seen.clear();
        if (!AddsOne(in.args[1], his, seen, 0)) return {};
        seen.clear();
        if (!AddsOne(in.args[0], los, seen, 0)) return {};
        return all;
    }

    struct Set {
        std::vector<ir::HandleExpr> exprs;
        bool partial = false; // it can be something else too, that is not made of such words
        bool operator==(const Set&) const = default;
    };
    // What a value is one of: words of constant buffers put together, or constants. Null: it is something else.
    const Set* Alternatives(const Base& b) {
        if (b.kind != Base::Known || (b.slot >= kImageSlot && b.slot != kExprSlot && b.slot != kSetSlot)) return nullptr;
        if (b.slot == kSetSlot) return &sets_[b.offset];
        Set s;
        if (b.slot == kExprSlot) s.exprs = {exprs_[b.offset]};
        else { ir::HandleExpr x; x.terms = {{b.slot, b.offset}}; s.exprs = {x}; }
        return &sets_[Number(std::move(s))];
    }
    // What a value comes from in the end (inputs, special registers, constants), as far as it can be followed: for the report.
    std::string Leaves(u32 v) {
        std::set<std::string> found;
        std::set<u32> seen;
        std::vector<u32> todo{v};
        for (size_t n = 0; !todo.empty() && n < 4000; ++n) {
            const u32 at = todo.back();
            todo.pop_back();
            if (!seen.insert(at).second) continue;
            const ir::Inst& in = p_.insts[at];
            char t[48];
            if (in.op == Opcode::Imm) continue;
            if (in.op == Opcode::GetInput) { std::snprintf(t, sizeof t, "input 0x%x mode %u", in.imm, in.aux); found.insert(t); }
            else if (in.op == Opcode::GetSpecial) { std::snprintf(t, sizeof t, "special 0x%x", in.imm); found.insert(t); }
            else if (in.op == Opcode::GetCbuf && in.nargs == 1 && p_.insts[in.args[0]].op == Opcode::Imm) { std::snprintf(t, sizeof t, "c%u[0x%x]", in.imm, p_.insts[in.args[0]].imm); found.insert(t); continue; }
            else if (in.op == Opcode::GetReg) {
                if (auto it = source_.find(at); it != source_.end()) { todo.push_back(it->second); continue; }
                std::set<u32> ways;
                if (block_of_[at] != ~0u) Entering(block_of_[at], in.imm, ways, [&](u32 w) { todo.push_back(w); return true; }, true);
                continue;
            } else if (in.op == Opcode::GlobalLoad || in.op == Opcode::TexComp || in.op == Opcode::GlobalAtomic) found.insert(ir::OpcodeName(in.op));
            for (u32 k = 0; k < in.nargs; ++k) todo.push_back(in.args[k]);
        }
        std::string out = "; it comes from";
        for (const std::string& f : found) out += (out.back() == 'm' ? " " : ", ") + f;
        return out.substr(0, 400);
    }
    // How the program makes a value that is not understood: for the report.
    std::string Describe(u32 v, int depth = 0) {
        const ir::Inst& in = p_.insts[v];
        char t[32];
        if (in.op == Opcode::Imm) { std::snprintf(t, sizeof t, "0x%x", in.imm); return t; }
        if (in.op == Opcode::GetReg) {
            if (auto it = source_.find(v); it != source_.end()) return Describe(it->second, depth);
            std::string s = "R" + std::to_string(in.imm) + " of";
            if (depth > 7 || block_of_[v] == ~0u) return s + " ..";
            std::vector<u32> ways = {block_of_[v]}; // back through the blocks that leave it as it is
            u32 told = 0;
            for (size_t k = 0; k < ways.size() && k < 200; ++k) {
                if (!ways[k] || preds_[ways[k]].empty()) { s += " {never set}"; continue; }
                for (u32 pr : preds_[ways[k]]) {
                    const ir::Inst* set = nullptr;
                    for (u32 w : p_.blocks[pr].code) if (p_.insts[w].op == Opcode::SetReg && p_.insts[w].imm == in.imm) set = &p_.insts[w];
                    if (!set) { if (std::find(ways.begin(), ways.end(), pr) == ways.end()) ways.push_back(pr); continue; }
                    if (++told > 4) return s + " ..";
                    s += " {" + Describe(set->args[0], depth + 1) + "}";
                }
            }
            return s;
        }
        std::string s = ir::OpcodeName(in.op);
        if (in.op == Opcode::GetCbuf) s += std::to_string(in.imm);
        if (depth > 7) return s + "(..)";
        s += "(";
        for (u32 k = 0; k < in.nargs; ++k) s += (k ? ", " : "") + Describe(in.args[k], depth + 1);
        return s + ")";
    }

private:
    u32 guard_ = ~0u; // Address: the condition of the access
    // The registers' values as they come into a block: what every way into it left there.
    // `unset`: what a way is that comes from the program's start without setting it.
    template <typename F> bool Entering(u32 block, u32 reg, std::set<u32>& seen, F&& each, bool unset = false) {
        if (!block || preds_[block].empty()) return unset;
        if (!seen.insert(block << 9 | reg).second) return true; // (round a loop: as the ways that come from outside it)
        for (u32 pr : preds_[block]) {
            u32 set = ~0u;
            for (u32 w : p_.blocks[pr].code) if (p_.insts[w].op == Opcode::SetReg && p_.insts[w].imm == reg) set = p_.insts[w].args[0];
            if (set != ~0u ? !each(set) : !Entering(pr, reg, seen, each, unset)) return false;
        }
        return true;
    }
    // The constant buffer words that are added up in a value.
    void Words(u32 v, std::set<std::pair<u32, u32>>& out, std::set<u32>& seen, int depth) {
        if (depth > 40 || out.size() > 16) return;
        const ir::Inst& in = p_.insts[v];
        const auto on = [&](u32 k) { Words(in.args[k], out, seen, depth + 1); };
        switch (in.op) {
        case Opcode::GetCbuf: if (in.nargs == 1 && p_.insts[in.args[0]].op == Opcode::Imm) out.insert({in.imm, p_.insts[in.args[0]].imm & ~3u}); break;
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: on(0); break;
        case Opcode::IAdd: on(0); on(1); break;
        case Opcode::Select: if (const int k = Known(in.args[0]); k) on(k > 0 ? 1 : 2); else { on(1); on(2); } break;
        case Opcode::GetReg:
            if (auto it = source_.find(v); it != source_.end()) Words(it->second, out, seen, depth + 1);
            else if (in.imm < ir::kRegisters && block_of_[v] != ~0u) Entering(block_of_[v], in.imm, seen, [&](u32 w) { Words(w, out, seen, depth + 1); return true; }, true);
            break;
        default: break;
        }
    }
    // Whether a word is one of the terms of a value, whichever way the program came.
    bool Adds(u32 v, u32 slot, u32 offset, std::set<u32>& seen, int depth) {
        if (depth > 40) return false;
        const ir::Inst& in = p_.insts[v];
        const auto on = [&](u32 k) { return Adds(in.args[k], slot, offset, seen, depth + 1); };
        switch (in.op) {
        case Opcode::GetCbuf: return in.nargs == 1 && in.imm == slot && p_.insts[in.args[0]].op == Opcode::Imm && (p_.insts[in.args[0]].imm & ~3u) == offset;
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: return on(0);
        case Opcode::IAdd: return on(0) || on(1);
        case Opcode::Select: { const int k = Known(in.args[0]); return k ? on(k > 0 ? 1 : 2) : on(1) && on(2); }
        case Opcode::GetReg:
            if (auto it = source_.find(v); it != source_.end()) return Adds(it->second, slot, offset, seen, depth + 1);
            return in.imm < ir::kRegisters && block_of_[v] != ~0u && Entering(block_of_[v], in.imm, seen, [&](u32 w) { return Adds(w, slot, offset, seen, depth + 1); });
        default: return false;
        }
    }
    // Whether one of `words` is a term of a value, whichever way the program came; 0 on a way of its own is no pointer.
    bool AddsOne(u32 v, const std::set<std::pair<u32, u32>>& words, std::set<u32>& seen, int depth) {
        if (depth > 40) return false;
        const ir::Inst& in = p_.insts[v];
        const auto on = [&](u32 k) { return AddsOne(in.args[k], words, seen, depth + 1); };
        const auto way = [&](u32 w) {
            while (p_.insts[w].op == Opcode::BitcastToU32 || p_.insts[w].op == Opcode::BitcastToF32) w = p_.insts[w].args[0];
            return (p_.insts[w].op == Opcode::Imm && !p_.insts[w].imm) || AddsOne(w, words, seen, depth + 1);
        };
        switch (in.op) {
        case Opcode::GetCbuf: return in.nargs == 1 && p_.insts[in.args[0]].op == Opcode::Imm && words.count({in.imm, p_.insts[in.args[0]].imm & ~3u});
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: return on(0);
        case Opcode::IAdd: return on(0) || on(1);
        case Opcode::Select: { const int k = Known(in.args[0]); return k ? on(k > 0 ? 1 : 2) : way(in.args[1]) && way(in.args[2]); }
        case Opcode::GetReg:
            if (auto it = source_.find(v); it != source_.end()) return AddsOne(it->second, words, seen, depth + 1);
            return in.imm < ir::kRegisters && block_of_[v] != ~0u && Entering(block_of_[v], in.imm, seen, way, true); // (never set on some way: no access there uses it)
        default: return false;
        }
    }
    // A condition without its negations and what changes nothing; `no` tells whether it is negated.
    u32 Plain(u32 v, bool& no) const {
        for (int n = 0; n < 32; ++n) {
            const ir::Inst& in = p_.insts[v];
            const auto is = [&](u32 k, u32 value) { return p_.insts[in.args[k]].op == Opcode::Imm && p_.insts[in.args[k]].imm == value; };
            if (in.op == Opcode::LNot) { no = !no; v = in.args[0]; }
            else if (in.op == Opcode::GetPred) { const auto it = source_.find(v); if (it == source_.end()) break; v = it->second; }
            else if ((in.op == Opcode::LAnd && is(1, 1)) || (in.op == Opcode::LOr && is(1, 0))) v = in.args[0];
            else if ((in.op == Opcode::LAnd && is(0, 1)) || (in.op == Opcode::LOr && is(0, 0))) v = in.args[1];
            else break;
        }
        return v;
    }
    bool Same(u32 a, u32 b, int depth) const { // the same calculation
        if (a == b) return true;
        const auto through = [&](u32 v) { for (int n = 0; n < 32 && p_.insts[v].op == Opcode::GetReg; ++n) { const auto it = source_.find(v); if (it == source_.end()) break; v = it->second; } return v; };
        a = through(a); b = through(b);
        const ir::Inst &x = p_.insts[a], &y = p_.insts[b];
        if (a == b) return true;
        if (depth > 12 || x.op != y.op || x.imm != y.imm || x.aux != y.aux || x.nargs != y.nargs) return false;
        switch (x.op) {
        case Opcode::Imm: return true;
        case Opcode::GetReg: case Opcode::GetPred: return block_of_[a] == block_of_[b]; // (neither was written earlier in it)
        case Opcode::GetSpecial: case Opcode::GetCbuf: case Opcode::IAdd: case Opcode::IMul: case Opcode::Shl: case Opcode::ShrU: case Opcode::And: case Opcode::Or: case Opcode::Not:
        case Opcode::ICmp: case Opcode::LAnd: case Opcode::LOr: case Opcode::LXor: case Opcode::LNot: case Opcode::Select: break;
        default: return false;
        }
        for (u32 k = 0; k < x.nargs; ++k) if (!Same(x.args[k], y.args[k], depth + 1)) return false;
        return true;
    }
    // What a condition is where the access is done: 1 true, -1 false, 0 not known.
    int Known(u32 cond) const {
        bool no = false;
        const u32 c = Plain(cond, no);
        if (p_.insts[c].op == Opcode::Imm) return (p_.insts[c].imm != 0) != no ? 1 : -1;
        if (guard_ == ~0u) return 0;
        std::vector<u32> holds = {guard_};
        for (size_t k = 0; k < holds.size() && k < 8; ++k) {
            bool other = false;
            const u32 g = Plain(holds[k], other);
            if (Same(c, g, 0)) return no == other ? 1 : -1;
            if (p_.insts[g].op == Opcode::LAnd && !other) { holds.push_back(p_.insts[g].args[0]); holds.push_back(p_.insts[g].args[1]); }
        }
        return 0;
    }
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
        if (const auto k = Constant(b)) return Base{Base::Multiple, 0, *k, 0}; // (of anything)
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
    // A texture's number and a sampler's shifted above it, added (ISCADD, LEA): as if combined with OR, as they do not overlap.
    Base Sum(const Base& a, const Base& b) {
        if (Constant(a) || Constant(b)) return kNone;
        const Set *x = Alternatives(a), *y = Alternatives(b);
        if (!x || !y || x->exprs.size() != 1 || y->exprs.size() != 1) return kNone;
        const auto high = [](const ir::HandleExpr& e) { return !e.constant && std::all_of(e.terms.begin(), e.terms.end(), [](const auto& t) { return t.shift >= 16 || (t.shift == 0 && !(t.mask & 0xFFFF)); }); };
        ir::HandleExpr z;
        if (high(x->exprs[0]) == high(y->exprs[0]) || !Combine(Opcode::Or, x->exprs[0], y->exprs[0], z)) return kNone;
        return Intern(z);
    }
    // One of some values and a constant, or one of some constants: added one by one. (A word plus 0 is the word, which
    // is how compilers write a copy; plus bits that it cannot have set, the two put together.)
    Base Plus(const Base& a, const Base& b) {
        const Set *x = Alternatives(a), *y = Alternatives(b);
        if (!x || !y) return kNone;
        const auto constants = [](const Set& s) { return std::all_of(s.exprs.begin(), s.exprs.end(), [](const auto& e) { return e.terms.empty(); }); };
        if (!constants(*y)) std::swap(x, y);
        if (!constants(*y) || x->exprs.size() * y->exprs.size() > kAlternatives) return kNone;
        Set all;
        all.partial = x->partial || y->partial;
        for (const ir::HandleExpr& e : x->exprs)
            for (const ir::HandleExpr& k : y->exprs) {
                ir::HandleExpr z = e;
                u32 bits = e.constant; // that can be set
                for (const ir::HandleExpr::Term& t : e.terms) bits |= t.shift >= 0 ? t.mask << t.shift : t.mask >> -t.shift;
                if (!e.terms.empty() && (bits & k.constant)) return kNone;
                z.constant += k.constant;
                all.exprs.push_back(std::move(z));
            }
        return Intern(std::move(all));
    }
    std::optional<u32> Constant(const Base& b) const {
        if (b.kind != Base::Known || b.slot != kExprSlot || !exprs_[b.offset].terms.empty()) return {};
        return exprs_[b.offset].constant;
    }
    u32 Number(Set&& s) {
        for (u32 i = 0; i < sets_.size(); ++i) if (sets_[i] == s) return i;
        sets_.push_back(std::move(s));
        return static_cast<u32>(sets_.size() - 1);
    }
    Base Intern(Set&& s) {
        std::vector<ir::HandleExpr> once;
        for (ir::HandleExpr& x : s.exprs) if (std::find(once.begin(), once.end(), x) == once.end()) once.push_back(std::move(x));
        if (once.size() == 1 && !s.partial) return Intern(once[0]);
        s.exprs = std::move(once);
        return Base{Base::Known, kSetSlot, Number(std::move(s))};
    }
    // A value that is one of two, by the way the program took.
    Base Join(const Base& a, const Base& b) {
        if (a.kind == Base::Top || a == b) return b;
        if (b.kind == Base::Top) return a;
        const Set *x = Alternatives(a), *y = Alternatives(b);
        if (!x && !y) return kNone;
        Set s = x ? *x : *y;
        if (x && y) {
            for (const ir::HandleExpr& e : y->exprs) if (std::find(s.exprs.begin(), s.exprs.end(), e) == s.exprs.end()) s.exprs.push_back(e);
            s.partial |= y->partial;
        } else s.partial = true;
        if (s.exprs.size() > kAlternatives) return kNone;
        return Intern(std::move(s));
    }
    // The constant in a sum: what tells the words of an element of an array apart. Null: the rest of it is seen to be no multiple of 16.
    std::optional<u32> Added(u32 v, int depth = 0) const {
        const ir::Inst& in = p_.insts[v];
        const auto imm = [&](u32 k) { return p_.insts[in.args[k]].op == Opcode::Imm; };
        if (depth > 16) return {};
        switch (in.op) {
        case Opcode::Imm: return in.imm;
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: return Added(in.args[0], depth + 1);
        case Opcode::IAdd: {
            const auto a = Added(in.args[0], depth + 1), b = Added(in.args[1], depth + 1);
            if (a && b) return *a + *b;
            return {};
        }
        case Opcode::Shl: if (imm(1)) { if (p_.insts[in.args[1]].imm >= 4) return 0; if (const auto a = Added(in.args[0], depth + 1); a) return *a << p_.insts[in.args[1]].imm; } return {};
        case Opcode::IMul: for (u32 k : {0u, 1u}) if (imm(k) && !(p_.insts[in.args[k]].imm & 15)) return 0; return {};
        case Opcode::And: for (u32 k : {0u, 1u}) if (imm(k)) { if (!(p_.insts[in.args[k]].imm & 15)) return 0; if ((p_.insts[in.args[k]].imm & 15) == 15 || (p_.insts[in.args[k]].imm & 0xFFFF) == 0xFFFF) return Added(in.args[1 - k], depth + 1); } return {};
        case Opcode::GetReg:
            if (auto it = source_.find(v); it != source_.end()) return Added(it->second, depth + 1);
            return 0;
        // (what comes from elsewhere is taken for whole elements: the offsets of the two words were found to be 4 apart, and compilers
        // work out the element's place once for both)
        case Opcode::GetCbuf: case Opcode::GlobalLoad: case Opcode::Select: return 0;
        default: return {};
        }
    }
    // What an index comes from, when it is only scaled, masked and offset on its way: two arrays indexed by the same.
    u32 Root(u32 v) const {
        for (int n = 0; n < 32; ++n) {
            const ir::Inst& in = p_.insts[v];
            const auto imm = [&](u32 k) { return p_.insts[in.args[k]].op == Opcode::Imm; };
            if (in.op == Opcode::BitcastToU32 || in.op == Opcode::BitcastToF32) v = in.args[0];
            else if ((in.op == Opcode::Shl || in.op == Opcode::And || in.op == Opcode::IAdd) && imm(1)) v = in.args[0];
            else if ((in.op == Opcode::And || in.op == Opcode::IAdd) && imm(0)) v = in.args[1];
            else if (in.op == Opcode::GetReg) {
                if (auto it = source_.find(v); it != source_.end()) v = it->second;
                else return 0x80000000u | block_of_[v] << 8 | in.imm;
            } else break;
        }
        return v;
    }
    // op of two expressions as one.
    static bool Combine(Opcode op, ir::HandleExpr x, ir::HandleExpr y, ir::HandleExpr& out) {
        if (op == Opcode::Or) {
            const auto indexed = [](const ir::HandleExpr& e) { return std::any_of(e.terms.begin(), e.terms.end(), [](const auto& t) { return t.stride != 0; }); };
            if (indexed(x) && indexed(y)) { // two arrays: element by element, when one index picks both
                if (x.index != y.index) return false;
                x.count = x.count && y.count ? std::min(x.count, y.count) : x.count | y.count;
            } else if (indexed(y)) { x.count = y.count; x.index = y.index; }
            x.terms.insert(x.terms.end(), y.terms.begin(), y.terms.end());
            x.constant |= y.constant;
            if (x.terms.size() > 4) return false;
            out = std::move(x);
            return true;
        }
        if (op == Opcode::And && x.terms.empty()) std::swap(x, y);
        if (!y.terms.empty()) return false; // by a value that is not a constant
        const u32 k = y.constant;
        if (op != Opcode::And && k > 31) return false;
        for (ir::HandleExpr::Term& t : x.terms) { // (word & mask) << shift
            bool ok = true;
            if (op == Opcode::And) t.mask &= t.shift >= 0 ? k >> t.shift : k << -t.shift;
            else if (op == Opcode::Shl) { ok = t.shift >= 0; t.mask &= ~0u >> k; t.shift += static_cast<i32>(k); }
            else {
                ok = t.shift <= 0 || (t.mask << t.shift >> t.shift) == t.mask; // no bits lost on the way up
                t.shift -= static_cast<i32>(k);
            }
            if (!ok || t.shift <= -32 || t.shift >= 32) return false;
        }
        x.constant = op == Opcode::And ? x.constant & k : op == Opcode::Shl ? x.constant << k : x.constant >> k;
        out = std::move(x);
        return true;
    }
    std::vector<ir::HandleExpr> exprs_;
    std::deque<Set> sets_;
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
        const bool store = in.op != Opcode::GlobalLoad;
        if (in.aux) { // a texel of a storage image
            out.images.insert(in.aux - 1);
            if (store) out.written_images.insert(in.aux - 1);
            continue;
        }
        bool agrees = false;
        if (t.Address(in, &agrees); !agrees) // (one of several)
            if (const std::vector<Base> all = t.Addresses(in); !all.empty()) {
                for (const Base& b : all) { out.bases.insert({b.slot, b.offset}); if (store) out.written.insert({b.slot, b.offset}); }
                continue;
            }
        const Base lo = t.Address(in, &agrees), hi = agrees ? Base{Base::Known, lo.slot, lo.offset + 4} : t.Of(in.args[1]);
        if (store && !(lo.kind == Base::Known && hi.kind == Base::Known && hi.slot == lo.slot && hi.offset == lo.offset + 4)) {
            // The low word comes from a pointer's place: that buffer is taken to be the one that is written. (To take every byte of memory for
            // written made whatever reads memory next wait for the card.)
            if (lo.kind == Base::Known && lo.slot < kImageSlot) { out.bases.insert({lo.slot, lo.offset}); out.written.insert({lo.slot, lo.offset}); }
            else out.stores_anywhere = true;
        }
        if (lo.kind != Base::Known) {
            out.unresolved = "a global memory address that is not a constant-buffer base pointer plus offsets (instruction at 0x" +
                             [&] { char b[16]; std::snprintf(b, sizeof b, "%x", in.guest_offset); return std::string(b); }() + "): " + t.Describe(in.args[0]).substr(0, 300) + " | " + t.Describe(in.args[1]).substr(0, 300);
            continue;
        }
        if (!(hi.kind == Base::Known && hi.slot == lo.slot && hi.offset == lo.offset + 4)) {
            out.unresolved = "a global memory address whose high word is not the base pointer's (c[" + std::to_string(lo.slot) + "][0x" +
                             [&] { char b[16]; std::snprintf(b, sizeof b, "%x", lo.offset + 4); return std::string(b); }() + "])";
            continue;
        }
        if (lo.slot >= kImageSlot) {
            out.images.insert(lo.slot - kImageSlot);
            if (store) out.written_images.insert(lo.slot - kImageSlot);
        } else {
            out.bases.insert({lo.slot, lo.offset});
            if (store) out.written.insert({lo.slot, lo.offset});
        }
    }
    return out;
}

std::map<u32, u32> GroupGlobalAccesses(const ir::Program& p, u32 most, std::set<u32>* untraced, std::vector<std::pair<u32, u32>>* bases) {
    std::map<u32, u32> out;
    if (!p.uses_global) return out;
    Tracer t(p);
    t.Solve();
    std::map<std::pair<u32, u32>, u32> groups;
    for (const ir::Block& b : p.blocks)
        for (u32 v : b.code) {
            const ir::Inst& in = p.insts[v];
            if (in.op != Opcode::GlobalLoad && in.op != Opcode::GlobalStore && in.op != Opcode::GlobalAtomic) continue;
            const Base lo = in.aux ? Base{} : t.Address(in);
            const bool table = lo.kind == Base::Known && lo.slot < kDescriptor && lo.slot >= GlobalBases::kTable; // (another buffer each time, perhaps)
            const std::pair<u32, u32> key = in.aux ? std::pair{kImageSlot + in.aux - 1, 0u} : lo.kind == Base::Known && !table ? std::pair{lo.slot, lo.offset} : std::pair{~0u, in.guest_offset};
            if (untraced && !in.aux && lo.kind != Base::Known && t.Addresses(in).empty()) untraced->insert(v);
            const auto [it, fresh] = groups.try_emplace(key, static_cast<u32>(groups.size()));
            out[v] = it->second % most;
            if (bases && fresh && it->second < most) bases->push_back(!in.aux && lo.kind == Base::Known && !table ? key : std::pair{~0u, 0u});
        }
    return out;
}

std::map<u32, std::vector<ir::HandleExpr>> TraceCbufWords(const ir::Program& p, const std::set<u32>& values, std::map<u32, std::string>& others) {
    std::map<u32, std::vector<ir::HandleExpr>> out;
    if (values.empty()) return out;
    Tracer t(p, true);
    t.Solve();
    for (u32 v : values) {
        const auto* s = t.Alternatives(t.Of(v));
        if (s && std::any_of(s->exprs.begin(), s->exprs.end(), [](const auto& x) { return !x.terms.empty(); })) out[v] = s->exprs;
        else others[v] = t.Describe(v).substr(0, 400) + t.Leaves(v);
    }
    return out;
}

} // namespace nexus::gpu::shader
