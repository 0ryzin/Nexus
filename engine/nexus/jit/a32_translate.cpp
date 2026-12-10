// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: AArch32 front end (see a32_translate.h). Original NEXUS code written from the
// Arm Architecture Reference Manual (ARMv7-A/R A8 and ARMv8-A AArch32 encodings); any difference from
// cpu/a32_interp.cpp / a32_thumb.cpp is a bug that tools/jit_check.cpp (--a32, --t32) looks for.
#include "jit/a32_translate.h"

#include "cpu/a32_interp.h"

namespace nexus::jit {

namespace {
constexpr u32 kNone = ~0u; // "no value" (an unchanged shifter carry)

// A32 data-processing opcodes (bits 24..21), plus ORN (T32 only)
enum Dp : unsigned { AND, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN, ORN };

struct Tr {
    Block& b;
    u32 pc;          // address of the instruction being translated
    bool thumb;
    u32 cond = kNone; // I1 value: the instruction's condition holds (conditional A32 instructions)
    u32 flags = kNone; // NZCV at the start of the instruction (read once, lazily)

    u32 C(u64 v, Ty t = Ty::I32) { Inst x{Opc::Const, t}; x.imm = v; return b.Emit(x); }
    u32 Op1(Opc o, u32 a, Ty t = Ty::I32) { Inst x{o, t}; x.a = a; return b.Emit(x); }
    u32 Op2(Opc o, u32 a, u32 c, Ty t = Ty::I32) { Inst x{o, t}; x.a = a; x.b = c; return b.Emit(x); }
    u32 Op3(Opc o, u32 a, u32 c, u32 d, Ty t = Ty::I32) { Inst x{o, t}; x.a = a; x.b = c; x.c = d; return b.Emit(x); }
    u32 PcVal() const { return pc + (thumb ? 4 : 8); }
    // R[n] as the instruction reads it (the PC reads as the instruction address + 8 / + 4)
    u32 R(unsigned n) {
        if (n == 15) return C(PcVal());
        Inst x{Opc::GetX, Ty::I64}; x.aux = static_cast<u8>(n);
        return Op1(Opc::ZExt32, b.Emit(x));
    }
    void W(unsigned n, u32 v) { // n != 15
        if (cond != kNone) v = Op3(Opc::Select, cond, v, R(n));
        Inst x{Opc::SetX}; x.aux = static_cast<u8>(n); x.a = v; b.Emit(x);
    }
    u32 Flags() { if (flags == kNone) flags = b.Emit(Inst{Opc::GetNZCV, Ty::I8}); return flags; }
    void SetFlags(u32 f) {
        if (cond != kNone) f = Op3(Opc::Select, cond, f, Flags());
        Inst x{Opc::SetNZCV}; x.a = f; b.Emit(x);
    }
    u32 CondHolds(unsigned c, u32 nzcv) { Inst x{Opc::CondHolds, Ty::I1}; x.aux = static_cast<u8>(c); x.a = nzcv; return b.Emit(x); }
    u32 CarryBit() { return Op2(Opc::And, Op2(Opc::Lshr, Flags(), C(1)), C(1)); } // C as 0/1
    u32 Bit(u32 v, unsigned n) { return Op2(Opc::And, n ? Op2(Opc::Lshr, v, C(n)) : v, C(1)); }
    void SetPC(u32 v) { Inst x{Opc::SetPC}; x.a = v; b.Emit(x); }
    void Exit() { b.Emit(Inst{Opc::Exit}); }
    void Branch(u32 target) { // unconditional or conditional (cond) branch to a constant target; ends the block
        const u32 next = pc + (thumb ? 2 : 4); // (only A32 and 16-bit T32 branches are conditional)
        SetPC(cond != kNone ? Op3(Opc::Select, cond, C(target, Ty::I64), C(next, Ty::I64), Ty::I64) : C(target, Ty::I64));
        Exit();
    }

    // Shift by an immediate (DecodeImmShift + Shift_C); sets carry to the shifter carry-out as 0/1,
    // or kNone where it is the unchanged C flag.
    u32 ShiftImm(u32 v, unsigned type, unsigned imm5, u32& carry) {
        carry = kNone;
        switch (type) {
        case 0:
            if (imm5 == 0) return v;
            carry = Bit(v, 32 - imm5);
            return Op2(Opc::Shl, v, C(imm5));
        case 1:
            if (imm5 == 0) { carry = Op2(Opc::Lshr, v, C(31)); return C(0); }
            carry = Bit(v, imm5 - 1);
            return Op2(Opc::Lshr, v, C(imm5));
        case 2: {
            const unsigned n = imm5 ? imm5 : 32;
            if (n == 32) { carry = Op2(Opc::Lshr, v, C(31)); return Op2(Opc::Ashr, v, C(31)); }
            carry = Bit(v, n - 1);
            return Op2(Opc::Ashr, v, C(n));
        }
        default:
            if (imm5 == 0) { // RRX
                carry = Op2(Opc::And, v, C(1));
                return Op2(Opc::Or, Op2(Opc::Lshr, v, C(1)), Op2(Opc::Shl, CarryBit(), C(31)));
            }
            {
                const u32 r = Op2(Opc::Ror, v, C(imm5));
                carry = Op2(Opc::Lshr, r, C(31));
                return r;
            }
        }
    }

    // Data processing: R[rd] = R[rn] op operand, flags if S. carry: shifter carry (0/1) or kNone.
    // Returns false (fallback) when the destination is the PC.
    bool DataOp(unsigned op, bool S, unsigned rn, unsigned rd, u32 operand, u32 carry) {
        const bool test = op >= TST && op <= CMN;
        if (!test && rd == 15) return false;
        const bool unary = op == MOV || op == MVN;
        const u32 a = unary ? 0 : R(rn);
        u32 r = 0;
        bool arith = true;
        switch (op) {
        case AND: case TST: r = Op2(Opc::And, a, operand); arith = false; break;
        case EOR: case TEQ: r = Op2(Opc::Xor, a, operand); arith = false; break;
        case ORR: r = Op2(Opc::Or, a, operand); arith = false; break;
        case ORN: r = Op2(Opc::Or, a, Op1(Opc::Not, operand)); arith = false; break;
        case MOV: r = operand; arith = false; break;
        case BIC: r = Op2(Opc::AndNot, a, operand); arith = false; break;
        case MVN: r = Op1(Opc::Not, operand); arith = false; break;
        case SUB: case CMP: r = Op2(S ? Opc::SubF : Opc::Sub, a, operand); break;
        case RSB: r = Op2(S ? Opc::SubF : Opc::Sub, operand, a); break;
        case ADD: case CMN: r = Op2(S ? Opc::AddF : Opc::Add, a, operand); break;
        case ADC: r = Op3(Opc::AdcF, a, operand, CondHolds(2, Flags())); break;
        case SBC: r = Op3(Opc::SbcF, a, operand, CondHolds(2, Flags())); break;
        case RSC: r = Op3(Opc::SbcF, operand, a, CondHolds(2, Flags())); break;
        default: return false;
        }
        if (S) {
            u32 f;
            if (arith) {
                f = Op1(Opc::Nzcv, r, Ty::I8);
            } else { // N, Z from the result; C from the shifter; V unchanged
                const u32 nz = Op2(Opc::And, Op1(Opc::Nzcv, Op1(Opc::LogicF, r), Ty::I8), C(0xC));
                const u32 c = carry == kNone ? Op2(Opc::And, Flags(), C(2)) : Op2(Opc::Shl, carry, C(1));
                f = Op2(Opc::Or, nz, Op2(Opc::Or, c, Op2(Opc::And, Flags(), C(1))));
            }
            if (!test) W(rd, r);
            SetFlags(f);
        } else if (!test) {
            W(rd, r);
        }
        return true;
    }
    // UBFX / SBFX
    void BitfieldExtract(bool sign, unsigned rd, unsigned rn, unsigned lsb, unsigned width) {
        u32 v = R(rn);
        if (sign) {
            if (32 - lsb - width) v = Op2(Opc::Shl, v, C(32 - lsb - width));
            if (32 - width) v = Op2(Opc::Ashr, v, C(32 - width));
        } else {
            if (lsb) v = Op2(Opc::Lshr, v, C(lsb));
            if (width < 32) v = Op2(Opc::And, v, C((1u << width) - 1));
        }
        W(rd, v);
    }
    void SetNZKeepCV(u32 r) { // MULS (T32 16-bit): N, Z from the result, C and V unchanged
        const u32 nz = Op2(Opc::And, Op1(Opc::Nzcv, Op1(Opc::LogicF, r), Ty::I8), C(0xC));
        SetFlags(Op2(Opc::Or, nz, Op2(Opc::And, Flags(), C(3))));
    }

    // Single load/store. size: log2 bytes; base 15 reads Align(PC, 4). Unconditional only.
    void LoadStore(bool load, unsigned size, bool sign, unsigned rn, unsigned rt, u32 offset, bool add, bool index, bool wback) {
        const u32 base = rn == 15 ? C(PcVal() & ~3u) : R(rn);
        const u32 off_addr = Op2(add ? Opc::Add : Opc::Sub, base, offset);
        const u32 addr = index ? off_addr : base;
        if (load) {
            Inst x{Opc::Load, Ty::I32}; x.aux = static_cast<u8>(size); x.a = addr;
            u32 v = b.Emit(x);
            if (sign) v = Op1(size == 0 ? Opc::SExt8 : Opc::SExt16, v);
            if (wback) W(rn, off_addr);
            W(rt, v);
        } else {
            const u32 v = R(rt);
            Inst x{Opc::Store}; x.aux = static_cast<u8>(size); x.a = addr; x.b = v; b.Emit(x);
            if (wback) W(rn, off_addr);
        }
    }
};

enum class Result { Continue, EndBlock, Fallback };

inline u32 Bits(u32 w, unsigned hi, unsigned lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); }
inline bool B(u32 w, unsigned n) { return (w >> n) & 1; }
inline u32 SignExtend(u32 v, unsigned bits) { const u32 m = 1u << (bits - 1); return (v ^ m) - m; }
inline u32 Ror32(u32 v, unsigned r) { r &= 31; return r ? (v >> r) | (v << (32 - r)) : v; }

// ------------------------------------------------------------------ A32
Result TranslateArm(Tr& t, u32 w) {
    const u32 cond = w >> 28;
    if (cond == 15) return Result::Fallback;
    const unsigned op1 = Bits(w, 27, 25);
    const bool conditional = cond != 14;
    auto guard = [&] { if (conditional) t.cond = t.CondHolds(cond, t.Flags()); };
    switch (op1) {
    case 0: {
        const unsigned dop1 = Bits(w, 24, 20);
        if (Bits(w, 7, 4) == 9 && Bits(w, 27, 22) == 0) { // MUL / MLA
            if (B(w, 20)) return Result::Fallback;      // MULS/MLAS
            guard();
            const unsigned rd = Bits(w, 19, 16), ra = Bits(w, 15, 12), rm = Bits(w, 11, 8), rn = Bits(w, 3, 0);
            u32 p = t.Op2(Opc::Mul, t.R(rn), t.R(rm));
            if (B(w, 21)) p = t.Op2(Opc::Add, p, t.R(ra));
            t.W(rd, p);
            return Result::Continue;
        }
        if (B(w, 4) == 0 && (dop1 & 0x19) != 0x10) { // data processing, register with immediate shift
            const unsigned op = Bits(w, 24, 21), rn = Bits(w, 19, 16), rd = Bits(w, 15, 12), rm = Bits(w, 3, 0);
            if (rd == 15 && !(op >= TST && op <= CMN)) return Result::Fallback;
            guard();
            u32 carry;
            const u32 v = t.ShiftImm(t.R(rm), Bits(w, 6, 5), Bits(w, 11, 7), carry);
            t.DataOp(op, B(w, 20), rn, rd, v, carry);
            return Result::Continue;
        }
        // extra loads/stores: LDRH/STRH/LDRSB/LDRSH (not LDRD/STRD, not unprivileged forms)
        if (B(w, 7) && B(w, 4) && Bits(w, 6, 5) != 0 && !(B(w, 24) == 0 && B(w, 21))) {
            if (conditional) return Result::Fallback;
            const bool L = B(w, 20);
            const unsigned op2 = Bits(w, 6, 5); // 1: STRH/LDRH; 2: LDRD/LDRSB; 3: STRD/LDRSH
            if (!L && op2 != 1) return Result::Fallback; // LDRD / STRD
            const unsigned rn = Bits(w, 19, 16), rt = Bits(w, 15, 12);
            if (rt == 15) return Result::Fallback;
            const bool P = B(w, 24), U = B(w, 23), I = B(w, 22), Wb = B(w, 21);
            const u32 off = I ? t.C((Bits(w, 11, 8) << 4) | Bits(w, 3, 0)) : t.R(Bits(w, 3, 0));
            t.LoadStore(L, op2 == 2 ? 0 : 1, op2 >= 2, rn, rt, off, U, P, !P || Wb);
            return Result::Continue;
        }
        return Result::Fallback;
    }
    case 1: {
        const unsigned dop1 = Bits(w, 24, 20);
        if (dop1 == 0x10 || dop1 == 0x14) { // MOVW / MOVT
            const unsigned rd = Bits(w, 15, 12);
            if (rd == 15) return Result::Fallback;
            guard();
            const u32 imm = (Bits(w, 19, 16) << 12) | Bits(w, 11, 0);
            t.W(rd, dop1 == 0x14 ? t.Op2(Opc::Or, t.Op2(Opc::And, t.R(rd), t.C(0xFFFF)), t.C(imm << 16)) : t.C(imm));
            return Result::Continue;
        }
        if ((dop1 & 0x19) == 0x10) return Result::Fallback; // MSR / hints
        const unsigned op = Bits(w, 24, 21), rn = Bits(w, 19, 16), rd = Bits(w, 15, 12);
        if (rd == 15 && !(op >= TST && op <= CMN)) return Result::Fallback;
        guard();
        const u32 rot = Bits(w, 11, 8);
        const u32 v = Ror32(Bits(w, 7, 0), 2 * rot);
        t.DataOp(op, B(w, 20), rn, rd, t.C(v), rot ? t.C(v >> 31) : kNone);
        return Result::Continue;
    }
    case 2: case 3: { // LDR/STR/LDRB/STRB
        if (op1 == 3 && B(w, 4)) { // media: UBFX / SBFX
            if ((Bits(w, 24, 21) == 0xF || Bits(w, 24, 21) == 0xD) && Bits(w, 6, 4) == 5) {
                const unsigned rd = Bits(w, 15, 12);
                if (rd == 15) return Result::Fallback;
                guard();
                t.BitfieldExtract(!B(w, 22), rd, Bits(w, 3, 0), Bits(w, 11, 7), Bits(w, 20, 16) + 1);
                return Result::Continue;
            }
            return Result::Fallback;
        }
        if (conditional) return Result::Fallback;
        const bool P = B(w, 24), U = B(w, 23), Bt = B(w, 22), Wb = B(w, 21), L = B(w, 20);
        if (!P && Wb) return Result::Fallback; // LDRT/STRT
        const unsigned rn = Bits(w, 19, 16), rt = Bits(w, 15, 12);
        if (L && rt == 15) return Result::Fallback; // load to PC: interworking branch
        u32 off;
        if (op1 == 3) { u32 c; off = t.ShiftImm(t.R(Bits(w, 3, 0)), Bits(w, 6, 5), Bits(w, 11, 7), c); }
        else off = t.C(Bits(w, 11, 0));
        t.LoadStore(L, Bt ? 0 : 2, false, rn, rt, off, U, P, !P || Wb);
        return Result::Continue;
    }
    case 5: { // B / BL
        guard();
        const u32 target = t.pc + 8 + (SignExtend(Bits(w, 23, 0), 24) << 2);
        if (B(w, 24)) t.W(14, t.C(t.pc + 4));
        t.Branch(target);
        return Result::EndBlock;
    }
    default: return Result::Fallback;
    }
}

// ------------------------------------------------------------------ T32, 16-bit (outside IT blocks)
Result TranslateThumb16(Tr& t, u32 w) {
    const unsigned top5 = w >> 11;
    if (top5 <= 2) { // LSLS/LSRS/ASRS (immediate); LSLS #0 is MOVS
        u32 carry;
        const u32 v = t.ShiftImm(t.R(Bits(w, 5, 3)), top5, Bits(w, 10, 6), carry);
        t.DataOp(MOV, true, 0, Bits(w, 2, 0), v, carry);
        return Result::Continue;
    }
    if (top5 == 3) { // ADDS/SUBS register / 3-bit immediate
        const u32 opnd = B(w, 10) ? t.C(Bits(w, 8, 6)) : t.R(Bits(w, 8, 6));
        t.DataOp(B(w, 9) ? SUB : ADD, true, Bits(w, 5, 3), Bits(w, 2, 0), opnd, kNone);
        return Result::Continue;
    }
    if ((w >> 13) == 1) { // MOVS/CMP/ADDS/SUBS 8-bit immediate
        static const unsigned ops[4] = {MOV, CMP, ADD, SUB};
        const unsigned rdn = Bits(w, 10, 8);
        t.DataOp(ops[Bits(w, 12, 11)], true, rdn, rdn, t.C(Bits(w, 7, 0)), kNone);
        return Result::Continue;
    }
    if ((w >> 10) == 0x10) { // data processing (register)
        const unsigned op = Bits(w, 9, 6), rm = Bits(w, 5, 3), rdn = Bits(w, 2, 0);
        static const int map[16] = {AND, EOR, -1, -1, -1, ADC, SBC, -1, TST, RSB, CMP, CMN, ORR, -1, BIC, MVN};
        if (op == 13) { // MULS
            const u32 r = t.Op2(Opc::Mul, t.R(rm), t.R(rdn));
            t.W(rdn, r);
            t.SetNZKeepCV(r);
            return Result::Continue;
        }
        if (map[op] < 0) return Result::Fallback; // register-controlled shifts
        if (op == 9) { t.DataOp(RSB, true, rm, rdn, t.C(0), kNone); return Result::Continue; } // RSBS rd, rn, #0
        t.DataOp(static_cast<unsigned>(map[op]), true, rdn, rdn, t.R(rm), kNone);
        return Result::Continue;
    }
    if ((w >> 10) == 0x11) { // special data processing, branch and exchange
        const unsigned op = Bits(w, 9, 8), rm = Bits(w, 6, 3), rd = (B(w, 7) << 3) | Bits(w, 2, 0);
        switch (op) {
        case 0: if (rd == 15) return Result::Fallback; t.DataOp(ADD, false, rd, rd, t.R(rm), kNone); return Result::Continue;
        case 1: t.DataOp(CMP, true, rd, 0, t.R(rm), kNone); return Result::Continue;
        case 2: if (rd == 15) return Result::Fallback; t.DataOp(MOV, false, 0, rd, t.R(rm), kNone); return Result::Continue;
        default: return Result::Fallback; // BX / BLX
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
            const u32 holds = t.CondHolds(Bits(hw1, 9, 6), t.Flags());
            t.SetPC(t.Op3(Opc::Select, holds, t.C(t.pc + 4 + imm, Ty::I64), t.C(t.pc + 4, Ty::I64), Ty::I64));
            t.Exit();
            return Result::EndBlock;
        }
        return Result::Fallback;
    }
    if ((hw1 & 0xFA00) == 0xF000 && !(hw2 & 0x8000)) { // data processing (modified immediate)
        const unsigned op = Bits(hw1, 8, 5), rn = Bits(hw1, 3, 0), rd = Bits(hw2, 11, 8);
        const bool S = B(hw1, 4);
        const int dop = T32DpOp(op, rn, rd, S);
        if (dop < 0) return Result::Fallback;
        if (rd == 15 && !(dop >= TST && dop <= CMN)) return Result::Fallback;
        bool rotated;
        const u32 v = ThumbExpandImm((B(hw1, 10) << 11) | (Bits(hw2, 14, 12) << 8) | Bits(hw2, 7, 0), rotated);
        t.DataOp(static_cast<unsigned>(dop), S, rn, rd, t.C(v), rotated ? t.C(v >> 31) : kNone);
        return Result::Continue;
    }
    if ((hw1 & 0xFA00) == 0xF200 && !(hw2 & 0x8000)) { // data processing (plain binary immediate)
        const unsigned op = Bits(hw1, 8, 4), rn = Bits(hw1, 3, 0), rd = Bits(hw2, 11, 8);
        if (rd == 15) return Result::Fallback;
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
        default: return Result::Fallback;
        }
    }
    if ((hw1 & 0xFE00) == 0xEA00) { // data processing (shifted register)
        const unsigned op = Bits(hw1, 8, 5), rn = Bits(hw1, 3, 0), rd = Bits(hw2, 11, 8), rm = Bits(hw2, 3, 0);
        const bool S = B(hw1, 4);
        const int dop = T32DpOp(op, rn, rd, S);
        if (dop < 0) return Result::Fallback;
        if (rd == 15 && !(dop >= TST && dop <= CMN)) return Result::Fallback;
        u32 carry;
        const u32 v = t.ShiftImm(t.R(rm), Bits(hw2, 5, 4), (Bits(hw2, 14, 12) << 2) | Bits(hw2, 7, 6), carry);
        t.DataOp(static_cast<unsigned>(dop), S, rn, rd, v, carry);
        return Result::Continue;
    }
    if ((hw1 & 0xFE00) == 0xF800) { // load/store single
        const bool sign = B(hw1, 8), L = B(hw1, 4);
        const unsigned size = Bits(hw1, 6, 5), rn = Bits(hw1, 3, 0), rt = Bits(hw2, 15, 12);
        if (size == 3 || (sign && !L) || (sign && size == 2)) return Result::Fallback;
        if (rt == 15) return Result::Fallback; // PLD/PLI, or a load to the PC
        if (rn == 15) { // literal
            if (!L) return Result::Fallback;
            t.LoadStore(true, size, sign, 15, rt, t.C(Bits(hw2, 11, 0)), B(hw1, 7), true, false);
            return Result::Continue;
        }
        if (B(hw1, 7)) { // imm12
            t.LoadStore(L, size, sign, rn, rt, t.C(Bits(hw2, 11, 0)), true, true, false);
            return Result::Continue;
        }
        if (B(hw2, 11)) { // imm8 with P U W
            const bool P = B(hw2, 10), U = B(hw2, 9), Wb = B(hw2, 8);
            if (P && U && !Wb) return Result::Fallback; // unprivileged (LDRT...)
            if (!P && !Wb) return Result::Fallback;
            t.LoadStore(L, size, sign, rn, rt, t.C(Bits(hw2, 7, 0)), U, P, Wb);
            return Result::Continue;
        }
        if (Bits(hw2, 11, 6) == 0) { // register, LSL #imm2
            const u32 off = t.Op2(Opc::Shl, t.R(Bits(hw2, 3, 0)), t.C(Bits(hw2, 5, 4)));
            t.LoadStore(L, size, sign, rn, rt, off, true, true, false);
            return Result::Continue;
        }
        return Result::Fallback;
    }
    if ((hw1 & 0xFFF0) == 0xFB00 && Bits(hw2, 7, 4) == 0) { // MUL / MLA
        const unsigned rn = Bits(hw1, 3, 0), ra = Bits(hw2, 15, 12), rd = Bits(hw2, 11, 8), rm = Bits(hw2, 3, 0);
        u32 p = t.Op2(Opc::Mul, t.R(rn), t.R(rm));
        if (ra != 15) p = t.Op2(Opc::Add, p, t.R(ra));
        t.W(rd, p);
        return Result::Continue;
    }
    return Result::Fallback;
}
} // namespace

Block TranslateA32(GuestMemory& mem, u32 pc, bool thumb, const TranslateOptions& opt) {
    Block b;
    b.pc = pc;
    const u32 page_end = (pc | 0xFFF) + 1; // 0 when pc is in the last page of the 4 GiB space
    auto fits = [&](u32 a, unsigned n) { return page_end == 0 ? a <= 0xFFFFFFFFu - (n - 1) : a + n <= page_end && a + n > a; };
    auto interp = [&](u32 at, unsigned size, u32 index) {
        Inst g{Opc::GuestInst}; g.imm = at; g.aux = static_cast<u8>(index); b.Emit(g);
        Inst f{Opc::Interp}; f.imm = size | (thumb ? kA32InterpThumb : 0); b.Emit(f);
        ++b.interp_fallbacks;
    };
    u32 at = pc;
    const unsigned align = thumb ? 1 : 3;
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
        const cpu::HaltInfo cls = thumb ? cpu::A32Interpreter::ClassifyThumb(word) : cpu::A32Interpreter::ClassifyArm(word);
        if (!opt.interp_only && cls.reason == cpu::Halt::None) {
            Tr t{b, at, thumb};
            r = thumb ? (size == 2 ? TranslateThumb16(t, word) : TranslateThumb32(t, word)) : TranslateArm(t, word);
            if (r == Result::Fallback) b.code.resize(mark + 1); // drop anything emitted before giving up
        }
        if (r == Result::EndBlock) return b;
        if (r == Result::Fallback) {
            b.code.resize(mark); // the helper below emits its own marker
            interp(at, size, n);
            // Halting instructions end the block (the helper stops it); everything else continues
            // unless the helper sees that the instruction changed the PC, state or IT block.
            if (cls.reason != cpu::Halt::None) { b.Emit(Inst{Opc::Exit}); return b; }
        }
        at += size;
        if (at == 0) break; // wrapped around the address space
    }
    Inst p{Opc::Const, Ty::I64}; p.imm = at; const u32 v = b.Emit(p);
    Inst s{Opc::SetPC}; s.a = v; b.Emit(s);
    b.Emit(Inst{Opc::Exit});
    return b;
}

} // namespace nexus::jit
