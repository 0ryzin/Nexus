// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch32 reference interpreter: Advanced SIMD (NEON) data processing as the Cortex-A57 runs it
// at EL0: Advanced SIMDv2 (incl. VFMA) plus the ARMv8 additions (VMAXNM/VMINNM, VRINT*, VCVT{A,N,P,M})
// and the Cryptography Extension (AES, SHA-1, SHA-256, VMULL.P64). Original NEXUS code written from
// the Arm ARM encoding tables (A7.4) and pseudocode. Floating point runs on the shared soft-float core
// with the "standard FPSCR value" the architecture prescribes for Advanced SIMD: flush-to-zero,
// default NaN and round to nearest, with only FPSCR.AHP taken from FPSCR. Saturation sets FPSCR.QC.
// D n is State::vreg viewed as 32 consecutive 8-byte registers (D2k / D2k+1 = V k low / high).
#include <cstring>

#include "cpu/a32_exec.h"
#include "cpu/a64_crypto.h"
#include "cpu/softfloat.h"

namespace nexus::cpu {

namespace {
using fp::Fmt;
using fp::Rnd;
typedef __int128 i128;

constexpr u32 kQC = 1u << 27;

struct Vec { u8 b[32] = {}; }; // up to four D registers (VTBL lists use up to 32 bytes)

u8* DPtr(State& s, unsigned d) { return reinterpret_cast<u8*>(&s.vreg[0][0]) + 8 * d; }
Vec Get(State& s, unsigned d, unsigned bytes) { Vec v; std::memcpy(v.b, DPtr(s, d), bytes); return v; }
void Put(State& s, unsigned d, const Vec& v, unsigned bytes) { std::memcpy(DPtr(s, d), v.b, bytes); }
u64 Lane(const Vec& v, unsigned esz, unsigned i) { u64 r = 0; std::memcpy(&r, v.b + esz * i, esz); return r; }
void SetLane(Vec& v, unsigned esz, unsigned i, u64 x) { std::memcpy(v.b + esz * i, &x, esz); }
u64 Mask(unsigned bits) { return bits >= 64 ? ~u64{0} : (u64{1} << bits) - 1; }
i128 Val(u64 v, unsigned bits, bool is_signed) {
    v &= Mask(bits);
    if (is_signed && bits < 64 && ((v >> (bits - 1)) & 1)) return static_cast<i128>(v) - (static_cast<i128>(1) << bits);
    if (is_signed && bits == 64) return static_cast<i128>(static_cast<i64>(v));
    return static_cast<i128>(v);
}
u64 Sat(i128 v, unsigned bits, bool is_signed, bool& q) {
    const i128 hi = is_signed ? (static_cast<i128>(1) << (bits - 1)) - 1 : (static_cast<i128>(1) << bits) - 1;
    const i128 lo = is_signed ? -(static_cast<i128>(1) << (bits - 1)) : 0;
    if (v > hi) { q = true; v = hi; }
    if (v < lo) { q = true; v = lo; }
    return static_cast<u64>(v) & Mask(bits);
}
// shift by a signed amount (positive: left); the VSHL/VRSHL/VQSHL/VQRSHL register forms
u64 ShiftBy(u64 a, int sh, unsigned bits, bool is_signed, bool round, bool sat, bool& q) {
    const i128 v = Val(a, bits, is_signed);
    i128 r;
    if (sh >= 0) {
        if (sh >= static_cast<int>(bits)) { // every bit leaves the element (and v << 64 would overflow i128)
            if (!sat || v == 0) return 0;
            return Sat(v > 0 ? (static_cast<i128>(1) << 100) : -(static_cast<i128>(1) << 100), bits, is_signed, q);
        }
        r = v << sh;
        if (!sat) return static_cast<u64>(r) & Mask(bits);
    } else {
        int n = -sh;
        if (n > static_cast<int>(bits) + 1) n = static_cast<int>(bits) + 1;
        r = (v + (round ? (static_cast<i128>(1) << (n - 1)) : 0)) >> n;
        if (!sat) return static_cast<u64>(r) & Mask(bits);
    }
    return Sat(r, bits, is_signed, q);
}
u64 PolyMul(u64 a, u64 b, unsigned bits) { // carry-less multiply, low `2*bits` bits kept by the caller
    u64 r = 0;
    for (unsigned k = 0; k < bits; ++k) if ((b >> k) & 1) r ^= a << k;
    return r;
}

fp::Ctx StdCtx(const State& s) { fp::Ctx c; c.fpcr = (s.fpcr & fp::kAHP) | fp::kDN | fp::kFZ; return c; }

// Arm ARM FPRecipStep / FPRSqrtStep for AArch32 (not fused): 2 - a*b and (3 - a*b) / 2, with
// infinity * zero giving +0 as the product
u64 RecipStepA32(u64 a, u64 b, fp::Ctx& c, bool rsqrt) {
    const u64 ea = (a >> 23) & 0xFF, eb = (b >> 23) & 0xFF;
    const bool nan_a = ea == 0xFF && (a & 0x7FFFFF), nan_b = eb == 0xFF && (b & 0x7FFFFF);
    if (nan_a || nan_b) return fp::Add(Fmt::Single, a, b, c); // FPProcessNaNs (default NaN under DN)
    // flush denormal inputs to zero first (FZ is set in the standard FPSCR value)
    auto flush = [&](u64 v) { if (((v >> 23) & 0xFF) == 0 && (v & 0x7FFFFF)) { c.flags |= fp::kIDC; return v & 0x80000000u; } return v; };
    a = flush(a); b = flush(b);
    const bool inf_a = ((a >> 23) & 0xFF) == 0xFF, inf_b = ((b >> 23) & 0xFF) == 0xFF;
    const bool zero_a = (a & 0x7FFFFFFF) == 0, zero_b = (b & 0x7FFFFFFF) == 0;
    const u64 product = ((inf_a && zero_b) || (zero_a && inf_b)) ? 0 : fp::Mul(Fmt::Single, a, b, c);
    if (!rsqrt) return fp::Sub(Fmt::Single, 0x40000000u, product, c);
    // (3 - product) / 2 with one rounding: 1.5 + (-product) * 0.5
    return fp::MulAdd(Fmt::Single, 0x3FC00000u, fp::Neg(Fmt::Single, product), 0x3F000000u, c);
}
} // namespace

// ------------------------------------------------------------------------------------------------
// Advanced SIMD data processing: A32 1111 001U xxxx ... (T32 111U 1111 is translated to this form)
HaltInfo A32Exec::Neon() {
    const bool U = Bit(w, 24);
    const unsigned A = Bits(w, 23, 19), B = Bits(w, 11, 8), C = Bits(w, 7, 4);
    const bool Q = Bit(w, 6);
    const unsigned d = (Bit(w, 22) << 4) | Bits(w, 15, 12), n = (Bit(w, 7) << 4) | Bits(w, 19, 16), mreg = (Bit(w, 5) << 4) | Bits(w, 3, 0);
    bool qc = false;
    auto finish = [&](const char* name) { if (qc) s.fpsr |= kQC; return Ok(name); };

    // ================= three registers of the same length =================
    if (!(A & 0x10)) {
        const unsigned op = B, size = Bits(w, 21, 20);
        const bool b4 = Bit(w, 4);
        const unsigned bytes = Q ? 16 : 8;
        if (Q && ((d | n | mreg) & 1)) return Undef();
        const Vec vn = exec ? Get(s, n, bytes) : Vec{}, vm = exec ? Get(s, mreg, bytes) : Vec{};
        Vec vd = exec ? Get(s, d, bytes) : Vec{};
        const unsigned esz = 1u << size, bits = 8 * esz, lanes = bytes / esz;
        // --- floating point (op 1101..1111, and 1100 with b4 = 1) ---
        if (op >= 13 || (op == 12 && b4)) {
            if (op == 12) { // VFMA / VFMS
                if (Bit(w, 20)) return Undef(); // half precision needs FEAT_FP16
                const bool sub = Bit(w, 21);
                if (U) return Undef();
                if (!exec) return Ok(sub ? "vfms" : "vfma");
                fp::Ctx c = StdCtx(s);
                for (unsigned i = 0; i < bytes / 4; ++i) {
                    u64 a = Lane(vn, 4, i);
                    if (sub) a = fp::Neg(Fmt::Single, a);
                    SetLane(vd, 4, i, fp::MulAdd(Fmt::Single, Lane(vd, 4, i), a, Lane(vm, 4, i), c));
                }
                Put(s, d, vd, bytes);
                s.fpsr |= c.flags;
                return Ok(sub ? "vfms" : "vfma");
            }
            if (Bit(w, 20)) return Undef(); // sz = 1: half precision (FEAT_FP16), absent on the A57
            const bool c1 = Bit(w, 21);
            const char* name = nullptr;
            int kind = -1;
            switch (op) {
            case 13:
                if (!b4) { kind = U ? (c1 ? 3 : 2) : (c1 ? 1 : 0); static const char* nm[4] = {"vadd", "vsub", "vpadd", "vabd"}; name = nm[kind]; }
                else if (!U) { kind = c1 ? 5 : 4; name = c1 ? "vmls" : "vmla"; }
                else if (!c1) { kind = 6; name = "vmul"; }
                break;
            case 14:
                if (!b4) { if (!U && !c1) { kind = 7; name = "vceq"; } else if (U) { kind = c1 ? 9 : 8; name = c1 ? "vcgt" : "vcge"; } }
                else if (U) { kind = c1 ? 11 : 10; name = c1 ? "vacgt" : "vacge"; }
                break;
            default: // 15
                if (!b4) { kind = (U ? 14 : 12) + c1; static const char* nm[4] = {"vmax", "vmin", "vpmax", "vpmin"}; name = nm[(U ? 2 : 0) + c1]; }
                else if (!U) { kind = c1 ? 17 : 16; name = c1 ? "vrsqrts" : "vrecps"; }
                else { kind = c1 ? 19 : 18; name = c1 ? "vminnm" : "vmaxnm"; }
                break;
            }
            if (kind < 0) return Undef();
            const bool pairwise = kind == 2 || kind == 14 || kind == 15;
            if (pairwise && Q) return Undef();
            if (!exec) return Ok(name);
            fp::Ctx c = StdCtx(s);
            const Fmt f = Fmt::Single;
            const unsigned nl = bytes / 4;
            auto cmp = [&](u64 a, u64 b, bool sig) { return fp::Compare(f, a, b, sig, c); };
            Vec r;
            for (unsigned i = 0; i < nl; ++i) {
                u64 a = Lane(vn, 4, i), b = Lane(vm, 4, i), out = 0;
                if (pairwise) {
                    const unsigned h = nl / 2; // nl = 2 for D
                    const Vec& src = i < h ? vn : vm;
                    const unsigned j = (i < h ? i : i - h) * 2;
                    a = Lane(src, 4, j); b = Lane(src, 4, j + 1);
                }
                switch (kind) {
                case 0: out = fp::Add(f, a, b, c); break;
                case 1: out = fp::Sub(f, a, b, c); break;
                case 2: out = fp::Add(f, a, b, c); break;
                case 3: out = fp::Abs(f, fp::Sub(f, a, b, c)); break;
                case 4: case 5: {
                    u64 p = fp::Mul(f, a, b, c);
                    if (kind == 5) p = fp::Neg(f, p);
                    out = fp::Add(f, Lane(vd, 4, i), p, c);
                    break;
                }
                case 6: out = fp::Mul(f, a, b, c); break;
                case 7: out = cmp(a, b, false) == 6 ? 0xFFFFFFFF : 0; break;
                case 8: { const u8 z = cmp(a, b, true); out = ((z & 2) && !(z & 1)) ? 0xFFFFFFFF : 0; break; }
                case 9: out = cmp(a, b, true) == 2 ? 0xFFFFFFFF : 0; break;
                case 10: { const u8 z = cmp(fp::Abs(f, a), fp::Abs(f, b), true); out = ((z & 2) && !(z & 1)) ? 0xFFFFFFFF : 0; break; }
                case 11: out = cmp(fp::Abs(f, a), fp::Abs(f, b), true) == 2 ? 0xFFFFFFFF : 0; break;
                case 12: case 14: out = fp::Max(f, a, b, c); break;
                case 13: case 15: out = fp::Min(f, a, b, c); break;
                case 16: out = RecipStepA32(a, b, c, false); break;
                case 17: out = RecipStepA32(a, b, c, true); break;
                case 18: out = fp::MaxNum(f, a, b, c); break;
                default: out = fp::MinNum(f, a, b, c); break;
                }
                SetLane(r, 4, i, out);
            }
            Put(s, d, r, bytes);
            s.fpsr |= c.flags;
            return Ok(name);
        }
        // --- SHA-1 / SHA-256 three-register forms (op 1100, b4 = 0) ---
        if (op == 12) {
            if (!Q) return Undef();
            static const char* const sha[2][4] = {{"sha1c", "sha1p", "sha1m", "sha1su0"}, {"sha256h", "sha256h2", "sha256su1", nullptr}};
            const char* name = sha[U][size];
            if (!name) return Undef();
            if (!exec) return Ok(name);
            if (!U) {
                if (size == 3) crypto::Sha1Su0(vd.b, vn.b, vm.b);
                else crypto::Sha1Hash(static_cast<int>(size), vd.b, vn.b, vm.b);
            } else {
                if (size == 2) crypto::Sha256Su1(vd.b, vn.b, vm.b);
                else crypto::Sha256H(vd.b, vn.b, vm.b, size == 0);
            }
            Put(s, d, vd, 16);
            return Ok(name);
        }
        // --- bitwise (op 0001, b4 = 1) ---
        if (op == 1 && b4) {
            static const char* const nm[2][4] = {{"vand", "vbic", "vorr", "vorn"}, {"veor", "vbsl", "vbit", "vbif"}};
            const char* name = nm[U][size];
            if (!exec) return Ok(name);
            for (unsigned i = 0; i < bytes; ++i) {
                const u8 a = vn.b[i], b = vm.b[i], x = vd.b[i];
                u8 r = 0;
                switch ((U << 2) | size) {
                case 0: r = a & b; break;
                case 1: r = a & static_cast<u8>(~b); break;
                case 2: r = a | b; break;
                case 3: r = a | static_cast<u8>(~b); break;
                case 4: r = a ^ b; break;
                case 5: r = static_cast<u8>((x & a) | (~x & b)); break;  // VBSL
                case 6: r = static_cast<u8>((x & ~b) | (a & b)); break;  // VBIT
                default: r = static_cast<u8>((x & b) | (a & ~b)); break; // VBIF
                }
                vd.b[i] = r;
            }
            Put(s, d, vd, bytes);
            return Ok(name);
        }
        // --- integer ---
        const bool sg = !U;
        const char* name = nullptr;
        enum K { HADD, QADD, RHADD, HSUB, QSUB, CGT, CGE, SHL, QSHL, RSHL, QRSHL, MAX, MIN, ABD, ABA, ADD, SUB, TST, CEQ,
                 MLA, MLS, MUL, PMUL, PMAX, PMIN, QDMULH, QRDMULH, PADD } k;
        switch (op) {
        case 0: k = b4 ? QADD : HADD; name = b4 ? "vqadd" : "vhadd"; break;
        case 1: k = RHADD; name = "vrhadd"; break;
        case 2: k = b4 ? QSUB : HSUB; name = b4 ? "vqsub" : "vhsub"; break;
        case 3: k = b4 ? CGE : CGT; name = b4 ? "vcge" : "vcgt"; break;
        case 4: k = b4 ? QSHL : SHL; name = b4 ? "vqshl" : "vshl"; break;
        case 5: k = b4 ? QRSHL : RSHL; name = b4 ? "vqrshl" : "vrshl"; break;
        case 6: k = b4 ? MIN : MAX; name = b4 ? "vmin" : "vmax"; break;
        case 7: k = b4 ? ABA : ABD; name = b4 ? "vaba" : "vabd"; break;
        case 8: if (!b4) { k = U ? SUB : ADD; name = U ? "vsub" : "vadd"; } else { k = U ? CEQ : TST; name = U ? "vceq" : "vtst"; } break;
        case 9:
            if (!b4) { k = U ? MLS : MLA; name = U ? "vmls" : "vmla"; }
            else { k = U ? PMUL : MUL; name = "vmul"; if (U && size) return Undef(); }
            break;
        case 10: k = b4 ? PMIN : PMAX; name = b4 ? "vpmin" : "vpmax"; break;
        case 11:
            if (!b4) { k = U ? QRDMULH : QDMULH; name = U ? "vqrdmulh" : "vqdmulh"; if (size == 0 || size == 3) return Undef(); }
            else { if (U) return Undef(); k = PADD; name = "vpadd"; }
            break;
        default: return Undef();
        }
        if (size == 3 && !(k == QADD || k == QSUB || k == SHL || k == QSHL || k == RSHL || k == QRSHL || k == ADD || k == SUB)) return Undef();
        if ((k == MLA || k == MLS || k == MUL) && size == 3) return Undef();
        const bool pairwise = k == PMAX || k == PMIN || k == PADD;
        if (pairwise && Q) return Undef();
        if (!exec) return Ok(name);
        const u64 mk = Mask(bits);
        Vec r;
        for (unsigned i = 0; i < lanes; ++i) {
            u64 a = Lane(vn, esz, i), b = Lane(vm, esz, i);
            if (pairwise) {
                const unsigned h = lanes / 2;
                const Vec& src = i < h ? vn : vm;
                const unsigned j = (i < h ? i : i - h) * 2;
                a = Lane(src, esz, j); b = Lane(src, esz, j + 1);
            }
            const i128 x = Val(a, bits, sg), y = Val(b, bits, sg);
            u64 out = 0;
            switch (k) {
            case HADD: out = static_cast<u64>((x + y) >> 1) & mk; break;
            case QADD: out = Sat(x + y, bits, sg, qc); break;
            case RHADD: out = static_cast<u64>((x + y + 1) >> 1) & mk; break;
            case HSUB: out = static_cast<u64>((x - y) >> 1) & mk; break;
            case QSUB: out = Sat(x - y, bits, sg, qc); break;
            case CGT: out = x > y ? mk : 0; break;
            case CGE: out = x >= y ? mk : 0; break;
            // register shifts: the value is Vm's element, the shift Vn's (signed low byte)
            case SHL: out = ShiftBy(b, static_cast<i8>(a), bits, sg, false, false, qc); break;
            case QSHL: out = ShiftBy(b, static_cast<i8>(a), bits, sg, false, true, qc); break;
            case RSHL: out = ShiftBy(b, static_cast<i8>(a), bits, sg, true, false, qc); break;
            case QRSHL: out = ShiftBy(b, static_cast<i8>(a), bits, sg, true, true, qc); break;
            case MAX: case PMAX: out = static_cast<u64>(x > y ? x : y) & mk; break;
            case MIN: case PMIN: out = static_cast<u64>(x < y ? x : y) & mk; break;
            case ABD: out = static_cast<u64>(x > y ? x - y : y - x) & mk; break;
            case ABA: out = (Lane(vd, esz, i) + static_cast<u64>(x > y ? x - y : y - x)) & mk; break;
            case ADD: case PADD: out = (a + b) & mk; break;
            case SUB: out = (a - b) & mk; break;
            case TST: out = (a & b & mk) ? mk : 0; break;
            case CEQ: out = ((a ^ b) & mk) ? 0 : mk; break;
            case MLA: out = (Lane(vd, esz, i) + a * b) & mk; break;
            case MLS: out = (Lane(vd, esz, i) - a * b) & mk; break;
            case MUL: out = (a * b) & mk; break;
            case PMUL: out = PolyMul(a & 0xFF, b & 0xFF, 8) & 0xFF; break;
            case QDMULH: case QRDMULH: {
                const i128 p = Val(a, bits, true) * Val(b, bits, true) * 2 + (k == QRDMULH ? (static_cast<i128>(1) << (bits - 1)) : 0);
                out = Sat(p >> bits, bits, true, qc);
                break;
            }
            }
            SetLane(r, esz, i, out);
        }
        Put(s, d, r, bytes);
        return finish(name);
    }

    // ================= one register and a modified immediate =================
    if ((A & 0x17) == 0x10 && (C & 9) == 1) {
        const unsigned cmode = B;
        const bool op = Bit(w, 5);
        const u64 imm8 = (u64{U} << 7) | (Bits(w, 18, 16) << 4) | Bits(w, 3, 0);
        if (Q && (d & 1)) return Undef();
        u64 imm = 0;
        const char* name = "vmov";
        int act = 0; // 0 mov, 1 mvn, 2 orr, 3 bic
        switch (cmode >> 1) {
        case 0: case 1: case 2: case 3: imm = imm8 << (8 * (cmode >> 1)); imm |= imm << 32; act = (cmode & 1) ? (op ? 3 : 2) : (op ? 1 : 0); break;
        case 4: case 5: imm = imm8 << (8 * ((cmode >> 1) & 1)); imm *= 0x0001000100010001ull; act = (cmode & 1) ? (op ? 3 : 2) : (op ? 1 : 0); break;
        case 6:
            imm = (cmode & 1) ? ((imm8 << 16) | 0xFFFF) : ((imm8 << 8) | 0xFF);
            imm |= imm << 32;
            act = op ? 1 : 0;
            break;
        default:
            if (!(cmode & 1)) {
                if (!op) imm = imm8 * 0x0101010101010101ull;
                else for (unsigned k = 0; k < 8; ++k) if ((imm8 >> k) & 1) imm |= u64{0xFF} << (8 * k);
            } else {
                if (op) return Undef();
                const u64 sgn = imm8 >> 7, b6 = (imm8 >> 6) & 1, rest = imm8 & 0x3F;
                const u64 f = (sgn << 31) | ((b6 ^ 1) << 30) | (b6 ? (0x1Fu << 25) : 0) | (rest << 19);
                imm = f | (f << 32);
            }
            act = 0;
            break;
        }
        static const char* const names[4] = {"vmov", "vmvn", "vorr", "vbic"};
        name = names[act];
        if (!exec) return Ok(name);
        for (unsigned r = 0; r < (Q ? 2u : 1u); ++r) {
            u64& reg = s.vreg[(d + r) >> 1][(d + r) & 1];
            switch (act) {
            case 0: reg = imm; break;
            case 1: reg = ~imm; break;
            case 2: reg |= imm; break;
            default: reg &= ~imm; break;
            }
        }
        return Ok(name);
    }

    // ================= two registers and a shift amount =================
    if ((C & 1) && ((A & 0x10) && (Bit(w, 7) || (A & 0x17) != 0x10))) {
        const bool L = Bit(w, 7);
        const unsigned imm6 = Bits(w, 21, 16);
        unsigned esize;
        if (L) esize = 64;
        else if (imm6 & 0x20) esize = 32;
        else if (imm6 & 0x10) esize = 16;
        else esize = 8;
        const unsigned esz = esize / 8;
        const unsigned rshift = (L ? 64 : 2 * esize) - imm6;          // right-shift amount
        const unsigned lshift = L ? imm6 : imm6 - esize;              // left-shift amount
        const unsigned op = B;
        const unsigned bytes = Q ? 16 : 8;
        if (op <= 7) { // same-length forms
            if (Q && ((d | mreg) & 1)) return Undef();
            static const char* const rn[4] = {"vshr", "vsra", "vrshr", "vrsra"};
            const char* name;
            int kind;
            if (op <= 3) { kind = op; name = rn[op]; }
            else if (op == 4) { if (!U) return Undef(); kind = 4; name = "vsri"; }
            else if (op == 5) { kind = U ? 6 : 5; name = U ? "vsli" : "vshl"; }
            else if (op == 6) { if (!U) return Undef(); kind = 7; name = "vqshlu"; }
            else { kind = 8; name = "vqshl"; }
            if (!exec) return Ok(name);
            const Vec vm = Get(s, mreg, bytes);
            Vec vd = Get(s, d, bytes);
            const u64 mk = Mask(esize);
            for (unsigned i = 0; i < bytes / esz; ++i) {
                const u64 a = Lane(vm, esz, i);
                const i128 x = Val(a, esize, !U);
                u64 out = 0;
                switch (kind) {
                case 0: case 1: case 2: case 3: {
                    const bool round = kind >= 2;
                    const i128 rr = (x + (round ? (static_cast<i128>(1) << (rshift - 1)) : 0)) >> rshift;
                    out = static_cast<u64>(rr) & mk;
                    if (kind & 1) out = (Lane(vd, esz, i) + out) & mk;
                    break;
                }
                case 4: { // VSRI
                    const u64 sm = rshift >= esize ? 0 : (mk >> rshift);
                    out = (Lane(vd, esz, i) & ~sm & mk) | ((rshift >= esize ? 0 : ((a & mk) >> rshift)) & sm);
                    break;
                }
                case 5: out = (a << lshift) & mk; break;
                case 6: { const u64 sm = (mk << lshift) & mk; out = (Lane(vd, esz, i) & ~sm & mk) | ((a << lshift) & sm); break; }
                case 7: out = Sat(Val(a, esize, true) << lshift, esize, false, qc); break;          // signed in, unsigned out
                default: out = Sat(x << lshift, esize, !U, qc); break;
                }
                SetLane(vd, esz, i, out);
            }
            Put(s, d, vd, bytes);
            return finish(name);
        }
        if (op == 8 || op == 9) { // narrowing shifts: Dd = narrow(Qm >> shift)
            if (L) return Undef();
            if (mreg & 1) return Undef();
            const unsigned n_sh = 2 * esize - imm6; // result element esize, operand 2 * esize
            const bool round = Q; // bit 6
            const char* name;
            int mode; // 0 plain, 1 signed->unsigned saturate, 2 saturate same sign
            if (op == 8) { mode = U ? 1 : 0; name = U ? (round ? "vqrshrun" : "vqshrun") : (round ? "vrshrn" : "vshrn"); }
            else { mode = 2; name = round ? "vqrshrn" : "vqshrn"; }
            if (!exec) return Ok(name);
            const Vec vm = Get(s, mreg, 16);
            Vec r;
            for (unsigned i = 0; i < 8 / esz; ++i) {
                const bool sg = mode == 1 ? true : (mode == 2 ? !U : true);
                const i128 x = Val(Lane(vm, 2 * esz, i), 2 * esize, sg);
                const i128 v = (x + (round ? (static_cast<i128>(1) << (n_sh - 1)) : 0)) >> n_sh;
                u64 out;
                if (mode == 0) out = static_cast<u64>(v) & Mask(esize);
                else if (mode == 1) out = Sat(v, esize, false, qc);
                else out = Sat(v, esize, !U, qc);
                SetLane(r, esz, i, out);
            }
            Put(s, d, r, 8);
            return finish(name);
        }
        if (op == 10) { // VSHLL / VMOVL: Qd = widen(Dm) << shift
            if (L || Q) return Undef();
            if (d & 1) return Undef();
            const bool movl = lshift == 0;
            const char* name = movl ? "vmovl" : "vshll";
            if (!exec) return Ok(name);
            const Vec vm = Get(s, mreg, 8);
            Vec r;
            for (unsigned i = 0; i < 8 / esz; ++i) SetLane(r, 2 * esz, i, static_cast<u64>(Val(Lane(vm, esz, i), esize, !U) << lshift) & Mask(2 * esize));
            Put(s, d, r, 16);
            return Ok(name);
        }
        if (op == 14 || op == 15) { // VCVT between floating point and fixed point
            if (L) return Undef();
            if (!(imm6 & 0x20)) return Undef();
            if (Q && ((d | mreg) & 1)) return Undef();
            const bool to_fixed = op == 15;
            const unsigned fbits = 64 - imm6;
            if (!exec) return Ok("vcvt");
            fp::Ctx c = StdCtx(s);
            const Vec vm = Get(s, mreg, bytes);
            Vec r;
            for (unsigned i = 0; i < bytes / 4; ++i) {
                const u64 a = Lane(vm, 4, i);
                SetLane(r, 4, i, to_fixed ? fp::ToFixed(Fmt::Single, a, fbits, U, 32, Rnd::Zero, c) & 0xFFFFFFFF
                                          : fp::FromFixed(Fmt::Single, a, fbits, U, 32, Rnd::Nearest, c));
            }
            Put(s, d, r, bytes);
            s.fpsr |= c.flags;
            return Ok("vcvt");
        }
        return Undef();
    }

    // ================= three registers of different lengths / two registers and a scalar =========
    if ((A & 0x14) == 0x10 || (A & 0x16) == 0x14) {
        if (Bits(w, 21, 20) == 3) { // size = 11: VEXT, VTBL/VTBX, VDUP (scalar), two-register misc
            return NeonOther();
        }
        const unsigned size = Bits(w, 21, 20), esz = 1u << size, esize = 8 * esz;
        if (!(C & 4)) { // three registers of different lengths (C = x0x0)
            if (Bit(w, 4)) return Undef();
            static const char* const nm[2][16] = {
                {"vaddl", "vaddw", "vsubl", "vsubw", "vaddhn", "vabal", "vsubhn", "vabdl", "vmlal", "vqdmlal", "vmlsl", "vqdmlsl", "vmull", "vqdmull", "vmull", nullptr},
                {"vaddl", "vaddw", "vsubl", "vsubw", "vraddhn", "vabal", "vrsubhn", "vabdl", "vmlal", nullptr, "vmlsl", nullptr, "vmull", nullptr, nullptr, nullptr}};
            const unsigned op = B;
            const char* name = nm[U][op];
            if (!name) return Undef();
            const bool narrow = op == 4 || op == 6;
            const bool wide_n = op == 1 || op == 3;
            if (!narrow && (d & 1)) return Undef();
            if ((narrow || wide_n) && (n & 1)) return Undef();
            if (narrow && (mreg & 1)) return Undef();
            const bool poly = op == 14;
            if (poly && !(size == 0 || size == 2)) return Undef();
            if ((op == 9 || op == 11 || op == 13) && (size == 0)) return Undef();
            if (!exec) return Ok(name);
            if (poly && size == 2) { // VMULL.P64 (Cryptography Extension)
                u8 out[16];
                crypto::Pmull64(out, s.vreg[n >> 1][n & 1], s.vreg[mreg >> 1][mreg & 1]);
                std::memcpy(DPtr(s, d), out, 16);
                return Ok(name);
            }
            const Vec vn = Get(s, n, (narrow || wide_n) ? 16 : 8), vm = Get(s, mreg, narrow ? 16 : 8);
            Vec vd = Get(s, d, narrow ? 8 : 16);
            Vec r;
            const bool sg = !U;
            const unsigned lanes = 8 / esz;
            for (unsigned i = 0; i < lanes; ++i) {
                if (narrow) { // VADDHN, VRADDHN, VSUBHN, VRSUBHN: Dd = high half of (Qn +/- Qm)
                    const u64 a = Lane(vn, 2 * esz, i), b = Lane(vm, 2 * esz, i);
                    u64 t = op == 4 ? a + b : a - b;
                    if (U) t += u64{1} << (esize - 1);
                    SetLane(r, esz, i, (t >> esize) & Mask(esize));
                    continue;
                }
                const i128 x = wide_n ? Val(Lane(vn, 2 * esz, i), 2 * esize, sg) : Val(Lane(vn, esz, i), esize, sg);
                const i128 y = Val(Lane(vm, esz, i), esize, sg);
                const u64 acc = Lane(vd, 2 * esz, i);
                const u64 m2 = Mask(2 * esize);
                u64 out = 0;
                switch (op) {
                case 0: case 1: out = static_cast<u64>(x + y) & m2; break;
                case 2: case 3: out = static_cast<u64>(x - y) & m2; break;
                case 5: out = (acc + static_cast<u64>(x > y ? x - y : y - x)) & m2; break;
                case 7: out = static_cast<u64>(x > y ? x - y : y - x) & m2; break;
                case 8: out = (acc + static_cast<u64>(x * y)) & m2; break;
                case 10: out = (acc - static_cast<u64>(x * y)) & m2; break;
                case 12: out = static_cast<u64>(x * y) & m2; break;
                case 14: out = PolyMul(static_cast<u64>(x) & 0xFF, static_cast<u64>(y) & 0xFF, 8) & 0xFFFF; break;
                default: { // 9 VQDMLAL, 11 VQDMLSL, 13 VQDMULL
                    const u64 p = Sat(x * y * 2, 2 * esize, true, qc);
                    if (op == 13) { out = p; break; }
                    const i128 pa = Val(acc, 2 * esize, true), pp = Val(p, 2 * esize, true);
                    out = Sat(op == 9 ? pa + pp : pa - pp, 2 * esize, true, qc);
                    break;
                }
                }
                SetLane(r, 2 * esz, i, out);
            }
            Put(s, d, r, narrow ? 8 : 16);
            return finish(name);
        }
        // two registers and a scalar (C = x1x0)
        if (Bit(w, 4)) return Undef();
        const unsigned op = B;
        const bool fl = Bit(w, 8) && (op & 2) == 0 && op != 3 && op != 7 && op < 10; // VMLA/VMLS/VMUL (float)
        static const char* const nm[16] = {"vmla", "vmla", "vmlal", "vqdmlal", "vmls", "vmls", "vmlsl", "vqdmlsl",
                                           "vmul", "vmul", "vmull", "vqdmull", "vqdmulh", "vqrdmulh", nullptr, nullptr};
        const char* name = nm[op];
        if (!name) return Undef();
        if (size == 0) return Undef();
        if (fl && size != 2) return Undef();
        const bool longop = op == 2 || op == 3 || op == 6 || op == 7 || op == 10 || op == 11;
        if (U && (op == 3 || op == 7 || op == 11)) return Undef();
        const bool Qs = !longop && U; // for the non-long forms bit 24 is Q
        if (longop && (d & 1)) return Undef();
        if (Qs && ((d | n) & 1)) return Undef();
        unsigned mr, idx;
        if (size == 1) { mr = Bits(w, 2, 0); idx = (Bit(w, 5) << 1) | Bit(w, 3); }
        else { mr = Bits(w, 3, 0); idx = Bit(w, 5); }
        if (!exec) return Ok(name);
        const u64 scalar = (s.vreg[mr >> 1][mr & 1] >> (esize * idx)) & Mask(esize);
        const unsigned nbytes = longop ? 8 : (Qs ? 16 : 8);
        const Vec vn = Get(s, n, nbytes);
        Vec vd = Get(s, d, longop ? 16 : nbytes);
        Vec r;
        const unsigned lanes = nbytes / esz;
        fp::Ctx c = StdCtx(s);
        for (unsigned i = 0; i < lanes; ++i) {
            const u64 a = Lane(vn, esz, i);
            if (fl) {
                const u64 p = fp::Mul(Fmt::Single, a, scalar, c);
                u64 out = p;
                if (op < 2) out = fp::Add(Fmt::Single, Lane(vd, 4, i), p, c);
                else if (op < 6) out = fp::Add(Fmt::Single, Lane(vd, 4, i), fp::Neg(Fmt::Single, p), c);
                SetLane(r, 4, i, out);
                continue;
            }
            const bool sg = !U || !longop;
            const i128 x = Val(a, esize, longop ? !U : true), y = Val(scalar, esize, longop ? !U : true);
            (void)sg;
            if (!longop) {
                u64 out;
                const u64 mk = Mask(esize);
                switch (op) {
                case 0: out = (Lane(vd, esz, i) + a * scalar) & mk; break;
                case 4: out = (Lane(vd, esz, i) - a * scalar) & mk; break;
                case 8: out = (a * scalar) & mk; break;
                default: { // 12 VQDMULH, 13 VQRDMULH
                    const i128 p = x * y * 2 + (op == 13 ? (static_cast<i128>(1) << (esize - 1)) : 0);
                    out = Sat(p >> esize, esize, true, qc);
                    break;
                }
                }
                SetLane(r, esz, i, out);
                continue;
            }
            const u64 m2 = Mask(2 * esize), acc = Lane(vd, 2 * esz, i);
            u64 out;
            switch (op) {
            case 2: out = (acc + static_cast<u64>(x * y)) & m2; break;
            case 6: out = (acc - static_cast<u64>(x * y)) & m2; break;
            case 10: out = static_cast<u64>(x * y) & m2; break;
            default: { // 3 VQDMLAL, 7 VQDMLSL, 11 VQDMULL
                const u64 p = Sat(x * y * 2, 2 * esize, true, qc);
                if (op == 11) { out = p; break; }
                const i128 pa = Val(acc, 2 * esize, true), pp = Val(p, 2 * esize, true);
                out = Sat(op == 3 ? pa + pp : pa - pp, 2 * esize, true, qc);
                break;
            }
            }
            SetLane(r, 2 * esz, i, out);
        }
        Put(s, d, r, longop ? 16 : nbytes);
        if (fl) s.fpsr |= c.flags;
        return finish(name);
    }
    if ((A & 0x16) == 0x16) return NeonOther();
    return Undef();
}

// VEXT (U = 0), and with U = 1: two registers misc, VTBL/VTBX, VDUP (scalar)
HaltInfo A32Exec::NeonOther() {
    const bool U = Bit(w, 24), Q = Bit(w, 6);
    const unsigned d = (Bit(w, 22) << 4) | Bits(w, 15, 12), n = (Bit(w, 7) << 4) | Bits(w, 19, 16), mreg = (Bit(w, 5) << 4) | Bits(w, 3, 0);
    if (Bit(w, 4)) return Undef();
    if (!U) { // VEXT
        const unsigned imm4 = Bits(w, 11, 8), bytes = Q ? 16 : 8;
        if (Q && ((d | n | mreg) & 1)) return Undef();
        if (!Q && imm4 > 7) return Undef();
        if (!exec) return Ok("vext");
        const Vec vn = Get(s, n, bytes), vm = Get(s, mreg, bytes);
        Vec r;
        for (unsigned i = 0; i < bytes; ++i) r.b[i] = i + imm4 < bytes ? vn.b[i + imm4] : vm.b[i + imm4 - bytes];
        Put(s, d, r, bytes);
        return Ok("vext");
    }
    const unsigned B = Bits(w, 11, 8);
    if ((B & 0xC) == 8) { // VTBL / VTBX
        const unsigned len = Bits(w, 9, 8) + 1;
        const bool tbx = Bit(w, 6);
        if (n + len > 32) return Unpred();
        const char* name = tbx ? "vtbx" : "vtbl";
        if (!exec) return Ok(name);
        const Vec table = Get(s, n, 8 * len), idx = Get(s, mreg, 8);
        Vec r = Get(s, d, 8);
        for (unsigned i = 0; i < 8; ++i) {
            const unsigned k = idx.b[i];
            if (k < 8 * len) r.b[i] = table.b[k];
            else if (!tbx) r.b[i] = 0;
        }
        Put(s, d, r, 8);
        return Ok(name);
    }
    if (B == 12) { // VDUP (scalar)
        if (Bit(w, 7)) return Undef();
        const unsigned imm4 = Bits(w, 19, 16);
        unsigned esz, idx;
        if (imm4 & 1) { esz = 1; idx = imm4 >> 1; }
        else if (imm4 & 2) { esz = 2; idx = imm4 >> 2; }
        else if (imm4 & 4) { esz = 4; idx = imm4 >> 3; }
        else return Undef();
        if (Q && (d & 1)) return Undef();
        if (!exec) return Ok("vdup");
        const u64 v = (s.vreg[mreg >> 1][mreg & 1] >> (8 * esz * idx)) & Mask(8 * esz);
        Vec r;
        for (unsigned i = 0; i < (Q ? 16u : 8u) / esz; ++i) SetLane(r, esz, i, v);
        Put(s, d, r, Q ? 16 : 8);
        return Ok("vdup");
    }
    if (B & 8) return Undef();
    return NeonMisc();
}

// Two registers, miscellaneous (A7.4.5): 1111 0011 1 D 11 size A Vd 0 B M 0 Vm (B = bits 10:6)
HaltInfo A32Exec::NeonMisc() {
    const unsigned size = Bits(w, 19, 18), A = Bits(w, 17, 16), B = Bits(w, 10, 6);
    const bool Q = Bit(w, 6);
    const unsigned d = (Bit(w, 22) << 4) | Bits(w, 15, 12), mreg = (Bit(w, 5) << 4) | Bits(w, 3, 0);
    const unsigned bytes = Q ? 16 : 8, esz = 1u << size, esize = 8 * esz;
    bool qc = false;
    auto finish = [&](const char* name) { if (qc) s.fpsr |= kQC; return Ok(name); };
    auto same_regs = [&]() { return !(Q && ((d | mreg) & 1)); };
    const u64 mk = Mask(esize);

    if (A == 0) {
        const unsigned b4 = B >> 1; // bits 10:7
        if (b4 <= 2) { // VREV64 / VREV32 / VREV16
            const unsigned container = 8 >> b4;
            if (esz >= container) return Undef();
            if (!same_regs()) return Undef();
            static const char* const nm[3] = {"vrev64", "vrev32", "vrev16"};
            if (!exec) return Ok(nm[b4]);
            const Vec v = Get(s, mreg, bytes);
            Vec r;
            const unsigned per = container / esz;
            for (unsigned i = 0; i < bytes / esz; ++i) {
                const unsigned base = i - i % per, j = base + (per - 1 - i % per);
                SetLane(r, esz, i, Lane(v, esz, j));
            }
            Put(s, d, r, bytes);
            return Ok(nm[b4]);
        }
        if ((b4 & 0xE) == 4 || (b4 & 0xE) == 12) { // VPADDL (010x) / VPADAL (110x); bit 7 = unsigned
            if (size == 3 || !same_regs()) return Undef();
            const bool acc = b4 >= 12, uns = Bit(w, 7);
            const char* name = acc ? "vpadal" : "vpaddl";
            if (!exec) return Ok(name);
            const Vec v = Get(s, mreg, bytes);
            Vec r = Get(s, d, bytes);
            for (unsigned i = 0; i < bytes / (2 * esz); ++i) {
                const i128 sum = Val(Lane(v, esz, 2 * i), esize, !uns) + Val(Lane(v, esz, 2 * i + 1), esize, !uns);
                u64 out = static_cast<u64>(sum) & Mask(2 * esize);
                if (acc) out = (out + Lane(r, 2 * esz, i)) & Mask(2 * esize);
                SetLane(r, 2 * esz, i, out);
            }
            Put(s, d, r, bytes);
            return Ok(name);
        }
        if (b4 == 6 || b4 == 7) { // AESE AESD AESMC AESIMC (B = 011 op1 op0)
            if (size != 0 || ((d | mreg) & 1)) return Undef();
            static const char* const nm[4] = {"aese", "aesd", "aesmc", "aesimc"};
            const unsigned op = B & 3;
            if (!exec) return Ok(nm[op]);
            Vec vd = Get(s, d, 16);
            const Vec vm = Get(s, mreg, 16);
            switch (op) {
            case 0: crypto::Aese(vd.b, vm.b); break;
            case 1: crypto::Aesd(vd.b, vm.b); break;
            case 2: crypto::Aesmc(vd.b, vm.b); break;
            default: crypto::Aesimc(vd.b, vm.b); break;
            }
            Put(s, d, vd, 16);
            return Ok(nm[op]);
        }
        if (b4 < 8 || !same_regs()) return Undef(); // b4 = 0011 is unallocated
        static const char* const nm[8] = {"vcls", "vclz", "vcnt", "vmvn", nullptr, nullptr, "vqabs", "vqneg"};
        const unsigned op = b4 - 8; // 1000 .. 1111
        const char* name = nm[op];
        if (!name) return Undef();
        if (size == 3 || ((op == 2 || op == 3) && size != 0)) return Undef();
        if (!exec) return Ok(name);
        const Vec v = Get(s, mreg, bytes);
        Vec r;
        for (unsigned i = 0; i < bytes / esz; ++i) {
            const u64 a = Lane(v, esz, i) & mk;
            u64 out = 0;
            switch (op) {
            case 0: { // count leading sign bits
                const u64 x = ((a >> (esize - 1)) & 1) ? (~a & mk) : a;
                unsigned c = 0;
                for (int b = static_cast<int>(esize) - 2; b >= 0 && !((x >> b) & 1); --b) ++c;
                out = c;
                break;
            }
            case 1: { unsigned c = 0; for (int b = static_cast<int>(esize) - 1; b >= 0 && !((a >> b) & 1); --b) ++c; out = c; break; }
            case 2: out = static_cast<u64>(__builtin_popcountll(a)); break;
            case 3: out = ~a & mk; break;
            case 6: { const i128 x = Val(a, esize, true); out = Sat(x < 0 ? -x : x, esize, true, qc); break; }
            default: out = Sat(-Val(a, esize, true), esize, true, qc); break;
            }
            SetLane(r, esz, i, out);
        }
        Put(s, d, r, bytes);
        return finish(name);
    }
    if (A == 1) {
        if (B == 0xB) { // SHA1H
            if (size != 2 || ((d | mreg) & 1)) return Undef();
            if (!exec) return Ok("sha1h");
            Vec vd;
            const Vec vm = Get(s, mreg, 16);
            crypto::Sha1H(vd.b, vm.b);
            Put(s, d, vd, 16);
            return Ok("sha1h");
        }
        const bool F = Bit(w, 10);
        const unsigned op = Bits(w, 9, 7);
        static const char* const nm[8] = {"vcgt", "vcge", "vceq", "vcle", "vclt", nullptr, "vabs", "vneg"};
        const char* name = nm[op];
        if (!name || size == 3 || !same_regs()) return Undef();
        if (F && size != 2) return Undef();
        if (!exec) return Ok(name);
        const Vec v = Get(s, mreg, bytes);
        Vec r;
        fp::Ctx c = StdCtx(s);
        for (unsigned i = 0; i < bytes / esz; ++i) {
            const u64 a = Lane(v, esz, i);
            u64 out = 0;
            if (F) {
                const Fmt f = Fmt::Single;
                switch (op) {
                case 0: out = fp::Compare(f, a, 0, true, c) == 2 ? mk : 0; break;                                       // a > 0
                case 1: { const u8 z = fp::Compare(f, a, 0, true, c); out = ((z & 2) && !(z & 1)) ? mk : 0; break; }  // a >= 0
                case 2: out = fp::Compare(f, a, 0, false, c) == 6 ? mk : 0; break;
                case 3: { const u8 z = fp::Compare(f, 0, a, true, c); out = ((z & 2) && !(z & 1)) ? mk : 0; break; }  // 0 >= a
                case 4: out = fp::Compare(f, 0, a, true, c) == 2 ? mk : 0; break;                                       // 0 > a
                case 6: out = fp::Abs(f, a); break;
                default: out = fp::Neg(f, a); break;
                }
            } else {
                const i128 x = Val(a, esize, true);
                switch (op) {
                case 0: out = x > 0 ? mk : 0; break;
                case 1: out = x >= 0 ? mk : 0; break;
                case 2: out = x == 0 ? mk : 0; break;
                case 3: out = x <= 0 ? mk : 0; break;
                case 4: out = x < 0 ? mk : 0; break;
                case 6: out = static_cast<u64>(x < 0 ? -x : x) & mk; break;
                default: out = static_cast<u64>(-x) & mk; break;
                }
            }
            SetLane(r, esz, i, out);
        }
        Put(s, d, r, bytes);
        if (F) s.fpsr |= c.flags;
        return Ok(name);
    }
    if (A == 2) {
        const unsigned b4 = B >> 1;
        if (b4 <= 3) { // VSWP VTRN VUZP VZIP
            static const char* const nm[4] = {"vswp", "vtrn", "vuzp", "vzip"};
            if (!same_regs()) return Undef();
            if (b4 == 0 && size != 0) return Undef();
            if (b4 >= 2 && (size == 3 || (!Q && size == 2))) return Undef();
            if (b4 == 1 && size == 3) return Undef();
            if (!exec) return Ok(nm[b4]);
            Vec a = Get(s, d, bytes), b = Get(s, mreg, bytes);
            const unsigned ne = bytes / esz;
            if (b4 == 0) std::swap(a, b);
            else if (b4 == 1) {
                for (unsigned i = 0; i + 1 < ne; i += 2) { const u64 t = Lane(a, esz, i + 1); SetLane(a, esz, i + 1, Lane(b, esz, i)); SetLane(b, esz, i, t); }
            } else {
                Vec cat; // a (Vd) then b (Vm)
                std::memcpy(cat.b, a.b, bytes);
                std::memcpy(cat.b + bytes, b.b, bytes);
                Vec ra, rb;
                if (b4 == 2) { // VUZP: even elements to Vd, odd to Vm
                    for (unsigned i = 0; i < ne; ++i) { SetLane(ra, esz, i, Lane(cat, esz, 2 * i)); SetLane(rb, esz, i, Lane(cat, esz, 2 * i + 1)); }
                } else {       // VZIP: interleave
                    for (unsigned i = 0; i < ne; ++i) {
                        const unsigned j = 2 * i;
                        const u64 lo = Lane(a, esz, i), hi = Lane(b, esz, i);
                        if (j < ne) { SetLane(ra, esz, j, lo); SetLane(ra, esz, j + 1, hi); }
                        else { SetLane(rb, esz, j - ne, lo); SetLane(rb, esz, j - ne + 1, hi); }
                    }
                }
                a = ra; b = rb;
            }
            // Vm is written first so that, when d == m, Vd's result wins (as the pseudocode's order does)
            Put(s, mreg, b, bytes);
            Put(s, d, a, bytes);
            return Ok(nm[b4]);
        }
        if (b4 == 4 || b4 == 5) { // VMOVN, VQMOVUN, VQMOVN (bits 7:6 = op)
            if (size == 3 || (mreg & 1)) return Undef();
            const unsigned op = Bits(w, 7, 6);
            static const char* const nm[4] = {"vmovn", "vqmovun", "vqmovn", "vqmovn"};
            if (!exec) return Ok(nm[op]);
            const Vec v = Get(s, mreg, 16);
            Vec r;
            for (unsigned i = 0; i < 8 / esz; ++i) {
                const u64 a = Lane(v, 2 * esz, i);
                u64 out;
                if (op == 0) out = a & mk;
                else if (op == 1) out = Sat(Val(a, 2 * esize, true), esize, false, qc);
                else out = Sat(Val(a, 2 * esize, op == 2), esize, op == 2, qc);
                SetLane(r, esz, i, out);
            }
            Put(s, d, r, 8);
            return finish(nm[op]);
        }
        if (B == 12) { // VSHLL (maximum shift)
            if (size == 3 || (d & 1)) return Undef();
            if (!exec) return Ok("vshll");
            const Vec v = Get(s, mreg, 8);
            Vec r;
            for (unsigned i = 0; i < 8 / esz; ++i) SetLane(r, 2 * esz, i, (Lane(v, esz, i) << esize) & Mask(2 * esize));
            Put(s, d, r, 16);
            return Ok("vshll");
        }
        if (B == 14 || B == 15) { // SHA1SU1, SHA256SU0
            if (size != 2 || ((d | mreg) & 1)) return Undef();
            const char* name = B == 14 ? "sha1su1" : "sha256su0";
            if (!exec) return Ok(name);
            Vec vd = Get(s, d, 16);
            const Vec vm = Get(s, mreg, 16);
            if (B == 14) crypto::Sha1Su1(vd.b, vm.b); else crypto::Sha256Su0(vd.b, vm.b);
            Put(s, d, vd, 16);
            return Ok(name);
        }
        if (B == 24 || B == 28) { // VCVT.F16.F32 (Dd = half(Qm)) / VCVT.F32.F16 (Qd = single(Dm))
            if (size != 1) return Undef();
            const bool to_single = B == 28;
            if (to_single ? (d & 1) : (mreg & 1)) return Undef();
            if (!exec) return Ok("vcvt");
            fp::Ctx c = StdCtx(s);
            const Vec v = Get(s, mreg, to_single ? 8 : 16);
            Vec r;
            for (unsigned i = 0; i < 4; ++i) {
                if (to_single) SetLane(r, 4, i, fp::Convert(Fmt::Half, Fmt::Single, Lane(v, 2, i), c));
                else SetLane(r, 2, i, fp::Convert(Fmt::Single, Fmt::Half, Lane(v, 4, i), c));
            }
            Put(s, d, r, to_single ? 16 : 8);
            s.fpsr |= c.flags;
            return Ok("vcvt");
        }
        if (B >= 16) { // VRINT{N,X,A,Z,M,P}: B = 1 op Q
            const unsigned op = Bits(w, 9, 7);
            static const Rnd modes[8] = {Rnd::Nearest, Rnd::Nearest, Rnd::TieAway, Rnd::Zero, Rnd::Nearest, Rnd::MinusInf, Rnd::Nearest, Rnd::PlusInf};
            static const char* const nm[8] = {"vrintn", "vrintx", "vrinta", "vrintz", nullptr, "vrintm", nullptr, "vrintp"};
            if (!nm[op] || size != 2 || !same_regs()) return Undef();
            if (!exec) return Ok(nm[op]);
            fp::Ctx c = StdCtx(s);
            const Vec v = Get(s, mreg, bytes);
            Vec r;
            for (unsigned i = 0; i < bytes / 4; ++i) SetLane(r, 4, i, fp::RoundInt(Fmt::Single, Lane(v, 4, i), modes[op], op == 1, c));
            Put(s, d, r, bytes);
            s.fpsr |= c.flags;
            return Ok(nm[op]);
        }
        return Undef();
    }
    // A == 3
    if (B < 16) { // VCVT{A,N,P,M}: B = 0 RM op Q
        if (size != 2 || !same_regs()) return Undef();
        static const Rnd modes[4] = {Rnd::TieAway, Rnd::Nearest, Rnd::PlusInf, Rnd::MinusInf};
        static const char* const nm[4] = {"vcvta", "vcvtn", "vcvtp", "vcvtm"};
        const unsigned rm = Bits(w, 9, 8);
        if (!exec) return Ok(nm[rm]);
        fp::Ctx c = StdCtx(s);
        const Vec v = Get(s, mreg, bytes);
        Vec r;
        for (unsigned i = 0; i < bytes / 4; ++i) SetLane(r, 4, i, fp::ToFixed(Fmt::Single, Lane(v, 4, i), 0, Bit(w, 7), 32, modes[rm], c) & 0xFFFFFFFF);
        Put(s, d, r, bytes);
        s.fpsr |= c.flags;
        return Ok(nm[rm]);
    }
    if (size != 2 || !same_regs()) return Undef();
    const bool F = Bit(w, 8);
    fp::Ctx c = StdCtx(s);
    const Vec v = exec ? Get(s, mreg, bytes) : Vec{};
    Vec r;
    if ((B & 0x18) == 0x10) { // VRECPE / VRSQRTE (bit 7 = rsqrt, bit 8 = float)
        const bool rs = Bit(w, 7);
        const char* name = rs ? "vrsqrte" : "vrecpe";
        if (!exec) return Ok(name);
        for (unsigned i = 0; i < bytes / 4; ++i) {
            const u64 a = Lane(v, 4, i);
            u64 out;
            if (F) out = rs ? fp::RSqrtEstimate(Fmt::Single, a, c) : fp::RecipEstimate(Fmt::Single, a, c);
            else out = rs ? fp::URSqrtEstimate(static_cast<u32>(a)) : fp::URecipEstimate(static_cast<u32>(a));
            SetLane(r, 4, i, out);
        }
    } else { // VCVT between floating point and integer: bits 8:7 = op (00 F32.S32, 01 F32.U32, 10 S32.F32, 11 U32.F32)
        if (!exec) return Ok("vcvt");
        const bool to_int = Bit(w, 8), uns = Bit(w, 7);
        for (unsigned i = 0; i < bytes / 4; ++i) {
            const u64 a = Lane(v, 4, i);
            SetLane(r, 4, i, to_int ? fp::ToFixed(Fmt::Single, a, 0, uns, 32, Rnd::Zero, c) & 0xFFFFFFFF
                                    : fp::FromFixed(Fmt::Single, a, 0, uns, 32, Rnd::Nearest, c));
        }
    }
    Put(s, d, r, bytes);
    s.fpsr |= c.flags;
    return Ok((B & 0x18) == 0x10 ? (Bit(w, 7) ? "vrsqrte" : "vrecpe") : "vcvt");
}

} // namespace nexus::cpu
