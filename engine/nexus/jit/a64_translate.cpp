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
    SimdSupport simd = nullptr;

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
    void LoadV(u32 addr, unsigned r) { Inst x{Opc::LoadV}; x.aux = static_cast<u8>(r); x.a = addr; b.Emit(x); }
    void StoreV(u32 addr, unsigned r) { Inst x{Opc::StoreV}; x.aux = static_cast<u8>(r); x.a = addr; b.Emit(x); }
    void MoveV(unsigned r, unsigned from) { Inst x{Opc::MoveV}; x.aux = static_cast<u8>(r); x.imm = from; b.Emit(x); }
    void Fence(u8 kind) { Inst x{Opc::Fence}; x.aux = kind; b.Emit(x); }
    u32 LoadPair(u32 addr, unsigned log2, u32& second) {
        Inst x{Opc::LoadPair, Ty::I64}; x.aux = static_cast<u8>(log2); x.a = addr; const u32 v = b.Emit(x);
        second = b.Emit(Inst{Opc::Second, Ty::I64});
        return v;
    }
    void StorePair(u32 addr, unsigned log2, u32 v, u32 second) { Inst x{Opc::StorePair}; x.aux = static_cast<u8>(log2); x.a = addr; x.b = v; x.c = second; b.Emit(x); }
    void Store(u32 addr, unsigned log2, u32 v) { Inst x{Opc::Store}; x.aux = static_cast<u8>(log2); x.a = addr; x.b = v; b.Emit(x); }
};

enum class Result { Continue, EndBlock, Fallback };

// LD1-LD4, ST1-ST4, LD1R-LD4R and their single-element forms. 8- and 16-bit structures are only taken where whole
// registers can be separated (LD2, LD4).
Result TranslateStructures(Tr& t, const cpu::Inst& i) {
    const bool q = i.raw >> 30 & 1;
    const unsigned reg_bytes = q ? 16 : 8, es = i.size, count = i.opc, members = i.n ? 0 : i.imms;
    const u32 bytes = i.n ? count << es : count * reg_bytes;
    if (!i.n && members > 1 && es < 2 && (!i.load || members == 3)) return Result::Fallback;
    if (!i.n && members > 1 && es == 3 && !q) return Result::Fallback; // (reserved)
    const u32 base = t.XSP(i.rn);
    const bool several = i.n ? count > 1 : count > 1 || members > 1;
    if (several) { // the interpreter takes what crosses a page: a fault leaves nothing half done
        t.b.decoded.push_back(i);
        const u32 cross = t.Cond(8, t.Nzcv(t.Op2(Opc::SubF, Ty::I64, t.Op2(Opc::And, Ty::I64, base, t.C(0xFFF)), t.C(0x1000 - bytes))));
        Inst x{Opc::InterpIf}; x.a = cross; x.imm = t.b.decoded.size(); t.b.Emit(x);
    }
    const auto at = [&](u32 off) { return off ? t.Op2(Opc::Add, Ty::I64, base, t.C(off)) : base; };
    const auto reg = [&](unsigned j) { return (i.rd + j) & 31; };
    const auto set_half = [&](unsigned r, unsigned half, u32 v) { Inst y{Opc::SetV}; y.aux = static_cast<u8>(r); y.a = v; y.imm = half; t.b.Emit(y); };
    const auto set_word = [&](unsigned r, unsigned k, u32 v) { Inst y{Opc::SetS}; y.aux = static_cast<u8>(4 * r + k); y.a = v; t.b.Emit(y); };
    const auto word = [&](unsigned r, unsigned k) { Inst y{Opc::GetS, Ty::I32}; y.aux = static_cast<u8>(4 * r + k); return t.b.Emit(y); };
    const auto low = [&](u32 v) { return t.Op1(Opc::ZExt32, Ty::I32, v); };
    if (i.n) {
        for (unsigned j = 0; j < count; ++j) {
            const unsigned r = reg(j), lane = i.amount, half = lane << es >> 3, shift = (lane << es & 7) * 8;
            const u32 a = at(j << es);
            const u64 mask = es == 3 ? ~u64{0} : (u64{1} << (8u << es)) - 1;
            if (!i.load) { t.Store(a, es, es == 2 ? word(r, lane) : shift ? t.Op2(Opc::Lshr, Ty::I64, t.GetV(r, half), t.C(shift)) : t.GetV(r, half)); continue; }
            const u32 v = t.Load(a, es);
            if (i.sub) { // to all lanes
                const u32 all = es == 3 ? v : t.Op2(Opc::Mul, Ty::I64, v, t.C(~u64{0} / mask));
                set_half(r, 0, all);
                set_half(r, 1, q ? all : t.C(0));
            } else if (es == 3) set_half(r, lane, v);
            else if (es == 2) set_word(r, lane, low(v));
            else set_half(r, half, t.Op2(Opc::Or, Ty::I64, t.Op2(Opc::And, Ty::I64, t.GetV(r, half), t.C(~(mask << shift))), shift ? t.Op2(Opc::Shl, Ty::I64, v, t.C(shift)) : v));
        }
    } else if (members == 1 || (i.load && es < 2)) {
        for (unsigned j = 0; j < count; ++j) {
            if (q) { if (i.load) t.LoadV(at(16 * j), reg(j)); else t.StoreV(at(16 * j), reg(j)); }
            else if (i.load) t.SetV(reg(j), t.Load(at(8 * j), 3));
            else t.Store(at(8 * j), 3, t.GetV(reg(j), 0));
        }
        if (members > 1) { // separate them: the even and the odd elements of two registers, and for four once more
            const auto unzip = [&](unsigned a, unsigned c) {
                SimdForm f;
                f.inst = cpu::Decode(0x0E001800u | u32{q} << 30 | es << 22 | reg(c) << 16 | reg(a) << 5 | reg(a)); // UZP1
                f.extra = SimdForm::Both;
                t.b.forms.push_back(f);
                Inst x{Opc::Simd}; x.aux = 2; x.imm = t.b.forms.size(); t.b.Emit(x);
            };
            unzip(0, 1);
            if (members == 4) { // 0: 0 2 4 .. of the first half, 1: 1 3 5 ..; 2 and 3 likewise of the second
                unzip(2, 3);
                unzip(0, 2);
                unzip(1, 3);
                // now 0: member 0, 2: member 2, 1: member 1, 3: member 3
            }
        }
    } else if (es == 3) {
        for (unsigned k = 0; k < 2; ++k) for (unsigned j = 0; j < members; ++j) {
            const u32 a = at(8 * (k * members + j));
            if (i.load) set_half(reg(j), k, t.Load(a, 3)); else t.Store(a, 3, t.GetV(reg(j), k));
        }
    } else { // words, two at a time
        const unsigned lanes = reg_bytes / 4, n = lanes * members;
        for (unsigned k = 0; k < n; k += 2) {
            const unsigned r0 = reg(k % members), l0 = k / members, r1 = reg((k + 1) % members), l1 = (k + 1) / members;
            if (i.load) { const u32 v = t.Load(at(4 * k), 3); set_word(r0, l0, low(v)); set_word(r1, l1, low(t.Op2(Opc::Lshr, Ty::I64, v, t.C(32)))); }
            else { const u32 lo = word(r0, l0), hi = word(r1, l1); t.Store(at(4 * k), 3, t.Op2(Opc::Or, Ty::I64, t.Op1(Opc::ZExt32, Ty::I64, lo), t.Op2(Opc::Shl, Ty::I64, t.Op1(Opc::ZExt32, Ty::I64, hi), t.C(32)))); }
        }
        if (i.load && !q) for (unsigned j = 0; j < members; ++j) set_half(reg(j), 1, t.C(0));
    }
    if (i.index == cpu::Index::PostIndex) t.SetSP(i.rn, t.Op2(Opc::Add, Ty::I64, base, i.rm == 31 ? t.C(bytes) : t.X(i.rm)));
    if (several) t.b.Emit(Inst{Opc::SkipEnd});
    return Result::Continue;
}

constexpr u32 SysReg(u32 op0, u32 op1, u32 crn, u32 crm, u32 op2) { return op0 << 14 | op1 << 11 | crn << 7 | crm << 3 | op2; }
constexpr u32 kTpidrEl0 = SysReg(3, 3, 13, 0, 2), kTpidrroEl0 = SysReg(3, 3, 13, 0, 3);

// FMOV (immediate): the value of the 8-bit constant.
u64 FpImm(unsigned ftype, u32 b) {
    const u64 sign = b >> 7, b6 = b >> 6 & 1, low = b & 63;
    if (ftype == 1) return sign << 63 | (b6 ^ 1) << 62 | (b6 ? 255ull : 0ull) << 54 | low << 48;
    return sign << 31 | (b6 ^ 1) << 30 | (b6 ? 31ull : 0ull) << 25 | low << 19;
}

// Floating-point and SIMD instructions: moves in the IR itself, the rest by the back end when it takes them.
Result TranslateSimd(Tr& t, const cpu::Inst& i) {
    const bool dbl = i.ftype == 1, scalar_fp = i.ftype <= 1;
    auto low = [&](unsigned r) { const u32 v = t.GetV(r, 0); return dbl ? v : t.Op1(Opc::ZExt32, Ty::I64, v); };
    if (scalar_fp || i.ftype == 2) switch (i.op) {
    case Op::FpImm: if (!scalar_fp) break; t.SetV(i.rd, t.C(FpImm(i.ftype, static_cast<u32>(i.imm)))); return Result::Continue;
    case Op::FpData1: if (scalar_fp && i.opc == 0) { t.SetV(i.rd, low(i.rn)); return Result::Continue; } break;
    case Op::FpCondSel: {
        if (!scalar_fp) break;
        const u32 holds = t.Cond(i.cond, t.GetNZCV());
        t.SetV(i.rd, t.Op3(Opc::Select, Ty::I64, holds, low(i.rn), low(i.rm)));
        return Result::Continue;
    }
    case Op::FpConv: {
        const unsigned rmode = i.opc >> 3, opcode = i.opc & 7;
        if (i.sub || (opcode != 6 && opcode != 7)) break;
        if (i.ftype == 2) { // FMOV with Vn.D[1]
            if (opcode == 6) t.SetX(i.rd, t.GetV(i.rn, 1));
            else { Inst y{Opc::SetV}; y.aux = i.rd; y.a = t.X(i.rn); y.imm = 1; t.b.Emit(y); }
            return Result::Continue;
        }
        if (rmode) break;
        if (opcode == 6) { const u32 v = low(i.rn); t.SetX(i.rd, i.sf ? v : t.Op1(Opc::ZExt32, Ty::I64, v)); }
        else { const u32 v = t.X(i.rn); t.SetV(i.rd, dbl ? v : t.Op1(Opc::ZExt32, Ty::I64, v)); }
        return Result::Continue;
    }
    default: break;
    }
    if (i.op == Op::FpCondCmp && scalar_fp) { // FCCMP, FCCMPE: the comparison is only made when the condition holds
        const cpu::Inst cmp = cpu::Decode(0x1E202000u | i.ftype << 22 | i.rm << 16 | i.rn << 5 | (i.raw & 16));
        if (!t.simd || t.simd(cmp) != SimdKind::Flags) return Result::Fallback;
        const u32 holds = t.Cond(i.cond, t.GetNZCV());
        t.SetNZCV(t.C(i.raw & 15, Ty::I8));
        Inst s{Opc::SkipUnless}; s.a = holds; t.b.Emit(s);
        t.b.decoded.push_back(cmp);
        Inst x{Opc::SimdOut, Ty::I8}; x.aux = 1; x.imm = t.b.decoded.size();
        t.SetNZCV(t.b.Emit(x));
        t.b.Emit(Inst{Opc::SkipEnd});
        return Result::Continue;
    }
    if (i.op == Op::Simd && (i.vclass == cpu::VClass::Copy || i.vclass == cpu::VClass::ScalarCopy)) { // one element to a register
        const u32 w = i.raw, imm5 = w >> 16 & 31, imm4 = w >> 11 & 15;
        const bool scalar = i.vclass == cpu::VClass::ScalarCopy, mov = !scalar && !(w >> 29 & 1) && (imm4 == 5 || imm4 == 7);
        if (scalar || mov) {
            const unsigned es = static_cast<unsigned>(__builtin_ctz(imm5)), byte = (imm5 >> (es + 1)) << es;
            u32 v = t.GetV(i.rn, byte >> 3);
            if (byte & 7) v = t.Op2(Opc::Lshr, Ty::I64, v, t.C(8 * (byte & 7)));
            static const Opc sx[3] = {Opc::SExt8, Opc::SExt16, Opc::SExt32}, zx[3] = {Opc::ZExt8, Opc::ZExt16, Opc::ZExt32};
            if (es < 3) v = t.Op1((mov && imm4 == 5 ? sx : zx)[es], Ty::I64, v);
            if (scalar) t.SetV(i.rd, v);
            else t.SetX(i.rd, w >> 30 & 1 ? v : t.Op1(Opc::ZExt32, Ty::I64, v));
            return Result::Continue;
        }
    }
    const SimdKind kind = t.simd ? t.simd(i) : SimdKind::None;
    if (kind == SimdKind::None || (kind == SimdKind::Out && i.rd == 31)) return Result::Fallback;
    t.b.decoded.push_back(i);
    Inst x{kind == SimdKind::Plain ? Opc::Simd : kind == SimdKind::In ? Opc::SimdIn : Opc::SimdOut};
    x.imm = t.b.decoded.size(); // 1 + index, as for Interp
    if (kind == SimdKind::In) x.a = t.X(i.rn);
    if (kind == SimdKind::Out || kind == SimdKind::Flags) { x.ty = kind == SimdKind::Out ? Ty::I64 : Ty::I8; x.aux = kind == SimdKind::Flags; }
    const u32 v = t.b.Emit(x);
    if (kind == SimdKind::Out) t.SetX(i.rd, v);
    if (kind == SimdKind::Flags) t.SetNZCV(v);
    return Result::Continue;
}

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
    case Op::DataProc1: {
        const unsigned bits = sf ? 64 : 32;
        const u64 m = sf ? ~0ull : 0xFFFFFFFFull;
        const u32 v = t.Narrow(t.X(i.rn), sf);
        // swaps neighbouring groups of `n` bits (k: the lower group of each pair)
        auto swap = [&](u32 x, unsigned n, u64 k) {
            return t.Op2(Opc::Or, ty, t.Op2(Opc::Shl, ty, t.Op2(Opc::And, ty, x, t.C(k & m, ty)), t.C(n, ty)), t.Op2(Opc::And, ty, t.Op2(Opc::Lshr, ty, x, t.C(n, ty)), t.C(k & m, ty)));
        };
        u32 r;
        switch (i.opc) {
        case 0: r = t.Op1(Opc::ByteSwap, ty, swap(swap(swap(v, 1, 0x5555555555555555ull), 2, 0x3333333333333333ull), 4, 0x0F0F0F0F0F0F0F0Full)); break; // RBIT
        case 1: r = swap(v, 8, 0x00FF00FF00FF00FFull); break; // REV16
        case 2: r = t.Op1(Opc::ByteSwap, ty, v); if (sf) r = t.Op2(Opc::Ror, ty, r, t.C(32, ty)); break; // REV32
        case 3: r = t.Op1(Opc::ByteSwap, ty, v); break;
        case 4: r = t.Op1(Opc::Clz, ty, v); break;
        default: r = t.Op2(Opc::Sub, ty, t.Op1(Opc::Clz, ty, t.Op2(Opc::Xor, ty, v, t.Op2(Opc::Ashr, ty, v, t.C(1, ty)))), t.C(1, ty)); break; // CLS
        }
        (void)bits;
        t.SetX(i.rd, r);
        return Result::Continue;
    }
    case Op::Mrs: {
        const u32 reg = static_cast<u32>(i.imm);
        if (reg != kTpidrEl0 && reg != kTpidrroEl0) return Result::Fallback;
        Inst x{Opc::GetSpecial, Ty::I64};
        x.aux = reg == kTpidrroEl0;
        t.SetX(i.rd, t.b.Emit(x));
        return Result::Continue;
    }
    case Op::LoadStoreExcl: {
        if (i.sub) return Result::Fallback; // pairs
        const bool acquire_release = i.raw >> 15 & 1; // LDAR, LDAXR, STLR, STLXR
        const u32 addr = t.XSP(i.rn);
        if (i.load) {
            const u32 v = t.Load(addr, i.size);
            if (!(i.opc & 4)) { Inst x{Opc::SetExcl}; x.a = addr; x.b = v; x.aux = static_cast<u8>(1u << i.size); t.b.Emit(x); }
            t.SetX(i.rd, v);
            if (acquire_release) t.Fence(kFenceLoads);
            return Result::Continue;
        }
        if (i.opc & 4) { // STLR: after everything before it, and before a later LDAR
            t.Fence(kFenceWeak);
            t.Store(addr, i.size, t.X(i.rd));
            t.Fence(kFenceFull);
            return Result::Continue;
        }
        Inst h{Opc::ExclHolds, Ty::I1}; h.a = addr; h.aux = static_cast<u8>(1u << i.size);
        const u32 ok = t.b.Emit(h);
        if (acquire_release) t.Fence(kFenceWeak);
        Inst s{Opc::StoreExcl, Ty::I64}; s.aux = i.size; s.a = addr; s.b = t.X(i.rd); s.c = ok;
        const u32 stored = t.b.Emit(s);
        t.b.Emit(Inst{Opc::ClearExcl});
        t.SetX(i.rm, t.Op2(Opc::Xor, Ty::I64, stored, t.C(1)));
        if (acquire_release) t.Fence(kFenceWeak);
        return Result::Continue;
    }
    case Op::Atomic: case Op::CompareSwap: { // (the least and the largest, and pairs: by the interpreter)
        if (i.op == Op::CompareSwap ? i.sub : i.opc >= 4 && i.opc <= 7) return Result::Fallback;
        Inst x{Opc::Atomic};
        x.a = t.XSP(i.rn);
        if (i.op == Op::CompareSwap) { x.b = t.X(i.rd); x.c = t.X(i.rm); }
        else { x.b = x.c = t.X(i.rm); if (i.opc == 1) x.b = t.Op1(Opc::Not, Ty::I64, x.b); }
        t.b.decoded.push_back(i);
        x.imm = t.b.decoded.size();
        t.b.Emit(x);
        return Result::Continue;
    }
    case Op::VecLdSt: return t.simd ? TranslateStructures(t, i) : Result::Fallback;
    case Op::ClearExcl: t.b.Emit(Inst{Opc::ClearExcl}); return Result::Continue;
    case Op::FpImm: case Op::FpData1: case Op::FpCompare: case Op::FpCondCmp: case Op::FpCondSel: case Op::FpData2: case Op::FpData3: case Op::FpConv: case Op::Simd:
        return TranslateSimd(t, i);
    case Op::DataProc2: {
        if (i.opc >= 16) { // CRC32, CRC32C
            if (!t.simd) return Result::Fallback; // (the ARM64 back end has none; without AVX2 the interpreter is as good)
            Inst c{Opc::Crc32, Ty::I32};
            c.a = t.Narrow(t.X(i.rn), false);
            c.b = t.X(i.rm);
            c.aux = static_cast<u8>(i.opc - 16);
            t.SetX(i.rd, t.Op1(Opc::ZExt32, Ty::I64, t.b.Emit(c)));
            return Result::Continue;
        }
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
    case Op::Hint: return Result::Continue;
    case Op::Barrier: {
        const u32 op = i.raw >> 5 & 7, domain = i.raw >> 8 & 3; // DSB 4, DMB 5, ISB 6
        if (op == 6) { t.SetPC(t.C(t.pc + 4)); t.Exit(); return Result::EndBlock; } // what follows is fetched again
        t.Fence(domain == 1 ? kFenceLoads : domain == 2 ? kFenceStores : kFenceFull);
        return Result::Continue;
    }
    case Op::LoadLiteral: {
        if (i.vec) {
            const u32 at = t.C(t.pc + static_cast<u64>(i.imm));
            if (i.size > 3) { t.LoadV(at, i.rd); return Result::Continue; }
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
    case Op::Sys: { // imm = op1:CRn:CRm:op2; the cache operations are op1 3, CRn 7, op2 1
        const u32 crm = static_cast<u32>(i.imm) >> 3 & 15;
        if ((static_cast<u32>(i.imm) & ~(15u << 3)) != (3u << 11 | 7u << 7 | 1)) return Result::Fallback;
        if (crm == 10 || crm == 11 || crm == 14) return Result::Continue; // DC CVAC, CVAU, CIVAC: memory is coherent
        if (crm != 4) return Result::Fallback;
        const u32 block = t.Op2(Opc::And, Ty::I64, t.X(i.rd), t.C(~u64{63})), zero = t.C(0); // DC ZVA: what large memsets are made of
        for (u64 at = 0; at < 64; at += 16) t.StorePair(at ? t.Op2(Opc::Add, Ty::I64, block, t.C(at)) : block, 3, zero, zero);
        return Result::Continue;
    }
    case Op::LoadStorePair: {
        const unsigned bytes = 1u << i.size;
        const u32 base = t.XSP(i.rn);
        const u32 addr = i.index == Index::PostIndex ? base : t.Op2(Opc::Add, Ty::I64, base, t.C(static_cast<u64>(i.imm)));
        if (i.vec && i.size > 3) { // Q pair: two accesses of 16 bytes; both loads before either register
            const u32 addr2 = t.Op2(Opc::Add, Ty::I64, addr, t.C(bytes));
            if (i.load) { t.LoadV(addr, 32); t.LoadV(addr2, 33); t.MoveV(i.rd, 32); t.MoveV(i.rt2, 33); }
            else { t.StoreV(addr, i.rd); t.StoreV(addr2, i.rt2); }
        } else if (i.vec) { // S or D pair
            if (i.load) {
                u32 c;
                const u32 a = t.LoadPair(addr, i.size, c);
                t.SetV(i.rd, a);
                t.SetV(i.rt2, c);
            } else {
                const u32 a = t.GetV(i.rd, 0), c = t.GetV(i.rt2, 0);
                t.StorePair(addr, i.size, a, c);
            }
        } else if (i.load) {
            u32 c, a = t.LoadPair(addr, i.size, c);
            if (i.sign_extend) { a = t.Op1(Opc::SExt32, Ty::I64, a); c = t.Op1(Opc::SExt32, Ty::I64, c); }
            t.SetX(i.rd, a);
            t.SetX(i.rt2, c);
        } else {
            const u32 a = t.X(i.rd), c = t.X(i.rt2); // both read before either store, as the interpreter does
            t.StorePair(addr, i.size, a, c);
        }
        if (i.index != Index::Offset) t.SetSP(i.rn, t.Op2(Opc::Add, Ty::I64, base, t.C(static_cast<u64>(i.imm))));
        return Result::Continue;
    }
    case Op::LoadStoreImm:
    case Op::LoadStoreReg: {
        if (i.ordered && !i.load) t.Fence(kFenceWeak); // STLUR: like STLR above
        const u32 base = t.XSP(i.rn);
        u32 addr;
        if (i.op == Op::LoadStoreReg) addr = t.Op2(Opc::Add, Ty::I64, base, t.Extend(t.X(i.rm), i.shift == 3 ? 3 : i.shift, i.amount, true));
        else addr = i.index == Index::PostIndex ? base : t.Op2(Opc::Add, Ty::I64, base, t.C(static_cast<u64>(i.imm)));
        if (i.vec && i.size > 3) {
            if (i.load) t.LoadV(addr, i.rd); else t.StoreV(addr, i.rd);
        } else if (i.vec) {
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
        if (i.ordered) t.Fence(i.load ? kFenceLoads : kFenceFull);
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
    Tr t{b, pc, opt.simd};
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
        const Result r = opt.interp_only || (i.a78c && !opt.a78c) ? Result::Fallback : TranslateOne(t, i);
        if (r == Result::EndBlock) return b;
        if (r == Result::Fallback) {
            b.decoded.push_back(i);
            Inst f{Opc::Interp};
            f.imm = b.decoded.size(); // 1 + index
            b.Emit(f);
            ++b.interp_fallbacks;
            if (EndsBlockWhenInterpreted(i.op) || (i.a78c && !opt.a78c)) {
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
