// SPDX-License-Identifier: GPL-3.0-or-later
// Internal to the recompiler's AArch32 front end (a32_translate.cpp, a32_translate_fp.cpp): the instruction being
// translated and what its translations are made of. Original NEXUS code.
#pragma once
#include "jit/a32_translate.h"

namespace nexus::jit::a32 {

constexpr u32 kNone = ~0u; // "no value" (an unchanged shifter carry)

// A32 data-processing opcodes (bits 24..21), plus ORN (T32 only)
enum Dp : unsigned { AND, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN, ORN };

struct Tr {
    Block& b;
    u32 pc;          // address of the instruction being translated
    bool thumb;
    unsigned size;   // of the instruction
    u8 it = 0;       // CPSR.IT for it (T32): not 0 inside an IT block
    u8 it_after = 0; // and after it
    u32 cond = kNone; // I1 value: the instruction's condition holds (conditional instructions)
    bool part = false; // a part that may be passed over is open
    const TranslateOptions* opt = nullptr;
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
    u32 Field(StateField f) { Inst x{Opc::GetField, Ty::I32}; x.aux = f; return b.Emit(x); }
    void SetField(StateField f, u32 v) { Inst x{Opc::SetField}; x.aux = f; x.a = v; b.Emit(x); }
    // Everything the instruction does from here on only happens when its condition holds. (Simple results use Select
    // instead: W and SetFlags.)
    void When() {
        if (cond == kNone) return;
        Inst x{Opc::SkipUnless}; x.a = cond; b.Emit(x);
        cond = kNone;
        part = true;
    }
    // The interpreter runs the instruction in place of what follows if c holds. Only before its first effect, and after
    // When().
    void InterpIf(u32 c) {
        Inst x{Opc::InterpIf}; x.a = c; x.imm = A32InterpArg(size, thumb, it_after); b.Emit(x);
        part = true;
    }
    void EndPart() { if (part) b.Emit(Inst{Opc::SkipEnd}); part = false; }
    // The instruction is complete: what its place in an IT block adds.
    void Finish() { EndPart(); if (it) SetField(kFieldIt, C(it_after)); }
    u32 S(unsigned n) { Inst x{Opc::GetS, Ty::I32}; x.aux = static_cast<u8>(n); return b.Emit(x); } // n: 0..63 (see GetS)
    void SetS(unsigned n, u32 v) { Inst x{Opc::SetS}; x.aux = static_cast<u8>(n); x.a = v; b.Emit(x); }
    u32 D(unsigned n) { Inst x{Opc::GetV, Ty::I64}; x.aux = static_cast<u8>(n >> 1); x.imm = n & 1; return b.Emit(x); }
    void SetD(unsigned n, u32 v) { Inst x{Opc::SetV}; x.aux = static_cast<u8>(n >> 1); x.imm = n & 1; x.a = v; b.Emit(x); }
    u32 Next() const { return pc + size; }
    void Exit() { b.Emit(Inst{Opc::Exit}); }
    u32 NonZero(u32 v, Ty t = Ty::I32) { return CondHolds(1, Op1(Opc::Nzcv, Op1(Opc::LogicF, v, t), Ty::I8)); }
    u32 Compare(unsigned c, u32 v, u32 k) { return CondHolds(c, Op1(Opc::Nzcv, Op2(Opc::SubF, v, k), Ty::I8)); }
    // A branch to a computed target ends the block. interwork: bit 0 is the next state, and an ARM target with bit 1
    // set is the interpreter's (CheckTarget, before the instruction's first effect).
    void BeginBranch() { if (cond != kNone) SetPC(C(Next(), Ty::I64)); When(); }
    void CheckTarget(u32 v) { InterpIf(Compare(0, Op2(Opc::And, v, C(3)), C(2))); }
    void BranchTo(u32 v, bool interwork) {
        if (interwork) SetField(kFieldThumb, Op2(Opc::And, v, C(1)));
        SetPC(Op2(Opc::And, v, C(~1u)));
        Finish();
        Inst x{Opc::Exit}; x.aux = 1; b.Emit(x);
    }
    void Branch(u32 target) { // unconditional or conditional (cond) branch to a constant target; ends the block
        const u32 next = Next();
        Finish();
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
    // With the PC as the destination it ends the block (S is then not set: that is an exception return).
    void DataOp(unsigned op, bool S, unsigned rn, unsigned rd, u32 operand, u32 carry) {
        const bool test = op >= TST && op <= CMN;
        const bool branch = !test && rd == 15;
        if (branch) BeginBranch();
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
        default: break;
        }
        if (branch) {
            if (!thumb) CheckTarget(r);
            BranchTo(r, !thumb);
        } else if (S) {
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
    void SetNZKeepCV(u32 r, Ty ty = Ty::I32) { // multiplies: N, Z from the result, C and V unchanged
        const u32 nz = Op2(Opc::And, Op1(Opc::Nzcv, Op1(Opc::LogicF, r, ty), Ty::I8), C(0xC));
        SetFlags(Op2(Opc::Or, nz, Op2(Opc::And, Flags(), C(3))));
    }

    // Shift by a register's low byte. Amounts from the width up are what 64-bit shifts of a wider value give.
    u32 ShiftReg(u32 v, unsigned type, u32 amount, u32& carry) {
        const u32 n = Op2(Opc::And, amount, C(0xFF));
        const u32 none = Compare(0, n, C(0));
        u32 r;
        if (type == 3) {
            r = Op2(Opc::Ror, v, Op2(Opc::And, n, C(31)));
            carry = Op2(Opc::Lshr, r, C(31));
        } else {
            const u32 k = Op3(Opc::Select, Compare(8, n, C(63)), C(63), n);
            if (type == 0) {
                const u32 t = Op2(Opc::Shl, Wide(v), k, Ty::I64);
                r = Low(t);
                carry = Op2(Opc::And, Low(Op2(Opc::Lshr, t, C(32), Ty::I64)), C(1));
            } else {
                const u32 wide = type == 1 ? Wide(v) : Op1(Opc::SExt32, v, Ty::I64);
                const Opc op = type == 1 ? Opc::Lshr : Opc::Ashr;
                r = Low(Op2(op, wide, k, Ty::I64));
                carry = Op2(Opc::And, Low(Op2(op, Op2(Opc::Shl, wide, C(1), Ty::I64), k, Ty::I64)), C(1));
            }
        }
        carry = Op3(Opc::Select, none, CarryBit(), carry);
        return r;
    }
    u32 Wide(u32 v) { return Op1(Opc::ZExt32, v, Ty::I64); }
    u32 Low(u32 v) { return Op1(Opc::ZExt32, v); }
    u32 High(u32 v) { return Low(Op2(Opc::Lshr, v, C(32), Ty::I64)); }
    u32 Pair(u32 lo, u32 hi) { return Op2(Opc::Or, Wide(lo), Op2(Opc::Shl, Wide(hi), C(32), Ty::I64), Ty::I64); }
    u32 Load(u32 addr, unsigned log2) { Inst x{Opc::Load, log2 == 3 ? Ty::I64 : Ty::I32}; x.aux = static_cast<u8>(log2); x.a = addr; return b.Emit(x); }
    void Store(u32 addr, unsigned log2, u32 v) { Inst x{Opc::Store}; x.aux = static_cast<u8>(log2); x.a = addr; x.b = v; b.Emit(x); }
    // The accesses of `bytes` bytes that follow are word-aligned and in one page (so the first one's fault, if any, is
    // the instruction's, before it did anything); the interpreter takes the others.
    void CheckRun(u32 addr, u32 bytes) {
        InterpIf(Compare(8, Op2(Opc::Ror, Op2(Opc::And, addr, C(0xFFF)), C(2)), C((0x1000 - bytes) >> 2)));
    }
    // LDM and STM: the registers of `list` from `start` upwards. wb: the base's new value, or kNone.
    // Returns true when it ended the block (the PC loaded).
    bool Multiple(bool load, unsigned rn, u32 list, u32 start, u32 wb) {
        const u32 count = static_cast<u32>(__builtin_popcount(list));
        CheckRun(start, 4 * count);
        unsigned regs[16];
        u32 n = 0;
        for (unsigned r = 0; r < 16; ++r) if (list >> r & 1) regs[n++] = r;
        const auto at = [&](u32 k) { return k ? Op2(Opc::Add, start, C(4 * k)) : start; };
        if (!load) {
            const auto two = [&](u32 k) { const u32 lo = R(regs[k]), hi = R(regs[k + 1]); return Pair(lo, hi); };
            u32 k = 0;
            for (; k + 3 < n; k += 4) { Inst x{Opc::StorePair}; x.aux = 3; x.b = two(k); x.c = two(k + 2); x.a = at(k); b.Emit(x); }
            for (; k < n; k += 2) {
                if (k + 1 < n) Store(at(k), 3, two(k));
                else Store(at(k), 2, R(regs[k]));
            }
            if (wb != kNone) W(rn, wb);
            return false;
        }
        u32 target = kNone, first = kNone; // (the lowest word first: a fault names it)
        if (list >> 15) {
            --n;
            if (n) first = Load(start, n > 1 ? 3 : 2);
            target = Load(at(n), 2);
            CheckTarget(target);
        }
        u32 k = 0;
        const auto two = [&](u32 v, u32 to) { W(regs[to], Low(v)); W(regs[to + 1], High(v)); };
        for (; first == kNone && k + 3 < n; k += 4) {
            Inst x{Opc::LoadPair, Ty::I64}; x.aux = 3; x.a = at(k);
            const u32 v = b.Emit(x), second = b.Emit(Inst{Opc::Second, Ty::I64});
            two(v, k);
            two(second, k + 2);
        }
        for (; k < n; k += 2) {
            if (k + 1 < n) { const u32 v = k || first == kNone ? Load(at(k), 3) : first; W(regs[k], Low(v)); W(regs[k + 1], High(v)); }
            else W(regs[k], k || first == kNone ? Load(at(k), 2) : first);
        }
        if (wb != kNone) W(rn, wb);
        if (target == kNone) return false;
        BranchTo(target, true);
        return true;
    }
    // LDRD / STRD
    void Dual(bool load, unsigned rn, unsigned rt, unsigned rt2, u32 offset, bool add, bool index, bool wback) {
        When();
        const u32 base = rn == 15 ? C(PcVal() & ~3u) : R(rn);
        const u32 off_addr = Op2(add ? Opc::Add : Opc::Sub, base, offset), addr = index ? off_addr : base;
        CheckRun(addr, 8);
        if (load) { const u32 v = Load(addr, 3); W(rt, Low(v)); W(rt2, High(v)); }
        else { const u32 lo = R(rt), hi = R(rt2); Store(addr, 3, Pair(lo, hi)); }
        if (wback) W(rn, off_addr);
    }
    // The exclusives and the acquire/release forms, at R[rn] + offset. kind: 0 acquire/release only, 1 both, 2 exclusive only.
    void Exclusive(bool load, unsigned kind, unsigned log2, unsigned rn, u32 offset, unsigned rt, unsigned rt2, unsigned rd) {
        When();
        const u32 addr = offset ? Op2(Opc::Add, R(rn), C(offset)) : R(rn);
        if (log2) InterpIf(NonZero(Op2(Opc::And, addr, C((1u << log2) - 1))));
        const auto fence = [&](u8 k) { Inst x{Opc::Fence}; x.aux = k; b.Emit(x); };
        if (load) {
            const u32 v = Load(addr, log2);
            if (kind) { Inst x{Opc::SetExcl}; x.a = addr; x.b = v; x.aux = static_cast<u8>(1u << log2); b.Emit(x); }
            if (log2 == 3) { W(rt, Low(v)); W(rt2, High(v)); } else W(rt, v);
            if (kind < 2) fence(kFenceLoads);
            return;
        }
        const u32 v = log2 == 3 ? Pair(R(rt), R(rt2)) : R(rt);
        if (!kind) { fence(kFenceWeak); Store(addr, log2, v); fence(kFenceFull); return; }
        Inst h{Opc::ExclHolds, Ty::I1}; h.a = addr; h.aux = static_cast<u8>(1u << log2);
        const u32 ok = b.Emit(h);
        b.Emit(Inst{Opc::ClearExcl});
        if (kind == 1) fence(kFenceWeak);
        Inst s{Opc::StoreExcl, Ty::I64}; s.aux = static_cast<u8>(log2); s.a = addr; s.b = v; s.c = ok;
        const u32 stored = b.Emit(s);
        W(rd, Op2(Opc::Xor, Low(stored), C(1)));
        if (kind == 1) fence(kFenceWeak);
    }
    void OrQ(u32 holds) { SetField(kFieldQ, Op2(Opc::Or, Field(kFieldQ), Low(holds))); }

    // Single load/store. size: log2 bytes; base 15 reads Align(PC, 4). Returns true when it ended the block (the PC
    // loaded).
    bool LoadStore(bool load, unsigned size, bool sign, unsigned rn, unsigned rt, u32 offset, bool add, bool index, bool wback) {
        if (load && rt == 15) BeginBranch(); else When();
        const u32 base = rn == 15 ? C(PcVal() & ~3u) : R(rn);
        const u32 off_addr = Op2(add ? Opc::Add : Opc::Sub, base, offset);
        const u32 addr = index ? off_addr : base;
        if (load) {
            Inst x{Opc::Load, Ty::I32}; x.aux = static_cast<u8>(size); x.a = addr;
            u32 v = b.Emit(x);
            if (sign) v = Op1(size == 0 ? Opc::SExt8 : Opc::SExt16, v);
            if (rt == 15) {
                CheckTarget(v);
                if (wback) W(rn, off_addr);
                BranchTo(v, true);
                return true;
            }
            if (wback) W(rn, off_addr);
            W(rt, v);
        } else {
            const u32 v = R(rt);
            Inst x{Opc::Store}; x.aux = static_cast<u8>(size); x.a = addr; x.b = v; b.Emit(x);
            if (wback) W(rn, off_addr);
        }
        return false;
    }
};

enum class Result { Continue, EndBlock, Fallback, FallbackEnds /* the interpreter runs it and the block ends */ };

// Coprocessor 10 and 11 and Advanced SIMD instructions, in their A32 encoding (a32_translate_fp.cpp).
Result TranslateVfp(Tr& t, u32 w);
Result TranslateNeon(Tr& t, u32 w); // 1111 001U
Result TranslateNeonLdSt(Tr& t, u32 w); // 1111 0100

inline u32 Bits(u32 w, unsigned hi, unsigned lo) { return (w >> lo) & ((2u << (hi - lo)) - 1); }
inline bool B(u32 w, unsigned n) { return (w >> n) & 1; }
inline u32 SignExtend(u32 v, unsigned bits) { const u32 m = 1u << (bits - 1); return (v ^ m) - m; }
inline u32 Ror32(u32 v, unsigned r) { r &= 31; return r ? (v >> r) | (v << (32 - r)) : v; }

} // namespace nexus::jit::a32
