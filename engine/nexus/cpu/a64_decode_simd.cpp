// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Advanced SIMD (NEON) decoding. Original NEXUS code written from the Arm Architecture
// Reference Manual's encoding index ("Data Processing -- Scalar Floating-Point and Advanced SIMD").
// The decoder only classifies and validates; the interpreter re-reads the fields from Inst::raw.
#include "cpu/a64_decode.h"

namespace nexus::cpu {
namespace {

constexpr u32 Bits(u32 w, unsigned hi, unsigned lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1u); }
constexpr bool Bit(u32 w, unsigned b) { return (w >> b) & 1u; }

// Match `value` against a pattern written MSB first with '0', '1' and 'x' (don't care).
bool M(u32 value, const char* pat) {
    unsigned n = 0;
    while (pat[n]) ++n;
    for (unsigned i = 0; i < n; ++i) {
        const char c = pat[i];
        if (c == 'x') continue;
        if (((value >> (n - 1 - i)) & 1u) != static_cast<u32>(c - '0')) return false;
    }
    return true;
}

Inst Base(Op op, u32 w, const char* name, VClass vc) {
    Inst i;
    i.op = op;
    i.raw = w;
    i.name = name;
    i.vclass = vc;
    i.rd = Bits(w, 4, 0);
    i.rn = Bits(w, 9, 5);
    i.rm = Bits(w, 20, 16);
    return i;
}
Inst Undef(u32 w) { return Base(Op::Undefined, w, "undefined", VClass::None); }
Inst Unsup(u32 w, const char* what) { return Base(Op::Unsupported, w, what, VClass::None); }
Inst Ok(u32 w, const char* name, VClass vc) { return Base(Op::Simd, w, name, vc); }
// The half-precision forms (FEAT_FP16) share a class with the others; ftype 3 marks them.
Inst Half(u32 w, const char* name, VClass vc) { Inst i = Base(Op::Simd, w, name, vc); i.ftype = 3; return i; }

// 0 Q U 01110 size 1 Rm opcode 1 Rn Rd
Inst DecodeThreeSame(u32 w) {
    const bool q = Bit(w, 30), u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 15, 11);
    const char* name = "simd three same";
    auto limited = [&](u32 max_size) { return size <= max_size; };
    auto any_size = [&] { return size != 3 || q; }; // 64-bit elements need the 128-bit form
    bool ok;
    if (opcode < 24) {
        switch (opcode) {
        case 0: case 2: case 4: case 12: case 13: case 14: case 15: case 18: case 20: case 21: ok = limited(2); break;
        case 1: case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 16: case 17: ok = any_size(); break;
        case 3: ok = true; break;            // AND/BIC/ORR/ORN/EOR/BSL/BIT/BIF
        case 19: ok = u ? size == 0 : limited(2); break; // PMUL / MUL
        case 22: ok = size == 1 || size == 2; break;      // SQDMULH / SQRDMULH
        default: ok = !u && any_size(); break;            // 23: ADDP
        }
        return ok ? Ok(w, name, VClass::ThreeSame) : Undef(w);
    }
    // floating point: size<1> selects the second member of a pair, size<0> (sz) the precision
    const bool sz = size & 1, hi = size >> 1;
    if (sz && !q) return Undef(w);
    switch (opcode) {
    case 24: ok = true; break;                                   // FMAXNM/FMINNM, FMAXNMP/FMINNMP
    case 25:                                                       // FMLA/FMLS ; U=1 is FMLAL2/FMLSL2 (fp16fml)
        if (u) return (size == 0 || size == 2) ? Unsup(w, "fmlal2/fmlsl2 (FEAT_FHM)") : Undef(w);
        ok = true; break;
    case 26: ok = true; break;                                   // FADD/FSUB, FADDP/FABD
    case 27: ok = !hi; break;                                    // FMULX, FMUL
    case 28: ok = u ? true : !hi; break;                         // FCMEQ; FCMGE/FCMGT
    case 29:
        if (!u) return (size == 0 || size == 2) ? Unsup(w, "fmlal/fmlsl (FEAT_FHM)") : Undef(w);
        ok = true; break;                                        // FACGE/FACGT
    case 30: ok = true; break;                                   // FMAX/FMIN, FMAXP/FMINP
    default: ok = u ? !hi : true; break;                         // 31: FRECPS/FRSQRTS, FDIV
    }
    return ok ? Ok(w, "simd three same fp", VClass::ThreeSame) : Undef(w);
}

// 0 Q op 01110000 imm5 0 imm4 1 Rn Rd
Inst DecodeCopy(u32 w) {
    const bool q = Bit(w, 30), op = Bit(w, 29);
    const u32 imm5 = Bits(w, 20, 16), imm4 = Bits(w, 14, 11);
    if ((imm5 & 15) == 0) return Undef(w);
    const unsigned size = __builtin_ctz(imm5); // 0 B, 1 H, 2 S, 3 D
    if (op) { // INS (element)
        if (!q) return Undef(w);
        if ((imm4 & ((1u << size) - 1)) != 0 && false) return Undef(w);
        return Ok(w, "ins", VClass::Copy);
    }
    switch (imm4) {
    case 0: return (size == 3 && !q) ? Undef(w) : Ok(w, "dup", VClass::Copy);  // DUP (element)
    case 1: return (size == 3 && !q) ? Undef(w) : Ok(w, "dup", VClass::Copy);  // DUP (general)
    case 3: return q ? Ok(w, "ins", VClass::Copy) : Undef(w);                 // INS (general)
    case 5: return (size == 3 || (!q && size == 2)) ? Undef(w) : Ok(w, "smov", VClass::Copy);
    case 7: return (q ? size == 3 : size <= 2) ? Ok(w, "umov", VClass::Copy) : Undef(w);
    default: return Undef(w);
    }
}

// 0 Q op 0111100000 abc cmode o2 1 defgh Rd
Inst DecodeModImm(u32 w) {
    const bool q = Bit(w, 30), op = Bit(w, 29);
    const u32 cmode = Bits(w, 15, 12), o2 = Bit(w, 11);
    if (o2) { // only the half-precision FMOV (immediate) uses o2
        if (cmode == 15 && !op) return Ok(w, "fmov (vector, half)", VClass::ModImm);
        return Undef(w);
    }
    if (cmode == 15 && op && !q) return Undef(w);
    return Ok(w, "movi", VClass::ModImm);
}

Inst DecodePermute(u32 w) {
    const bool q = Bit(w, 30);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 14, 12);
    if ((size == 3 && !q) || opcode == 0 || opcode == 4) return Undef(w);
    return Ok(w, "permute", VClass::Permute);
}

Inst DecodeExtract(u32 w) {
    if (!Bit(w, 30) && Bit(w, 14)) return Undef(w); // imm4<3> must be 0 for the 64-bit form
    return Ok(w, "ext", VClass::Extract);
}


// 0 Q U 01110 size 10000 opcode 10 Rn Rd
Inst DecodeTwoRegMisc(u32 w) {
    const bool q = Bit(w, 30), u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 16, 12);
    const bool sz = size & 1, hi = size >> 1;
    const char* name = "simd two-register misc";
    auto any = [&] { return size != 3 || q; };
    auto fpok = [&] { return !(sz && !q); }; // double precision needs the 128-bit form
    bool ok = false;
    switch (opcode) {
    case 0: ok = u ? size <= 1 : size <= 2; break;               // REV32 / REV64
    case 1: ok = !u && size == 0; break;                         // REV16
    case 2: ok = size <= 2; break;                               // SADDLP / UADDLP
    case 3: ok = any(); break;                                   // SUQADD / USQADD
    case 4: ok = size <= 2; break;                               // CLS / CLZ
    case 5: ok = !u ? size == 0 : size <= 1; break;              // CNT ; NOT / RBIT
    case 6: ok = size <= 2; break;                               // SADALP / UADALP
    case 7: ok = any(); break;                                   // SQABS / SQNEG
    case 8: case 9: ok = any(); break;                           // CMGT/CMGE, CMEQ/CMLE (zero)
    case 10: ok = !u && any(); break;                            // CMLT (zero)
    case 11: ok = any(); break;                                  // ABS / NEG
    case 12: case 13: ok = hi && fpok(); break;                  // FCMGT/FCMGE, FCMEQ/FCMLE (zero)
    case 14: ok = !u && hi && fpok(); break;                     // FCMLT (zero)
    case 15: ok = hi && fpok(); break;                           // FABS / FNEG
    case 18: ok = size <= 2; break;                              // XTN / SQXTUN
    case 19: ok = u && size <= 2; break;                         // SHLL
    case 20: ok = size <= 2; break;                              // SQXTN / UQXTN
    case 22: ok = u ? size == 1 : size <= 1; break;              // FCVTXN ; FCVTN
    case 23: ok = !u && !hi; break;                              // FCVTL
    case 24: ok = (u ? !hi : true) && fpok(); break;             // FRINTN/FRINTP ; FRINTA
    case 25: case 26: case 27: ok = fpok(); break;               // FRINTM/Z/X/I, FCVTxx
    case 28: ok = hi ? (size == 2) : fpok(); break;              // FCVTAx ; URECPE / URSQRTE
    case 29: ok = fpok(); break;                                 // SCVTF/UCVTF, FRECPE/FRSQRTE
    case 30: case 31:
        if (!hi && fpok()) return Unsup(w, "FRINT32/64 (FEAT_FRINTTS)");
        if (opcode == 31 && u && hi && fpok()) ok = true;        // FSQRT
        break;
    default: ok = false;
    }
    return ok ? Ok(w, name, VClass::TwoRegMisc) : Undef(w);
}

// 0 Q U 01110 size 11000 opcode 10 Rn Rd
Inst DecodeAcrossLanes(u32 w) {
    const bool q = Bit(w, 30), u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 16, 12);
    bool ok;
    switch (opcode) {
    case 0x03: case 0x0A: case 0x1A: ok = size <= 2 && !(size == 2 && !q); break;
    case 0x1B: ok = !u && size <= 2 && !(size == 2 && !q); break;
    case 0x0C: case 0x0F:
        if (!u) return (size & 1) ? Undef(w) : Half(w, "simd across lanes (half)", VClass::AcrossLanes);
        ok = !(size & 1) && q; break;   // FMAXNMV/FMINNMV/FMAXV/FMINV: 4S only
    default: ok = false;
    }
    return ok ? Ok(w, "simd across lanes", VClass::AcrossLanes) : Undef(w);
}

// 0 Q U 01110 size 1 Rm opcode 00 Rn Rd
Inst DecodeThreeDifferent(u32 w) {
    const bool u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 15, 12);
    if (opcode == 14) { // PMULL
        if (u) return Undef(w);
        if (size == 0) return Ok(w, "simd three different", VClass::ThreeDifferent);
        return size == 3 ? Ok(w, "simd three different", VClass::ThreeDifferent) : Undef(w); // 64-bit: Cryptography Extension
    }
    if (opcode > 14 || size == 3) return Undef(w);
    if ((opcode == 9 || opcode == 11 || opcode == 13) && (u || size == 0)) return Undef(w);
    return Ok(w, "simd three different", VClass::ThreeDifferent);
}

// 0 Q U 011110 immh immb opcode 1 Rn Rd, immh != 0
Inst DecodeShiftImm(u32 w) {
    const bool q = Bit(w, 30), u = Bit(w, 29);
    const u32 immh = Bits(w, 22, 19), opcode = Bits(w, 15, 11);
    const bool d64 = immh >> 3;
    bool ok;
    switch (opcode) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x0E: ok = !(d64 && !q); break;
    case 0x08: ok = u && !(d64 && !q); break;                    // SRI
    case 0x0A: ok = !(d64 && !q); break;                         // SHL / SLI
    case 0x0C: ok = u && !(d64 && !q); break;                    // SQSHLU
    case 0x10: case 0x11: ok = !d64; break;                      // SHRN / SQSHRUN, RSHRN / SQRSHRUN
    case 0x12: case 0x13: ok = !d64; break;                      // SQSHRN / UQSHRN, ...
    case 0x14: ok = !d64; break;                                 // SSHLL / USHLL
    case 0x1C: case 0x1F:                                        // SCVTF/UCVTF, FCVTZS/FCVTZU fixed-point
        if ((immh >> 2) == 0) return (immh >> 1) ? Half(w, "simd shift by immediate (half)", VClass::ShiftImm) : Undef(w);
        ok = !(d64 && !q);
        break;
    default: ok = false;
    }
    return ok ? Ok(w, "simd shift by immediate", VClass::ShiftImm) : Undef(w);
}

// 0 Q U 01111 size L M Rm opcode H 0 Rn Rd
Inst DecodeIndexed(u32 w) {
    const bool q = Bit(w, 30), u = Bit(w, 29), l = Bit(w, 21);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 15, 12);
    const char* name = "simd indexed element";
    const bool hw = size == 1 || size == 2;
    switch (opcode) {
    case 0x0: case 0x4: // MLA / MLS (U=1); FMLAL / FMLSL (FEAT_FHM, U=0, size 2)
        if (u) return hw ? Ok(w, name, VClass::IndexedElem) : Undef(w);
        return size == 2 ? Unsup(w, "fmlal/fmlsl by element (FEAT_FHM)") : Undef(w);
    case 0x8: // MUL (U=0); FMLAL2 (U=1, size 2)
        if (!u) return hw ? Ok(w, name, VClass::IndexedElem) : Undef(w);
        return size == 2 ? Unsup(w, "fmlal2 by element (FEAT_FHM)") : Undef(w);
    case 0xC: // SQDMULH (U=0); FMLSL2 (U=1, size 2)
        if (!u) return hw ? Ok(w, name, VClass::IndexedElem) : Undef(w);
        return size == 2 ? Unsup(w, "fmlsl2 by element (FEAT_FHM)") : Undef(w);
    case 0x1: case 0x5: case 0x9: { // FMLA / FMLS / FMUL(X); FCMLA by element for U=1 (0x1)
        if (u && opcode != 0x9) return hw ? Unsup(w, "fcmla by element (FEAT_FCMA)") : Undef(w);
        if (size == 0) return Half(w, "simd indexed element (half)", VClass::IndexedElem);
        if (size == 1) return Undef(w);
        if (size == 3 && (l || !q)) return Undef(w);
        return Ok(w, name, VClass::IndexedElem);
    }
    case 0x3: case 0x7: case 0xB: // SQDMLAL, SQDMLSL, SQDMULL (U=0); FCMLA for U=1 (0x3, 0x7)
        if (u) return (opcode != 0xB && hw) ? Unsup(w, "fcmla by element (FEAT_FCMA)") : Undef(w);
        return hw ? Ok(w, name, VClass::IndexedElem) : Undef(w);
    case 0x2: case 0x6: case 0xA: return hw ? Ok(w, name, VClass::IndexedElem) : Undef(w);
    case 0xD: // SQRDMULH (U=0); SQRDMLAH (U=1)
        if (!u) return hw ? Ok(w, name, VClass::IndexedElem) : Undef(w);
        return hw ? Ok(w, name, VClass::IndexedElem) : Undef(w);
    case 0xF: return (u && hw) ? Ok(w, name, VClass::IndexedElem) : Undef(w);
    case 0xE: return (size == 2) ? Ok(w, "sdot/udot by element", VClass::IndexedElem) : Undef(w);
    default: return Undef(w);
    }
}

Inst DecodeSimdLdStImpl(u32 w) {
    const bool q = Bit(w, 30), l = Bit(w, 22), post = Bit(w, 23);
    Inst i = Base(Op::VecLdSt, w, l ? "ld (structure)" : "st (structure)", VClass::None);
    i.rd = Bits(w, 4, 0);
    i.rn = Bits(w, 9, 5);
    i.rm = Bits(w, 20, 16);
    i.load = l;
    i.index = post ? Index::PostIndex : Index::Offset;
    if (!post && i.rm != 0) return Undef(w);
    const u32 size = Bits(w, 11, 10);
    if (!Bit(w, 24)) { // multiple structures
        if (Bit(w, 21)) return Undef(w);
        const u32 opcode = Bits(w, 15, 12);
        unsigned regs, il;
        switch (opcode) {
        case 0x0: regs = 4; il = 4; break;   // LD4 / ST4
        case 0x2: regs = 4; il = 1; break;   // LD1 (four registers)
        case 0x4: regs = 3; il = 3; break;   // LD3
        case 0x6: regs = 3; il = 1; break;   // LD1 (three registers)
        case 0x7: regs = 1; il = 1; break;   // LD1 (one register)
        case 0x8: regs = 2; il = 2; break;   // LD2
        case 0xA: regs = 2; il = 1; break;   // LD1 (two registers)
        default: return Undef(w);
        }
        if (size == 3 && !q && il != 1) return Undef(w); // 1D arrangement exists only for LD1/ST1
        i.opc = static_cast<u8>(regs);
        i.imms = static_cast<u8>(il);
        i.size = static_cast<u8>(size);
        i.n = false;
        return i;
    }
    // single structure
    if (Bit(w, 21) && false) return Undef(w);
    const u32 opcode = Bits(w, 15, 13), s = Bit(w, 12), r = Bit(w, 21);
    const unsigned selem = (((opcode & 1) << 1) | r) + 1;
    i.n = true;
    i.opc = static_cast<u8>(selem);
    switch (opcode >> 1) {
    case 0: i.size = 0; i.amount = static_cast<u8>((q << 3) | (s << 2) | size); break;
    case 1:
        if (size & 1) return Undef(w);
        i.size = 1; i.amount = static_cast<u8>((q << 2) | (s << 1) | (size >> 1)); break;
    case 2:
        if (size == 0) { i.size = 2; i.amount = static_cast<u8>((q << 1) | s); }
        else if (size == 1) { if (s) return Undef(w); i.size = 3; i.amount = static_cast<u8>(q); }
        else return Undef(w);
        break;
    default: // load and replicate
        if (!l || s) return Undef(w);
        i.sub = true;
        i.size = static_cast<u8>(size);
        break;
    }
    return i;
}

// ---- scalar Advanced SIMD classes (bit 30 set, bit 31 clear)
// 01 U 11110 size 1 Rm opcode 1 Rn Rd
Inst DecodeScalarThreeSame(u32 w) {
    const bool u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 15, 11);
    const bool hi = size >> 1;
    bool ok;
    switch (opcode) {
    case 1: case 5: case 9: case 11: ok = true; break;          // SQADD, SQSUB, SQSHL, SQRSHL (all sizes)
    case 6: case 7: case 8: case 10: case 16: case 17: ok = size == 3; break;
    case 22: ok = !u ? (size == 1 || size == 2) : (size == 1 || size == 2); break;
    case 27: ok = !u && !hi; break;                              // FMULX
    case 28: ok = u ? true : !hi; break;                         // FCMEQ ; FCMGE / FCMGT
    case 29: ok = u; break;                                      // FACGE / FACGT
    case 26: ok = u && hi; break;                                // FABD
    case 31: ok = !u; break;                                     // FRECPS / FRSQRTS
    default: ok = false;
    }
    return ok ? Ok(w, "simd scalar three same", VClass::ScalarThreeSame) : Undef(w);
}

Inst DecodeScalarTwoRegMisc(u32 w) {
    const bool u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 16, 12);
    const bool hi = size >> 1;
    bool ok;
    switch (opcode) {
    case 3: case 7: ok = true; break;
    case 8: case 9: case 11: ok = size == 3; break;
    case 10: ok = !u && size == 3; break;
    case 12: case 13: ok = hi; break;
    case 14: ok = !u && hi; break;
    case 18: ok = u && size <= 2; break;                         // SQXTUN
    case 20: ok = size <= 2; break;                              // SQXTN / UQXTN
    case 22: ok = u && size == 1; break;                         // FCVTXN
    case 26: case 27: ok = true; break;
    case 28: ok = !hi; break;
    case 29: ok = true; break;                                   // SCVTF/UCVTF ; FRECPE/FRSQRTE
    case 31: ok = !u && hi; break;                               // FRECPX
    default: ok = false;
    }
    return ok ? Ok(w, "simd scalar two-register misc", VClass::ScalarTwoRegMisc) : Undef(w);
}

Inst DecodeScalarPairwise(u32 w) {
    const bool u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 16, 12);
    if (opcode == 0x1B) return (!u && size == 3) ? Ok(w, "addp (scalar)", VClass::ScalarPairwise) : Undef(w);
    if (opcode == 0x0C || opcode == 0x0D || opcode == 0x0F) {
        if (opcode == 0x0D && (size >> 1)) return Undef(w);
        if (!u) return (size & 1) ? Undef(w) : Half(w, "fp pairwise (scalar, half)", VClass::ScalarPairwise);
        return Ok(w, "fp pairwise (scalar)", VClass::ScalarPairwise);
    }
    return Undef(w);
}

Inst DecodeScalarCopy(u32 w) {
    const u32 imm5 = Bits(w, 20, 16), imm4 = Bits(w, 14, 11);
    if (Bit(w, 29) || imm4 != 0 || (imm5 & 15) == 0) return Undef(w);
    return Ok(w, "dup (scalar)", VClass::ScalarCopy);
}

Inst DecodeScalarThreeDifferent(u32 w) {
    const bool u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 15, 12);
    if (u || (opcode != 9 && opcode != 11 && opcode != 13) || (size != 1 && size != 2)) return Undef(w);
    return Ok(w, "simd scalar three different", VClass::ScalarThreeDifferent);
}

Inst DecodeScalarShiftImm(u32 w) {
    if (Bits(w, 22, 19) == 0) return Undef(w);
    const bool u = Bit(w, 29);
    const u32 immh = Bits(w, 22, 19), opcode = Bits(w, 15, 11);
    const bool d64 = immh >> 3;
    bool ok;
    switch (opcode) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x0A: ok = d64; break;
    case 0x08: ok = u && d64; break;
    case 0x0C: ok = u; break;
    case 0x0E: ok = true; break;
    case 0x10: case 0x11: ok = u && !d64; break;
    case 0x12: case 0x13: ok = !d64; break;
    case 0x1C: case 0x1F:
        if ((immh >> 2) == 0) return (immh >> 1) ? Half(w, "simd scalar shift by immediate (half)", VClass::ScalarShiftImm) : Undef(w);
        ok = true;
        break;
    default: ok = false;
    }
    return ok ? Ok(w, "simd scalar shift by immediate", VClass::ScalarShiftImm) : Undef(w);
}

Inst DecodeScalarIndexed(u32 w) {
    const bool u = Bit(w, 29), l = Bit(w, 21);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 15, 12);
    const bool hw = size == 1 || size == 2;
    const char* name = "simd scalar indexed element";
    switch (opcode) {
    case 0x1: case 0x5: case 0x9:
        if (u && opcode != 0x9) return Undef(w);
        if (size == 0) return Half(w, "simd scalar indexed element (half)", VClass::ScalarIndexed);
        if (size == 1 || (size == 3 && l)) return Undef(w);
        return Ok(w, name, VClass::ScalarIndexed);
    case 0x3: case 0x7: case 0xB: case 0xC: return (!u && hw) ? Ok(w, name, VClass::ScalarIndexed) : Undef(w);
    case 0xD: return hw ? (u ? Ok(w, name, VClass::ScalarIndexed) : Ok(w, name, VClass::ScalarIndexed)) : Undef(w);
    case 0xF: return (u && hw) ? Ok(w, name, VClass::ScalarIndexed) : Undef(w);
    default: return Undef(w);
    }
}

// Half precision, three registers: 0 Q U 01110 a 10 Rm 00 opcode 1 Rn Rd (bit 28 set: scalar)
Inst DecodeThreeSameHalf(u32 w, bool scalar) {
    const bool u = Bit(w, 29), hi = Bit(w, 23);
    bool ok = false;
    switch (Bits(w, 13, 11)) {
    case 0: case 6: ok = !scalar; break;                         // FMAXNM, FMINNM, FMAX, FMIN and their pairwise forms
    case 1: ok = !scalar && !u; break;                           // FMLA, FMLS
    case 2: ok = scalar ? u && hi : true; break;                 // FADD, FSUB, FADDP, FABD
    case 3: ok = !hi && !(scalar && u); break;                   // FMULX, FMUL
    case 4: ok = u || !hi; break;                                // FCMEQ ; FCMGE, FCMGT
    case 5: ok = u; break;                                       // FACGE, FACGT
    default: ok = u ? !hi && !scalar : true; break;              // FRECPS, FRSQRTS ; FDIV
    }
    return ok ? Half(w, "simd three same (half)", scalar ? VClass::ScalarThreeSame : VClass::ThreeSame) : Undef(w);
}

// Half precision, two registers: 0 Q U 01110 a 111100 opcode 10 Rn Rd (bit 28 set: scalar)
Inst DecodeTwoRegMiscHalf(u32 w, bool scalar) {
    const bool u = Bit(w, 29), hi = Bit(w, 23);
    bool ok = false;
    switch (Bits(w, 16, 12)) {
    case 12: case 13: ok = hi; break;                            // FCMGT, FCMGE, FCMEQ, FCMLE (zero)
    case 14: ok = !u && hi; break;                               // FCMLT (zero)
    case 15: ok = hi && !scalar; break;                          // FABS, FNEG
    case 24: ok = !scalar && !(u && hi); break;                  // FRINTN, FRINTP, FRINTA
    case 25: ok = !scalar; break;                                // FRINTM, FRINTZ, FRINTX, FRINTI
    case 26: case 27: case 29: ok = true; break;                 // FCVTxx ; SCVTF, UCVTF, FRECPE, FRSQRTE
    case 28: ok = !hi; break;                                    // FCVTAS, FCVTAU
    case 31: ok = hi && (scalar ? !u : u); break;                // FRECPX ; FSQRT
    default: break;
    }
    return ok ? Half(w, "simd two-register misc (half)", scalar ? VClass::ScalarTwoRegMisc : VClass::TwoRegMisc) : Undef(w);
}

// 0 Q U 01110 size 0 Rm 1 opcode 1 Rn Rd (bit 28 set: scalar)
Inst DecodeThreeExtra(u32 w, bool scalar) {
    const bool u = Bit(w, 29);
    const u32 size = Bits(w, 23, 22), opcode = Bits(w, 14, 11);
    if (opcode <= 1) return u && (size == 1 || size == 2) ? Ok(w, "sqrdmlah/sqrdmlsh", VClass::ThreeExtra) : Undef(w);
    if (scalar) return Undef(w);
    if (opcode == 2) return size == 2 ? Ok(w, "sdot/udot", VClass::ThreeExtra) : Undef(w);
    return Unsup(w, "Advanced SIMD three-register extension (FCMLA, FCADD, matrix multiply, BFloat16)");
}

} // namespace

Inst DecodeSimdLdSt(u32 w) { return DecodeSimdLdStImpl(w); }

Inst DecodeSimd(u32 w) {
    const u32 op0 = Bits(w, 31, 28), op1 = Bits(w, 24, 23), op2 = Bits(w, 22, 19), op3 = Bits(w, 18, 10);
    // Advanced SIMD scalar groups and cryptography: recognised, not implemented yet
    // Cryptography Extension (Arm ARM C4.1.95-97): size must be 00; unallocated opcodes are undefined.
    if (M(op0, "0100") && M(op1, "0x") && M(op2, "x101") && M(op3, "00xxxxx10")) {
        const u32 opc = Bits(w, 16, 12);
        if (Bits(w, 23, 22) != 0 || opc < 4 || opc > 7) return Undef(w);
        static const char* const n[] = {"aese", "aesd", "aesmc", "aesimc"};
        return Ok(w, n[opc - 4], VClass::CryptoAES);
    }
    if (M(op0, "0101") && M(op1, "0x") && M(op2, "x0xx") && M(op3, "xxx0xxx00")) {
        const u32 opc = Bits(w, 14, 12);
        if (Bits(w, 23, 22) != 0 || opc == 7) return Undef(w);
        static const char* const n[] = {"sha1c", "sha1p", "sha1m", "sha1su0", "sha256h", "sha256h2", "sha256su1"};
        return Ok(w, n[opc], VClass::CryptoSHA3);
    }
    if (M(op0, "0101") && M(op1, "0x") && M(op2, "x101") && M(op3, "00xxxxx10")) {
        const u32 opc = Bits(w, 16, 12);
        if (Bits(w, 23, 22) != 0 || opc > 2) return Undef(w);
        static const char* const n[] = {"sha1h", "sha1su1", "sha256su0"};
        return Ok(w, n[opc], VClass::CryptoSHA2);
    }
    if (M(op0, "01x1")) {
        if (M(op1, "00") && M(op2, "00xx") && M(op3, "xxx0xxxx1")) return DecodeScalarCopy(w);
        if (M(op1, "0x") && M(op2, "10xx") && M(op3, "xxx00xxx1")) return DecodeThreeSameHalf(w, true);
        if (M(op1, "0x") && M(op2, "1111") && M(op3, "00xxxxx10")) return DecodeTwoRegMiscHalf(w, true);
        if (M(op1, "0x") && M(op2, "x0xx") && M(op3, "xxx1xxxx1")) return DecodeThreeExtra(w, true);
        if (M(op1, "0x") && M(op2, "x100") && M(op3, "00xxxxx10")) return DecodeScalarTwoRegMisc(w);
        if (M(op1, "0x") && M(op2, "x110") && M(op3, "00xxxxx10")) return DecodeScalarPairwise(w);
        if (M(op1, "0x") && M(op2, "x1xx") && M(op3, "xxxxxxx00")) return DecodeScalarThreeDifferent(w);
        if (M(op1, "0x") && M(op2, "x1xx") && M(op3, "xxxxxxxx1")) return DecodeScalarThreeSame(w);
        if (M(op1, "10") && M(op3, "xxxxxxxx1")) return DecodeScalarShiftImm(w);
        if (M(op1, "1x") && M(op3, "xxxxxxxx0")) return DecodeScalarIndexed(w);
        return Undef(w);
    }
    if (M(op0, "0x00") && M(op1, "0x") && M(op2, "x0xx") && M(op3, "xxx0xxx00")) return Bits(w, 23, 22) == 0 ? Ok(w, "simd table lookup", VClass::TableLookup) : Undef(w);
    if (M(op0, "0x00") && M(op1, "0x") && M(op2, "x0xx") && M(op3, "xxx0xxx10")) return DecodePermute(w);
    if (M(op0, "0x10") && M(op1, "0x") && M(op2, "x0xx") && M(op3, "xxx0xxxx0")) {
        return Bits(w, 23, 22) == 0 ? DecodeExtract(w) : Undef(w);
    }
    if (M(op0, "0xx0")) {
        if (M(op1, "00") && M(op2, "00xx") && M(op3, "xxx0xxxx1")) return DecodeCopy(w);
        if (M(op1, "0x") && M(op2, "10xx") && M(op3, "xxx00xxx1")) return DecodeThreeSameHalf(w, false);
        if (M(op1, "0x") && M(op2, "1111") && M(op3, "00xxxxx10")) return DecodeTwoRegMiscHalf(w, false);
        if (M(op1, "0x") && M(op2, "x0xx") && M(op3, "xxx1xxxx1")) return DecodeThreeExtra(w, false);
        if (M(op1, "0x") && M(op2, "x100") && M(op3, "00xxxxx10")) return DecodeTwoRegMisc(w);
        if (M(op1, "0x") && M(op2, "x110") && M(op3, "00xxxxx10")) return DecodeAcrossLanes(w);
        if (M(op1, "0x") && M(op2, "x1xx") && M(op3, "xxxxxxx00")) return DecodeThreeDifferent(w);
        if (M(op1, "0x") && M(op2, "x1xx") && M(op3, "xxxxxxxx1")) return DecodeThreeSame(w);
        if (M(op1, "10") && M(op2, "0000") && M(op3, "xxxxxxxx1")) return DecodeModImm(w);
        if (M(op1, "10") && !M(op2, "0000") && M(op3, "xxxxxxxx1")) return DecodeShiftImm(w);
        if (M(op1, "1x") && M(op3, "xxxxxxxx0")) return DecodeIndexed(w);
        return Undef(w);
    }
    return Unsup(w, "Advanced SIMD / cryptographic extension (not implemented)");
}

} // namespace nexus::cpu
