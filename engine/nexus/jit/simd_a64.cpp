// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD instructions on ARM64 hosts (see simd_a64.h).
#include "jit/simd_a64.h"

#include <cstddef>

#include "cpu/a64_interp.h"

#if defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#endif

namespace nexus::jit {

namespace {
using cpu::Inst;
using cpu::Op;
using cpu::VClass;

bool HostHas(VClass c) { // the Cryptography Extension is optional; the interpreter has it all
    if (c != VClass::CryptoAES && c != VClass::CryptoSHA3 && c != VClass::CryptoSHA2) return true;
#if defined(__aarch64__) && defined(__linux__)
    static const unsigned long caps = getauxval(AT_HWCAP);
    if (c == VClass::CryptoAES) return caps >> 3 & 1;
    return (caps >> 5 & 1) && (caps >> 6 & 1); // SHA1 and SHA2 share groups
#else
    return false;
#endif
}
bool IsPmull64(const Inst& i) { return i.vclass == VClass::ThreeDifferent && (i.raw >> 12 & 15) == 14 && (i.raw >> 22 & 3) == 3; }
} // namespace

SimdKind SimdSupportA64(const Inst& i) {
    if (cpu::IsNewSimd(i)) return SimdKind::None;
    if (i.op == Op::Simd) {
        if (!HostHas(i.vclass) || IsPmull64(i)) return SimdKind::None;
        if (i.vclass == VClass::ModImm && (i.raw >> 11 & 1)) return SimdKind::None; // half-precision FMOV (FEAT_FP16)
        const u32 imm4 = i.raw >> 11 & 15;
        if (i.vclass == VClass::Copy && !(i.raw >> 29 & 1) && (imm4 == 1 || imm4 == 3)) return SimdKind::In;
        return SimdKind::Plain;
    }
    if (i.ftype > 1) return i.op == Op::FpData1 && (i.opc == 4 || i.opc == 5) && i.ftype == 3 ? SimdKind::Plain : SimdKind::None; // FCVT from half
    switch (i.op) {
    case Op::FpData1: case Op::FpData2: case Op::FpData3: return SimdKind::Plain;
    case Op::FpCompare: return SimdKind::Flags;
    case Op::FpConv: return ((i.opc >> 3) == 0 && ((i.opc & 7) == 2 || (i.opc & 7) == 3)) ? SimdKind::In : SimdKind::Out;
    default: return SimdKind::None;
    }
}

SimdKind SimdFormSupportA64(const SimdForm& f) { return SimdSupportA64(f.inst); }

void GenerateSimdA64(const SimdForm& f, a64::Emitter& e, a64::Reg gpr, a64::Reg state, u32 v) {
    const Inst& i = f.inst;
    const u32 w = i.raw;
    // `bytes` bytes at `off` to or from a register (the rest of it 0)
    const auto move = [&](bool load, a64::Reg t, u32 off, unsigned bytes) {
        if (off % bytes) { e.AddSubImm(false, false, 16, state, off); e.FpLoadStore(load, t, 16, 0, bytes); }
        else e.FpLoadStore(load, t, state, off, bytes);
    };
    const auto at = [&](unsigned r, u8 unit) { return v + unit * r; };
    const SimdKind kind = SimdSupportA64(i);
    // the fields that name registers: Rd (V0), Rn (V1), Rm (V2), Ra (V3)
    u32 out = w & ~31u;
    bool has_n = kind != SimdKind::In, has_m = false, has_a = false;
    unsigned rm = w >> 16 & 31;
    u32 rm_mask = 31u << 16;
    unsigned table = 0;
    if (i.op == Op::Simd) switch (i.vclass) {
    case VClass::ThreeSame: case VClass::ScalarThreeSame: case VClass::ThreeDifferent: case VClass::ScalarThreeDifferent: case VClass::Permute: case VClass::Extract: case VClass::CryptoSHA3: has_m = true; break;
    case VClass::TableLookup: has_m = true; table = (w >> 13 & 3) + 1; break;
    case VClass::IndexedElem: case VClass::ScalarIndexed: // 16-bit elements: M is part of the index
        has_m = true;
        if ((w >> 22 & 3) == 1) { rm &= 15; rm_mask = 15u << 16; }
        break;
    case VClass::ModImm: has_n = false; break; // (those bits are the constant)
    default: break;
    } else if (i.op == Op::FpData2 || (i.op == Op::FpCompare && !i.sub)) has_m = true;
    else if (i.op == Op::FpData3) { has_m = has_a = true; move(true, 3, at(w >> 10 & 31, f.a), f.a); out = (out & ~(31u << 10)) | 3u << 10; }

    // the destination is read by many forms (accumulating, inserting, "2" and partial ones): always there
    if (kind != SimdKind::Out && kind != SimdKind::Flags) move(true, 0, at(i.rd, f.d), f.d);
    if (table) { // consecutive registers: V4-V7
        for (unsigned k = 0; k < table; ++k) {
            const u32 off = f.n == 16 ? at((i.rn + k) & 31, 16) : at(i.rn, f.n) + 16 * k;
            move(true, static_cast<a64::Reg>(4 + k), off, f.extra == SimdForm::OddTable && k + 1 == table ? 8 : 16);
        }
        out = (out & ~(31u << 5)) | 4u << 5;
    } else if (has_n) { move(true, 1, at(i.rn, f.n), f.n); out = (out & ~(31u << 5)) | 1u << 5; }
    if (has_m) { move(true, 2, at(rm, f.m), f.m); out = (out & ~rm_mask) | 2u << 16; }
    if (f.extra == SimdForm::OddTable && (w >> 12 & 1)) { // TBX: the missing half's indices are made ones that leave the lane
        const u32 limit = 16 * table - 8;
        e.Word(0x0F00E400u | (limit >> 5) << 16 | (limit & 31) << 5 | 3); // MOVI V3
        e.Word(0x2E203C00u | 3u << 16 | 2u << 5 | 3);                     // CMHS V3 = V2 >= V3
        e.Word(0x0EA01C00u | 3u << 16 | 2u << 5 | 2);                     // ORR V2
    }
    if (kind == SimdKind::In) out = (out & ~(31u << 5)) | u32{gpr} << 5;
    if (kind == SimdKind::Out) out |= gpr;
    if (kind == SimdKind::Flags) out |= w & 31; // (opcode bits)
    if (f.standard) { e.MovRI(16, (1u << 25) | (1u << 24)); e.WriteFpcr(16); } // default NaN, flush to zero
    const u32 q = w & 1u << 30;
    switch (f.extra) {
    case SimdForm::MulAdd: {
        e.Word(out | 3); // the product in V3
        if (i.op == Op::Simd) {
            if (f.neg_product) e.Word(0x2EA0F800u | q | 3u << 5 | 3); // FNEG
            e.Word(0x0E20D400u | q | 3u << 16 | 0u << 5 | 0);         // FADD V0, V0, V3
        } else {
            const u32 type = i.ftype << 22;
            if (f.neg_product) e.Word(0x1E214000u | type | 3u << 5 | 3);
            if (f.neg_d) e.Word(0x1E214000u | type);
            e.Word(0x1E202800u | type | 3u << 16);
        }
        break;
    }
    case SimdForm::RecipStep: case SimdForm::RSqrtStep: { // with 0 for the product of infinity and 0, no error
        e.Word(0x0E20DC00u | q | 2u << 16 | 1u << 5 | 3); // V3 = n * m (FMULX: 2 there)
        e.Word(0x0EA0D800u | q | 1u << 5 | 4);            // V4 = n is 0
        e.Word(0x0EA0D800u | q | 2u << 5 | 5);            // V5 = m is 0
        e.Word(0x0EA01C00u | q | 5u << 16 | 4u << 5 | 4); // V4 |= V5
        e.Word(0x0E20E400u | q | 3u << 16 | 3u << 5 | 5); // V5 = the product is a number
        e.Word(0x0E201C00u | q | 5u << 16 | 4u << 5 | 4); // V4 &= V5
        e.Word(0x0E601C00u | q | 4u << 16 | 3u << 5 | 3); // V3 &= ~V4
        if (f.extra == SimdForm::RecipStep) {
            e.Word(0x0F00F400u | q | 5);                       // FMOV V5, #2
            e.Word(0x0EA0D400u | q | 3u << 16 | 5u << 5 | 0);  // FSUB V0, V5, V3
        } else {
            e.Word(0x0F03F700u | q | 0);            // FMOV V0, #1.5
            e.Word(0x0F03F400u | q | 5);                       // FMOV V5, #0.5
            e.Word(0x0EA0CC00u | q | 5u << 16 | 3u << 5 | 0);  // FMLS V0, V3, V5
        }
        break;
    }
    case SimdForm::Both: // the inputs are V1 (n) and V2 (m)
        e.Word(out | 1u << 14 | 3);
        e.Word(out);
        move(false, 3, at(rm, f.m), f.m);
        break;
    default: e.Word(out); break;
    }
    if (f.standard) { e.Load(16, state, v - static_cast<u32>(offsetof(cpu::State, vreg)) + static_cast<u32>(offsetof(cpu::State, fpcr)), 2); e.WriteFpcr(16); }
    if (kind == SimdKind::Flags) { e.ReadNzcv(gpr); e.ShiftI(a64::Shift::Lsr, gpr, gpr, 28); }
    else if (kind != SimdKind::Out) move(false, 0, at(i.rd, f.d), f.d);
}

} // namespace nexus::jit
