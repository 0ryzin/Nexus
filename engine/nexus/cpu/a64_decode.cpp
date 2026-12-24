// SPDX-License-Identifier: GPL-3.0-or-later
#include "cpu/a64_decode.h"

namespace nexus::cpu {
namespace {

constexpr u32 Bits(u32 w, unsigned hi, unsigned lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1u); }
constexpr bool Bit(u32 w, unsigned b) { return (w >> b) & 1u; }
constexpr i64 SignExtend(u64 v, unsigned bits) {
    const u64 m = 1ull << (bits - 1);
    return static_cast<i64>((v ^ m) - m);
}
constexpr u64 Ones(unsigned n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }

u64 RorBits(u64 v, unsigned r, unsigned size) {
    r %= size;
    if (r == 0) return v & Ones(size);
    return ((v >> r) | (v << (size - r))) & Ones(size);
}

Inst Make(Op op, u32 w, const char* name) {
    Inst i;
    i.op = op;
    i.raw = w;
    i.name = name;
    i.sf = Bit(w, 31);
    i.rd = Bits(w, 4, 0);
    i.rn = Bits(w, 9, 5);
    i.rm = Bits(w, 20, 16);
    return i;
}
Inst Undef(u32 w) { return Make(Op::Undefined, w, "undefined"); }
Inst Unsup(u32 w, const char* what) { return Make(Op::Unsupported, w, what); }

Inst DecodeDpImm(u32 w) {
    const u32 op0 = Bits(w, 25, 23);
    if (op0 <= 1) { // PC-relative addressing
        Inst i = Make(Op::PcRel, w, Bit(w, 31) ? "adrp" : "adr");
        const i64 imm = SignExtend((Bits(w, 23, 5) << 2) | Bits(w, 30, 29), 21);
        i.opc = Bit(w, 31);
        i.imm = i.opc ? imm * 4096 : imm;
        return i;
    }
    if (op0 == 2) { // add/subtract immediate
        Inst i = Make(Op::AddSubImm, w, "addsub");
        i.sub = Bit(w, 30);
        i.set_flags = Bit(w, 29);
        i.imm = Bits(w, 21, 10) << (Bit(w, 22) ? 12 : 0);
        if (Bit(w, 23)) return Undef(w); // sh = 1x reserved (op0 == 3 handled below)
        i.name = i.sub ? (i.set_flags ? "subs" : "sub") : (i.set_flags ? "adds" : "add");
        return i;
    }
    if (op0 == 3) return Undef(w); // add/sub immediate with tags (MTE) is not in the base set
    if (op0 == 4) { // logical immediate
        Inst i = Make(Op::LogicalImm, w, "logical");
        i.opc = Bits(w, 30, 29);
        i.n = Bit(w, 22);
        if (!i.sf && i.n) return Undef(w);
        const u8 immr = Bits(w, 21, 16);
        i.imms = Bits(w, 15, 10);
        if (!DecodeBitMasks(i.n, i.imms, immr, true, i.sf ? 64 : 32, i.wmask, i.tmask)) return Undef(w);
        static const char* const names[] = {"and", "orr", "eor", "ands"};
        i.name = names[i.opc];
        i.set_flags = i.opc == 3;
        return i;
    }
    if (op0 == 5) { // move wide immediate
        Inst i = Make(Op::MoveWide, w, "movewide");
        i.opc = Bits(w, 30, 29);
        if (i.opc == 1) return Undef(w);
        const u32 hw = Bits(w, 22, 21);
        if (!i.sf && hw > 1) return Undef(w);
        i.amount = hw * 16;
        i.imm = Bits(w, 20, 5);
        i.name = i.opc == 0 ? "movn" : (i.opc == 2 ? "movz" : "movk");
        return i;
    }
    if (op0 == 6) { // bitfield
        Inst i = Make(Op::Bitfield, w, "bitfield");
        i.opc = Bits(w, 30, 29);
        if (i.opc == 3) return Undef(w);
        i.n = Bit(w, 22);
        if (i.n != i.sf) return Undef(w);
        i.amount = Bits(w, 21, 16); // immr
        i.imms = Bits(w, 15, 10);
        if (!i.sf && (Bit(w, 21) || Bit(w, 15))) return Undef(w); // immr/imms bit 5 must be 0 in 32-bit
        if (!DecodeBitMasks(i.n, i.imms, i.amount, false, i.sf ? 64 : 32, i.wmask, i.tmask)) return Undef(w);
        i.name = i.opc == 0 ? "sbfm" : (i.opc == 1 ? "bfm" : "ubfm");
        return i;
    }
    // op0 == 7: extract
    Inst i = Make(Op::Extract, w, "extr");
    if (Bits(w, 30, 29) != 0 || Bit(w, 21)) return Undef(w);
    i.n = Bit(w, 22);
    if (i.n != i.sf) return Undef(w);
    i.imms = Bits(w, 15, 10);
    if (!i.sf && Bit(w, 15)) return Undef(w);
    return i;
}

Inst DecodeBranchSys(u32 w) {
    const u32 op0 = Bits(w, 31, 29), op1 = Bits(w, 25, 22);
    if (op0 == 0 || op0 == 4) { // unconditional branch, immediate
        Inst i = Make(Op::Branch, w, Bit(w, 31) ? "bl" : "b");
        i.opc = Bit(w, 31); // link
        i.imm = SignExtend(Bits(w, 25, 0), 26) * 4;
        return i;
    }
    if (op0 == 1 || op0 == 5) {
        if (!Bit(w, 25)) { // compare and branch
            Inst i = Make(Op::CompareBranch, w, Bit(w, 24) ? "cbnz" : "cbz");
            i.opc = Bit(w, 24);
            i.imm = SignExtend(Bits(w, 23, 5), 19) * 4;
            i.rd = Bits(w, 4, 0); // Rt
            return i;
        }
        Inst i = Make(Op::TestBranch, w, Bit(w, 24) ? "tbnz" : "tbz"); // test and branch
        i.opc = Bit(w, 24);
        i.amount = (Bit(w, 31) << 5) | Bits(w, 23, 19);
        i.imm = SignExtend(Bits(w, 18, 5), 14) * 4;
        return i;
    }
    if (op0 == 2) { // conditional branch (immediate)
        if (Bit(w, 25) || Bit(w, 24) || Bit(w, 4)) return Undef(w); // 0101010 0 ... o0 = 0 only
        Inst i = Make(Op::BranchCond, w, "b.cond");
        i.cond = Bits(w, 3, 0);
        i.imm = SignExtend(Bits(w, 23, 5), 19) * 4;
        return i;
    }
    if (op0 == 6) {
        if (!Bit(w, 25) && !Bit(w, 24)) { // exception generation: 11010100 opc imm16 op2 LL
            const u32 opc = Bits(w, 23, 21), op2 = Bits(w, 4, 2), ll = Bits(w, 1, 0);
            if (op2 != 0) return Undef(w);
            Inst i = Make(Op::Undefined, w, "exception");
            i.imm = Bits(w, 20, 5);
            if (opc == 0 && ll == 1) { i.op = Op::Svc; i.name = "svc"; return i; }
            if (opc == 1 && ll == 0) { i.op = Op::Brk; i.name = "brk"; return i; }
            if ((opc == 0 && (ll == 2 || ll == 3)) || (opc == 2 && ll == 0) || (opc == 5 && ll >= 1 && ll <= 3))
                return Unsup(w, "exception (HVC/SMC/HLT/DCPS)"); // valid, not used by guest code
            return Undef(w);
        }
        if (Bits(w, 31, 22) == 0x354) { // system instructions: 1101010100 L ...
            const bool l = Bit(w, 21);
            const u32 op0s = Bits(w, 20, 19), op1s = Bits(w, 18, 16), crn = Bits(w, 15, 12), crm = Bits(w, 11, 8),
                      op2s = Bits(w, 7, 5);
            if (!l && op0s == 0 && crn == 2 && Bits(w, 4, 0) == 31) {
                Inst i = Make(Op::Hint, w, "hint"); // NOP, YIELD, WFE, WFI, SEV, SEVL and the reserved hints
                i.imm = (crm << 3) | op2s;
                return i;
            }
            if (!l && op0s == 0 && crn == 3 && Bits(w, 4, 0) == 31 && op1s == 3) {
                if (op2s == 2) { Inst i = Make(Op::ClearExcl, w, "clrex"); return i; }
                if (op2s == 4 || op2s == 5 || op2s == 6) {
                    Inst i = Make(Op::Barrier, w, op2s == 4 ? "dsb" : (op2s == 5 ? "dmb" : "isb"));
                    return i;
                }
                if (op2s == 7 && crm == 0) return Make(Op::Barrier, w, "sb"); // (FEAT_SB: speculation only)
                return Undef(w);
            }
            if (op0s == 1) {
                if (l) return Unsup(w, "SYSL");
                Inst i = Make(Op::Sys, w, "sys");
                i.imm = (static_cast<i64>(op1s) << 11) | (crn << 7) | (crm << 3) | op2s;
                return i;
            }
            if (op0s >= 2) { // MRS / MSR (register): op0 is 2 or 3
                Inst i = Make(l ? Op::Mrs : Op::Msr, w, l ? "mrs" : "msr");
                // pack op0:op1:CRn:CRm:op2 into imm so the interpreter can match registers by value
                i.imm = (static_cast<i64>(op0s) << 14) | (op1s << 11) | (crn << 7) | (crm << 3) | op2s;
                return i;
            }
            if (op0s == 0 && !l && crn == 4 && Bits(w, 4, 0) == 31) { // MSR (immediate): PSTATE fields
                if (op1s == 0 && op2s <= 2 && crm == 0) { // CFINV, XAFLAG, AXFLAG
                    static const char* const names[] = {"cfinv", "xaflag", "axflag"};
                    Inst i = Make(Op::FlagOp, w, names[op2s]);
                    i.opc = static_cast<u8>(3 + op2s);
                    return i;
                }
                if (op1s == 3 && (op2s == 1 || op2s == 2)) return Make(Op::Hint, w, op2s == 1 ? "msr ssbs" : "msr dit"); // (timing and speculation: nothing here)
            }
            return Unsup(w, "system instruction");
        }
        if (Bits(w, 31, 25) == 0x6B) { // unconditional branch (register): 1101011 opc op2 op3 Rn op4
            const u32 opc = Bits(w, 24, 21), op2 = Bits(w, 20, 16), op3 = Bits(w, 15, 10), op4 = Bits(w, 4, 0);
            if (op2 != 0x1F || op3 != 0 || op4 != 0) {
                // BRAA, BLRAA, RETAA and their kin. Pointers are never signed here (Op::PointerAuth), so there is nothing to check.
                const bool zero = opc < 3, modifier = opc == 8 || opc == 9;
                if (op2 == 0x1F && op3 >> 1 == 1 && (modifier || (zero && op4 == 31 && (opc != 2 || Bits(w, 9, 5) == 31)))) {
                    static const char* const names[2][3] = {{"braaz", "blraaz", "retaa"}, {"braa", "blraa", ""}};
                    Inst i = Make(Op::BranchReg, w, names[modifier][opc & 7]);
                    i.opc = opc & 7;
                    if (i.opc == 2) i.rn = 30;
                    return i;
                }
                return Undef(w);
            }
            if (opc > 2) return opc == 4 || opc == 5 ? Unsup(w, "eret/drps") : Undef(w);
            Inst i = Make(Op::BranchReg, w, opc == 0 ? "br" : (opc == 1 ? "blr" : "ret"));
            i.opc = opc;
            return i;
        }
    }
    (void)op1;
    return Undef(w);
}

// SIMD&FP load/store register (V = 1): B, H, S, D and Q registers, all four addressing forms.
Inst DecodeVecLoadStore(u32 w) {
    const u32 size = Bits(w, 31, 30), opc = Bits(w, 23, 22);
    unsigned lg;
    if (opc >= 2) {
        if (size != 0) return Undef(w);
        lg = 4; // 128-bit Q register
    } else {
        lg = size;
    }
    Inst i = Make(Op::LoadStoreImm, w, (opc & 1) ? "ldr" : "str");
    i.vec = true;
    i.sf = false;
    i.size = static_cast<u8>(lg);
    i.load = opc & 1;
    if (Bit(w, 24)) {
        i.imm = static_cast<i64>(Bits(w, 21, 10)) << lg;
        i.index = Index::Offset;
    } else if (!Bit(w, 21)) {
        const u32 kind = Bits(w, 11, 10); // 00 unscaled, 01 post, 10 unprivileged (no SIMD&FP form), 11 pre
        if (kind == 2) return Undef(w);
        i.imm = SignExtend(Bits(w, 20, 12), 9);
        i.index = kind == 1 ? Index::PostIndex : (kind == 3 ? Index::PreIndex : Index::Offset);
    } else {
        if (Bits(w, 11, 10) != 2) return Undef(w);
        i.op = Op::LoadStoreReg;
        i.shift = Bits(w, 15, 13);
        i.amount = Bit(w, 12) ? lg : 0;
        if (!(i.shift == 2 || i.shift == 3 || i.shift == 6 || i.shift == 7)) return Undef(w);
    }
    return i;
}

// size 111 0 00 A R 1 Rs o3 opc 00 Rn Rt
Inst DecodeAtomic(u32 w) {
    const u32 opc = Bits(w, 14, 12);
    const bool o3 = Bit(w, 15), acquire = Bit(w, 23), release = Bit(w, 22);
    if (o3 && opc == 4) { // LDAPR: a load with acquire (RCpc); here LDAR
        if (!acquire || release || Bits(w, 20, 16) != 31) return Undef(w);
        Inst i = Make(Op::LoadStoreExcl, w, "ldapr");
        i.size = Bits(w, 31, 30);
        i.sf = false;
        i.load = true;
        i.opc = 5;
        return i;
    }
    if (o3 && opc != 0) return Undef(w); // (ST64B and LD64B: not in this processor)
    static const char* const names[] = {"ldadd", "ldclr", "ldeor", "ldset", "ldsmax", "ldsmin", "ldumax", "ldumin", "swp"};
    Inst i = Make(Op::Atomic, w, names[o3 ? 8 : opc]);
    i.opc = static_cast<u8>(o3 ? 8 : opc);
    i.size = Bits(w, 31, 30);
    i.sf = i.size == 3;
    return i;
}

Inst DecodeLoadStore(u32 w) {
    // Advanced SIMD load/store structures: 0 Q 0011 0 ... (bit 31 clear, bits 29:25 = 00110)
    if (Bit(w, 31) == 0 && Bits(w, 29, 25) == 0b00110) return DecodeSimdLdSt(w);
    const u32 op0 = Bits(w, 31, 28), op1 = Bit(w, 26), op2 = Bits(w, 24, 23);
    const bool v = op1;
    // exclusive and ordered: xx00 1000
    if ((op0 & 3) == 0 && Bits(w, 29, 24) == 0x08) {
        if (v) return Undef(w);
        Inst i = Make(Op::LoadStoreExcl, w, "exclusive");
        i.sf = false;
        i.size = Bits(w, 31, 30);
        i.load = Bit(w, 22);
        const bool o2 = Bit(w, 23), o1 = Bit(w, 21), o0 = Bit(w, 15);
        i.rt2 = Bits(w, 14, 10);
        i.opc = (o2 << 2) | (o1 << 1) | o0;
        if (o1) {
            if (o2) { // CAS, CASA, CASL, CASAL and B, H
                if (i.rt2 != 31) return Undef(w);
                i.op = Op::CompareSwap;
                i.name = "cas";
                return i;
            }
            if (i.size < 2) { // CASP: size 0 is two 32-bit registers, 1 two 64-bit ones
                if (i.rt2 != 31 || (i.rm & 1) || (i.rd & 1)) return Undef(w);
                i.op = Op::CompareSwap;
                i.sub = true;
                i.size = static_cast<u8>(i.size + 2);
                i.name = "casp";
                return i;
            }
            i.sub = true; // exclusive pair: LDXP, LDAXP, STXP, STLXP
            if (i.load && i.rd == i.rt2) return Undef(w); // UNPREDICTABLE: Rt == Rt2
            // Rs is a "should be one" field for LDXP/LDAXP: rejected like LDXR (see below).
            if (i.load && i.rm != 31) return Undef(w);
            i.name = i.load ? (o0 ? "ldaxp" : "ldxp") : (o0 ? "stlxp" : "stxp");
            return i;
        }
        // Rt2 is a "should be one" field everywhere, Rs too except for the status register of STXR/STLXR.
        // A load or an ordered load/store with them not 11111 is UNPREDICTABLE: reported as undefined.
        // (STXR/STLXR with Rt2 != 11111 is accepted, as the common disassemblers do.)
        if (!o2) {
            if (i.load && (i.rt2 != 31 || i.rm != 31)) return Undef(w);
            i.name = i.load ? (o0 ? "ldaxr" : "ldxr") : (o0 ? "stlxr" : "stxr");
        } else {
            if (i.rt2 != 31 || i.rm != 31) return Undef(w);
            i.name = i.load ? (o0 ? "ldar" : "ldlar") : (o0 ? "stlr" : "stllr");
        }
        return i;
    }
    // compare-and-swap, SWP/LDADD etc. (atomics): size 1xx, Bit 21 = 1 with ...
    if ((op0 & 3) == 3 && Bits(w, 29, 27) == 7 && Bit(w, 24) == 0 && Bit(w, 21) && Bits(w, 11, 10) == 0)
        return v ? Undef(w) : DecodeAtomic(w);
    if ((op0 & 3) == 1 && Bits(w, 29, 27) == 3 && !v && Bits(w, 25, 24) == 0 && false) return Undef(w);
    // load register (literal): opc 011 V 00 imm19 Rt
    if ((op0 & 3) == 1 && Bits(w, 29, 27) == 3 && Bits(w, 25, 24) == 0) {
        if (v) {
            const u32 vopc = Bits(w, 31, 30);
            if (vopc == 3) return Undef(w);
            Inst i = Make(Op::LoadLiteral, w, "ldr (literal)");
            i.vec = true; i.sf = false; i.load = true;
            i.size = static_cast<u8>(2 + vopc);
            i.imm = SignExtend(Bits(w, 23, 5), 19) * 4;
            return i;
        }
        Inst i = Make(Op::LoadLiteral, w, "ldr (literal)");
        i.opc = Bits(w, 31, 30);
        i.imm = SignExtend(Bits(w, 23, 5), 19) * 4;
        i.rd = Bits(w, 4, 0);
        i.sf = i.opc == 1;
        i.sign_extend = i.opc == 2;
        i.name = i.opc == 0 ? "ldr" : (i.opc == 1 ? "ldr" : (i.opc == 2 ? "ldrsw" : "prfm"));
        return i;
    }
    // load/store pair: opc 101 V type L imm7 Rt2 Rn Rt
    if (Bits(w, 29, 27) == 5) {
        const u32 opc = Bits(w, 31, 30);
        if (opc == 3) return Undef(w);
        if (v) {
            Inst i = Make(Op::LoadStorePair, w, "pair");
            i.vec = true; i.sf = false;
            i.opc = opc;
            i.load = Bit(w, 22);
            i.size = static_cast<u8>(2 + opc);
            i.rt2 = Bits(w, 14, 10);
            i.imm = SignExtend(Bits(w, 21, 15), 7) * (1 << i.size);
            i.index = op2 == 1 ? Index::PostIndex : (op2 == 3 ? Index::PreIndex : Index::Offset);
            if (i.load && i.rd == i.rt2) return Undef(w); // UNPREDICTABLE: LDP with Rt == Rt2
            i.name = i.load ? (op2 == 0 ? "ldnp" : "ldp") : (op2 == 0 ? "stnp" : "stp");
            return i;
        }
        Inst i = Make(Op::LoadStorePair, w, "pair");
        i.opc = opc;
        i.load = Bit(w, 22);
        if (opc == 1 && !i.load) return Undef(w); // STPSW does not exist
        i.size = opc == 2 ? 3 : 2;
        i.sf = opc == 2;
        i.sign_extend = opc == 1;
        i.rt2 = Bits(w, 14, 10);
        i.imm = SignExtend(Bits(w, 21, 15), 7) * (1 << i.size);
        i.index = op2 == 1 ? Index::PostIndex : (op2 == 3 ? Index::PreIndex : Index::Offset);
        if (opc == 1 && op2 == 0) return Undef(w); // there is no LDNPSW
        if (i.index != Index::Offset && i.rn != 31 && (i.rn == i.rd || i.rn == i.rt2)) return Undef(w); // UNPREDICTABLE: writeback to a transferred register
        if (i.load && i.rd == i.rt2) return Undef(w); // UNPREDICTABLE: LDP with Rt == Rt2
        i.name = i.load ? (opc == 1 ? "ldpsw" : (op2 == 0 ? "ldnp" : "ldp")) : (op2 == 0 ? "stnp" : "stp");
        return i;
    }
    // load/store register: size 111 V 0x opc ...
    if (Bits(w, 29, 27) == 7) {
        const u32 size = Bits(w, 31, 30), opc = Bits(w, 23, 22);
        if (v) return DecodeVecLoadStore(w);
        const bool unsigned_offset = Bit(w, 24);
        Inst i = Make(Op::LoadStoreImm, w, "ldst");
        i.size = size;
        if (unsigned_offset) {
            i.imm = static_cast<i64>(Bits(w, 21, 10)) << size;
            i.index = Index::Offset;
        } else if (!Bit(w, 21)) {
            const u32 kind = Bits(w, 11, 10); // 00 unscaled, 01 post, 10 unprivileged, 11 pre
            i.imm = SignExtend(Bits(w, 20, 12), 9);
            i.index = kind == 1 ? Index::PostIndex : (kind == 3 ? Index::PreIndex : Index::Offset);
        } else {
            if (Bits(w, 11, 10) != 2) {
                if (Bits(w, 11, 10) == 0) return DecodeAtomic(w);
                if (size == 3 && Bit(w, 10)) { // LDRAA, LDRAB: M in bit 23, a signed offset of ten bits in eights, W in bit 11
                    i.name = "ldraa";
                    i.load = true;
                    i.sf = true;
                    i.imm = SignExtend(Bit(w, 22) << 9 | Bits(w, 20, 12), 10) * 8;
                    i.index = Bit(w, 11) ? Index::PreIndex : Index::Offset;
                    if (i.index != Index::Offset && i.rn != 31 && i.rn == i.rd) return Undef(w);
                    return i;
                }
                return Undef(w);
            }
            i.op = Op::LoadStoreReg;
            i.shift = Bits(w, 15, 13); // option
            i.amount = Bit(w, 12) ? size : 0;
            if (!(i.shift == 2 || i.shift == 3 || i.shift == 6 || i.shift == 7)) return Undef(w);
        }
        // opc: 00 store, 01 load (zero-extend), 10 signed load to X, 11 signed load to W
        if (size == 3 && opc >= 2) {
            if (opc == 2) { // PRFM: a hint (no memory access); it has no pre/post-index or unprivileged form
                if (i.op == Op::LoadStoreImm && !unsigned_offset && Bits(w, 11, 10) != 0) return Undef(w);
                i.op = Op::Hint;
                i.name = "prfm";
                return i;
            }
            return Undef(w);
        }
        if (size == 2 && opc == 3) return Undef(w);
        i.load = opc != 0;
        // UNPREDICTABLE: a load that writes back to its own destination register (reported as undefined).
        // For stores the architecture says the same, but common disassemblers accept it, so NEXUS does too.
        if (i.load && i.index != Index::Offset && i.rn != 31 && i.rn == i.rd) return Undef(w);
        i.sign_extend = opc >= 2;
        i.to_64 = opc == 2;
        i.sf = size == 3 || (opc == 2);
        static const char* const names[4][4] = {{"strb", "ldrb", "ldrsb", "ldrsb"}, {"strh", "ldrh", "ldrsh", "ldrsh"},
                                                {"str", "ldr", "ldrsw", "undef"}, {"str", "ldr", "prfm", "undef"}};
        i.name = names[size][opc];
        return i;
    }
    // LDAPUR, STLUR and the signed loads: size 011001 opc 0 imm9 00 Rn Rt
    if (Bits(w, 29, 24) == 0x19 && !Bit(w, 21) && Bits(w, 11, 10) == 0) {
        const u32 size = Bits(w, 31, 30), opc = Bits(w, 23, 22);
        if ((size == 3 && opc >= 2) || (size == 2 && opc == 3)) return Undef(w);
        Inst i = Make(Op::LoadStoreImm, w, opc ? "ldapur" : "stlur");
        i.size = size;
        i.imm = SignExtend(Bits(w, 20, 12), 9);
        i.index = Index::Offset;
        i.load = opc != 0;
        i.sign_extend = opc >= 2;
        i.to_64 = opc == 2;
        i.sf = size == 3 || opc == 2;
        i.ordered = true;
        return i;
    }
    return Unsup(w, "load/store (other)");
}

Inst DecodeDpReg(u32 w) {
    const bool op1 = Bit(w, 28);
    const u32 op2 = Bits(w, 24, 21);
    if (!op1) {
        if ((op2 & 8) == 0) { // logical (shifted register)
            Inst i = Make(Op::LogicalShift, w, "logical");
            i.opc = Bits(w, 30, 29);
            i.shift = Bits(w, 23, 22);
            i.n = Bit(w, 21);
            i.amount = Bits(w, 15, 10);
            if (!i.sf && Bit(w, 15)) return Undef(w);
            i.set_flags = i.opc == 3;
            static const char* const names[2][4] = {{"and", "orr", "eor", "ands"}, {"bic", "orn", "eon", "bics"}};
            i.name = names[i.n][i.opc];
            return i;
        }
        if ((op2 & 1) == 0) { // add/subtract (shifted register)
            if (Bits(w, 23, 22) == 3) return Undef(w);
            Inst i = Make(Op::AddSubShift, w, "addsub");
            i.sub = Bit(w, 30);
            i.set_flags = Bit(w, 29);
            i.shift = Bits(w, 23, 22);
            i.amount = Bits(w, 15, 10);
            if (!i.sf && Bit(w, 15)) return Undef(w);
            i.name = i.sub ? (i.set_flags ? "subs" : "sub") : (i.set_flags ? "adds" : "add");
            return i;
        }
        // add/subtract (extended register)
        if (Bits(w, 23, 22) != 0) return Undef(w);
        Inst i = Make(Op::AddSubExt, w, "addsub");
        i.sub = Bit(w, 30);
        i.set_flags = Bit(w, 29);
        i.shift = Bits(w, 15, 13); // option
        i.amount = Bits(w, 12, 10);
        if (i.amount > 4) return Undef(w);
        i.name = i.sub ? (i.set_flags ? "subs" : "sub") : (i.set_flags ? "adds" : "add");
        return i;
    }
    switch (op2) {
    case 0: { // add/subtract with carry
        if (Bits(w, 15, 10) != 0) {
            if ((w & 0xFFE07C10u) == 0xBA000400u) return Make(Op::FlagOp, w, "rmif");
            if ((w & 0xFFFFBC1Fu) == 0x3A00080Du) { Inst i = Make(Op::FlagOp, w, Bit(w, 14) ? "setf16" : "setf8"); i.opc = static_cast<u8>(1 + Bit(w, 14)); return i; }
            return Undef(w);
        }
        Inst i = Make(Op::AddSubCarry, w, "adc");
        i.sub = Bit(w, 30);
        i.set_flags = Bit(w, 29);
        i.name = i.sub ? (i.set_flags ? "sbcs" : "sbc") : (i.set_flags ? "adcs" : "adc");
        return i;
    }
    case 1: return Undef(w);
    case 2: { // conditional compare
        if (!Bit(w, 29) || Bit(w, 10) || Bit(w, 4)) return Undef(w);
        Inst i = Make(Op::CondCompare, w, Bit(w, 30) ? "ccmp" : "ccmn");
        i.sub = Bit(w, 30);
        i.n = Bit(w, 11); // immediate form
        i.cond = Bits(w, 15, 12);
        i.opc = Bits(w, 3, 0); // nzcv
        return i;
    }
    case 4: { // conditional select
        if (Bit(w, 29) || Bit(w, 11)) return Undef(w);
        const u32 o2 = Bits(w, 11, 10);
        if (o2 > 1) return Undef(w);
        Inst i = Make(Op::CondSelect, w, "csel");
        i.opc = (Bit(w, 30) << 1) | o2; // 00 csel, 01 csinc, 10 csinv, 11 csneg
        i.cond = Bits(w, 15, 12);
        static const char* const names[] = {"csel", "csinc", "csinv", "csneg"};
        i.name = names[i.opc];
        return i;
    }
    case 6: { // data-processing (1 source) and (2 source)
        if (Bit(w, 29)) return Undef(w);
        if (Bit(w, 30)) { // 1 source
            if (Bits(w, 20, 16) != 0) { // PACIA ... AUTDB (0-7), with a zero modifier (8-15), XPACI, XPACD
                const u32 code = Bits(w, 15, 10);
                if (Bits(w, 20, 16) != 1 || !Bit(w, 31) || code > 17 || (code >= 8 && Bits(w, 9, 5) != 31)) return Undef(w);
                Inst i = Make(Op::PointerAuth, w, code >= 16 ? "xpac" : code & 4 ? "aut" : "pac");
                i.opc = code;
                return i;
            }
            const u32 opcode = Bits(w, 15, 10);
            Inst i = Make(Op::DataProc1, w, "dp1");
            i.opc = opcode;
            if (opcode > 5) return Unsup(w, "dp1 (other)");
            if (!i.sf && (opcode == 3)) return Undef(w); // REV (64-bit) needs sf = 1
            static const char* const names[] = {"rbit", "rev16", "rev", "rev", "clz", "cls"};
            i.name = names[opcode];
            return i;
        }
        const u32 opcode = Bits(w, 15, 10);
        Inst i = Make(Op::DataProc2, w, "dp2");
        i.opc = opcode;
        switch (opcode) {
        case 2: i.name = "udiv"; break;
        case 12: if (!i.sf) return Undef(w); i.op = Op::PointerAuth; i.opc = 64; i.name = "pacga"; break;
        case 3: i.name = "sdiv"; break;
        case 8: i.name = "lslv"; break;
        case 9: i.name = "lsrv"; break;
        case 10: i.name = "asrv"; break;
        case 11: i.name = "rorv"; break;
        case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23: { // CRC32[C] B/H/W/X
            if (i.sf != ((opcode & 3) == 3)) return Undef(w); // the 64-bit form takes a doubleword, the others a 32-bit register
            static const char* const crc[] = {"crc32b", "crc32h", "crc32w", "crc32x", "crc32cb", "crc32ch", "crc32cw", "crc32cx"};
            i.name = crc[opcode - 16];
            break;
        }
        default: return opcode == 0 || opcode == 1 || opcode >= 4 ? Unsup(w, "dp2 (other: subp, irg, ...)") : Undef(w);
        }
        return i;
    }
    default:
        if ((op2 & 8) == 0) return Undef(w);
        { // data-processing (3 source)
            const u32 op54 = Bits(w, 30, 29), op31 = Bits(w, 23, 21), o0 = Bit(w, 15);
            if (op54 != 0) return Undef(w);
            Inst i = Make(Op::DataProc3, w, "dp3");
            i.ra = Bits(w, 14, 10);
            i.sub = o0;
            i.opc = op31;
            switch (op31) {
            case 0: i.name = o0 ? "msub" : "madd"; break;
            case 1: if (!i.sf) return Undef(w); i.name = o0 ? "smsubl" : "smaddl"; break;
            case 2: if (!i.sf || o0 || i.ra != 31) return Undef(w); i.name = "smulh"; break; // Ra is "should be one"
            case 5: if (!i.sf) return Undef(w); i.name = o0 ? "umsubl" : "umaddl"; break;
            case 6: if (!i.sf || o0 || i.ra != 31) return Undef(w); i.name = "umulh"; break;
            default: return Undef(w);
            }
            return i;
        }
    }
}

// ---- scalar floating point ----
bool ValidFtype(u32 ftype) { return ftype == 0 || ftype == 1 || ftype == 3; }

Inst DecodeFpScalar(u32 w) {
    // callers guarantee bit 28 = 1 and bit 30 = 0; bits 31 (M / sf) and 29 (S) are checked here
    const bool m = Bit(w, 31), sbit = Bit(w, 29);
    const u32 ftype = Bits(w, 23, 22);
    if (Bit(w, 24)) { // data-processing (3 source): M 0 S 11111 ftype o1 Rm o0 Ra Rn Rd
        if (m || sbit || !ValidFtype(ftype)) return Undef(w);
        Inst i = Make(Op::FpData3, w, "fmadd");
        i.ftype = ftype;
        i.ra = Bits(w, 14, 10);
        i.opc = (Bit(w, 21) << 1) | Bit(w, 15);
        static const char* const n[4] = {"fmadd", "fmsub", "fnmadd", "fnmsub"};
        i.name = n[i.opc];
        return i;
    }
    if (!Bit(w, 21)) { // conversion to/from fixed point: sf 0 S 11110 ftype 0 rmode opcode scale Rn Rd
        if (sbit || !ValidFtype(ftype)) return Undef(w);
        const u32 rmode = Bits(w, 20, 19), opcode = Bits(w, 18, 16), scale = Bits(w, 15, 10);
        const bool to_fp = rmode == 0 && (opcode == 2 || opcode == 3);
        const bool to_int = rmode == 3 && (opcode == 0 || opcode == 1);
        if (!to_fp && !to_int) return Undef(w);
        if (!Bit(w, 31) && !(scale & 32)) return Undef(w);
        Inst i = Make(Op::FpConv, w, to_fp ? (opcode == 2 ? "scvtf" : "ucvtf") : (opcode == 0 ? "fcvtzs" : "fcvtzu"));
        i.ftype = ftype;
        i.opc = (rmode << 3) | opcode;
        i.fbits = 64 - scale;
        i.sub = true; // fixed-point form
        return i;
    }
    const u32 b1110 = Bits(w, 11, 10);
    if (b1110 == 1) { // conditional compare: M 0 S 11110 ftype 1 Rm cond 01 Rn op nzcv
        if (m || sbit || !ValidFtype(ftype)) return Undef(w);
        Inst i = Make(Op::FpCondCmp, w, Bit(w, 4) ? "fccmpe" : "fccmp");
        i.ftype = ftype; i.cond = Bits(w, 15, 12); i.imm = Bits(w, 3, 0); i.n = Bit(w, 4);
        return i;
    }
    if (b1110 == 2) { // data-processing (2 source): M 0 S 11110 ftype 1 Rm opcode 10 Rn Rd
        if (m || sbit || !ValidFtype(ftype)) return Undef(w);
        const u32 opcode = Bits(w, 15, 12);
        if (opcode > 8) return Undef(w);
        Inst i = Make(Op::FpData2, w, "fp2");
        i.ftype = ftype; i.opc = opcode;
        static const char* const n[9] = {"fmul", "fdiv", "fadd", "fsub", "fmax", "fmin", "fmaxnm", "fminnm", "fnmul"};
        i.name = n[opcode];
        return i;
    }
    if (b1110 == 3) { // conditional select
        if (m || sbit || !ValidFtype(ftype)) return Undef(w);
        Inst i = Make(Op::FpCondSel, w, "fcsel");
        i.ftype = ftype; i.cond = Bits(w, 15, 12);
        return i;
    }
    // bits 11:10 == 00
    if (Bits(w, 15, 10) == 0) { // conversion between floating point and integer
        if (sbit) return Undef(w);
        const u32 rmode = Bits(w, 20, 19), opcode = Bits(w, 18, 16);
        const bool sf = Bit(w, 31);
        Inst i = Make(Op::FpConv, w, "fpconv");
        i.opc = (rmode << 3) | opcode;
        i.ftype = ftype;
        if (ftype == 2) { // FMOV Xd, Vn.D[1] / FMOV Vd.D[1], Xn
            if (!(sf && rmode == 1 && (opcode == 6 || opcode == 7))) return Undef(w);
            i.name = "fmov";
            return i;
        }
        if (!ValidFtype(ftype)) return Undef(w);
        switch (rmode) {
        case 0:
            switch (opcode) {
            case 0: i.name = "fcvtns"; break; case 1: i.name = "fcvtnu"; break;
            case 2: i.name = "scvtf"; break; case 3: i.name = "ucvtf"; break;
            case 4: i.name = "fcvtas"; break; case 5: i.name = "fcvtau"; break;
            case 6: case 7: // FMOV between general and FP registers: W<->S, X<->D, W/X<->H
                if (ftype == 3 || (ftype == 0 && !sf) || (ftype == 1 && sf)) { i.name = "fmov"; break; }
                return Undef(w);
            }
            break;
        case 1: if (opcode == 0) i.name = "fcvtps"; else if (opcode == 1) i.name = "fcvtpu"; else return Undef(w); break;
        case 2: if (opcode == 0) i.name = "fcvtms"; else if (opcode == 1) i.name = "fcvtmu"; else return Undef(w); break;
        default:
            if (opcode == 0) i.name = "fcvtzs"; else if (opcode == 1) i.name = "fcvtzu";
            else if (opcode == 6 && !sf && ftype == 1) return Unsup(w, "fjcvtzs");
            else return Undef(w);
            break;
        }
        return i;
    }
    if (Bits(w, 14, 10) == 0x10) { // data-processing (1 source)
        if (m || sbit || !ValidFtype(ftype)) return Undef(w);
        const u32 opcode = Bits(w, 20, 15);
        Inst i = Make(Op::FpData1, w, "fp1");
        i.ftype = ftype; i.opc = opcode;
        switch (opcode) {
        case 0: i.name = "fmov"; break; case 1: i.name = "fabs"; break; case 2: i.name = "fneg"; break;
        case 3: i.name = "fsqrt"; break;
        case 4: case 5: case 7: { // FCVT: the opcode low bits name the destination type
            const u32 dst = opcode & 3;
            if (dst == ftype) return Undef(w);
            i.name = "fcvt";
            return i;
        }
        case 8: i.name = "frintn"; break; case 9: i.name = "frintp"; break; case 10: i.name = "frintm"; break;
        case 11: i.name = "frintz"; break; case 12: i.name = "frinta"; break;
        case 14: i.name = "frintx"; break; case 15: i.name = "frinti"; break;
        case 16: case 17: case 18: case 19:
            if (ftype == 3) return Undef(w);
            return Unsup(w, "frint32/64 (Armv8.5 FRINTTS)");
        default: return Undef(w);
        }
        return i;
    }
    if (Bits(w, 13, 10) == 8) { // compare: M 0 S 11110 ftype 1 Rm op 1000 Rn opcode2
        if (m || sbit || !ValidFtype(ftype) || Bits(w, 15, 14) != 0 || Bits(w, 2, 0) != 0) return Undef(w);
        Inst i = Make(Op::FpCompare, w, Bit(w, 4) ? "fcmpe" : "fcmp");
        i.ftype = ftype; i.n = Bit(w, 4); i.sub = Bit(w, 3); // sub: compare with zero
        if (i.sub && i.rm != 0) return Undef(w);             // Rm is "should be zero"
        return i;
    }
    if (Bits(w, 12, 10) == 4) { // immediate: M 0 S 11110 ftype 1 imm8 100 imm5 Rd
        if (m || sbit || !ValidFtype(ftype) || Bits(w, 9, 5) != 0) return Undef(w);
        Inst i = Make(Op::FpImm, w, "fmov");
        i.ftype = ftype; i.imm = Bits(w, 20, 13);
        return i;
    }
    return Undef(w);
}

} // namespace

bool DecodeBitMasks(bool n, u8 imms, u8 immr, bool immediate, unsigned datasize, u64& wmask, u64& tmask) {
    const u32 combined = (static_cast<u32>(n) << 6) | (~static_cast<u32>(imms) & 0x3F);
    if (combined == 0) return false;
    unsigned len = 31 - __builtin_clz(combined); // highest set bit of N:NOT(imms)
    if (len < 1) return false;
    if (datasize < (1u << len)) return false;
    const u32 levels = (1u << len) - 1;
    if (immediate && (imms & levels) == levels) return false;
    const u32 s = imms & levels, r = immr & levels;
    const u32 diff = (s - r) & 0x3F;
    const unsigned esize = 1u << len;
    const u32 d = diff & levels;
    const u64 welem = Ones(s + 1);
    const u64 telem = Ones(d + 1);
    u64 w = RorBits(welem, r, esize), t = telem;
    u64 wm = 0, tm = 0;
    for (unsigned pos = 0; pos < datasize; pos += esize) {
        wm |= w << pos;
        tm |= t << pos;
    }
    wmask = wm & Ones(datasize);
    tmask = tm & Ones(datasize);
    return true;
}

namespace {
Inst DecodeAny(u32 w) {
    const u32 op0 = Bits(w, 28, 25);
    if (Bits(w, 31, 31) == 0 && op0 == 0) return Undef(w); // reserved (UDF) and SME space
    if ((op0 & 0xE) == 0x8) return DecodeDpImm(w);
    if ((op0 & 0xE) == 0xA) return DecodeBranchSys(w);
    if ((op0 & 5) == 4) return DecodeLoadStore(w);
    if ((op0 & 7) == 5) return DecodeDpReg(w);
    if (op0 <= 3) return Unsup(w, "SVE/SME/reserved"); // (0010 is SVE: the console's A57 has none)
    if (Bit(w, 28) && !Bit(w, 30)) return DecodeFpScalar(w); // scalar floating point
    return DecodeSimd(w); // the rest of x111
}

bool NeedsA78C(const Inst& i) {
    switch (i.op) {
    case Op::Atomic: case Op::CompareSwap: case Op::PointerAuth: case Op::FlagOp: return true;
    case Op::Simd: return IsNewSimd(i);
    case Op::BranchReg: return Bit(i.raw, 11);                                        // BRAA, BLRAA, RETAA
    case Op::LoadStoreExcl: return Bits(i.raw, 29, 24) == 0x38;                       // LDAPR
    case Op::LoadStoreImm: return i.ordered || (i.raw & 0xFF200400u) == 0xF8200400u;  // LDAPUR, STLUR ; LDRAA, LDRAB
    case Op::Barrier: return i.raw == 0xD50330FFu;                                    // SB
    case Op::Hint: return (i.raw & 0xFFF8F01Fu) == 0xD500401Fu;                       // MSR DIT, SSBS
    default: return false;
    }
}
} // namespace

Inst Decode(u32 w) {
    Inst i = DecodeAny(w);
    i.a78c = NeedsA78C(i);
    return i;
}

} // namespace nexus::cpu
