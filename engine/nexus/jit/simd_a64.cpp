// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: floating-point and SIMD instructions on ARM64 hosts (see simd_a64.h).
#include "jit/simd_a64.h"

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

void GenerateSimdA64(const Inst& i, a64::Emitter& e, a64::Reg gpr, a64::Reg state, u32 v) {
    const u32 w = i.raw;
    const auto at = [&](unsigned r) { return v + 16 * r; };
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
    else if (i.op == Op::FpData3) { has_m = has_a = true; e.LoadQ(3, state, at(w >> 10 & 31)); out = (out & ~(31u << 10)) | 3u << 10; }

    // the destination is read by many forms (accumulating, inserting, "2" and partial ones): always there
    if (kind != SimdKind::Out && kind != SimdKind::Flags) e.LoadQ(0, state, at(i.rd));
    if (table) { // consecutive registers: V4-V7
        for (unsigned k = 0; k < table; ++k) e.LoadQ(static_cast<a64::Reg>(4 + k), state, at((i.rn + k) & 31));
        out = (out & ~(31u << 5)) | 4u << 5;
    } else if (has_n) { e.LoadQ(1, state, at(i.rn)); out = (out & ~(31u << 5)) | 1u << 5; }
    if (has_m) { e.LoadQ(2, state, at(rm)); out = (out & ~rm_mask) | 2u << 16; }
    if (kind == SimdKind::In) out = (out & ~(31u << 5)) | u32{gpr} << 5;
    if (kind == SimdKind::Out) out |= gpr;
    if (kind == SimdKind::Flags) out |= w & 31; // (opcode bits)
    e.Word(out);
    if (kind == SimdKind::Flags) { e.ReadNzcv(gpr); e.ShiftI(a64::Shift::Lsr, gpr, gpr, 28); }
    else if (kind != SimdKind::Out) e.StoreQ(0, state, at(i.rd));
}

} // namespace nexus::jit
