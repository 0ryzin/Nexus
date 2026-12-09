// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: AArch64 front end (see a64_translate.h). The semantics mirror cpu/a64_interp.cpp
// case by case; any difference is a bug that the differential tests (tools/jit_check.cpp) look for.
#include "jit/a64_translate.h"

#include "cpu/a64_decode.h"

namespace nexus::jit {

namespace {
using cpu::Op;
using cpu::Index;

struct Tr {
    Block& b;
    u64 pc;

    u32 C(u64 v, Ty t = Ty::I64) { Inst x{Opc::Const, t}; x.imm = v; return b.Emit(x); }
    u32 Op1(Opc o, Ty t, u32 a) { Inst x{o, t}; x.a = a; return b.Emit(x); }
    u32 Op2(Opc o, Ty t, u32 a, u32 c) { Inst x{o, t}; x.a = a; x.b = c; return b.Emit(x); }
    u32 Op3(Opc o, Ty t, u32 a, u32 c, u32 d) { Inst x{o, t}; x.a = a; x.b = c; x.c = d; return b.Emit(x); }
    static Ty W(bool sf) { return sf ? Ty::I64 : Ty::I32; }
    // an operand of width sf: 32-bit operands are the low word
    u32 Narrow(u32 v, bool sf) { return sf ? v : Op1(Opc::ZExt32, Ty::I32, v); }
    u32 X(unsigned r) { if (r == 31) return C(0); Inst x{Opc::GetX, Ty::I64}; x.aux = static_cast<u8>(r); return b.Emit(x); }
    u32 XSP(unsigned r) { if (r == 31) return b.Emit(Inst{Opc::GetSP, Ty::I64}); return X(r); }
    void SetX(unsigned r, u32 v) { if (r == 31) return; Inst x{Opc::SetX}; x.aux = static_cast<u8>(r); x.a = v; b.Emit(x); }
    void SetSP(unsigned r, u32 v) { if (r != 31) { SetX(r, v); return; } Inst x{Opc::SetSP}; x.a = v; b.Emit(x); }
    void SetNZCV(u32 v) { Inst x{Opc::SetNZCV}; x.a = v; b.Emit(x); }
    u32 GetNZCV() { return b.Emit(Inst{Opc::GetNZCV, Ty::I8}); }
    u32 Nzcv(u32 v) { return Op1(Opc::Nzcv, Ty::I8, v); }
    u32 Cond(unsigned cond, u32 nzcv) { Inst x{Opc::CondHolds, Ty::I1}; x.aux = static_cast<u8>(cond); x.a = nzcv; return b.Emit(x); }
    void SetPC(u32 v) { Inst x{Opc::SetPC}; x.a = v; b.Emit(x); }
    void Exit() { b.Emit(Inst{Opc::Exit}); }

    u32 Shift(u32 v, unsigned type, unsigned amount, bool sf) {
        const unsigned bits = sf ? 64 : 32;
        amount %= bits;
        v = Narrow(v, sf);
        if (amount == 0) return v;
        static const Opc ops[4] = {Opc::Shl, Opc::Lshr, Opc::Ashr, Opc::Ror};
        return Op2(ops[type & 3], W(sf), v, C(amount, W(sf)));
    }
    u32 Extend(u32 v, unsigned option, unsigned shift, bool sf) { // in I64, then narrowed
        switch (option) {
        case 0: v = Op1(Opc::ZExt8, Ty::I64, v); break;
        case 1: v = Op1(Opc::ZExt16, Ty::I64, v); break;
        case 2: v = Op1(Opc::ZExt32, Ty::I64, v); break;
        case 4: v = Op1(Opc::SExt8, Ty::I64, v); break;
        case 5: v = Op1(Opc::SExt16, Ty::I64, v); break;
        case 6: v = Op1(Opc::SExt32, Ty::I64, v); break;
        default: break;
        }
        if (shift) v = Op2(Opc::Shl, Ty::I64, v, C(shift));
        return Narrow(v, sf);
    }
    // AddWithCarry(a, b or ~b, ...) with optional flags; a and b already narrowed
    u32 AddSub(u32 a, u32 bb, bool sub, bool sf, bool flags) {
        if (!flags) return Op2(sub ? Opc::Sub : Opc::Add, W(sf), a, bb);
        const u32 r = Op2(sub ? Opc::SubF : Opc::AddF, W(sf), a, bb);
        SetNZCV(Nzcv(r));
        return r;
    }
    u32 GetV(unsigned r, unsigned half) { Inst x{Opc::GetV, Ty::I64}; x.aux = static_cast<u8>(r); x.imm = half; return b.Emit(x); }
    void SetV(unsigned r, u32 lo) { // a scalar SIMD&FP load: the value, upper bits of the register cleared
        Inst x{Opc::SetV}; x.aux = static_cast<u8>(r); x.a = lo; x.imm = 0; b.Emit(x);
        Inst y{Opc::SetV}; y.aux = static_cast<u8>(r); y.a = C(0); y.imm = 1; b.Emit(y);
    }
    u32 Load(u32 addr, unsigned log2) { Inst x{Opc::Load, Ty::I64}; x.aux = static_cast<u8>(log2); x.a = addr; return b.Emit(x); }
    void Store(u32 addr, unsigned log2, u32 v) { Inst x{Opc::Store}; x.aux = static_cast<u8>(log2); x.a = addr; x.b = v; b.Emit(x); }
};

enum class Result { Continue, EndBlock, Fallback };

// Translates one instruction. Fallback: the caller emits Interp. EndBlock: a branch was emitted.
Result TranslateOne(Tr& t, const cpu::Inst& i) {
    const bool sf = i.sf;
    const Ty ty = Tr::W(sf);
    switch (i.op) {
    case Op::PcRel: {
        const u64 base = i.opc ? (t.pc & ~0xFFFull) : t.pc;
        t.SetX(i.rd, t.C(base + static_cast<u64>(i.imm)));
        return Result::Continue;
    }
    case Op::AddSubImm: {
        const u32 a = t.Narrow(t.XSP(i.rn), sf);
        const u32 r = t.AddSub(a, t.C(static_cast<u64>(i.imm) & (sf ? ~0ull : 0xFFFFFFFFull), ty), i.sub, sf, i.set_flags);
        if (i.set_flags) t.SetX(i.rd, r); else t.SetSP(i.rd, r);
        return Result::Continue;
    }
    case Op::LogicalImm: {
        const u32 a = t.Narrow(t.X(i.rn), sf);
        const u32 m = t.C(i.wmask & (sf ? ~0ull : 0xFFFFFFFFull), ty);
        const u32 r = t.Op2(i.opc == 1 ? Opc::Or : (i.opc == 2 ? Opc::Xor : Opc::And), ty, a, m);
        if (i.opc == 3) { t.SetNZCV(t.Nzcv(t.Op1(Opc::LogicF, ty, r))); t.SetX(i.rd, r); }
        else t.SetSP(i.rd, r);
        return Result::Continue;
    }
    case Op::MoveWide: {
        const u64 imm = static_cast<u64>(i.imm) << i.amount;
        const u64 m = sf ? ~0ull : 0xFFFFFFFFull;
        if (i.opc == 0) t.SetX(i.rd, t.C(~imm & m));
        else if (i.opc == 2) t.SetX(i.rd, t.C(imm & m));
        else {
            const u32 old = t.Narrow(t.X(i.rd), sf);
            const u32 r = t.Op2(Opc::Or, ty, t.Op2(Opc::And, ty, old, t.C(~(0xFFFFull << i.amount) & m, ty)), t.C(imm & m, ty));
            t.SetX(i.rd, r);
        }
        return Result::Continue;
    }
    case Op::Bitfield: {
        const unsigned bits = sf ? 64 : 32;
        const u64 m = sf ? ~0ull : 0xFFFFFFFFull;
        const u32 src = t.Narrow(t.X(i.rn), sf);
        const u32 rot = (i.amount % bits) ? t.Op2(Opc::Ror, ty, src, t.C(i.amount % bits, ty)) : src;
        u32 bot = t.Op2(Opc::And, ty, rot, t.C(i.wmask & m, ty));
        u32 dst = 0;
        if (i.opc == 1) {
            dst = t.Narrow(t.X(i.rd), sf);
            bot = t.Op2(Opc::Or, ty, t.Op2(Opc::And, ty, dst, t.C(~i.wmask & m, ty)), bot);
        }
        u32 r;
        const u32 tm = t.C(i.tmask & m, ty), ntm = t.C(~i.tmask & m, ty);
        if (i.opc == 0) { // SBFM: top = replicated bit imms of src
            const u32 top = t.Op2(Opc::Ashr, ty, t.Op2(Opc::Shl, ty, src, t.C(bits - 1 - i.imms, ty)), t.C(bits - 1, ty));
            r = t.Op2(Opc::Or, ty, t.Op2(Opc::And, ty, top, ntm), t.Op2(Opc::And, ty, bot, tm));
        } else if (i.opc == 1) {
            r = t.Op2(Opc::Or, ty, t.Op2(Opc::And, ty, dst, ntm), t.Op2(Opc::And, ty, bot, tm));
        } else {
            r = t.Op2(Opc::And, ty, bot, tm);
        }
        t.SetX(i.rd, r);
        return Result::Continue;
    }
    case Op::Extract: {
        const unsigned bits = sf ? 64 : 32;
        const u32 hi = t.Narrow(t.X(i.rn), sf), lo = t.Narrow(t.X(i.rm), sf);
        u32 r = lo;
        if (i.imms) r = t.Op2(Opc::Or, ty, t.Op2(Opc::Lshr, ty, lo, t.C(i.imms, ty)), t.Op2(Opc::Shl, ty, hi, t.C(bits - i.imms, ty)));
        t.SetX(i.rd, r);
        return Result::Continue;
    }
    case Op::LogicalShift: {
        const u32 a = t.Narrow(t.X(i.rn), sf);
        u32 bb = t.Shift(t.X(i.rm), i.shift, i.amount, sf);
        if (i.n) bb = t.Op1(Opc::Not, ty, bb);
        const u32 r = t.Op2(i.opc == 1 ? Opc::Or : (i.opc == 2 ? Opc::Xor : Opc::And), ty, a, bb);
        if (i.opc == 3) t.SetNZCV(t.Nzcv(t.Op1(Opc::LogicF, ty, r)));
        t.SetX(i.rd, r);
        return Result::Continue;
    }
    case Op::AddSubShift: {
        const u32 a = t.Narrow(t.X(i.rn), sf);
        const u32 bb = t.Shift(t.X(i.rm), i.shift, i.amount, sf);
        t.SetX(i.rd, t.AddSub(a, bb, i.sub, sf, i.set_flags));
        return Result::Continue;
    }
    case Op::AddSubExt: {
        const u32 a = t.Narrow(t.XSP(i.rn), sf);
        const u32 bb = t.Extend(t.X(i.rm), i.shift, i.amount, sf);
        const u32 r = t.AddSub(a, bb, i.sub, sf, i.set_flags);
        if (i.set_flags) t.SetX(i.rd, r); else t.SetSP(i.rd, r);
        return Result::Continue;
    }
    case Op::AddSubCarry: {
        const u32 a = t.Narrow(t.X(i.rn), sf), bb = t.Narrow(t.X(i.rm), sf);
        const u32 carry = t.Cond(2 /* CS */, t.GetNZCV());
        const u32 r = t.Op3(i.sub ? Opc::SbcF : Opc::AdcF, ty, a, bb, carry);
        if (i.set_flags) t.SetNZCV(t.Nzcv(r));
        t.SetX(i.rd, r);
        return Result::Continue;
    }
    case Op::CondCompare: {
        const u32 a = t.Narrow(t.X(i.rn), sf);
        const u32 bb = i.n ? t.C(i.rm, ty) : t.Narrow(t.X(i.rm), sf);
        const u32 f = t.Nzcv(t.Op2(i.sub ? Opc::SubF : Opc::AddF, ty, a, bb));
        const u32 holds = t.Cond(i.cond, t.GetNZCV());
        t.SetNZCV(t.Op3(Opc::Select, Ty::I8, holds, f, t.C(i.opc & 15, Ty::I8)));
        return Result::Continue;
    }
    case Op::CondSelect: {
        const u32 holds = t.Cond(i.cond, t.GetNZCV());
        const u32 a = t.Narrow(t.X(i.rn), sf);
        u32 bb = t.Narrow(t.X(i.rm), sf);
        if (i.opc == 1) bb = t.Op2(Opc::Add, ty, bb, t.C(1, ty));
        else if (i.opc == 2) bb = t.Op1(Opc::Not, ty, bb);
        else if (i.opc == 3) bb = t.Op1(Opc::Neg, ty, bb);
        t.SetX(i.rd, t.Op3(Opc::Select, ty, holds, a, bb));
        return Result::Continue;
    }
    case Op::DataProc2: {
        if (i.opc >= 16) return Result::Fallback; // CRC32
        const unsigned bits = sf ? 64 : 32;
        const u32 a = t.Narrow(t.X(i.rn), sf), bb = t.Narrow(t.X(i.rm), sf);
        u32 r;
        switch (i.opc) {
        case 2: r = t.Op2(Opc::UDiv, ty, a, bb); break;
        case 3: r = t.Op2(Opc::SDiv, ty, a, bb); break;
        default: {
            static const Opc ops[4] = {Opc::Shl, Opc::Lshr, Opc::Ashr, Opc::Ror};
            r = t.Op2(ops[(i.opc - 8) & 3], ty, a, t.Op2(Opc::And, ty, bb, t.C(bits - 1, ty)));
            break;
        }
        }
        t.SetX(i.rd, r);
        return Result::Continue;
    }
    case Op::DataProc3: {
        const u32 a = t.X(i.rn), bb = t.X(i.rm);
        u32 r;
        switch (i.opc) {
        case 0: {
            const u32 p = t.Op2(Opc::Mul, ty, t.Narrow(a, sf), t.Narrow(bb, sf));
            r = t.Op2(i.sub ? Opc::Sub : Opc::Add, ty, t.Narrow(t.X(i.ra), sf), p);
            break;
        }
        case 1: case 5: {
            const Opc ext = i.opc == 1 ? Opc::SExt32 : Opc::ZExt32;
            const u32 p = t.Op2(Opc::Mul, Ty::I64, t.Op1(ext, Ty::I64, a), t.Op1(ext, Ty::I64, bb));
            r = t.Op2(i.sub ? Opc::Sub : Opc::Add, Ty::I64, t.X(i.ra), p);
            break;
        }
        case 2: r = t.Op2(Opc::SMulHi, Ty::I64, a, bb); break;
        default: r = t.Op2(Opc::UMulHi, Ty::I64, a, bb); break;
        }
        t.SetX(i.rd, sf ? r : t.Narrow(r, false));
        return Result::Continue;
    }
    case Op::Branch:
        if (i.opc) t.SetX(30, t.C(t.pc + 4));
        t.SetPC(t.C(t.pc + static_cast<u64>(i.imm)));
        t.Exit();
        return Result::EndBlock;
    case Op::BranchCond: {
        const u32 holds = t.Cond(i.cond, t.GetNZCV());
        t.SetPC(t.Op3(Opc::Select, Ty::I64, holds, t.C(t.pc + static_cast<u64>(i.imm)), t.C(t.pc + 4)));
        t.Exit();
        return Result::EndBlock;
    }
    case Op::CompareBranch: {
        const u32 v = t.Narrow(t.X(i.rd), sf);
        const u32 z = t.Nzcv(t.Op1(Opc::LogicF, ty, v));
        const u32 taken = t.Cond(i.opc == 1 ? 1 /* NE */ : 0 /* EQ */, z);
        t.SetPC(t.Op3(Opc::Select, Ty::I64, taken, t.C(t.pc + static_cast<u64>(i.imm)), t.C(t.pc + 4)));
        t.Exit();
        return Result::EndBlock;
    }
    case Op::TestBranch: {
        const u32 bit = t.Op2(Opc::And, Ty::I64, t.X(i.rd), t.C(1ull << i.amount));
        const u32 z = t.Nzcv(t.Op1(Opc::LogicF, Ty::I64, bit));
        const u32 taken = t.Cond(i.opc == 1 ? 1 : 0, z);
        t.SetPC(t.Op3(Opc::Select, Ty::I64, taken, t.C(t.pc + static_cast<u64>(i.imm)), t.C(t.pc + 4)));
        t.Exit();
        return Result::EndBlock;
    }
    case Op::BranchReg: {
        const u32 target = t.X(i.rn);
        if (i.opc == 1) t.SetX(30, t.C(t.pc + 4));
        t.SetPC(target);
        t.Exit();
        return Result::EndBlock;
    }
    case Op::Hint:
    case Op::Barrier: return Result::Continue;
    case Op::LoadLiteral: {
        if (i.vec) {
            if (i.size > 3) return Result::Fallback; // Q: one 16-byte access (all-or-nothing)
            t.SetV(i.rd, t.Load(t.C(t.pc + static_cast<u64>(i.imm)), i.size));
            return Result::Continue;
        }
        if (i.opc == 3) return Result::Continue; // PRFM (literal)
        const u32 addr = t.C(t.pc + static_cast<u64>(i.imm));
        const u32 v = t.Load(addr, i.opc == 1 ? 3 : 2);
        if (i.opc == 2) t.SetX(i.rd, t.Op1(Opc::SExt32, Ty::I64, v));
        else t.SetX(i.rd, v);
        return Result::Continue;
    }
    case Op::LoadStorePair: {
        if (i.vec && i.size > 3) return Result::Fallback;
        const unsigned bytes = 1u << i.size;
        const u32 base = t.XSP(i.rn);
        const u32 addr = i.index == Index::PostIndex ? base : t.Op2(Opc::Add, Ty::I64, base, t.C(static_cast<u64>(i.imm)));
        const u32 addr2 = t.Op2(Opc::Add, Ty::I64, addr, t.C(bytes));
        if (i.vec) { // S or D pair
            if (i.load) {
                const u32 a = t.Load(addr, i.size), c = t.Load(addr2, i.size);
                t.SetV(i.rd, a);
                t.SetV(i.rt2, c);
            } else {
                const u32 a = t.GetV(i.rd, 0), c = t.GetV(i.rt2, 0);
                t.Store(addr, i.size, a);
                t.Store(addr2, i.size, c);
            }
        } else if (i.load) {
            u32 a = t.Load(addr, i.size), c = t.Load(addr2, i.size);
            if (i.sign_extend) { a = t.Op1(Opc::SExt32, Ty::I64, a); c = t.Op1(Opc::SExt32, Ty::I64, c); }
            t.SetX(i.rd, a);
            t.SetX(i.rt2, c);
        } else {
            const u32 a = t.X(i.rd), c = t.X(i.rt2); // both read before either store, as the interpreter does
            t.Store(addr, i.size, a);
            t.Store(addr2, i.size, c);
        }
        if (i.index != Index::Offset) t.SetSP(i.rn, t.Op2(Opc::Add, Ty::I64, base, t.C(static_cast<u64>(i.imm))));
        return Result::Continue;
    }
    case Op::LoadStoreImm:
    case Op::LoadStoreReg: {
        if (i.vec && i.size > 3) return Result::Fallback;
        const unsigned bytes = 1u << i.size;
        const u32 base = t.XSP(i.rn);
        u32 addr;
        if (i.op == Op::LoadStoreReg) addr = t.Op2(Opc::Add, Ty::I64, base, t.Extend(t.X(i.rm), i.shift == 3 ? 3 : i.shift, i.amount, true));
        else addr = i.index == Index::PostIndex ? base : t.Op2(Opc::Add, Ty::I64, base, t.C(static_cast<u64>(i.imm)));
        if (i.vec) {
            if (i.load) t.SetV(i.rd, t.Load(addr, i.size));
            else t.Store(addr, i.size, t.GetV(i.rd, 0));
        } else if (i.load) {
            u32 v = t.Load(addr, i.size);
            if (i.sign_extend) {
                static const Opc sx[3] = {Opc::SExt8, Opc::SExt16, Opc::SExt32};
                v = t.Op1(sx[i.size], Ty::I64, v);
                if (!i.to_64) v = t.Op1(Opc::ZExt32, Ty::I64, v);
            }
            t.SetX(i.rd, v);
        } else {
            t.Store(addr, i.size, t.X(i.rd));
        }
        (void)bytes;
        if (i.op == Op::LoadStoreImm && i.index != Index::Offset) t.SetSP(i.rn, t.Op2(Opc::Add, Ty::I64, base, t.C(static_cast<u64>(i.imm))));
        return Result::Continue;
    }
    default: return Result::Fallback;
    }
}

// Interpreter fallbacks after which the block must end: they halt, or change the PC or the
// translation environment in ways the block cannot follow.
bool EndsBlockWhenInterpreted(Op op) {
    switch (op) {
    case Op::Undefined: case Op::Unsupported: case Op::Svc: case Op::Brk: case Op::Sys: case Op::Msr:
    case Op::Branch: case Op::BranchCond: case Op::CompareBranch: case Op::TestBranch: case Op::BranchReg: return true;
    default: return false;
    }
}
} // namespace

Block TranslateA64(GuestMemory& mem, u64 pc, const TranslateOptions& opt) {
    Block b;
    b.pc = pc;
    Tr t{b, pc};
    const u64 page_end = (pc | 0xFFF) + 1;
    if (pc + 4 > page_end || (pc & 3)) { // straddles a page or is misaligned: one interpreted instruction
        Inst g{Opc::GuestInst}; g.imm = pc; g.aux = 0; b.Emit(g);
        b.Emit(Inst{Opc::Interp});
        b.interp_fallbacks = 1;
        b.guest_insts = 1;
        b.Emit(Inst{Opc::Exit});
        return b;
    }
    for (u32 n = 0; n < opt.max_insts && t.pc + 4 <= page_end; ++n) {
        u32 word = 0;
        // An unaligned PC (only reachable through BR/RET to a misaligned address) or a failed fetch:
        // the first instruction is left to the interpreter, which reports what the hardware model says.
        if ((t.pc & 3) || mem.ReadValue(t.pc, word, Access::Execute) != MemFault::None) {
            if (n == 0) { // let the interpreter report the fetch fault
                Inst g{Opc::GuestInst}; g.imm = t.pc; g.aux = 0; b.Emit(g);
                b.Emit(Inst{Opc::Interp});
                ++b.interp_fallbacks;
                b.guest_insts = 1;
                t.SetPC(t.C(t.pc)); // not reached when the fetch faults; keeps the block well formed
                t.Exit();
                return b;
            }
            break;
        }
        const cpu::Inst i = cpu::Decode(word);
        Inst g{Opc::GuestInst};
        g.imm = t.pc;
        g.aux = static_cast<u8>(n);
        b.Emit(g);
        b.guest_insts = n + 1;
        const Result r = opt.interp_only ? Result::Fallback : TranslateOne(t, i);
        if (r == Result::EndBlock) return b;
        if (r == Result::Fallback) {
            b.decoded.push_back(i);
            Inst f{Opc::Interp};
            f.imm = b.decoded.size(); // 1 + index
            b.Emit(f);
            ++b.interp_fallbacks;
            if (EndsBlockWhenInterpreted(i.op)) {
                // the interpreter has set the PC; the block just leaves
                b.Emit(Inst{Opc::Exit});
                return b;
            }
        }
        t.pc += 4;
    }
    t.SetPC(t.C(t.pc));
    t.Exit();
    return b;
}

} // namespace nexus::jit
