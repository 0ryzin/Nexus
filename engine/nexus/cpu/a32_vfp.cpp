// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch32 reference interpreter: VFP (floating point in coprocessors 10 and 11), as the
// Cortex-A57 implements it at EL0: VFPv4-D32 plus the ARMv8 additions (VSEL, VMAXNM/VMINNM,
// VRINT*, VCVT{A,N,P,M}, half <-> double conversion). Original NEXUS code written from the Arm ARM's
// encoding tables and pseudocode; the arithmetic is the shared soft-float core (softfloat.*), the
// same one the hardware-verified A64 interpreter uses.
//
// Register file: S2n and S2n+1 are the low and high words of Dn; D2k and D2k+1 are the low and high
// halves of V k (State::vreg), as the architecture maps AArch32 onto AArch64. FPSCR is
// State::fpcr | State::fpsr, with FPSCR.NZCV in fpsr bits 31:28. Short vectors (FPSCR.Len/Stride)
// are not implemented: Arm's AArch32 MVFR0 description (system register XML, 2026-03) permits only
// FPShVec = 0b0000 in Armv8, so those fields are RES0.
#include "cpu/a32_exec.h"
#include "cpu/softfloat.h"

namespace nexus::cpu {

namespace {
using fp::Fmt;
using fp::Rnd;

constexpr u32 kFpscrCtrlMask = 0x07C00000;  // AHP DN FZ RMode (FZ16 needs FEAT_FP16, absent on the A57)
constexpr u32 kFpscrStatMask = 0xF800009F;  // NZCV QC IDC IXC UFC OFC DZC IOC

u32 GetS(const State& s, unsigned n) { return static_cast<u32>(s.vreg[n >> 2][(n >> 1) & 1] >> (32 * (n & 1))); }
void SetS(State& s, unsigned n, u32 v) {
    u64& r = s.vreg[n >> 2][(n >> 1) & 1];
    const unsigned sh = 32 * (n & 1);
    r = (r & ~(u64{0xFFFFFFFF} << sh)) | (u64{v} << sh);
}
u64 GetD(const State& s, unsigned n) { return s.vreg[n >> 1][n & 1]; }
void SetD(State& s, unsigned n, u64 v) { s.vreg[n >> 1][n & 1] = v; }

u64 VfpExpandImm(u32 imm8, bool dbl) {
    const u64 sign = imm8 >> 7, b6 = (imm8 >> 6) & 1, b54 = (imm8 >> 4) & 3, frac = imm8 & 15;
    if (dbl) {
        const u64 exp = ((b6 ^ 1) << 10) | (b6 ? 0xFFu << 2 : 0) | b54; // NOT(b6):Replicate(b6,8):b5:b4
        return (sign << 63) | (exp << 52) | (frac << 48);
    }
    const u64 exp = ((b6 ^ 1) << 7) | (b6 ? 0x1Fu << 2 : 0) | b54;      // NOT(b6):Replicate(b6,5):b5:b4
    return (sign << 31) | (exp << 23) | (frac << 19);
}
} // namespace

// ------------------------------------------------------------------------------------------------
// Dispatch for coprocessor 10/11 encodings with a condition (A32 cond != 1111; T32 1110 11xx).
HaltInfo A32Exec::Vfp() {
    const unsigned op = Bits(w, 27, 24);
    if (op == 14) return Bit(w, 4) ? VfpTransfer() : VfpDataProc();
    if (op == 12 && Bits(w, 23, 21) == 2) return VfpTransfer(); // 64-bit transfers (1100 010x)
    if (op == 12 || op == 13) return VfpLoadStore();
    return Undef();
}

// ------------------------------------------------------------------------------------------------
// Floating-point data processing (A7.5 / F5.1.x)
HaltInfo A32Exec::VfpDataProc() {
    const bool dbl = Bit(w, 8);
    const Fmt f = dbl ? Fmt::Double : Fmt::Single;
    const unsigned o = (Bit(w, 23) << 2) | Bits(w, 21, 20), opb = Bit(w, 6);
    const unsigned vd = dbl ? (Bit(w, 22) << 4) | Bits(w, 15, 12) : (Bits(w, 15, 12) << 1) | Bit(w, 22);
    const unsigned vn = dbl ? (Bit(w, 7) << 4) | Bits(w, 19, 16) : (Bits(w, 19, 16) << 1) | Bit(w, 7);
    const unsigned vm = dbl ? (Bit(w, 5) << 4) | Bits(w, 3, 0) : (Bits(w, 3, 0) << 1) | Bit(w, 5);
    auto get = [&](unsigned r) -> u64 { return dbl ? GetD(s, r) : GetS(s, r); };
    auto set = [&](unsigned r, u64 v) { if (dbl) SetD(s, r, v); else SetS(s, r, static_cast<u32>(v)); };
    fp::Ctx c;
    c.fpcr = s.fpcr & kFpscrCtrlMask;
    auto done = [&](const char* name) { s.fpsr |= c.flags; return Ok(name); };

    if (o != 7) {
        static const char* const names[7][2] = {{"vmla", "vmls"}, {"vnmls", "vnmla"}, {"vmul", "vnmul"}, {"vadd", "vsub"},
                                                {"vdiv", nullptr}, {"vfnms", "vfnma"}, {"vfma", "vfms"}};
        const char* name = names[o][opb];
        if (!name) return Undef();
        if (!exec) return Ok(name);
        const u64 d = get(vd), n = get(vn), m = get(vm);
        u64 r = 0;
        switch (o) {
        case 0: { u64 p = fp::Mul(f, n, m, c); if (opb) p = fp::Neg(f, p); r = fp::Add(f, d, p, c); break; }       // VMLA/VMLS
        case 1: { u64 p = fp::Mul(f, n, m, c); if (opb) p = fp::Neg(f, p); r = fp::Add(f, fp::Neg(f, d), p, c); break; } // VNMLS/VNMLA
        case 2: r = fp::Mul(f, n, m, c); if (opb) r = fp::Neg(f, r); break;                                         // VMUL/VNMUL
        case 3: r = opb ? fp::Sub(f, n, m, c) : fp::Add(f, n, m, c); break;                                         // VADD/VSUB
        case 4: r = fp::Div(f, n, m, c); break;                                                                      // VDIV
        case 5: r = fp::MulAdd(f, fp::Neg(f, d), opb ? fp::Neg(f, n) : n, m, c); break;                             // VFNMS/VFNMA
        default: r = fp::MulAdd(f, d, opb ? fp::Neg(f, n) : n, m, c); break;                                        // VFMA/VFMS
        }
        set(vd, r);
        return done(name);
    }

    // "other" data processing: opc2 = bits 19:16, opc3 = bits 7:6
    const unsigned opc2 = Bits(w, 19, 16), opc3 = Bits(w, 7, 6);
    if (!(opc3 & 1)) { // VMOV (immediate)
        if (Bits(w, 7, 4) & 0xA) return Unpred(); // (0) bits 7 and 5
        if (!exec) return Ok("vmov");
        set(vd, VfpExpandImm((Bits(w, 19, 16) << 4) | Bits(w, 3, 0), dbl));
        return Ok("vmov");
    }
    const bool opc3hi = Bit(w, 7);
    const unsigned sm = (Bits(w, 3, 0) << 1) | Bit(w, 5);         // Sm numbering (for single-precision sources)
    const unsigned sd = (Bits(w, 15, 12) << 1) | Bit(w, 22);      // Sd numbering
    const unsigned dd = (Bit(w, 22) << 4) | Bits(w, 15, 12);      // Dd numbering
    const unsigned dm = (Bit(w, 5) << 4) | Bits(w, 3, 0);
    const Rnd fpscr_mode = c.rmode();
    switch (opc2) {
    case 0: // VMOV (register) / VABS
        if (!exec) return Ok(opc3hi ? "vabs" : "vmov");
        set(vd, opc3hi ? fp::Abs(f, get(vm)) : get(vm));
        return Ok(opc3hi ? "vabs" : "vmov");
    case 1: // VNEG / VSQRT
        if (!exec) return Ok(opc3hi ? "vsqrt" : "vneg");
        if (opc3hi) { set(vd, fp::Sqrt(f, get(vm), c)); return done("vsqrt"); }
        set(vd, fp::Neg(f, get(vm)));
        return Ok("vneg");
    case 2: case 3: { // VCVTB / VCVTT: half <-> single/double. bit 16: 1 = to half
        const bool to_half = Bit(w, 16), top = opc3hi;
        const char* name = top ? "vcvtt" : "vcvtb";
        if (!exec) return Ok(name);
        if (to_half) { // Sd<half> = convert(Sm or Dm)
            const u64 src = dbl ? GetD(s, dm) : GetS(s, sm);
            const u32 h = static_cast<u32>(fp::Convert(f, Fmt::Half, src, c)) & 0xFFFF;
            const u32 old = GetS(s, sd);
            SetS(s, sd, top ? (old & 0xFFFF) | (h << 16) : (old & 0xFFFF0000u) | h);
        } else {       // Sd or Dd = convert(Sm<half>)
            const u32 h = top ? GetS(s, sm) >> 16 : GetS(s, sm) & 0xFFFF;
            const u64 r = fp::Convert(Fmt::Half, f, h, c);
            if (dbl) SetD(s, dd, r); else SetS(s, sd, static_cast<u32>(r));
        }
        return done(name);
    }
    case 4: case 5: { // VCMP / VCMPE (bit 16: with zero)
        const bool zero = Bit(w, 16), e = opc3hi;
        if (zero && (Bit(w, 5) || Bits(w, 3, 0))) return Unpred(); // (0) fields
        const char* name = e ? "vcmpe" : "vcmp";
        if (!exec) return Ok(name);
        const u8 nzcv = fp::Compare(f, get(vd), zero ? 0 : get(vm), e, c);
        s.fpsr = (s.fpsr & 0x0FFFFFFFu) | (u32{nzcv} << 28);
        return done(name);
    }
    case 6: // VRINTR / VRINTZ
        if (!exec) return Ok(opc3hi ? "vrintz" : "vrintr");
        set(vd, fp::RoundInt(f, get(vm), opc3hi ? Rnd::Zero : fpscr_mode, false, c));
        return done(opc3hi ? "vrintz" : "vrintr");
    case 7:
        if (!opc3hi) { // VRINTX
            if (!exec) return Ok("vrintx");
            set(vd, fp::RoundInt(f, get(vm), fpscr_mode, true, c));
            return done("vrintx");
        }
        // VCVT between double and single: sz = 1: Sd = double(Dm); sz = 0: Dd = single(Sm)
        if (!exec) return Ok("vcvt");
        if (dbl) SetS(s, sd, static_cast<u32>(fp::Convert(Fmt::Double, Fmt::Single, GetD(s, dm), c)));
        else SetD(s, dd, fp::Convert(Fmt::Single, Fmt::Double, GetS(s, sm), c));
        return done("vcvt");
    case 8: { // VCVT integer -> float: source Sm, bit 7 = signed
        if (!exec) return Ok("vcvt");
        const bool is_unsigned = !opc3hi;
        set(vd, fp::FromFixed(f, GetS(s, sm), 0, is_unsigned, 32, fpscr_mode, c));
        return done("vcvt");
    }
    case 10: case 11: case 14: case 15: { // VCVT between floating point and fixed point (same register)
        const bool to_fixed = Bit(w, 18), is_unsigned = Bit(w, 16);
        const unsigned size = opc3hi ? 32 : 16;
        const unsigned imm5 = (Bits(w, 3, 0) << 1) | Bit(w, 5);
        if (imm5 > size) return Unpred();
        const unsigned fbits = size - imm5;
        if (!exec) return Ok("vcvt");
        if (to_fixed) {
            u64 r = fp::ToFixed(f, get(vd), fbits, is_unsigned, size, Rnd::Zero, c);
            if (size == 16) r = is_unsigned ? (r & 0xFFFF) : static_cast<u64>(static_cast<i64>(static_cast<i16>(r)));
            else r = is_unsigned ? (r & 0xFFFFFFFFu) : static_cast<u64>(static_cast<i64>(static_cast<i32>(r)));
            set(vd, dbl ? r : (r & 0xFFFFFFFFu));
        } else {
            // fixed to float always rounds to nearest even, whatever FPSCR.RMode says (Arm ARM:
            // FixedToFP(..., FPRounding_TIEEVEN)); only the integer form above follows FPSCR
            set(vd, fp::FromFixed(f, get(vd), fbits, is_unsigned, size, Rnd::Nearest, c));
        }
        return done("vcvt");
    }
    case 12: case 13: { // VCVT / VCVTR float -> integer: Sd = int(Sm or Dm); bit 16 = signed; bit 7 = round to zero
        const bool is_unsigned = !Bit(w, 16);
        const char* name = opc3hi ? "vcvt" : "vcvtr";
        if (!exec) return Ok(name);
        const u64 src = dbl ? GetD(s, dm) : GetS(s, sm);
        SetS(s, sd, static_cast<u32>(fp::ToFixed(f, src, 0, is_unsigned, 32, opc3hi ? Rnd::Zero : fpscr_mode, c)));
        return done(name);
    }
    default: return Undef(); // includes VJCVT (opc2 1001, ARMv8.3), absent on the A57
    }
}

// ------------------------------------------------------------------------------------------------
// Transfers between core and floating-point / Advanced SIMD registers (A7.8, A7.9)
HaltInfo A32Exec::VfpTransfer() {
    const bool tsp = thumb; // T32: SP is UNPREDICTABLE as a transfer register
    auto badreg = [&](unsigned r) { return r == 15 || (tsp && r == 13); };
    if (Bits(w, 27, 24) == 12) { // 64-bit: VMOV two core registers <-> two singles / a double
        const bool to_core = Bit(w, 20), dbl = Bit(w, 8);
        const unsigned rt2 = Bits(w, 19, 16), rt = Bits(w, 15, 12);
        if (Bits(w, 7, 6) || !Bit(w, 4)) return Undef();
        if (badreg(rt) || badreg(rt2) || (to_core && rt == rt2)) return Unpred();
        const unsigned m = dbl ? (Bit(w, 5) << 4) | Bits(w, 3, 0) : (Bits(w, 3, 0) << 1) | Bit(w, 5);
        if (!dbl && m == 31) return Unpred();
        if (!exec) return Ok("vmov");
        if (dbl) {
            if (to_core) { const u64 v = GetD(s, m); W(rt, static_cast<u32>(v)); W(rt2, static_cast<u32>(v >> 32)); }
            else SetD(s, m, (u64{R(rt2)} << 32) | R(rt));
        } else {
            if (to_core) { W(rt, GetS(s, m)); W(rt2, GetS(s, m + 1)); }
            else { SetS(s, m, R(rt)); SetS(s, m + 1, R(rt2)); }
        }
        return Ok("vmov");
    }
    const bool L = Bit(w, 20), C = Bit(w, 8);
    const unsigned a = Bits(w, 23, 21), rt = Bits(w, 15, 12);
    if (Bits(w, 3, 0)) return Unpred(); // (0)(0)(0)(0)
    if (!C) { // coprocessor 10
        if (a == 0) { // VMOV between a core register and a single
            if (Bits(w, 6, 5)) return Unpred();
            if (badreg(rt)) return Unpred();
            const unsigned n = (Bits(w, 19, 16) << 1) | Bit(w, 7);
            if (!exec) return Ok("vmov");
            if (L) W(rt, GetS(s, n)); else SetS(s, n, R(rt));
            return Ok("vmov");
        }
        if (a == 7) { // VMSR / VMRS
            const unsigned reg = Bits(w, 19, 16);
            if (Bits(w, 7, 5)) return Unpred();
            if (reg != 1) return Unsup("VMRS/VMSR of FPSID, MVFR0-2 or FPEXC (not accessible at EL0)");
            if (L) {
                if (tsp && rt == 13) return Unpred();
                if (!exec) return Ok("vmrs");
                if (rt == 15) { const u32 f = s.fpsr >> 28; s.n = f >> 3; s.z = (f >> 2) & 1; s.c = (f >> 1) & 1; s.v = f & 1; }
                else W(rt, (s.fpcr & kFpscrCtrlMask) | (s.fpsr & kFpscrStatMask));
                return Ok("vmrs");
            }
            if (badreg(rt)) return Unpred();
            if (!exec) return Ok("vmsr");
            const u32 v = R(rt);
            s.fpcr = (s.fpcr & ~kFpscrCtrlMask) | (v & kFpscrCtrlMask);
            s.fpsr = v & kFpscrStatMask;
            return Ok("vmsr");
        }
        return Undef();
    }
    // coprocessor 11: VMOV core <-> scalar, VDUP (Advanced SIMD register file)
    if (!L) {
        if (Bit(w, 23)) { // VDUP (core register): 1 B Q 0
            if (Bit(w, 20)) return Undef();
            const bool B = Bit(w, 22), Q = Bit(w, 21), E = Bit(w, 5);
            if (B && E) return Undef();
            if (Bit(w, 6)) return Unpred();
            const unsigned d = (Bit(w, 7) << 4) | Bits(w, 19, 16);
            if (Q && (d & 1)) return Undef();
            if (badreg(rt)) return Unpred();
            if (!exec) return Ok("vdup");
            const u32 v = R(rt);
            u64 rep;
            if (B) rep = u64{v & 0xFF} * 0x0101010101010101ull;
            else if (E) rep = u64{v & 0xFFFF} * 0x0001000100010001ull;
            else rep = (u64{v} << 32) | v;
            SetD(s, d, rep);
            if (Q) SetD(s, d + 1, rep);
            return Ok("vdup");
        }
        // VMOV (core register to scalar): 0 opc1 0
        const unsigned opc = (Bits(w, 22, 21) << 2) | Bits(w, 6, 5);
        unsigned esize, index;
        if (opc & 8) { esize = 8; index = opc & 7; }
        else if (opc & 1) { esize = 16; index = (opc >> 1) & 3; }
        else if (!(opc & 2)) { esize = 32; index = (opc >> 2) & 1; }
        else return Undef();
        if (badreg(rt)) return Unpred();
        const unsigned d = (Bit(w, 7) << 4) | Bits(w, 19, 16);
        if (!exec) return Ok("vmov");
        const u64 mask = (esize == 32 ? u64{0xFFFFFFFF} : (u64{1} << esize) - 1) << (esize * index);
        SetD(s, d, (GetD(s, d) & ~mask) | ((u64{R(rt)} << (esize * index)) & mask));
        return Ok("vmov");
    }
    // VMOV (scalar to core register): U opc1 1
    const bool U = Bit(w, 23);
    const unsigned opc = (Bits(w, 22, 21) << 2) | Bits(w, 6, 5);
    unsigned esize, index;
    if (opc & 8) { esize = 8; index = opc & 7; }
    else if (opc & 1) { esize = 16; index = (opc >> 1) & 3; }
    else if (!(opc & 2) && !U) { esize = 32; index = (opc >> 2) & 1; }
    else return Undef();
    if (badreg(rt)) return Unpred();
    const unsigned n = (Bit(w, 7) << 4) | Bits(w, 19, 16);
    if (!exec) return Ok("vmov");
    u32 v = static_cast<u32>(GetD(s, n) >> (esize * index));
    if (esize == 8) v = U ? (v & 0xFF) : static_cast<u32>(static_cast<i8>(v));
    else if (esize == 16) v = U ? (v & 0xFFFF) : static_cast<u32>(static_cast<i16>(v));
    W(rt, v);
    return Ok("vmov");
}

// ------------------------------------------------------------------------------------------------
// Extension register load/store (A7.6): VLDR, VSTR, VLDM, VSTM, VPUSH, VPOP
HaltInfo A32Exec::VfpLoadStore() {
    const bool P = Bit(w, 24), U = Bit(w, 23), Wb = Bit(w, 21), L = Bit(w, 20), dbl = Bit(w, 8);
    const unsigned rn = Bits(w, 19, 16), imm8 = Bits(w, 7, 0);
    const unsigned d = dbl ? (Bit(w, 22) << 4) | Bits(w, 15, 12) : (Bits(w, 15, 12) << 1) | Bit(w, 22);
    if (P && !Wb) { // VLDR / VSTR
        if (!L && rn == 15 && thumb) return Unpred();
        const char* name = L ? "vldr" : "vstr";
        if (!exec) return Ok(name);
        const u32 base = rn == 15 ? (R(15) & ~3u) : R(rn);
        const u32 a = U ? base + (imm8 << 2) : base - (imm8 << 2);
        if (a & 3) return Fault(MemFault::Alignment, a, L ? Access::Read : Access::Write);
        if (L) {
            if (dbl) { u64 v; if (const auto f = m.Read(a, &v, 8); f != MemFault::None) return Fault(f, a, Access::Read); SetD(s, d, v); }
            else { u32 v; if (const auto f = m.Read(a, &v, 4); f != MemFault::None) return Fault(f, a, Access::Read); SetS(s, d, v); }
        } else {
            if (dbl) { const u64 v = GetD(s, d); if (const auto f = m.Write(a, &v, 8); f != MemFault::None) return Fault(f, a, Access::Write); }
            else { const u32 v = GetS(s, d); if (const auto f = m.Write(a, &v, 4); f != MemFault::None) return Fault(f, a, Access::Write); }
        }
        return Ok(name);
    }
    // VLDM / VSTM: P U W = 0 1 x (increment after) or 1 0 1 (decrement before)
    if (P == U) return Undef(); // P=U=0 is the 64-bit transfer space (handled before), P=U=1 undefined
    if (dbl && (imm8 & 1)) return Unsup("FLDMX/FSTMX (deprecated, IMPLEMENTATION DEFINED format)");
    const unsigned count = dbl ? imm8 / 2 : imm8;
    if (count == 0 || (dbl && count > 16) || d + count > 32) return Unpred();
    if (rn == 15 && (Wb || thumb)) return Unpred();
    static const char* const names[2][2] = {{"vstmia", "vstmdb"}, {"vldmia", "vldmdb"}};
    const char* name = names[L][P];
    if (!exec) return Ok(name);
    const u32 base = R(rn), bytes = count * (dbl ? 8 : 4);
    const u32 start = U ? base : base - bytes;
    if (start & 3) return Fault(MemFault::Alignment, start, L ? Access::Read : Access::Write);
    u32 buf[64];
    if (L) {
        if (const auto f = m.Read(start, buf, bytes); f != MemFault::None) return Fault(f, start, Access::Read);
        for (unsigned k = 0; k < count; ++k) {
            if (dbl) SetD(s, d + k, (u64{buf[2 * k + 1]} << 32) | buf[2 * k]);
            else SetS(s, d + k, buf[k]);
        }
    } else {
        for (unsigned k = 0; k < count; ++k) {
            if (dbl) { const u64 v = GetD(s, d + k); buf[2 * k] = static_cast<u32>(v); buf[2 * k + 1] = static_cast<u32>(v >> 32); }
            else buf[k] = GetS(s, d + k);
        }
        if (const auto f = m.Write(start, buf, bytes); f != MemFault::None) return Fault(f, start, Access::Write);
    }
    if (Wb) W(rn, U ? base + bytes : base - bytes);
    return Ok(name);
}

// ------------------------------------------------------------------------------------------------
// ARMv8 unconditional VFP (A32 cond = 1111, T32 1111 1110): VSEL, VMAXNM/VMINNM, VRINT{A,N,P,M},
// VCVT{A,N,P,M}
HaltInfo A32Exec::VfpUncond() {
    if (thumb && InIT()) return Unpred();
    const bool dbl = Bit(w, 8);
    const Fmt f = dbl ? Fmt::Double : Fmt::Single;
    const unsigned vd = dbl ? (Bit(w, 22) << 4) | Bits(w, 15, 12) : (Bits(w, 15, 12) << 1) | Bit(w, 22);
    const unsigned vn = dbl ? (Bit(w, 7) << 4) | Bits(w, 19, 16) : (Bits(w, 19, 16) << 1) | Bit(w, 7);
    const unsigned vm = dbl ? (Bit(w, 5) << 4) | Bits(w, 3, 0) : (Bits(w, 3, 0) << 1) | Bit(w, 5);
    auto get = [&](unsigned r) -> u64 { return dbl ? GetD(s, r) : GetS(s, r); };
    auto set = [&](unsigned r, u64 v) { if (dbl) SetD(s, r, v); else SetS(s, r, static_cast<u32>(v)); };
    fp::Ctx c;
    c.fpcr = s.fpcr & kFpscrCtrlMask;
    if (Bits(w, 27, 24) != 14 || Bits(w, 11, 9) != 5 || Bit(w, 4)) return Undef();
    if (!Bit(w, 23)) { // VSEL: 1111 1110 0 D cc Vn Vd 101 sz N 0 M 0 Vm
        if (Bit(w, 6)) return Undef();
        static const char* const names[4] = {"vseleq", "vselvs", "vselge", "vselgt"};
        const unsigned cc = Bits(w, 21, 20);
        if (!exec) return Ok(names[cc]);
        bool take;
        switch (cc) {
        case 0: take = s.z; break;
        case 1: take = s.v; break;
        case 2: take = s.n == s.v; break;
        default: take = !s.z && s.n == s.v; break;
        }
        set(vd, take ? get(vn) : get(vm));
        return Ok(names[cc]);
    }
    if (Bits(w, 21, 20) == 0) { // VMAXNM / VMINNM: 1111 1110 1 D 00 Vn Vd 101 sz N op M 0 Vm
        const bool mn = Bit(w, 6);
        if (!exec) return Ok(mn ? "vminnm" : "vmaxnm");
        set(vd, mn ? fp::MinNum(f, get(vn), get(vm), c) : fp::MaxNum(f, get(vn), get(vm), c));
        s.fpsr |= c.flags;
        return Ok(mn ? "vminnm" : "vmaxnm");
    }
    if (Bits(w, 21, 19) != 7 || !Bit(w, 6)) return Undef();
    static const Rnd modes[4] = {Rnd::TieAway, Rnd::Nearest, Rnd::PlusInf, Rnd::MinusInf};
    const Rnd mode = modes[Bits(w, 17, 16)];
    if (!Bit(w, 18)) { // VRINTA/N/P/M: 1111 1110 1 D 11 10 RM Vd 101 sz 0 1 M 0 Vm
        if (Bit(w, 7)) return Undef();
        static const char* const names[4] = {"vrinta", "vrintn", "vrintp", "vrintm"};
        if (!exec) return Ok(names[Bits(w, 17, 16)]);
        set(vd, fp::RoundInt(f, get(vm), mode, false, c));
        s.fpsr |= c.flags;
        return Ok(names[Bits(w, 17, 16)]);
    }
    // VCVTA/N/P/M: 1111 1110 1 D 11 11 RM Vd 101 sz op 1 M 0 Vm; Sd = int(Sm or Dm), op = signed
    static const char* const names[4] = {"vcvta", "vcvtn", "vcvtp", "vcvtm"};
    if (!exec) return Ok(names[Bits(w, 17, 16)]);
    const unsigned sd = (Bits(w, 15, 12) << 1) | Bit(w, 22);
    SetS(s, sd, static_cast<u32>(fp::ToFixed(f, get(vm), 0, !Bit(w, 7), 32, mode, c)));
    s.fpsr |= c.flags;
    return Ok(names[Bits(w, 17, 16)]);
}

} // namespace nexus::cpu
