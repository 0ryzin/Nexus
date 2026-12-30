// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler IR optimisation passes. Every pass preserves the guest-visible behaviour: the
// State at each GuestInst boundary that can be observed (faults, fallbacks, exits) is unchanged, and
// memory operations keep their order.
#include <vector>

#include "jit/ir.h"

namespace nexus::jit {

namespace {
u64 MaskOf(Ty t) { return t == Ty::I32 ? 0xFFFFFFFFull : t == Ty::I16 ? 0xFFFF : t == Ty::I8 ? 0xFF : t == Ty::I1 ? 1 : ~0ull; }
unsigned Bits(Ty t) { return t == Ty::I32 ? 32 : 64; }
i64 SExtTo(u64 v, unsigned from) { const u64 m = 1ull << (from - 1); v &= (from == 64 ? ~0ull : (1ull << from) - 1); return static_cast<i64>((v ^ m) - m); }

void Rewrite(Inst& x, const std::vector<u32>& repl) {
    x.a = repl[x.a];
    x.b = repl[x.b];
    x.c = repl[x.c];
}

// Value of a pure op on constant operands. Returns false if it cannot or should not fold.
bool Eval(const Inst& x, u64 a, u64 b, u64& r) {
    const u64 m = MaskOf(x.ty);
    const unsigned bits = Bits(x.ty);
    switch (x.op) {
    case Opc::Add: r = (a + b) & m; return true;
    case Opc::Sub: r = (a - b) & m; return true;
    case Opc::And: r = a & b & m; return true;
    case Opc::Or: r = (a | b) & m; return true;
    case Opc::Xor: r = (a ^ b) & m; return true;
    case Opc::AndNot: r = a & ~b & m; return true;
    case Opc::Not: r = ~a & m; return true;
    case Opc::Neg: r = (0 - a) & m; return true;
    case Opc::Mul: r = (a * b) & m; return true;
    case Opc::Shl: r = (a << (b % bits)) & m; return true;
    case Opc::Lshr: r = (a & m) >> (b % bits); return true;
    case Opc::Ashr: r = static_cast<u64>(SExtTo(a, bits) >> (b % bits)) & m; return true;
    case Opc::Ror: { const unsigned s = static_cast<unsigned>(b % bits); a &= m; r = s ? ((a >> s) | (a << (bits - s))) & m : a; return true; }
    case Opc::SExt8: r = static_cast<u64>(SExtTo(a, 8)) & m; return true;
    case Opc::SExt16: r = static_cast<u64>(SExtTo(a, 16)) & m; return true;
    case Opc::SExt32: r = static_cast<u64>(SExtTo(a, 32)) & m; return true;
    case Opc::ZExt8: r = a & 0xFF; return true;
    case Opc::ZExt16: r = a & 0xFFFF; return true;
    case Opc::ZExt32: r = a & 0xFFFFFFFF; return true;
    case Opc::CondHolds: r = (kCondTable[x.aux & 15] >> (a & 15)) & 1; return true;
    default: return false;
    }
}
} // namespace

void FoldConstants(Block& blk) {
    auto& code = blk.code;
    std::vector<u32> repl(code.size());
    for (u32 i = 0; i < code.size(); ++i) {
        repl[i] = i;
        Inst& x = code[i];
        Rewrite(x, repl);
        const bool ca = x.a < i && code[x.a].op == Opc::Const, cb = x.b < i && code[x.b].op == Opc::Const;
        u64 r;
        const bool unary = x.op == Opc::Not || x.op == Opc::Neg || x.op == Opc::CondHolds ||
                           (x.op >= Opc::SExt8 && x.op <= Opc::ZExt32);
        if (x.op == Opc::Select && x.a < i && code[x.a].op == Opc::Const) { repl[i] = code[x.a].imm ? x.b : x.c; continue; }
        if ((unary && ca) || (!unary && ca && cb)) {
            if (Eval(x, code[x.a].imm, unary ? 0 : code[x.b].imm, r)) { x.op = Opc::Const; x.imm = r; x.a = x.b = x.c = 0; continue; }
        }
        // identities that return an operand of the same type unchanged
        auto same_type = [&](u32 v) { return code[v].ty == x.ty; };
        if (cb && code[x.b].imm == 0 && same_type(x.a) &&
            (x.op == Opc::Add || x.op == Opc::Sub || x.op == Opc::Or || x.op == Opc::Xor || x.op == Opc::Shl ||
             x.op == Opc::Lshr || x.op == Opc::Ashr || x.op == Opc::Ror || x.op == Opc::AndNot)) {
            repl[i] = x.a;
        } else if (cb && (code[x.b].imm & MaskOf(x.ty)) == MaskOf(x.ty) && x.op == Opc::And && same_type(x.a)) {
            repl[i] = x.a;
        }
    }
}

void RemoveRedundantState(Block& blk) {
    auto& code = blk.code;
    std::vector<u32> repl(code.size());
    i64 known_x[31], known_nzcv = -1;
    for (auto& k : known_x) k = -1;
    // a part that may be passed over: what was known before it and still holds is known after it
    struct { bool open = false, interp = false; i64 x[31], nzcv; } before;
    for (u32 i = 0; i < code.size(); ++i) {
        repl[i] = i;
        Inst& x = code[i];
        Rewrite(x, repl);
        switch (x.op) {
        case Opc::GetX:
            if (known_x[x.aux] >= 0 && code[known_x[x.aux]].ty == x.ty) repl[i] = static_cast<u32>(known_x[x.aux]);
            else known_x[x.aux] = i;
            break;
        case Opc::SetX:
            known_x[x.aux] = code[x.a].ty == Ty::I64 ? static_cast<i64>(x.a) : -1;
            break;
        case Opc::GetNZCV:
            if (known_nzcv >= 0) repl[i] = static_cast<u32>(known_nzcv);
            else known_nzcv = i;
            break;
        case Opc::SetNZCV: known_nzcv = x.a; break;
        case Opc::Interp: case Opc::Atomic: // the interpreter may change any register or flag
            for (auto& k : known_x) k = -1;
            known_nzcv = -1;
            break;
        case Opc::SkipUnless: case Opc::InterpIf:
            if (!before.open) { before = {}; before.open = true; for (int r = 0; r < 31; ++r) before.x[r] = known_x[r]; before.nzcv = known_nzcv; }
            before.interp |= x.op == Opc::InterpIf;
            break;
        case Opc::SkipEnd:
            for (int r = 0; r < 31; ++r) if (before.interp || known_x[r] != before.x[r]) known_x[r] = -1;
            if (before.interp || known_nzcv != before.nzcv) known_nzcv = -1;
            before.open = false;
            break;
        default: break;
        }
    }
    // A SetX / SetNZCV overwritten later with no possible exit in between is dead (no fault, fallback
    // or exit can observe it). The start of the instruction after a store is such an exit: the block
    // leaves there when the store changed translated code.
    std::vector<bool> dead(code.size(), false);
    i64 last_set_x[31], last_set_nzcv = -1, last_set_it = -1;
    bool stored = false;
    for (auto& k : last_set_x) k = -1;
    for (u32 i = 0; i < code.size(); ++i) {
        const Inst& x = code[i];
        if (x.op == Opc::SetX) { if (last_set_x[x.aux] >= 0) dead[last_set_x[x.aux]] = true; last_set_x[x.aux] = i; }
        else if (x.op == Opc::SetNZCV) { if (last_set_nzcv >= 0) dead[last_set_nzcv] = true; last_set_nzcv = i; }
        else if (x.op == Opc::SetField && x.aux == kFieldIt) { if (last_set_it >= 0) dead[last_set_it] = true; last_set_it = i; } // (never read here)
        else if (x.op == Opc::GetX) last_set_x[x.aux] = -1;  // the stored value is read: keep it
        else if (x.op == Opc::GetNZCV) last_set_nzcv = -1;
        // (SimdIn: its instruction may run on the interpreter, which reads the register from the State; for AArch32 also
        // the flags and CPSR.IT)
        else if (MayStop(x.op) || x.op == Opc::SimdIn || x.op == Opc::SkipUnless || x.op == Opc::InterpIf || x.op == Opc::SkipEnd || (blk.aarch32 && (x.op == Opc::Simd || x.op == Opc::SimdOut)) || x.op == Opc::Exit || (x.op == Opc::GuestInst && stored)) {
            stored = WritesMemory(x.op) || (stored && x.op != Opc::GuestInst);
            for (auto& k : last_set_x) k = -1;
            last_set_nzcv = last_set_it = -1;
        }
    }
    for (u32 i = 0; i < code.size(); ++i)
        if (dead[i]) { code[i].op = Opc::Const; code[i].ty = Ty::I64; code[i].imm = 0; code[i].a = code[i].b = code[i].c = 0; }
}

void EliminateDeadCode(Block& blk) {
    auto& code = blk.code;
    std::vector<bool> live(code.size(), false);
    for (u32 i = static_cast<u32>(code.size()); i-- > 0;) {
        const Inst& x = code[i];
        if (HasSideEffects(x.op)) live[i] = true;
        if (!live[i]) continue;
        // mark operands (unused operand fields are 0, which is harmless to mark)
        live[x.a] = live[x.a] || x.a < i;
        live[x.b] = live[x.b] || x.b < i;
        live[x.c] = live[x.c] || x.c < i;
    }
    // compact, renumbering operands
    std::vector<u32> map(code.size(), 0);
    std::vector<Inst> out;
    out.reserve(code.size());
    for (u32 i = 0; i < code.size(); ++i) {
        if (!live[i]) continue;
        Inst x = code[i];
        x.a = map[x.a]; x.b = map[x.b]; x.c = map[x.c];
        map[i] = static_cast<u32>(out.size());
        out.push_back(x);
    }
    code.swap(out);
}

} // namespace nexus::jit
