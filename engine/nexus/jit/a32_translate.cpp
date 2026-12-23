// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: AArch32 front end (see a32_translate.h). Original NEXUS code written from the
// Arm Architecture Reference Manual (ARMv7-A/R A8 and ARMv8-A AArch32 encodings); any difference from
// cpu/a32_interp.cpp / a32_thumb.cpp is a bug that tools/jit_check.cpp (--a32, --t32) looks for.
#include "jit/a32_translate.h"

#include "cpu/a32_interp.h"
#include "jit/a32_tr.h"

namespace nexus::jit {

namespace {
using namespace a32;

// ------------------------------------------------------------------ A32
// Multiply and multiply accumulate (A5.2.5)
Result TranslateMultiply(Tr& t, u32 w) {
    const unsigned op = Bits(w, 23, 21), rd = Bits(w, 19, 16), ra = Bits(w, 15, 12), rm = Bits(w, 11, 8), rn = Bits(w, 3, 0);
    const bool S = B(w, 20);
    if (op < 2 || op == 3) { // MUL, MLA, MLS
        u32 p = t.Op2(Opc::Mul, t.R(rn), t.R(rm));
        if (op) p = t.Op2(op == 3 ? Opc::Sub : Opc::Add, op == 3 ? t.R(ra) : p, op == 3 ? p : t.R(ra));
        t.W(rd, p);
        if (S) t.SetNZKeepCV(p);
        return Result::Continue;
    }
    const Opc ext = op >= 6 ? Opc::SExt32 : Opc::ZExt32;
    u32 r = t.Op2(Opc::Mul, t.Op1(ext, t.R(rn), Ty::I64), t.Op1(ext, t.R(rm), Ty::I64), Ty::I64);
    if (op == 2) r = t.Op2(Opc::Add, t.Op2(Opc::Add, r, t.Wide(t.R(rd)), Ty::I64), t.Wide(t.R(ra)), Ty::I64); // UMAAL
    else if (op & 1) r = t.Op2(Opc::Add, r, t.Pair(t.R(ra), t.R(rd)), Ty::I64);
    t.W(ra, t.Low(r));
    t.W(rd, t.High(r));
    if (S) t.SetNZKeepCV(r, Ty::I64);
    return Result::Continue;
}

// Halfword multiplies (A5.2.7)
Result TranslateHalfMultiply(Tr& t, u32 w) {
    const unsigned op = Bits(w, 22, 21), rd = Bits(w, 19, 16), ra = Bits(w, 15, 12), rm = Bits(w, 11, 8), rn = Bits(w, 3, 0);
    const bool x = B(w, 5), y = B(w, 6);
    const auto half = [&](unsigned r, bool top) { const u32 v = t.R(r); return t.Op1(Opc::SExt16, top ? t.Op2(Opc::Lshr, v, t.C(16)) : v, Ty::I64); };
    const auto sum = [&](u32 r) { t.W(rd, t.Low(r)); t.OrQ(t.NonZero(t.Op2(Opc::Xor, r, t.Op1(Opc::SExt32, r, Ty::I64), Ty::I64), Ty::I64)); };
    const auto wide = [&](unsigned r) { return t.Op1(Opc::SExt32, t.R(r), Ty::I64); };
    const auto mul = [&](u32 a, u32 c) { return t.Op2(Opc::Mul, a, c, Ty::I64); };
    switch (op) {
    case 0: t.When(); sum(t.Op2(Opc::Add, mul(half(rn, x), half(rm, y)), wide(ra), Ty::I64)); return Result::Continue; // SMLAxy
    case 1: { // SMLAWy, SMULWy
        if (!x) t.When();
        u32 p = mul(wide(rn), half(rm, y));
        if (!x) p = t.Op2(Opc::Add, p, t.Op2(Opc::Shl, wide(ra), t.C(16), Ty::I64), Ty::I64);
        p = t.Op2(Opc::Ashr, p, t.C(16), Ty::I64);
        if (x) t.W(rd, t.Low(p)); else sum(p);
        return Result::Continue;
    }
    case 2: { // SMLALxy
        const u32 r = t.Op2(Opc::Add, mul(half(rn, x), half(rm, y)), t.Pair(t.R(ra), t.R(rd)), Ty::I64);
        t.W(ra, t.Low(r));
        t.W(rd, t.High(r));
        return Result::Continue;
    }
    default: t.W(rd, t.Low(mul(half(rn, x), half(rm, y)))); return Result::Continue; // SMULxy
    }
}

// Media instructions (A5.4)
Result TranslateMedia(Tr& t, u32 w) {
    const unsigned op1 = Bits(w, 24, 20), op2 = Bits(w, 7, 5), rd = Bits(w, 15, 12), rd16 = Bits(w, 19, 16), rm = Bits(w, 3, 0);
    if ((op1 >> 3) == 1) {
        const unsigned o = op1 & 7, rn = rd16;
        if (o == 0 && !(op2 & 1)) { // PKHBT, PKHTB
            const bool tb = B(w, 6);
            u32 c;
            const u32 sh = t.ShiftImm(t.R(rm), tb ? 2 : 0, Bits(w, 11, 7), c), n = t.R(rn);
            t.W(rd, t.Op2(Opc::Or, t.Op2(Opc::And, tb ? n : sh, t.C(0xFFFF0000u)), t.Op1(Opc::ZExt16, tb ? sh : n)));
            return Result::Continue;
        }
        if ((o & 2) && !(op2 & 1)) { // SSAT, USAT
            const bool u = o >= 6;
            const unsigned bits = Bits(w, 20, 16);
            const u32 hi = u ? (1u << bits) - 1 : (1u << bits) - 1, lo = u ? 0 : ~hi; // (SSAT's field is one less than its width)
            t.When();
            u32 c;
            const u32 v = t.ShiftImm(t.R(rm), B(w, 6) ? 2 : 0, Bits(w, 11, 7), c);
            u32 r = t.Op3(Opc::Select, t.Compare(12, v, t.C(hi)), t.C(hi), v);
            r = t.Op3(Opc::Select, t.Compare(11, v, t.C(lo)), t.C(lo), r);
            t.W(rd, r);
            t.OrQ(t.Compare(1, r, v));
            return Result::Continue;
        }
        if (op2 == 3) { // extend, and add
            const unsigned rot = 8 * Bits(w, 11, 10);
            const u32 m = t.R(rm), v = rot ? t.Op2(Opc::Ror, m, t.C(rot)) : m;
            u32 r;
            if (o == 0 || o == 4) { // both halves
                const u32 top = t.Op2(Opc::Lshr, v, t.C(16));
                const Opc e = o ? Opc::ZExt8 : Opc::SExt8;
                u32 a = t.Op1(e, v), c = t.Op1(e, top);
                if (rn != 15) { const u32 n = t.R(rn); a = t.Op2(Opc::Add, a, n); c = t.Op2(Opc::Add, c, t.Op2(Opc::Lshr, n, t.C(16))); }
                r = t.Op2(Opc::Or, t.Op1(Opc::ZExt16, a), t.Op2(Opc::Shl, c, t.C(16)));
            } else {
                static const Opc e[8] = {Opc::Not, Opc::Not, Opc::SExt8, Opc::SExt16, Opc::Not, Opc::Not, Opc::ZExt8, Opc::ZExt16};
                r = t.Op1(e[o], v);
                if (rn != 15) r = t.Op2(Opc::Add, r, t.R(rn));
            }
            t.W(rd, r);
            return Result::Continue;
        }
        if ((o == 3 || o == 7) && (op2 == 1 || op2 == 5)) { // REV, REV16, RBIT, REVSH
            const u32 v = t.R(rm);
            const auto swap = [&](u32 x, unsigned n, u32 mask) { // neighbouring groups of n bits
                return t.Op2(Opc::Or, t.Op2(Opc::And, t.Op2(Opc::Lshr, x, t.C(n)), t.C(mask)), t.Op2(Opc::Shl, t.Op2(Opc::And, x, t.C(mask)), t.C(n)));
            };
            if (o == 3) t.W(rd, op2 == 1 ? t.Op1(Opc::ByteSwap, v) : t.Op2(Opc::Ror, t.Op1(Opc::ByteSwap, v), t.C(16)));
            else if (op2 == 5) t.W(rd, t.Op1(Opc::SExt16, t.Op2(Opc::Lshr, t.Op1(Opc::ByteSwap, v), t.C(16))));
            else t.W(rd, swap(swap(swap(t.Op1(Opc::ByteSwap, v), 4, 0x0F0F0F0F), 2, 0x33333333), 1, 0x55555555));
            return Result::Continue;
        }
        return Result::Fallback;
    }
    if ((op1 >> 3) == 2) { // signed multiplies, division
        const unsigned o = op1 & 7, ra = rd, rb = Bits(w, 11, 8), rn = rm;
        if ((o == 1 || o == 3) && op2 == 0) { t.W(rd16, t.Op2(o == 3 ? Opc::UDiv : Opc::SDiv, t.R(rn), t.R(rb))); return Result::Continue; }
        const auto wide = [&](u32 v, Opc e) { return t.Op1(e, v, Ty::I64); };
        if (o == 5) { // SMMUL, SMMLA, SMMLS
            const bool sub = op2 >= 6;
            u32 r = t.Op2(Opc::Mul, wide(t.R(rn), Opc::SExt32), wide(t.R(rb), Opc::SExt32), Ty::I64);
            if (ra != 15) { const u32 acc = t.Op2(Opc::Shl, t.Wide(t.R(ra)), t.C(32), Ty::I64); r = sub ? t.Op2(Opc::Sub, acc, r, Ty::I64) : t.Op2(Opc::Add, acc, r, Ty::I64); }
            if (B(w, 5)) r = t.Op2(Opc::Add, r, t.C(0x80000000u, Ty::I64), Ty::I64);
            t.W(rd16, t.High(r));
            return Result::Continue;
        }
        if (o != 0 && o != 4) return Result::Fallback;
        // SMLAD, SMUAD, SMLSD, SMUSD, SMLALD, SMLSLD
        if (o == 0) t.When();
        const u32 n = t.R(rn), m0 = t.R(rb), m = B(w, 5) ? t.Op2(Opc::Ror, m0, t.C(16)) : m0;
        const auto top = [&](u32 v) { return wide(t.Op2(Opc::Lshr, v, t.C(16)), Opc::SExt16); };
        const u32 p1 = t.Op2(Opc::Mul, wide(n, Opc::SExt16), wide(m, Opc::SExt16), Ty::I64), p2 = t.Op2(Opc::Mul, top(n), top(m), Ty::I64);
        u32 r = t.Op2(op2 >= 2 ? Opc::Sub : Opc::Add, p1, p2, Ty::I64);
        if (o == 4) {
            r = t.Op2(Opc::Add, r, t.Pair(t.R(ra), t.R(rd16)), Ty::I64);
            t.W(ra, t.Low(r));
            t.W(rd16, t.High(r));
            return Result::Continue;
        }
        if (ra != 15) r = t.Op2(Opc::Add, r, wide(t.R(ra), Opc::SExt32), Ty::I64);
        t.W(rd16, t.Low(r));
        t.OrQ(t.NonZero(t.Op2(Opc::Xor, r, wide(r, Opc::SExt32), Ty::I64), Ty::I64));
        return Result::Continue;
    }
    const unsigned lsb = Bits(w, 11, 7), top = Bits(w, 20, 16);
    if (((op1 & 0x1E) == 0x1A || (op1 & 0x1E) == 0x1E) && (op2 & 3) == 2) { t.BitfieldExtract(!B(w, 22), rd, rm, lsb, top + 1); return Result::Continue; }
    if ((op1 & 0x1E) == 0x1C && (op2 & 3) == 0) { // BFC, BFI
        const u32 mask = ((2u << (top - lsb)) - 1) << lsb;
        const u32 kept = t.Op2(Opc::And, t.R(rd), t.C(~mask));
        t.W(rd, rm == 15 ? kept : t.Op2(Opc::Or, kept, t.Op2(Opc::And, lsb ? t.Op2(Opc::Shl, t.R(rm), t.C(lsb)) : t.R(rm), t.C(mask))));
        return Result::Continue;
    }
    return Result::Fallback;
}

// BX, BXJ, BLX to a register's address
Result TranslateBx(Tr& t, unsigned rm, bool link) {
    t.BeginBranch();
    const u32 target = t.R(rm);
    t.CheckTarget(target);
    if (link) t.W(14, t.C(t.thumb ? t.Next() | 1 : t.Next()));
    t.BranchTo(target, true);
    return Result::EndBlock;
}

// Barriers and CLREX: op as in bits 7..4
Result TranslateBarrier(Tr& t, unsigned op) {
    if (op == 1) t.b.Emit(Inst{Opc::ClearExcl});
    else if (op == 6) { t.Finish(); t.SetPC(t.C(t.Next(), Ty::I64)); t.Exit(); return Result::EndBlock; } // ISB: what follows is fetched again
    else { Inst x{Opc::Fence}; x.aux = kFenceFull; t.b.Emit(x); }
    return Result::Continue;
}

// MRC of the thread ID registers; the rest of CP15, VFP and Advanced SIMD transfers
Result TranslateCoproc(Tr& t, u32 w) {
    if ((Bits(w, 11, 8) & 0xE) == 0xA && Bits(w, 27, 24) != 15) return TranslateVfp(t, w);
    if ((w & 0x0FFF0FDFu) == 0x0E1D0F50u) { // MRC p15, 0, Rt, c13, c0, 2 or 3
        Inst x{Opc::GetSpecial, Ty::I64};
        x.aux = B(w, 5);
        t.W(Bits(w, 15, 12), t.Low(t.b.Emit(x)));
        return Result::Continue;
    }
    return Result::Fallback;
}

Result TranslateUnconditional(Tr& t, u32 w) {
    if ((w & 0xFFFFFF00u) == 0xF57FF000u) return TranslateBarrier(t, Bits(w, 7, 4));
    if ((w >> 26) == 0x3D && Bits(w, 24, 24) + Bits(w, 22, 22) && (Bits(w, 21, 20) == 1) && (Bits(w, 15, 12) == 15)) return Result::Continue; // PLD, PLDW, PLI
    if ((w >> 25) == 0x7D) { // BLX (immediate)
        t.W(14, t.C(t.Next()));
        t.BranchTo(t.C((t.pc + 8 + (SignExtend(Bits(w, 23, 0), 24) << 2) + (Bits(w, 24, 24) << 1)) | 1), true);
        return Result::EndBlock;
    }
    if ((w >> 25) == 0x79) return TranslateNeon(t, w);
    if ((w >> 24) == 0xF4 && !B(w, 20)) return TranslateNeonLdSt(t, w);
    if ((w >> 24) == 0xFE) return TranslateVfp(t, w);
    return Result::Fallback;
}

Result TranslateArm(Tr& t, u32 w) {
    const u32 cond = w >> 28;
    if (cond == 15) return TranslateUnconditional(t, w);
    const unsigned op1 = Bits(w, 27, 25);
    const bool conditional = cond != 14;
    auto guard = [&] { if (conditional) t.cond = t.CondHolds(cond, t.Flags()); };
    switch (op1) {
    case 0: {
        const unsigned dop1 = Bits(w, 24, 20);
        const unsigned dop2 = Bits(w, 7, 4);
        guard();
        if (dop2 == 9) {
            if (!(dop1 & 0x10)) return TranslateMultiply(t, w);
            static const unsigned log2[4] = {2, 3, 0, 1};
            const unsigned kind = Bits(w, 9, 8), rd = Bits(w, 15, 12), sz = log2[Bits(w, 22, 21)];
            const bool L = B(w, 20);
            t.Exclusive(L, kind ? kind - 1 : 0, sz, Bits(w, 19, 16), 0, L ? rd : Bits(w, 3, 0), (L ? rd : Bits(w, 3, 0)) + 1, rd);
            return Result::Continue;
        }
        if (B(w, 4) == 0 && (dop1 & 0x19) != 0x10) { // data processing, register with immediate shift
            const unsigned op = Bits(w, 24, 21), rn = Bits(w, 19, 16), rd = Bits(w, 15, 12), rm = Bits(w, 3, 0);
            u32 carry;
            const u32 v = t.ShiftImm(t.R(rm), Bits(w, 6, 5), Bits(w, 11, 7), carry);
            t.DataOp(op, B(w, 20), rn, rd, v, carry);
            return rd == 15 && !(op >= TST && op <= CMN) ? Result::EndBlock : Result::Continue;
        }
        if ((dop2 & 9) == 1 && (dop1 & 0x19) != 0x10) { // data processing, register shifted by a register
            u32 carry;
            const u32 v = t.ShiftReg(t.R(Bits(w, 3, 0)), Bits(w, 6, 5), t.R(Bits(w, 11, 8)), carry);
            t.DataOp(Bits(w, 24, 21), B(w, 20), Bits(w, 19, 16), Bits(w, 15, 12), v, carry);
            return Result::Continue;
        }
        if ((dop1 & 0x19) == 0x10 && (dop2 & 9) == 8) return TranslateHalfMultiply(t, w);
        if ((dop1 & 0x19) == 0x10 && dop2 < 4) {
            if (dop1 == 0x12 && dop2) return TranslateBx(t, Bits(w, 3, 0), dop2 == 3);
            if (dop1 == 0x16 && dop2 == 1) { t.W(Bits(w, 15, 12), t.Op1(Opc::Clz, t.R(Bits(w, 3, 0)))); return Result::Continue; }
            return Result::Fallback;
        }
        // extra loads/stores: LDRH/STRH/LDRSB/LDRSH, LDRD/STRD (the unprivileged forms are the same here)
        if (B(w, 7) && B(w, 4) && Bits(w, 6, 5) != 0) {
            const bool L = B(w, 20);
            const unsigned op2 = Bits(w, 6, 5); // 1: STRH/LDRH; 2: LDRD/LDRSB; 3: STRD/LDRSH
            const unsigned rn = Bits(w, 19, 16), rt = Bits(w, 15, 12);
            const bool P = B(w, 24), U = B(w, 23), I = B(w, 22), Wb = B(w, 21);
            const u32 off = I ? t.C((Bits(w, 11, 8) << 4) | Bits(w, 3, 0)) : t.R(Bits(w, 3, 0));
            if (!L && op2 != 1) { t.Dual(op2 == 2, rn, rt, rt + 1, off, U, P, !P || Wb); return Result::Continue; }
            t.LoadStore(L, op2 == 2 ? 0 : 1, op2 >= 2, rn, rt, off, U, P, !P || Wb);
            return Result::Continue;
        }
        return Result::Fallback;
    }
    case 1: {
        const unsigned dop1 = Bits(w, 24, 20);
        if (dop1 == 0x12 && !Bits(w, 19, 16)) return Result::Continue; // hints
        if (dop1 == 0x10 || dop1 == 0x14) { // MOVW / MOVT
            const unsigned rd = Bits(w, 15, 12);
            guard();
            const u32 imm = (Bits(w, 19, 16) << 12) | Bits(w, 11, 0);
            t.W(rd, dop1 == 0x14 ? t.Op2(Opc::Or, t.Op2(Opc::And, t.R(rd), t.C(0xFFFF)), t.C(imm << 16)) : t.C(imm));
            return Result::Continue;
        }
        if ((dop1 & 0x19) == 0x10) return Result::Fallback; // MSR
        const unsigned op = Bits(w, 24, 21), rn = Bits(w, 19, 16), rd = Bits(w, 15, 12);
        guard();
        const u32 rot = Bits(w, 11, 8);
        const u32 v = Ror32(Bits(w, 7, 0), 2 * rot);
        t.DataOp(op, B(w, 20), rn, rd, t.C(v), rot ? t.C(v >> 31) : kNone);
        return rd == 15 && !(op >= TST && op <= CMN) ? Result::EndBlock : Result::Continue;
    }
    case 2: case 3: { // LDR/STR/LDRB/STRB
        guard();
        if (op1 == 3 && B(w, 4)) return TranslateMedia(t, w);
        const bool P = B(w, 24), U = B(w, 23), Bt = B(w, 22), Wb = B(w, 21), L = B(w, 20);
        const unsigned rn = Bits(w, 19, 16), rt = Bits(w, 15, 12);
        u32 off;
        if (op1 == 3) { u32 c; off = t.ShiftImm(t.R(Bits(w, 3, 0)), Bits(w, 6, 5), Bits(w, 11, 7), c); }
        else off = t.C(Bits(w, 11, 0));
        return t.LoadStore(L, Bt ? 0 : 2, false, rn, rt, off, U, P, !P || Wb) ? Result::EndBlock : Result::Continue;
    }
    case 4: { // LDM/STM
        const bool P = B(w, 24), U = B(w, 23), Wb = B(w, 21), L = B(w, 20);
        const unsigned rn = Bits(w, 19, 16);
        const u32 list = w & 0xFFFF, bytes = 4 * static_cast<u32>(__builtin_popcount(list));
        guard();
        if (L && list >> 15) t.BeginBranch(); else t.When();
        const u32 base = t.R(rn), end = t.Op2(U ? Opc::Add : Opc::Sub, base, t.C(bytes));
        const u32 low = U ? base : end; // (the DA and IB forms leave out the first word)
        return t.Multiple(L, rn, list, P == U ? t.Op2(Opc::Add, low, t.C(4)) : low, Wb ? end : kNone) ? Result::EndBlock : Result::Continue;
    }
    case 5: { // B / BL
        guard();
        const u32 target = t.pc + 8 + (SignExtend(Bits(w, 23, 0), 24) << 2);
        if (B(w, 24)) t.W(14, t.C(t.pc + 4));
        t.Branch(target);
        return Result::EndBlock;
    }
    default: guard(); return TranslateCoproc(t, w);
    }
}

// ------------------------------------------------------------------ T32, 16-bit
Result TranslateThumb16(Tr& t, u32 w) {
    const unsigned top5 = w >> 11;
    const bool S = !t.it; // inside an IT block the data-processing forms leave the flags alone (but not the comparisons)
    if (top5 <= 2) { // LSLS/LSRS/ASRS (immediate); LSLS #0 is MOVS
        u32 carry;
        const u32 v = t.ShiftImm(t.R(Bits(w, 5, 3)), top5, Bits(w, 10, 6), carry);
        t.DataOp(MOV, S, 0, Bits(w, 2, 0), v, carry);
        return Result::Continue;
    }
    if (top5 == 3) { // ADDS/SUBS register / 3-bit immediate
        const u32 opnd = B(w, 10) ? t.C(Bits(w, 8, 6)) : t.R(Bits(w, 8, 6));
        t.DataOp(B(w, 9) ? SUB : ADD, S, Bits(w, 5, 3), Bits(w, 2, 0), opnd, kNone);
        return Result::Continue;
    }
    if ((w >> 13) == 1) { // MOVS/CMP/ADDS/SUBS 8-bit immediate
        static const unsigned ops[4] = {MOV, CMP, ADD, SUB};
        const unsigned rdn = Bits(w, 10, 8);
        t.DataOp(ops[Bits(w, 12, 11)], S || Bits(w, 12, 11) == 1, rdn, rdn, t.C(Bits(w, 7, 0)), kNone);
        return Result::Continue;
    }
    if ((w >> 10) == 0x10) { // data processing (register)
        const unsigned op = Bits(w, 9, 6), rm = Bits(w, 5, 3), rdn = Bits(w, 2, 0);
        static const int map[16] = {AND, EOR, -1, -1, -1, ADC, SBC, -1, TST, RSB, CMP, CMN, ORR, -1, BIC, MVN};
        if (op == 13) { // MULS
            const u32 r = t.Op2(Opc::Mul, t.R(rm), t.R(rdn));
            t.W(rdn, r);
            if (S) t.SetNZKeepCV(r);
            return Result::Continue;
        }
        if (map[op] < 0) { // shifts by a register
            u32 carry;
            const u32 v = t.ShiftReg(t.R(rdn), op == 7 ? 3 : op - 2, t.R(rm), carry);
            t.DataOp(MOV, S, 0, rdn, v, carry);
            return Result::Continue;
        }
        if (op == 9) { t.DataOp(RSB, S, rm, rdn, t.C(0), kNone); return Result::Continue; } // RSBS rd, rn, #0
        t.DataOp(static_cast<unsigned>(map[op]), S || op == 8 || op == 10 || op == 11, rdn, rdn, t.R(rm), kNone);
        return Result::Continue;
    }
    if ((w >> 10) == 0x11) { // special data processing, branch and exchange
        const unsigned op = Bits(w, 9, 8), rm = Bits(w, 6, 3), rd = (B(w, 7) << 3) | Bits(w, 2, 0);
        switch (op) {
        case 0: t.DataOp(ADD, false, rd, rd, t.R(rm), kNone); return rd == 15 ? Result::EndBlock : Result::Continue;
        case 1: t.DataOp(CMP, true, rd, 0, t.R(rm), kNone); return Result::Continue;
        case 2: t.DataOp(MOV, false, 0, rd, t.R(rm), kNone); return rd == 15 ? Result::EndBlock : Result::Continue;
        default: return TranslateBx(t, rm, B(w, 7));
        }
    }
    if (top5 == 9) { // LDR (literal)
        t.LoadStore(true, 2, false, 15, Bits(w, 10, 8), t.C(Bits(w, 7, 0) << 2), true, true, false);
        return Result::Continue;
    }
    if ((w >> 12) == 5) { // load/store (register offset)
        static const struct { bool load; u8 size; bool sign; } k[8] = {
            {false, 2, false}, {false, 1, false}, {false, 0, false}, {true, 0, true},
            {true, 2, false}, {true, 1, false}, {true, 0, false}, {true, 1, true}};
        const auto& e = k[Bits(w, 11, 9)];
        t.LoadStore(e.load, e.size, e.sign, Bits(w, 5, 3), Bits(w, 2, 0), t.R(Bits(w, 8, 6)), true, true, false);
        return Result::Continue;
    }
    if ((w >> 13) == 3) { // LDR/STR/LDRB/STRB (immediate)
        const bool byte = B(w, 12);
        t.LoadStore(B(w, 11), byte ? 0 : 2, false, Bits(w, 5, 3), Bits(w, 2, 0), t.C(Bits(w, 10, 6) << (byte ? 0 : 2)), true, true, false);
        return Result::Continue;
    }
    if ((w >> 12) == 8) { // LDRH/STRH (immediate)
        t.LoadStore(B(w, 11), 1, false, Bits(w, 5, 3), Bits(w, 2, 0), t.C(Bits(w, 10, 6) << 1), true, true, false);
        return Result::Continue;
    }
    if ((w >> 12) == 9) { // LDR/STR SP-relative
        t.LoadStore(B(w, 11), 2, false, 13, Bits(w, 10, 8), t.C(Bits(w, 7, 0) << 2), true, true, false);
        return Result::Continue;
    }
    if (top5 == 0x14) { t.W(Bits(w, 10, 8), t.C((t.PcVal() & ~3u) + (Bits(w, 7, 0) << 2))); return Result::Continue; } // ADR
    if (top5 == 0x15) { t.W(Bits(w, 10, 8), t.Op2(Opc::Add, t.R(13), t.C(Bits(w, 7, 0) << 2))); return Result::Continue; } // ADD Rd, SP, #imm
    if ((w >> 8) == 0xB0) { // ADD/SUB SP, SP, #imm
        t.W(13, t.Op2(B(w, 7) ? Opc::Sub : Opc::Add, t.R(13), t.C(Bits(w, 6, 0) << 2)));
        return Result::Continue;
    }
    if ((w & 0xF500) == 0xB100) { // CBZ / CBNZ
        const u32 target = t.pc + 4 + ((B(w, 9) << 6) | (Bits(w, 7, 3) << 1));
        const u32 z = t.Op1(Opc::Nzcv, t.Op1(Opc::LogicF, t.R(Bits(w, 2, 0))), Ty::I8);
        const u32 taken = t.CondHolds(B(w, 11) ? 1 : 0, z);
        t.SetPC(t.Op3(Opc::Select, taken, t.C(target, Ty::I64), t.C(t.pc + 2, Ty::I64), Ty::I64));
        t.Exit();
        return Result::EndBlock;
    }
    if ((w >> 8) == 0xB2) { // SXTH / SXTB / UXTH / UXTB
        static const Opc ops[4] = {Opc::SExt16, Opc::SExt8, Opc::ZExt16, Opc::ZExt8};
        t.W(Bits(w, 2, 0), t.Op1(ops[Bits(w, 7, 6)], t.R(Bits(w, 5, 3))));
        return Result::Continue;
    }
    if ((w & 0xF600) == 0xB400) { // PUSH, POP
        const bool pop = B(w, 11);
        const u32 list = (w & 0xFF) | (Bits(w, 8, 8) << (pop ? 15 : 14)), bytes = 4 * static_cast<u32>(__builtin_popcount(list));
        if (list >> 15) t.BeginBranch(); else t.When();
        const u32 sp = t.R(13), end = t.Op2(pop ? Opc::Add : Opc::Sub, sp, t.C(bytes));
        return t.Multiple(pop, 13, list, pop ? sp : end, end) ? Result::EndBlock : Result::Continue;
    }
    if ((w >> 12) == 0xC) { // STM, LDM
        const bool L = B(w, 11);
        const unsigned rn = Bits(w, 10, 8);
        const u32 list = w & 0xFF;
        t.When();
        const u32 base = t.R(rn);
        t.Multiple(L, rn, list, base, L && (list >> rn & 1) ? kNone : t.Op2(Opc::Add, base, t.C(4 * static_cast<u32>(__builtin_popcount(list)))));
        return Result::Continue;
    }
    if ((w >> 8) == 0xBA) return TranslateMedia(t, (B(w, 7) ? 0x06FF0FB0u : B(w, 6) ? 0x06BF0FB0u : 0x06BF0F30u) | Bits(w, 2, 0) << 12 | Bits(w, 5, 3)); // REV, REV16, REVSH
    if ((w >> 8) == 0xBF) return Result::Continue; // hints (an IT instruction does not come here)
    if ((w >> 12) == 0xD && Bits(w, 11, 8) < 14) { // B<c>
        t.cond = t.CondHolds(Bits(w, 11, 8), t.Flags());
        t.Branch(t.pc + 4 + (SignExtend(Bits(w, 7, 0), 8) << 1));
        return Result::EndBlock;
    }
    if (top5 == 0x1C) { t.Branch(t.pc + 4 + (SignExtend(Bits(w, 10, 0), 11) << 1)); return Result::EndBlock; } // B
    return Result::Fallback;
}

// ThumbExpandImm_C
u32 ThumbExpandImm(u32 imm12, bool& rotated) {
    rotated = false;
    const u32 imm8 = imm12 & 0xFF;
    if ((imm12 >> 10) == 0) {
        switch ((imm12 >> 8) & 3) {
        case 0: return imm8;
        case 1: return imm8 | (imm8 << 16);
        case 2: return (imm8 << 8) | (imm8 << 24);
        default: return imm8 | (imm8 << 8) | (imm8 << 16) | (imm8 << 24);
        }
    }
    rotated = true;
    return Ror32(0x80 | (imm12 & 0x7F), imm12 >> 7);
}

// T32 modified-immediate / shifted-register opcodes -> data-processing op (with the test and
// move aliases); -1: not translated
int T32DpOp(unsigned op, unsigned rn, unsigned rd, bool S) {
    switch (op) {
    case 0: return rd == 15 && S ? TST : AND;
    case 1: return BIC;
    case 2: return rn == 15 ? MOV : ORR;
    case 3: return rn == 15 ? MVN : ORN;
    case 4: return rd == 15 && S ? TEQ : EOR;
    case 8: return rd == 15 && S ? CMN : ADD;
    case 10: return ADC;
    case 11: return SBC;
    case 13: return rd == 15 && S ? CMP : SUB;
    case 14: return RSB;
    default: return -1;
    }
}

// ------------------------------------------------------------------ T32, 32-bit
Result TranslateThumb32(Tr& t, u32 w) {
    const u32 hw1 = w >> 16, hw2 = w & 0xFFFF;
    if ((hw1 & 0xF800) == 0xF000 && (hw2 & 0x8000)) { // branches and miscellaneous control
        const u32 S = B(hw1, 10), J1 = B(hw2, 13), J2 = B(hw2, 11);
        if ((hw2 & 0x5000) == 0x5000 || (hw2 & 0x5000) == 0x1000) { // BL, B.W (T4)
            const u32 I1 = !(J1 ^ S), I2 = !(J2 ^ S);
            const u32 imm = SignExtend((S << 24) | (I1 << 23) | (I2 << 22) | (Bits(hw1, 9, 0) << 12) | (Bits(hw2, 10, 0) << 1), 25);
            if (B(hw2, 14)) t.W(14, t.C((t.pc + 4) | 1));
            t.Branch(t.pc + 4 + imm);
            return Result::EndBlock;
        }
        if ((hw2 & 0x5000) == 0 && Bits(hw1, 9, 6) < 14) { // B<c>.W (T3)
            const u32 imm = SignExtend((S << 20) | (J2 << 19) | (J1 << 18) | (Bits(hw1, 5, 0) << 12) | (Bits(hw2, 10, 0) << 1), 21);
            t.cond = t.CondHolds(Bits(hw1, 9, 6), t.Flags());
            t.Branch(t.pc + 4 + imm);
            return Result::EndBlock;
        }
        if ((hw2 & 0x5000) == 0x4000) { // BLX (immediate): to ARM state
            const u32 I1 = !(J1 ^ S), I2 = !(J2 ^ S);
            const u32 imm = SignExtend((S << 24) | (I1 << 23) | (I2 << 22) | (Bits(hw1, 9, 0) << 12) | (Bits(hw2, 10, 0) << 1), 25);
            t.BeginBranch();
            t.W(14, t.C(t.Next() | 1));
            t.BranchTo(t.C((t.PcVal() & ~3u) + imm), true);
            return Result::EndBlock;
        }
        const unsigned op = Bits(hw1, 10, 4);
        if ((hw2 & 0x5000) == 0 && op == 0x3A) return Result::Continue; // hints
        if ((hw2 & 0x5000) == 0 && op == 0x3B) { t.When(); return TranslateBarrier(t, Bits(hw2, 7, 4) == 2 ? 1 : Bits(hw2, 7, 4)); }
        if ((hw2 & 0x5000) == 0 && op == 0x3C) return TranslateBx(t, Bits(hw1, 3, 0), false); // BXJ
        return Result::Fallback;
    }
    if ((hw1 & 0xFA00) == 0xF000 && !(hw2 & 0x8000)) { // data processing (modified immediate)
        const unsigned op = Bits(hw1, 8, 5), rn = Bits(hw1, 3, 0), rd = Bits(hw2, 11, 8);
        const bool S = B(hw1, 4);
        const int dop = T32DpOp(op, rn, rd, S);
        if (dop < 0) return Result::Fallback;
        bool rotated;
        const u32 v = ThumbExpandImm((B(hw1, 10) << 11) | (Bits(hw2, 14, 12) << 8) | Bits(hw2, 7, 0), rotated);
        t.DataOp(static_cast<unsigned>(dop), S, rn, rd, t.C(v), rotated ? t.C(v >> 31) : kNone);
        return Result::Continue;
    }
    if ((hw1 & 0xFA00) == 0xF200 && !(hw2 & 0x8000)) { // data processing (plain binary immediate)
        const unsigned op = Bits(hw1, 8, 4), rn = Bits(hw1, 3, 0), rd = Bits(hw2, 11, 8);
        const u32 imm12 = (B(hw1, 10) << 11) | (Bits(hw2, 14, 12) << 8) | Bits(hw2, 7, 0);
        switch (op) {
        case 0x00: case 0x0A: { // ADDW / SUBW (ADR when Rn is the PC)
            const u32 base = rn == 15 ? t.C(t.PcVal() & ~3u) : t.R(rn);
            t.W(rd, t.Op2(op ? Opc::Sub : Opc::Add, base, t.C(imm12)));
            return Result::Continue;
        }
        case 0x04: t.W(rd, t.C((Bits(hw1, 3, 0) << 12) | imm12)); return Result::Continue; // MOVW
        case 0x14: case 0x1C: // SBFX / UBFX
            t.BitfieldExtract(op == 0x14, rd, rn, (Bits(hw2, 14, 12) << 2) | Bits(hw2, 7, 6), Bits(hw2, 4, 0) + 1);
            return Result::Continue;
        case 0x0C: // MOVT
            t.W(rd, t.Op2(Opc::Or, t.Op2(Opc::And, t.R(rd), t.C(0xFFFF)), t.C(((Bits(hw1, 3, 0) << 12) | imm12) << 16)));
            return Result::Continue;
        case 0x10: case 0x12: case 0x18: case 0x1A: { // SSAT, USAT (not the halfword forms)
            const u32 shift = (Bits(hw2, 14, 12) << 2) | Bits(hw2, 7, 6);
            if ((op & 2) && !shift) return Result::Fallback;
            return TranslateMedia(t, (op >= 0x18 ? 0x06E00010u : 0x06A00010u) | Bits(hw2, 4, 0) << 16 | rd << 12 | shift << 7 | (op & 2) << 5 | rn);
        }
        case 0x16: return TranslateMedia(t, 0x07C00010u | Bits(hw2, 4, 0) << 16 | rd << 12 | ((Bits(hw2, 14, 12) << 2) | Bits(hw2, 7, 6)) << 7 | rn); // BFI, BFC
        default: return Result::Fallback;
        }
    }
    if ((hw1 & 0xFE40) == 0xE800) { // load/store multiple
        const bool ia = Bits(hw1, 8, 7) == 1, Wb = B(hw1, 5), L = B(hw1, 4);
        const unsigned rn = Bits(hw1, 3, 0);
        if (L && hw2 >> 15) t.BeginBranch(); else t.When();
        const u32 base = t.R(rn), end = t.Op2(ia ? Opc::Add : Opc::Sub, base, t.C(4 * static_cast<u32>(__builtin_popcount(hw2))));
        return t.Multiple(L, rn, hw2, ia ? base : end, Wb ? end : kNone) ? Result::EndBlock : Result::Continue;
    }
    if ((hw1 & 0xFE40) == 0xE840) { // load/store dual, exclusive, table branch
        const unsigned rn = Bits(hw1, 3, 0), rt = Bits(hw2, 15, 12), r2 = Bits(hw2, 11, 8), r0 = Bits(hw2, 3, 0), o3 = Bits(hw2, 7, 4);
        const bool P = B(hw1, 8), U = B(hw1, 7), Wb = B(hw1, 5), L = B(hw1, 4);
        if (P || Wb) { t.Dual(L, rn, rt, r2, t.C(Bits(hw2, 7, 0) << 2), U, P, Wb); return Result::Continue; }
        if (!U) { t.Exclusive(L, 2, 2, rn, Bits(hw2, 7, 0) << 2, rt, 0, r2); return Result::Continue; } // LDREX, STREX
        if (L && o3 < 2) { // TBB, TBH
            t.BeginBranch();
            const u32 i = t.R(r0), v = t.Load(t.Op2(Opc::Add, t.R(rn), o3 ? t.Op2(Opc::Shl, i, t.C(1)) : i), o3);
            t.BranchTo(t.Op2(Opc::Add, t.C(t.PcVal()), t.Op2(Opc::Shl, v, t.C(1))), false);
            return Result::EndBlock;
        }
        const unsigned kind = o3 >> 2; // 1 exclusive, 2 acquire/release, 3 both
        t.Exclusive(L, kind == 1 ? 2 : kind == 2 ? 0 : 1, o3 & 3, rn, 0, rt, r2, r0);
        return Result::Continue;
    }
    if ((hw1 & 0xFE00) == 0xEA00) { // data processing (shifted register)
        const unsigned op = Bits(hw1, 8, 5), rn = Bits(hw1, 3, 0), rd = Bits(hw2, 11, 8), rm = Bits(hw2, 3, 0);
        const bool S = B(hw1, 4);
        if (op == 6) return TranslateMedia(t, 0x06800010u | rn << 16 | rd << 12 | ((Bits(hw2, 14, 12) << 2) | Bits(hw2, 7, 6)) << 7 | Bits(hw2, 5, 5) << 6 | rm); // PKH
        const int dop = T32DpOp(op, rn, rd, S);
        if (dop < 0) return Result::Fallback;
        u32 carry;
        const u32 v = t.ShiftImm(t.R(rm), Bits(hw2, 5, 4), (Bits(hw2, 14, 12) << 2) | Bits(hw2, 7, 6), carry);
        t.DataOp(static_cast<unsigned>(dop), S, rn, rd, v, carry);
        return Result::Continue;
    }
    if ((hw1 & 0xFF10) == 0xF900) return TranslateNeonLdSt(t, 0xF4000000u | (w & 0x00FFFFFF));
    if ((hw1 & 0xFE00) == 0xF800) { // load/store single
        const bool sign = B(hw1, 8), L = B(hw1, 4);
        const unsigned size = Bits(hw1, 6, 5), rn = Bits(hw1, 3, 0), rt = Bits(hw2, 15, 12);
        if (size == 3 || (sign && !L) || (sign && size == 2)) return Result::Fallback;
        if (rt == 15 && size < 2) return Result::Continue; // PLD, PLI
        const auto done = [](bool ended) { return ended ? Result::EndBlock : Result::Continue; };
        if (rn == 15) { // literal
            if (!L) return Result::Fallback;
            return done(t.LoadStore(true, size, sign, 15, rt, t.C(Bits(hw2, 11, 0)), B(hw1, 7), true, false));
        }
        if (B(hw1, 7)) { // imm12
            return done(t.LoadStore(L, size, sign, rn, rt, t.C(Bits(hw2, 11, 0)), true, true, false));
        }
        if (B(hw2, 11)) { // imm8 with P U W
            const bool P = B(hw2, 10), U = B(hw2, 9), Wb = B(hw2, 8);
            // (P and U without W: the unprivileged forms, the same here)
            return done(t.LoadStore(L, size, sign, rn, rt, t.C(Bits(hw2, 7, 0)), U, P, Wb));
        }
        if (Bits(hw2, 11, 6) == 0) { // register, LSL #imm2
            const u32 off = t.Op2(Opc::Shl, t.R(Bits(hw2, 3, 0)), t.C(Bits(hw2, 5, 4)));
            return done(t.LoadStore(L, size, sign, rn, rt, off, true, true, false));
        }
        return Result::Fallback;
    }
    if ((hw1 & 0xFF00) == 0xFA00) { // data processing (register)
        const unsigned o1 = Bits(hw1, 7, 4), o2 = Bits(hw2, 7, 4), rn = Bits(hw1, 3, 0), rd = Bits(hw2, 11, 8), rm = Bits(hw2, 3, 0);
        if (o1 < 8 && o2 == 0) { // shifts by a register
            u32 carry;
            const u32 v = t.ShiftReg(t.R(rn), o1 >> 1, t.R(rm), carry);
            t.DataOp(MOV, o1 & 1, 0, rd, v, carry);
            return Result::Continue;
        }
        if (o1 < 6 && (o2 & 8)) { // extend, and add
            static const u32 op[6] = {3, 7, 0, 4, 2, 6};
            return TranslateMedia(t, 0x06800070u | op[o1] << 20 | rn << 16 | rd << 12 | (o2 & 3) << 10 | rm);
        }
        if (o1 == 9 && (o2 & 12) == 8) { // REV, REV16, RBIT, REVSH
            static const u32 enc[4] = {0x06BF0F30u, 0x06BF0FB0u, 0x06FF0F30u, 0x06FF0FB0u};
            return TranslateMedia(t, enc[o2 & 3] | rd << 12 | rm);
        }
        if (o1 == 11 && o2 == 8) { t.W(rd, t.Op1(Opc::Clz, t.R(rm))); return Result::Continue; }
        return Result::Fallback;
    }
    if ((hw1 & 0xFF00) == 0xFB00) { // multiplies and divisions, as their A32 forms
        const unsigned o1 = Bits(hw1, 6, 4), rn = Bits(hw1, 3, 0), ra = Bits(hw2, 15, 12), rd = Bits(hw2, 11, 8), o2 = Bits(hw2, 7, 4), rm = Bits(hw2, 3, 0);
        const u32 base = rd << 16 | rm << 8 | rn, a = ra << 12;
        const u32 x = (o2 & 2) << 4, y = (o2 & 1) << 6, m = (o2 & 1) << 5; // the halves, or the exchange / rounding bit
        if (!B(hw1, 7)) switch (o1) {
        case 0: return TranslateMultiply(t, base | (o2 ? 0x00600090u | a : ra == 15 ? 0x90u : 0x00200090u | a)); // MUL, MLA, MLS
        case 1: return TranslateHalfMultiply(t, base | x | y | (ra == 15 ? 0x01600080u : 0x01000080u | a));
        case 2: case 4: return TranslateMedia(t, 0x07000010u | a | (o1 == 4 ? 0x40u : 0) | m | base);
        case 3: return TranslateHalfMultiply(t, 0x01200080u | (ra == 15 ? 0x20u : a) | y | base);
        case 5: case 6: return TranslateMedia(t, 0x07500010u | a | (o1 == 6 ? 0xC0u : 0) | m | base);
        default: return Result::Fallback; // USAD8, USADA8
        }
        switch (o1) {
        case 0: return TranslateMultiply(t, 0x00C00090u | a | base); // SMULL
        case 1: return TranslateMedia(t, 0x0710F010u | base);        // SDIV
        case 2: return TranslateMultiply(t, 0x00800090u | a | base); // UMULL
        case 3: return TranslateMedia(t, 0x0730F010u | base);        // UDIV
        case 4:
            if (o2 == 0) return TranslateMultiply(t, 0x00E00090u | a | base); // SMLAL
            if (o2 < 12) return TranslateHalfMultiply(t, 0x01400080u | x | y | a | base);
            return TranslateMedia(t, 0x07400010u | m | a | base);
        case 5: return TranslateMedia(t, 0x07400050u | m | a | base);
        default: return TranslateMultiply(t, (o2 ? 0x00400090u : 0x00A00090u) | a | base); // UMAAL, UMLAL
        }
    }
    if ((hw1 & 0xEF00) == 0xEF00) return TranslateNeon(t, 0xF2000000u | Bits(hw1, 12, 12) << 24 | (w & 0x00FFFFFF));
    if ((hw1 & 0xEC00) == 0xEC00) return B(hw1, 12) ? TranslateUnconditional(t, 0xF0000000u | (w & 0x0FFFFFFF)) : TranslateCoproc(t, 0xE0000000u | (w & 0x0FFFFFFF));
    return Result::Fallback;
}
} // namespace

Block TranslateA32(GuestMemory& mem, u32 pc, bool thumb, const TranslateOptions& opt) {
    Block b;
    b.pc = pc;
    b.aarch32 = true;
    const u32 page_end = (pc | 0xFFF) + 1; // 0 when pc is in the last page of the 4 GiB space
    auto fits = [&](u32 a, unsigned n) { return page_end == 0 ? a <= 0xFFFFFFFFu - (n - 1) : a + n <= page_end && a + n > a; };
    auto interp = [&](u32 at, unsigned size, u32 index, u8 it_after = 0) {
        Inst g{Opc::GuestInst}; g.imm = at; g.aux = static_cast<u8>(index); b.Emit(g);
        Inst f{Opc::Interp}; f.imm = A32InterpArg(size, thumb, it_after); b.Emit(f);
        ++b.interp_fallbacks;
    };
    u32 at = pc;
    const unsigned align = thumb ? 1 : 3;
    u8 it = 0; // CPSR.IT at `at`
    // Whether what an IT instruction at `a` governs can be in this block, after `n` instructions
    const auto it_fits = [&](u32 a, u32 n, u32 mask) {
        const u32 count = 4 - static_cast<u32>(__builtin_ctz(mask));
        if (n + 1 + count > opt.max_insts) return false;
        a += 2;
        for (u32 k = 0; k < count; ++k) {
            u16 h1;
            if (!fits(a, 2) || mem.ReadValue(a, h1, Access::Execute) != MemFault::None) return false;
            const u32 size = (h1 >> 11) >= 0x1D ? 4 : 2;
            if (size == 4 && !fits(a, 4)) return false;
            a += size;
        }
        return true;
    };
    for (u32 n = 0; n < opt.max_insts; ++n) {
        u32 word = 0;
        unsigned size = thumb ? 2 : 4;
        bool ok = !(at & align) && fits(at, size);
        if (ok) {
            if (thumb) {
                u16 h1 = 0, h2 = 0;
                ok = mem.ReadValue(at, h1, Access::Execute) == MemFault::None;
                if (ok && (h1 >> 11) >= 0x1D) {
                    size = 4;
                    ok = fits(at, 4) && mem.ReadValue(at + 2, h2, Access::Execute) == MemFault::None;
                    word = (u32{h1} << 16) | h2;
                } else {
                    word = h1;
                }
            } else {
                ok = mem.ReadValue(at, word, Access::Execute) == MemFault::None;
            }
        }
        if (!ok) {
            // misaligned, straddling the page, or a fetch fault: the interpreter runs (and reports) it
            if (n == 0) {
                interp(at, size, 0);
                b.guest_insts = 1;
                // Reached only when the interpreter simply moved on (a T32 instruction straddling a
                // page boundary executes normally): continue after it. A fault or a change of PC,
                // state or IT block stops the block inside the helper.
                Inst p{Opc::Const, Ty::I64}; p.imm = static_cast<u32>(at + size); const u32 v = b.Emit(p);
                Inst s{Opc::SetPC}; s.a = v; b.Emit(s);
                b.Emit(Inst{Opc::Exit});
                return b;
            }
            break;
        }
        Inst g{Opc::GuestInst}; g.imm = at; g.aux = static_cast<u8>(n);
        const u32 mark = b.Emit(g);
        b.guest_insts = n + 1;
        Result r = Result::Fallback;
        const u8 after = (it & 7) == 0 ? 0 : static_cast<u8>((it & 0xE0) | (it << 1 & 0x1F)); // CPSR.IT after it
        const cpu::HaltInfo cls = thumb ? cpu::A32Interpreter::ClassifyThumb(word, it) : cpu::A32Interpreter::ClassifyArm(word);
        if (!opt.interp_only && cls.reason == cpu::Halt::None) {
            if (thumb && size == 2 && (word >> 8) == 0xBF && (word & 15) && it_fits(at, n, word & 15)) {
                it = static_cast<u8>(word);
                Inst k{Opc::Const, Ty::I32}; k.imm = it;
                Inst f{Opc::SetField}; f.aux = kFieldIt; f.a = b.Emit(k); b.Emit(f);
                at += size;
                continue;
            }
            Tr t{b, at, thumb, size};
            t.opt = &opt;
            t.it = it;
            t.it_after = after;
            if (it && (it >> 4) != 14) t.cond = t.CondHolds(it >> 4, t.Flags());
            if (!(thumb && size == 2 && (word >> 8) == 0xBF && (word & 15))) r = thumb ? (size == 2 ? TranslateThumb16(t, word) : TranslateThumb32(t, word)) : TranslateArm(t, word);
            if (r == Result::Continue) t.Finish();
            if (r == Result::Fallback || r == Result::FallbackEnds) b.code.resize(mark + 1); // drop anything emitted before giving up
        }
        if (r == Result::EndBlock) return b;
        if (r == Result::Fallback || r == Result::FallbackEnds) {
            b.code.resize(mark); // the helper below emits its own marker
            interp(at, size, n, after);
            // Halting instructions end the block (the helper stops it); everything else continues
            // unless the helper sees that the instruction changed the PC, state or IT block.
            if (cls.reason != cpu::Halt::None || r == Result::FallbackEnds) { b.Emit(Inst{Opc::Exit}); return b; }
        }
        it = after;
        at += size;
        if (at == 0) break; // wrapped around the address space
    }
    Inst p{Opc::Const, Ty::I64}; p.imm = at; const u32 v = b.Emit(p);
    Inst s{Opc::SetPC}; s.a = v; b.Emit(s);
    b.Emit(Inst{Opc::Exit});
    return b;
}

} // namespace nexus::jit
