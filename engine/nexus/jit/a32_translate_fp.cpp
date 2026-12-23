// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: AArch32 floating-point and Advanced SIMD instructions (see a32_translate.h). Original NEXUS code;
// the semantics mirror cpu/a32_vfp.cpp and cpu/a32_neon*.cpp.
//
// Moves, transfers, loads and stores are ordinary IR on the halves and words of the V registers. Arithmetic is the
// AArch64 instruction that computes the same, on the registers' bytes (SimdForm, simd.h): in Advanced SIMD the two
// instruction sets number the operations alike.
#include "jit/a32_tr.h"

namespace nexus::jit::a32 {

namespace {
// The instruction as `f` with AArch64's encoding `word`; Fallback when the host does not do it. a: SimdIn's operand,
// result: SimdOut's.
bool Take(Tr& t, SimdForm& f, u32 word, SimdKind& kind) {
    f.inst = cpu::Decode(word);
    kind = t.opt->simd32 ? t.opt->simd32(f) : SimdKind::None;
    f.interp = A32InterpArg(t.size, t.thumb, t.it_after);
    return kind != SimdKind::None;
}
u32 Put(Tr& t, const SimdForm& f, SimdKind kind, u32 in = 0) {
    t.b.forms.push_back(f);
    Inst x{kind == SimdKind::In ? Opc::SimdIn : kind == SimdKind::Out || kind == SimdKind::Flags ? Opc::SimdOut : Opc::Simd};
    x.imm = t.b.forms.size();
    if (kind == SimdKind::In) x.a = in;
    if (x.op == Opc::SimdOut) x.ty = Ty::I32;
    x.aux = 2 | (kind == SimdKind::Flags);
    return t.b.Emit(x);
}
Result Plain(Tr& t, SimdForm f, u32 word) {
    SimdKind kind;
    if (!Take(t, f, word, kind)) return Result::Fallback;
    t.When();
    Put(t, f, kind);
    return Result::Continue;
}
u64 Replicate(u64 v, unsigned bits) { for (; bits < 64; bits *= 2) v |= v << bits; return v; }
u32 Splat(Tr& t, u32 v, unsigned log2) { // the low 8 << log2 bits of v in every lane of 64 bits
    if (log2 == 3) return v;
    static const u64 ones[3] = {0x0101010101010101u, 0x0001000100010001u, 0x0000000100000001u};
    static const Opc low[3] = {Opc::ZExt8, Opc::ZExt16, Opc::ZExt32};
    return t.Op2(Opc::Mul, t.Op1(low[log2], v, Ty::I64), t.C(ones[log2], Ty::I64), Ty::I64);
}
void SetLane(Tr& t, unsigned d, unsigned log2, unsigned index, u32 v) { // the low bits of v
    if (log2 == 3) { t.SetD(d, v); return; }
    if (log2 == 2) { t.SetS(2 * d + index, v); return; }
    const unsigned at = index << (3 + log2);
    const u64 mask = ((u64{1} << (8u << log2)) - 1) << at;
    const u32 field = t.Op2(Opc::And, t.Op2(Opc::Shl, t.Wide(v), t.C(at), Ty::I64), t.C(mask, Ty::I64), Ty::I64);
    t.SetD(d, t.Op2(Opc::Or, t.Op2(Opc::And, t.D(d), t.C(~mask, Ty::I64), Ty::I64), field, Ty::I64));
}
u32 GetLane(Tr& t, unsigned d, unsigned log2, unsigned index) { // the bits above it are not cleared below 32
    if (log2 == 3) return t.D(d);
    const unsigned at = index << (3 + log2);
    const u32 v = t.S(2 * d + (at >> 5));
    return at & 31 ? t.Op2(Opc::Lshr, v, t.C(at & 31)) : v;
}

// `count` registers from d (doubles or singles) in memory at start; page and alignment are checked
void Registers(Tr& t, bool load, bool dbl, unsigned d, unsigned count, u32 start) {
    const auto at = [&](u32 bytes) { return bytes ? t.Op2(Opc::Add, start, t.C(bytes)) : start; };
    u32 off = 0;
    unsigned s = dbl ? 2 * d : d, left = dbl ? 2 * count : count; // in words
    while (left) {
        if (s & 1 || left == 1) {
            if (load) t.SetS(s, t.Load(at(off), 2)); else t.Store(at(off), 2, t.S(s));
            ++s; --left; off += 4;
        } else if (s & 3 || left < 4) {
            if (load) t.SetD(s / 2, t.Load(at(off), 3)); else t.Store(at(off), 3, t.D(s / 2));
            s += 2; left -= 2; off += 8;
        } else {
            Inst x{load ? Opc::LoadV : Opc::StoreV}; x.aux = static_cast<u8>(s / 4); x.a = at(off); t.b.Emit(x);
            s += 4; left -= 4; off += 16;
        }
    }
}

Result LoadStore(Tr& t, u32 w) {
    const bool P = B(w, 24), U = B(w, 23), Wb = B(w, 21), L = B(w, 20), dbl = B(w, 8);
    const unsigned rn = Bits(w, 19, 16), imm8 = Bits(w, 7, 0);
    const unsigned d = dbl ? (B(w, 22) << 4) | Bits(w, 15, 12) : (Bits(w, 15, 12) << 1) | B(w, 22);
    const bool one = P && !Wb; // VLDR, VSTR
    if (!one && dbl && (imm8 & 1)) return Result::Fallback;
    t.When();
    const unsigned count = one ? 1 : dbl ? imm8 / 2 : imm8;
    const u32 bytes = count * (dbl ? 8 : 4);
    const u32 base = rn == 15 ? t.C(t.PcVal() & ~3u) : t.R(rn), end = t.Op2(U ? Opc::Add : Opc::Sub, base, t.C(imm8 << 2));
    const u32 start = one || !U ? end : base;
    t.CheckRun(start, bytes);
    Registers(t, L, dbl, d, count, start);
    if (!one && Wb) t.W(rn, end);
    return Result::Continue;
}

Result Transfer(Tr& t, u32 w) {
    if (Bits(w, 27, 24) == 12) { // two core registers and a double or two singles
        const bool to_core = B(w, 20), dbl = B(w, 8);
        const unsigned rt2 = Bits(w, 19, 16), rt = Bits(w, 15, 12);
        const unsigned s = dbl ? 2 * ((B(w, 5) << 4) | Bits(w, 3, 0)) : (Bits(w, 3, 0) << 1) | B(w, 5);
        t.When();
        if (to_core) { const u32 lo = t.S(s), hi = t.S(s + 1); t.W(rt, lo); t.W(rt2, hi); }
        else if (dbl) t.SetD(s / 2, t.Pair(t.R(rt), t.R(rt2)));
        else { t.SetS(s, t.R(rt)); t.SetS(s + 1, t.R(rt2)); }
        return Result::Continue;
    }
    const bool L = B(w, 20);
    const unsigned rt = Bits(w, 15, 12), a = Bits(w, 23, 21), d = (B(w, 7) << 4) | Bits(w, 19, 16);
    if (!B(w, 8)) {
        if (a == 0) { // a core register and a single
            const unsigned n = (Bits(w, 19, 16) << 1) | B(w, 7);
            t.When();
            if (L) t.W(rt, t.S(n)); else t.SetS(n, t.R(rt));
            return Result::Continue;
        }
        if (!L) return Result::FallbackEnds; // VMSR: what follows may be translated for another mode
        if (rt != 15) return Result::Fallback;
        t.SetFlags(t.Op2(Opc::Lshr, t.Field(kFieldFpsr), t.C(28))); // VMRS APSR_nzcv, FPSCR
        return Result::Continue;
    }
    if (!L && a & 4) { // VDUP
        t.When();
        const u32 v = Splat(t, t.R(rt), B(w, 22) ? 0 : B(w, 5) ? 1 : 2);
        t.SetD(d, v);
        if (B(w, 21)) t.SetD(d + 1, v);
        return Result::Continue;
    }
    const unsigned opc = (Bits(w, 22, 21) << 2) | Bits(w, 6, 5);
    const unsigned log2 = opc & 8 ? 0 : opc & 1 ? 1 : 2, index = log2 == 0 ? opc & 7 : log2 == 1 ? opc >> 1 & 3 : opc >> 2 & 1;
    t.When();
    if (!L) { SetLane(t, d, log2, index, t.R(rt)); return Result::Continue; }
    const u32 v = GetLane(t, d, log2, index);
    const bool u = B(w, 23);
    t.W(rt, log2 == 2 ? v : t.Op1(log2 ? (u ? Opc::ZExt16 : Opc::SExt16) : (u ? Opc::ZExt8 : Opc::SExt8), v));
    return Result::Continue;
}

// A64's scalar floating-point encodings
constexpr u32 Data1(u32 type, u32 opc) { return 0x1E204000u | type << 22 | opc << 15; }
constexpr u32 Data2(u32 type, u32 opc) { return 0x1E200800u | type << 22 | opc << 12; }
constexpr u32 Data3(u32 type, u32 o1, u32 o0) { return 0x1F000000u | type << 22 | o1 << 21 | o0 << 15; }
constexpr u32 Conv(u32 type, u32 rmode, u32 opc) { return 0x1E200000u | type << 22 | rmode << 19 | opc << 16; }

// a float to the integer in Sd
Result ToInteger(Tr& t, u32 word, unsigned vm, bool dbl, unsigned sd) {
    SimdForm f;
    f.n = dbl ? 8 : 4;
    f.out = static_cast<u8>(sd);
    SimdKind kind;
    if (!Take(t, f, word | vm << 5, kind)) return Result::Fallback;
    t.When();
    t.SetS(sd, Put(t, f, kind));
    return Result::Continue;
}

Result Arithmetic(Tr& t, u32 w) {
    const bool dbl = B(w, 8);
    const u32 type = dbl;
    const unsigned o = (B(w, 23) << 2) | Bits(w, 21, 20), opb = B(w, 6);
    const auto reg = [&](unsigned field, unsigned bit) { return dbl ? u32{B(w, bit)} << 4 | Bits(w, field + 3, field) : Bits(w, field + 3, field) << 1 | B(w, bit); };
    const u32 vd = reg(12, 22), vn = reg(16, 7), vm = reg(0, 5);
    const u32 sm = Bits(w, 3, 0) << 1 | B(w, 5), sd = Bits(w, 15, 12) << 1 | B(w, 22), dd = B(w, 22) << 4 | Bits(w, 15, 12), dm = B(w, 5) << 4 | Bits(w, 3, 0);
    SimdForm f;
    f.d = f.n = f.m = f.a = dbl ? 8 : 4;
    const u32 regs3 = vm << 16 | vn << 5 | vd;
    if (o != 7) {
        if (!t.opt->vfp) return Result::Fallback;
        switch (o) {
        case 0: case 1: // VMLA, VMLS, VNMLS, VNMLA
            f.extra = SimdForm::MulAdd;
            f.neg_product = opb;
            f.neg_d = o;
            return Plain(t, f, Data2(type, 0) | regs3);
        case 2: return Plain(t, f, Data2(type, opb ? 8 : 0) | regs3);
        case 3: return Plain(t, f, Data2(type, opb ? 3 : 2) | regs3);
        case 4: return Plain(t, f, Data2(type, 1) | regs3);
        case 5: return Plain(t, f, Data3(type, 1, !opb) | regs3 | vd << 10); // VFNMS: n * m - d; VFNMA: -(n * m) - d
        default: return Plain(t, f, Data3(type, 0, opb) | regs3 | vd << 10); // VFMA, VFMS
        }
    }
    const auto get = [&](u32 r) { return dbl ? t.D(r) : t.S(r); };
    const auto set = [&](u32 r, u32 v) { if (dbl) t.SetD(r, v); else t.SetS(r, v); };
    const Ty ty = dbl ? Ty::I64 : Ty::I32;
    const u64 sign = dbl ? u64{1} << 63 : u64{1} << 31;
    const unsigned opc2 = Bits(w, 19, 16);
    const bool hi = B(w, 7);
    if (!opb) { // VMOV (immediate)
        const u32 imm8 = opc2 << 4 | Bits(w, 3, 0), b6 = imm8 >> 6 & 1;
        const u64 v = dbl ? u64{imm8 >> 7} << 63 | u64{b6 ^ 1} << 62 | (b6 ? u64{0xFF} << 54 : 0) | u64{imm8 & 63} << 48
                          : u64{imm8 >> 7} << 31 | u64{b6 ^ 1} << 30 | (b6 ? u64{0x1F} << 25 : 0) | u64{imm8 & 63} << 19;
        t.When();
        set(vd, t.C(v, ty));
        return Result::Continue;
    }
    if (opc2 == 0 || (opc2 == 1 && !hi)) { // VMOV, VABS, VNEG
        t.When();
        const u32 v = get(vm);
        set(vd, opc2 ? t.Op2(Opc::Xor, v, t.C(sign, ty), ty) : hi ? t.Op2(Opc::And, v, t.C(sign - 1, ty), ty) : v);
        return Result::Continue;
    }
    if (!t.opt->vfp) return Result::Fallback;
    const u32 regs2 = vm << 5 | vd;
    switch (opc2) {
    case 1: return Plain(t, f, Data1(type, 3) | regs2); // VSQRT
    case 4: case 5: { // VCMP, VCMPE
        SimdKind kind;
        if (!Take(t, f, 0x1E202000u | type << 22 | (opc2 == 5 ? 0 : vm << 16) | vd << 5 | u32{hi} << 4 | u32{opc2 == 5} << 3, kind)) return Result::Fallback;
        t.When();
        const u32 nzcv = Put(t, f, kind);
        t.SetField(kFieldFpsr, t.Op2(Opc::Or, t.Op2(Opc::And, t.Field(kFieldFpsr), t.C(0x0FFFFFFF)), t.Op2(Opc::Shl, nzcv, t.C(28))));
        return Result::Continue;
    }
    case 6: return Plain(t, f, Data1(type, hi ? 11 : 15) | regs2); // VRINTZ, VRINTR
    case 7:
        if (!hi) return Plain(t, f, Data1(type, 14) | regs2); // VRINTX
        f.d = dbl ? 4 : 8;                                    // VCVT between single and double
        f.n = dbl ? 8 : 4;
        return Plain(t, f, Data1(type, dbl ? 4 : 5) | (dbl ? dm : sm) << 5 | (dbl ? sd : dd));
    case 8: { // VCVT from an integer in Sm
        SimdKind kind;
        if (!Take(t, f, Conv(type, 0, hi ? 2 : 3) | vd, kind)) return Result::Fallback;
        t.When();
        Put(t, f, kind, t.S(sm));
        return Result::Continue;
    }
    case 12: case 13: // VCVT, VCVTR (by FPSCR's mode)
        if (!hi && !t.opt->nearest) return Result::Fallback;
        return ToInteger(t, Conv(type, hi ? 3 : 0, !(opc2 & 1)), dbl ? dm : sm, dbl, sd);
    default: return Result::Fallback;
    }
}

// VSEL, VMAXNM, VMINNM, VRINTA/N/P/M, VCVTA/N/P/M
Result Unconditional(Tr& t, u32 w) {
    const bool dbl = B(w, 8);
    const u32 type = dbl;
    const auto reg = [&](unsigned field, unsigned bit) { return dbl ? u32{B(w, bit)} << 4 | Bits(w, field + 3, field) : Bits(w, field + 3, field) << 1 | B(w, bit); };
    const u32 vd = reg(12, 22), vn = reg(16, 7), vm = reg(0, 5);
    if (!B(w, 23)) {
        static const u8 cond[4] = {0, 6, 10, 12}; // EQ, VS, GE, GT
        const u32 holds = t.CondHolds(cond[Bits(w, 21, 20)], t.Flags());
        if (dbl) t.SetD(vd, t.Op3(Opc::Select, holds, t.D(vn), t.D(vm), Ty::I64)); else t.SetS(vd, t.Op3(Opc::Select, holds, t.S(vn), t.S(vm)));
        return Result::Continue;
    }
    if (!t.opt->vfp) return Result::Fallback;
    SimdForm f;
    f.d = f.n = f.m = dbl ? 8 : 4;
    if (Bits(w, 21, 20) == 0) return Plain(t, f, Data2(type, B(w, 6) ? 7 : 6) | vm << 16 | vn << 5 | vd);
    const unsigned mode = Bits(w, 17, 16); // A, N, P, M
    static const u8 rint[4] = {12, 8, 9, 10}, rmode[4] = {0, 0, 1, 2};
    if (!B(w, 18)) return Plain(t, f, Data1(type, rint[mode]) | vm << 5 | vd);
    return ToInteger(t, Conv(type, rmode[mode], (mode ? 0u : 4u) | !B(w, 7)), vm, dbl, Bits(w, 15, 12) << 1 | B(w, 22));
}
} // namespace

Result TranslateVfp(Tr& t, u32 w) {
    if ((w >> 28) == 15) return Unconditional(t, w);
    const unsigned op = Bits(w, 27, 24);
    if (op == 14) return B(w, 4) ? Transfer(t, w) : Arithmetic(t, w);
    if (op == 12 && Bits(w, 23, 21) == 2) return Transfer(t, w);
    return LoadStore(t, w);
}

// ------------------------------------------------------------------ Advanced SIMD data processing
Result TranslateNeon(Tr& t, u32 w) {
    const bool U = B(w, 24), Q = B(w, 6);
    const unsigned d = (B(w, 22) << 4) | Bits(w, 15, 12), n = (B(w, 7) << 4) | Bits(w, 19, 16), m = (B(w, 5) << 4) | Bits(w, 3, 0);
    SimdForm f;
    const u8 unit = Q ? 16 : 8;
    const auto num = [](unsigned r, u8 u) { return u == 16 ? r >> 1 : r; };
    f.d = f.n = f.m = unit;
    const auto three = [&](u32 word, unsigned x, unsigned y) { return word | num(y, f.m) << 16 | num(x, f.n) << 5 | num(d, f.d); };
    const u32 q = u32{Q} << 30, u = u32{U} << 29;
    if (!B(w, 23)) { // three registers of the same length: AArch64 numbers the operations alike
        const unsigned opcode = Bits(w, 11, 8) << 1 | B(w, 4), size = Bits(w, 21, 20);
        const u32 word = 0x0E200400u | size << 22;
        if (opcode == 3) { // bitwise
            if (!U && size == 2 && n == m) { // VMOV
                const u32 lo = t.D(m), hi = Q ? t.D(m + 1) : 0;
                t.SetD(d, lo);
                if (Q) t.SetD(d + 1, hi);
                return Result::Continue;
            }
            return Plain(t, f, three(word | q | u | 3u << 11, n, m));
        }
        if (opcode < 24) {
            const bool shift = opcode >= 8 && opcode <= 11; // (the value is in Vm)
            return Plain(t, f, three(word | (size == 3 ? 1u << 30 : q) | u | opcode << 11, shift ? m : n, shift ? n : m)); // (64-bit lanes: one of them, as the lower of two)
        }
        if (opcode == 24) return Result::Fallback; // SHA
        f.standard = true;
        const bool hi = size & 2;
        if (opcode == 27 && !U) { f.extra = SimdForm::MulAdd; f.neg_product = hi; return Plain(t, f, three(0x2E20DC00u | q, n, m)); } // VMLA, VMLS
        if (opcode == 31 && U) return Plain(t, f, three(0x0E20C400u | u32{hi} << 23 | q, n, m)); // VMAXNM, VMINNM
        if (opcode == 31) f.extra = hi ? SimdForm::RSqrtStep : SimdForm::RecipStep;
        return Plain(t, f, three(word | q | u | opcode << 11, n, m));
    }
    if (B(w, 4)) {
        const unsigned imm6 = Bits(w, 21, 16), op = Bits(w, 11, 8);
        if (!B(w, 7) && Bits(w, 21, 19) == 0) { // modified immediate
            const unsigned cmode = op;
            const bool inv = B(w, 5);
            const u64 imm8 = u64{U} << 7 | Bits(w, 18, 16) << 4 | Bits(w, 3, 0);
            u64 imm = 0;
            bool merge = false;
            if (cmode < 8) { imm = Replicate(imm8 << (8 * (cmode >> 1)), 32); merge = cmode & 1; }
            else if (cmode < 12) { imm = Replicate(imm8 << (8 * (cmode >> 1 & 1)), 16); merge = cmode & 1; }
            else if (cmode < 14) imm = Replicate(cmode & 1 ? imm8 << 16 | 0xFFFF : imm8 << 8 | 0xFF, 32);
            else if (cmode == 14) { if (!inv) imm = Replicate(imm8, 8); else for (unsigned k = 0; k < 8; ++k) if (imm8 >> k & 1) imm |= u64{0xFF} << (8 * k); }
            else { const u64 b6 = imm8 >> 6 & 1; imm = Replicate((imm8 >> 7) << 31 | (b6 ^ 1) << 30 | (b6 ? u64{0x1F} << 25 : 0) | (imm8 & 63) << 19, 32); }
            if (inv && cmode < 14) imm = merge ? imm : ~imm;
            for (unsigned k = 0; k < (Q ? 2u : 1u); ++k) {
                const u32 v = t.C(imm, Ty::I64);
                t.SetD(d + k, !merge ? v : t.Op2(inv ? Opc::AndNot : Opc::Or, t.D(d + k), v, Ty::I64));
            }
            return Result::Continue;
        }
        // two registers and a shift
        const bool L = B(w, 7);
        const u32 word = 0x0F000400u | u | u32{L} << 22 | imm6 << 16;
        const auto two = [&](u32 x) { return x | num(m, f.n) << 5 | num(d, f.d); };
        if (op <= 7) return Plain(t, f, two(word | (L ? 1u << 30 : q) | op << 12));
        if (op == 8 || op == 9) { f.d = 8; f.n = 16; return Plain(t, f, two(word | (op == 8 ? 16u : 18u) << 11 | u32{Q} << 11)); }
        if (op == 10) { f.d = 16; f.n = 8; return Plain(t, f, two(word | 20u << 11)); }
        f.standard = true;
        return Plain(t, f, two(word | q | (op == 14 ? 28u : 31u) << 11));
    }
    const unsigned size = Bits(w, 21, 20), op = Bits(w, 11, 8);
    if (size != 3) {
        if (!B(w, 6)) { // different lengths
            if (op == 14 && size == 2) return Result::Fallback; // VMULL.P64
            const bool narrow = op == 4 || op == 6;
            f.d = narrow ? 8 : 16;
            f.n = narrow || op == 1 || op == 3 ? 16 : 8;
            f.m = narrow ? 16 : 8;
            return Plain(t, f, three(0x0E200000u | u | size << 22 | op << 12, n, m));
        }
        // a register (or two) and a scalar
        const unsigned vm = size == 1 ? Bits(w, 2, 0) : Bits(w, 3, 0), index = size == 1 ? B(w, 5) << 1 | B(w, 3) : B(w, 5);
        const unsigned lane = index + (vm & 1) * (size == 1 ? 4 : 2);
        const bool longer = (op & 2) != 0 && op < 12;
        const u8 width = !longer && U ? 16 : 8;
        f.d = longer ? 16 : width;
        f.n = width;
        f.m = 16;
        u32 word = 0x0F000000u | size << 22 | (vm >> 1) << 16 | num(n, f.n) << 5 | num(d, f.d);
        word |= size == 1 ? (lane >> 2 & 1) << 11 | (lane >> 1 & 1) << 21 | (lane & 1) << 20 : (lane >> 1 & 1) << 11 | (lane & 1) << 21;
        if (width == 16) word |= 1u << 30;
        if (!longer && op < 10 && (op & 1)) { // VMLA, VMLS, VMUL of floats
            f.standard = true;
            if (op != 9) { f.extra = SimdForm::MulAdd; f.neg_product = op == 5; }
            return Plain(t, f, word | 9u << 12);
        }
        if (longer ? U : op == 0 || op == 4) word |= 1u << 29;
        return Plain(t, f, word | op << 12);
    }
    if (!U) { // VEXT
        return Plain(t, f, three(0x2E000000u | q | op << 11, n, m));
    }
    if ((op & 12) == 8) { // VTBL, VTBX
        const unsigned len = Bits(w, 9, 8) + 1;
        f.n = f.m = f.d = 8;
        if (len & 1) f.extra = SimdForm::OddTable;
        return Plain(t, f, 0x0E000000u | u32{Q} << 12 | m << 16 | ((len + 1) / 2 - 1) << 13 | n << 5 | d);
    }
    if (op == 12) { // VDUP (scalar)
        const unsigned imm4 = Bits(w, 19, 16), log2 = static_cast<unsigned>(__builtin_ctz(imm4));
        const u32 v = Splat(t, GetLane(t, m, log2, imm4 >> (log2 + 1)), log2);
        t.SetD(d, v);
        if (Q) t.SetD(d + 1, v);
        return Result::Continue;
    }
    // two registers, miscellaneous
    const unsigned es = Bits(w, 19, 18), A = Bits(w, 17, 16), op7 = Bits(w, 10, 7);
    const auto misc = [&](u32 uns, u32 opcode, unsigned sz) { return 0x0E200800u | q | uns << 29 | sz << 22 | opcode << 12 | num(m, f.n) << 5 | num(d, f.d); };
    if (A == 0) switch (op7) {
    case 0: return Plain(t, f, misc(0, 0, es)); // VREV64, VREV32, VREV16
    case 1: return Plain(t, f, misc(1, 0, es));
    case 2: return Plain(t, f, misc(0, 1, es));
    case 4: case 5: return Plain(t, f, misc(op7 & 1, 2, es));   // VPADDL
    case 12: case 13: return Plain(t, f, misc(op7 & 1, 6, es)); // VPADAL
    case 8: return Plain(t, f, misc(0, 4, es));                 // VCLS, VCLZ, VCNT, VMVN
    case 9: return Plain(t, f, misc(1, 4, es));
    case 10: return Plain(t, f, misc(0, 5, 0));
    case 11: return Plain(t, f, misc(1, 5, 0));
    case 14: return Plain(t, f, misc(0, 7, es)); // VQABS, VQNEG
    case 15: return Plain(t, f, misc(1, 7, es));
    default: return Result::Fallback;
    }
    if (A == 1) {
        const unsigned k = op7 & 7;
        const bool fp = op7 & 8;
        if (k == 5) return Result::Fallback; // SHA1H
        if (k >= 6) return Plain(t, f, fp ? misc(k & 1, 15, 2) : misc(k & 1, 11, es)); // VABS, VNEG (no arithmetic: no flushing)
        static const u8 code[5] = {8, 8, 9, 9, 10}, un[5] = {0, 1, 0, 1, 0}; // > 0, >= 0, == 0, <= 0, < 0
        f.standard = fp;
        return Plain(t, f, fp ? misc(un[k], code[k] + 4u, 2) : misc(un[k], code[k], es));
    }
    if (A == 2) {
        const unsigned b5 = Bits(w, 10, 6);
        if (op7 == 0) { // VSWP
            for (unsigned k = 0; k < (Q ? 2u : 1u); ++k) { const u32 a = t.D(d + k), c = t.D(m + k); t.SetD(m + k, a); t.SetD(d + k, c); }
            return Result::Continue;
        }
        if (op7 < 4) { // VTRN, VUZP, VZIP
            if (d == m) return Result::Fallback;
            static const u8 code[4] = {0, 2, 1, 3};
            f.extra = SimdForm::Both;
            return Plain(t, f, 0x0E000800u | q | es << 22 | num(m, f.m) << 16 | u32{code[op7]} << 12 | num(d, f.n) << 5 | num(d, f.d));
        }
        const auto narrow = [&](u32 uns, u32 opcode, unsigned sz) { return 0x0E200800u | uns << 29 | sz << 22 | opcode << 12 | num(m, f.n) << 5 | num(d, f.d); };
        if (op7 == 4 || op7 == 5) { // VMOVN, VQMOVUN, VQMOVN
            f.d = 8; f.n = 16;
            const unsigned k = Bits(w, 7, 6);
            return Plain(t, f, narrow(k == 1 || k == 3, k == 0 ? 18 : k == 1 ? 18 : 20, es));
        }
        if (b5 == 12) { f.d = 16; f.n = 8; return Plain(t, f, narrow(1, 19, es)); } // VSHLL by the element's size
        if (b5 >= 16 && op7 < 16 && b5 != 24 && b5 != 28) { // VRINTN, X, A, Z, M, P
            static const u8 code[8] = {24, 25, 24, 25, 0, 25, 0, 24}, un[8] = {0, 1, 1, 0, 0, 0, 0, 0}, high[8] = {0, 0, 0, 1, 0, 0, 0, 1};
            const unsigned k = op7 & 7;
            if (!code[k]) return Result::Fallback;
            f.standard = true;
            return Plain(t, f, misc(un[k], code[k], high[k] ? 2 : 0));
        }
        return Result::Fallback; // half precision, SHA
    }
    f.standard = true;
    if (op7 < 8) { // VCVTA, N, P, M
        const unsigned mode = op7 >> 1 & 3;
        static const u8 code[4] = {28, 26, 26, 27}, high[4] = {0, 0, 1, 0};
        return Plain(t, f, misc(op7 & 1, code[mode], high[mode] ? 2 : 0));
    }
    if (op7 < 12) { // VRECPE, VRSQRTE
        const bool fp = op7 & 2;
        f.standard = fp;
        return Plain(t, f, misc(op7 & 1, fp ? 29 : 28, 2));
    }
    const bool to_int = op7 & 2; // VCVT
    f.standard = true; // (to a float: rounded to nearest, whatever FPSCR says)
    return Plain(t, f, misc(op7 & 1, to_int ? 27 : 29, to_int ? 2 : 0));
}

// ------------------------------------------------------------------ element and structure loads and stores
Result TranslateNeonLdSt(Tr& t, u32 w) {
    const bool L = B(w, 21);
    const unsigned rn = Bits(w, 19, 16), rm = Bits(w, 3, 0), d = (B(w, 22) << 4) | Bits(w, 15, 12);
    u32 alignment = 1, total;
    const auto begin = [&] { // the interpreter takes what is misaligned or crosses a page
        const u32 base = t.R(rn);
        if (alignment > 1) t.InterpIf(t.NonZero(t.Op2(Opc::And, base, t.C(alignment - 1))));
        if (total > alignment) t.InterpIf(t.Compare(8, t.Op2(Opc::And, base, t.C(0xFFF)), t.C(0x1000 - total)));
        return base;
    };
    const auto end = [&](u32 base) { if (rm != 15) t.W(rn, t.Op2(Opc::Add, base, rm == 13 ? t.C(total) : t.R(rm))); return Result::Continue; };
    const auto at = [&](u32 base, u32 off) { return off ? t.Op2(Opc::Add, base, t.C(off)) : base; };
    if (!B(w, 23)) { // multiple structures
        const unsigned type = Bits(w, 11, 8), log2 = Bits(w, 7, 6), align = Bits(w, 5, 4);
        alignment = align ? 4u << align : 1;
        unsigned members = 1, regs = 0, inc = 1;
        switch (type) {
        case 7: regs = 1; break;
        case 10: regs = 2; break;
        case 6: regs = 3; break;
        case 2: regs = 4; break;
        case 8: case 9: members = 2; regs = 1; inc = type - 7; break;
        case 3: members = 2; regs = 2; inc = 2; break;
        case 4: case 5: members = 3; regs = 1; inc = type - 3; break;
        default: members = 4; regs = 1; inc = type + 1; break; // 0, 1
        }
        total = 8 * members * regs;
        if (members == 1) {
            const u32 base = begin();
            Registers(t, L, true, d, regs, base);
            return end(base);
        }
        if (log2 != 2) {
            SimdForm f;
            f.d = f.n = f.m = 8;
            f.extra = SimdForm::Both;
            SimdKind kind;
            if (!L || members == 3 || !Take(t, f, 0x0E001800u | log2 << 22, kind)) return Result::Fallback;
            const u32 base = begin();
            for (unsigned r = 0; r < regs; ++r) for (unsigned k = 0; k < members; ++k) t.SetD(d + r + k * inc, t.Load(at(base, 8 * (r * members + k)), 3));
            const auto unzip = [&](unsigned a, unsigned c) { f.inst = cpu::Decode(0x0E001800u | log2 << 22 | c << 16 | a << 5 | a); Put(t, f, kind); }; // the even and the odd elements of two registers
            for (unsigned r = 0; r < regs; ++r) {
                const auto reg = [&](unsigned k) { return d + r + k * inc; };
                unzip(reg(0), reg(1));
                if (members == 4) { unzip(reg(2), reg(3)); unzip(reg(0), reg(2)); unzip(reg(1), reg(3)); }
            }
            return end(base);
        }
        const u32 base = begin();
        unsigned slot[16], n = 0; // the word (GetS) of each element in memory order
        for (unsigned r = 0; r < regs; ++r) for (unsigned e = 0; e < 2; ++e) for (unsigned k = 0; k < members; ++k) slot[n++] = 2 * (d + r + k * inc) + e;
        for (unsigned k = 0; k < n; k += 2) {
            if (L) { const u32 v = t.Load(at(base, 4 * k), 3); t.SetS(slot[k], t.Low(v)); t.SetS(slot[k + 1], t.High(v)); }
            else { const u32 lo = t.S(slot[k]), hi = t.S(slot[k + 1]); t.Store(at(base, 4 * k), 3, t.Pair(lo, hi)); }
        }
        return end(base);
    }
    const unsigned members = Bits(w, 9, 8) + 1;
    unsigned log2 = Bits(w, 11, 10);
    if (log2 == 3) { // one element (of each member) to all lanes
        const bool T = B(w, 5), a = B(w, 4);
        log2 = Bits(w, 7, 6);
        if (log2 == 3) { log2 = 2; alignment = 16; }
        else if (a) alignment = members == 1 ? 1u << log2 : members == 2 ? 2u << log2 : log2 == 2 ? 8 : 4u << log2;
        total = members << log2;
        const u32 base = begin();
        for (unsigned k = 0; k < members; ++k) {
            const u32 v = Splat(t, t.Load(at(base, k << log2), log2), log2);
            t.SetD(d + k * (T && members > 1 ? 2 : 1), v);
            if (members == 1 && T) t.SetD(d + 1, v);
        }
        return end(base);
    }
    const unsigned ia = Bits(w, 7, 4), index = ia >> (log2 + 1), inc = log2 == 1 ? (ia & 2 && members > 1 ? 2 : 1) : log2 == 2 ? (ia & 4 && members > 1 ? 2 : 1) : 1;
    switch (members) {
    case 1: if (log2 == 1) alignment = ia & 1 ? 2 : 1; else if (log2 == 2) alignment = ia & 3 ? 4 : 1; break;
    case 2: alignment = ia & 1 ? 2u << log2 : 1; break;
    case 3: break;
    default: alignment = log2 == 2 ? (ia & 3 ? 4u << (ia & 3) : 1) : ia & 1 ? 4u << log2 : 1; break;
    }
    total = members << log2;
    const u32 base = begin();
    for (unsigned k = 0; k < members; ++k) {
        const unsigned r = d + k * inc;
        if (L) SetLane(t, r, log2, index, t.Load(at(base, k << log2), log2)); else t.Store(at(base, k << log2), log2, GetLane(t, r, log2, index));
    }
    return end(base);
}

} // namespace nexus::jit::a32
