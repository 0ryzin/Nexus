// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Advanced SIMD (NEON) execution. Original NEXUS code written from the Arm Architecture
// Reference Manual's operation pseudocode. Covered so far: three-register same (integer and
// single/double FP), copy (DUP/INS/SMOV/UMOV), modified immediate, permute (ZIP/UZP/TRN), EXT.
// Anything the decoder accepts but this file does not implement yet halts as Unsupported.
#include "cpu/a64_interp.h"
#include "cpu/a64_crypto.h"
#include "cpu/softfloat.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace nexus::cpu {
namespace {
using fp::Fmt;
using fp::Ctx;
typedef __int128 i128;
typedef unsigned __int128 u128;

constexpr u32 kQC = 1u << 27;

// A lane is at most 8 bytes. A larger request is an internal NEXUS bug: stop at once rather than
// overrun the 8-byte value (and say so plainly to anyone reading a crash report).
[[noreturn]] void LaneSizeBug() {
    std::fputs("NEXUS internal error: SIMD lane wider than 8 bytes\n", stderr);
    std::abort();
}
u64 GetLane(const u8* v, unsigned bytes, unsigned idx) {
    if (bytes > 8) LaneSizeBug();
    u64 r = 0;
    std::memcpy(&r, v + idx * bytes, bytes);
    return r;
}
void SetLane(u8* v, unsigned bytes, unsigned idx, u64 val) {
    if (bytes > 8) LaneSizeBug();
    std::memcpy(v + idx * bytes, &val, bytes);
}

u64 Mask(unsigned bits) { return bits == 64 ? ~u64{0} : (u64{1} << bits) - 1; }
i128 SExt(u64 v, unsigned bits) {
    const u64 m = Mask(bits);
    v &= m;
    if (bits < 64 && (v >> (bits - 1)) & 1) return static_cast<i128>(v) - (static_cast<i128>(1) << bits);
    if (bits == 64) return static_cast<i128>(static_cast<int64_t>(v));
    return static_cast<i128>(v);
}
i128 Val(u64 v, unsigned bits, bool sign) { return sign ? SExt(v, bits) : static_cast<i128>(v & Mask(bits)); }

// saturate to an element; sets `q` when clamped
u64 Sat(i128 v, unsigned bits, bool sign, bool& q) {
    i128 lo, hi;
    if (sign) { hi = (static_cast<i128>(1) << (bits - 1)) - 1; lo = -hi - 1; }
    else { lo = 0; hi = (static_cast<i128>(1) << bits) - 1; }
    if (v > hi) { q = true; v = hi; }
    else if (v < lo) { q = true; v = lo; }
    return static_cast<u64>(v) & Mask(bits);
}

// SSHL/USHL and the rounding / saturating forms. `sh` is the signed low byte of the shift operand.
u64 ShiftLane(u64 a, int8_t sh, unsigned bits, bool sign, bool round, bool sat, bool& q) {
    const i128 v = Val(a, bits, sign);
    i128 r;
    if (sh >= 0) {
        if (sh >= static_cast<int>(bits)) { // every set bit is shifted out
            if (!sat) return 0;
            if (v == 0) return 0;
            return Sat(v > 0 ? (static_cast<i128>(1) << 100) : -(static_cast<i128>(1) << 100), bits, sign, q);
        }
        r = v << sh;
    } else {
        const int s = -static_cast<int>(sh) > 100 ? 100 : -static_cast<int>(sh);
        i128 t = v;
        if (round) t += static_cast<i128>(1) << (s - 1);
        r = t >> s;
    }
    if (sat) return Sat(r, bits, sign, q);
    return static_cast<u64>(r) & Mask(bits);
}

// rounding high multiply for SQDMULH / SQRDMULH
u64 DoublingMulHigh(u64 a, u64 b, unsigned bits, bool round, bool& q) {
    const i128 p = SExt(a, bits) * SExt(b, bits) * 2 + (round ? (static_cast<i128>(1) << (bits - 1)) : 0);
    return Sat(p >> bits, bits, true, q);
}

// SQRDMLAH / SQRDMLSH: the accumulator takes part before the one rounding and the one saturation
u64 RoundingMulAcc(u64 acc, u64 a, u64 b, unsigned bits, bool sub, bool& q) {
    const i128 p = SExt(a, bits) * SExt(b, bits) * 2;
    const i128 v = (SExt(acc, bits) << bits) + (sub ? -p : p) + (static_cast<i128>(1) << (bits - 1));
    return Sat(v >> bits, bits, true, q);
}
// SDOT / UDOT: four products of bytes added to a 32-bit element
u64 Dot(u64 a, u64 b, u64 acc, bool u) {
    i128 v = static_cast<i128>(acc);
    for (unsigned k = 0; k < 4; ++k) v += Val(a >> 8 * k & 0xFF, 8, !u) * Val(b >> 8 * k & 0xFF, 8, !u);
    return static_cast<u64>(v) & 0xFFFFFFFF;
}

u64 IntLane(unsigned opcode, bool u, unsigned bits, u64 a, u64 b, u64 acc, bool& q) {
    const bool s = !u;
    const i128 x = Val(a, bits, s), y = Val(b, bits, s);
    const u64 m = Mask(bits);
    switch (opcode) {
    case 0: return static_cast<u64>((x + y) >> 1) & m;                       // SHADD/UHADD
    case 1: return Sat(x + y, bits, s, q);                                    // SQADD/UQADD
    case 2: return static_cast<u64>((x + y + 1) >> 1) & m;                    // SRHADD/URHADD
    case 4: return static_cast<u64>((x - y) >> 1) & m;                        // SHSUB/UHSUB
    case 5: return Sat(x - y, bits, s, q);                                    // SQSUB/UQSUB
    case 6: return x > y ? m : 0;                                             // CMGT/CMHI
    case 7: return x >= y ? m : 0;                                            // CMGE/CMHS
    case 8: return ShiftLane(a, static_cast<int8_t>(b), bits, s, false, false, q);
    case 9: return ShiftLane(a, static_cast<int8_t>(b), bits, s, false, true, q);
    case 10: return ShiftLane(a, static_cast<int8_t>(b), bits, s, true, false, q);
    case 11: return ShiftLane(a, static_cast<int8_t>(b), bits, s, true, true, q);
    case 12: return static_cast<u64>(x > y ? x : y) & m;                      // SMAX/UMAX
    case 13: return static_cast<u64>(x < y ? x : y) & m;                      // SMIN/UMIN
    case 14: return static_cast<u64>(x > y ? x - y : y - x) & m;             // SABD/UABD
    case 15: return (acc + static_cast<u64>(x > y ? x - y : y - x)) & m;      // SABA/UABA
    case 16: return (u ? a - b : a + b) & m;                                  // SUB / ADD
    case 17: return u ? ((a & m) == (b & m) ? m : 0) : ((a & b & m) ? m : 0); // CMEQ / CMTST
    case 18: return (u ? acc - a * b : acc + a * b) & m;                      // MLS / MLA
    case 19: {                                                                // MUL / PMUL
        if (!u) return (a * b) & m;
        u64 r = 0;
        for (unsigned k = 0; k < 8; ++k) if ((b >> k) & 1) r ^= a << k;
        return r & m;
    }
    case 22: return DoublingMulHigh(a, b, bits, u, q);
    default: return 0;
    }
}

} // namespace

HaltInfo Interpreter::ExecSimd(const Inst& i) {
    auto halt = [&](Halt r, const char* what) {
        HaltInfo h;
        h.reason = r;
        h.word = i.raw;
        h.what = what;
        return h;
    };
    const u32 w = i.raw;
    const bool scalar = (i.vclass >= VClass::ScalarCopy && i.vclass <= VClass::ScalarIndexed) || (i.vclass == VClass::ThreeExtra && ((i.raw >> 28) & 1));
    const bool q = scalar ? false : (w >> 30) & 1;
    const bool u = (w >> 29) & 1;
    const unsigned size = (w >> 22) & 3;
    const unsigned total = q ? 16 : 8;
    const bool half = i.ftype == 3; // half precision: the element size is not in `size`, whose upper bit still means the same
    // Scalar forms operate on lane 0 only: element counts collapse to one.
    auto LN = [&](unsigned eb_) { return scalar ? 1u : total / eb_; };
    auto NL = [&](unsigned eb_) { return scalar ? 1u : 8 / eb_; };
    VClass vc = i.vclass;
    switch (i.vclass) {
    case VClass::ScalarThreeSame: vc = VClass::ThreeSame; break;
    case VClass::ScalarTwoRegMisc: vc = VClass::TwoRegMisc; break;
    case VClass::ScalarShiftImm: vc = VClass::ShiftImm; break;
    case VClass::ScalarIndexed: vc = VClass::IndexedElem; break;
    case VClass::ScalarThreeDifferent: vc = VClass::ThreeDifferent; break;
    default: break;
    }
    u8 a[16] = {}, b[16] = {}, d[16] = {};
    bool qc = false;
    u32 flags = 0;
    ReadVBytes(i.rn, 16, a);
    ReadVBytes(i.rm, 16, b);
    ReadVBytes(i.rd, 16, d);
    if (!q && i.vclass != VClass::Copy && i.vclass != VClass::ScalarCopy && i.vclass != VClass::ScalarPairwise && i.vclass != VClass::TwoRegMisc && i.vclass != VClass::AcrossLanes && i.vclass != VClass::ThreeDifferent && i.vclass != VClass::ShiftImm && i.vclass != VClass::IndexedElem) { std::memset(a + 8, 0, 8); std::memset(b + 8, 0, 8); }
    u8 r[16] = {};
    bool write_dest = true;

    switch (vc) {
    case VClass::CryptoAES: {
        std::memcpy(r, d, 16);
        switch ((w >> 12) & 31) {
        case 4: crypto::Aese(r, a); break;
        case 5: crypto::Aesd(r, a); break;
        case 6: crypto::Aesmc(r, a); break;
        default: crypto::Aesimc(r, a); break;
        }
        break;
    }
    case VClass::CryptoSHA3: {
        std::memcpy(r, d, 16);
        const unsigned opc = (w >> 12) & 7;
        if (opc <= 2) crypto::Sha1Hash(static_cast<int>(opc), r, a, b);
        else if (opc == 3) crypto::Sha1Su0(r, a, b);
        else if (opc == 6) crypto::Sha256Su1(r, a, b);
        else crypto::Sha256H(r, a, b, opc == 4);
        break;
    }
    case VClass::CryptoSHA2: {
        std::memcpy(r, d, 16);
        switch ((w >> 12) & 31) {
        case 0: crypto::Sha1H(r, a); break;
        case 1: crypto::Sha1Su1(r, a); break;
        default: crypto::Sha256Su0(r, a); break;
        }
        break;
    }
    case VClass::ThreeSame: {
        const unsigned opcode = ((w >> 11) & 31) | (half ? 24 : 0);
        if (opcode == 3) { // logical; Q selects 8B/16B
            for (unsigned k = 0; k < 16; ++k) {
                const u8 n = a[k], m = b[k], dd = d[k];
                u8 v;
                if (!u) v = size == 0 ? (n & m) : size == 1 ? (n & ~m) : size == 2 ? (n | m) : (n | ~m);
                else if (size == 0) v = n ^ m;
                else if (size == 1) v = (n & dd) | (m & ~dd);      // BSL: Rd selects between Rn and Rm
                else if (size == 2) v = (n & m) | (dd & ~m);       // BIT: insert Rn bits where Rm is 1
                else v = (n & ~m) | (dd & m);                      // BIF: insert Rn bits where Rm is 0
                r[k] = v;
            }
            if (!q) std::memset(r + 8, 0, 8);
            break;
        }
        if (opcode >= 24) {
            // floating point
            const bool sz = size & 1, hi = size >> 1;
            const Fmt f = half ? Fmt::Half : sz ? Fmt::Double : Fmt::Single;
            const unsigned eb = half ? 2 : sz ? 8 : 4, lanes = LN(eb);
            Ctx c;
            c.fpcr = s_.fpcr;
            auto cmp = [&](u64 x, u64 y, bool signalling) { return fp::Compare(f, x, y, signalling, c); };
            auto boolmask = [&](bool v) { return v ? Mask(eb * 8) : u64{0}; };
            auto lane2 = [&](unsigned op, u64 x, u64 y, u64 acc, bool& ok) -> u64 {
                ok = true;
                switch (op) {
                case 24: return hi ? fp::MinNum(f, x, y, c) : fp::MaxNum(f, x, y, c);
                case 25: return fp::MulAdd(f, acc, hi ? fp::Neg(f, x) : x, y, c);
                case 26: return hi ? (u ? fp::Abs(f, fp::Sub(f, x, y, c)) : fp::Sub(f, x, y, c)) : fp::Add(f, x, y, c);
                case 27: return u ? fp::Mul(f, x, y, c) : fp::MulX(f, x, y, c);
                case 28: { const u8 n = cmp(x, y, u); return boolmask(u ? (hi ? n == 2 : (n == 6 || n == 2)) : n == 6); }
                case 29: { const u8 n = cmp(fp::Abs(f, x), fp::Abs(f, y), true); return boolmask(hi ? n == 2 : (n == 6 || n == 2)); }
                case 30: return hi ? fp::Min(f, x, y, c) : fp::Max(f, x, y, c);
                case 31: if (u) return fp::Div(f, x, y, c); return hi ? fp::RSqrtStep(f, x, y, c) : fp::RecipStep(f, x, y, c);
                }
                ok = false;
                return 0;
            };
            // opcode 26 with U=1,hi=0 is FADDP; 24 / 30 with U=1 are the pairwise forms
            const bool pairwise = u && ((opcode == 24) || (opcode == 30) || (opcode == 26 && !hi));
            bool ok = true;
            if (pairwise) {
                u8 cat[32];
                std::memcpy(cat, a, 16);
                std::memcpy(cat + 16, b, 16);
                // for the 64-bit form the second operand follows the first operand's 8 bytes
                if (!q) { std::memcpy(cat + 8, b, 8); }
                const unsigned n = lanes;
                for (unsigned k = 0; k < n; ++k) {
                    const u64 x = GetLane(cat, eb, 2 * k), y = GetLane(cat, eb, 2 * k + 1);
                    u64 v;
                    if (opcode == 26) v = fp::Add(f, x, y, c);
                    else if (opcode == 24) v = hi ? fp::MinNum(f, x, y, c) : fp::MaxNum(f, x, y, c);
                    else v = hi ? fp::Min(f, x, y, c) : fp::Max(f, x, y, c);
                    SetLane(r, eb, k, v);
                }
            } else {
                for (unsigned k = 0; k < lanes && ok; ++k) {
                    const u64 v = lane2(opcode, GetLane(a, eb, k), GetLane(b, eb, k), GetLane(d, eb, k), ok);
                    SetLane(r, eb, k, v);
                }
            }
            if (!ok) return halt(Halt::Unsupported, i.name);
            flags = c.flags;
            break;
        }
        // integer
        const unsigned eb = 1u << size, bits = eb * 8, lanes = LN(eb);
        if (opcode == 23 || opcode == 20 || opcode == 21) { // ADDP / SMAXP,UMAXP / SMINP,UMINP
            u8 cat[32];
            std::memcpy(cat, a, 16);
            std::memcpy(cat + 16, b, 16);
            if (!q) std::memcpy(cat + 8, b, 8);
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(cat, eb, 2 * k), y = GetLane(cat, eb, 2 * k + 1);
                u64 v;
                if (opcode == 23) v = (x + y) & Mask(bits);
                else {
                    const i128 sx = Val(x, bits, !u), sy = Val(y, bits, !u);
                    v = static_cast<u64>(opcode == 20 ? (sx > sy ? sx : sy) : (sx < sy ? sx : sy)) & Mask(bits);
                }
                SetLane(r, eb, k, v);
            }
            break;
        }
        for (unsigned k = 0; k < lanes; ++k)
            SetLane(r, eb, k, IntLane(opcode, u, bits, GetLane(a, eb, k), GetLane(b, eb, k), GetLane(d, eb, k), qc));
        break;
    }
    case VClass::Copy: {
        const u32 imm5 = (w >> 16) & 31, imm4 = (w >> 11) & 15;
        const unsigned es = __builtin_ctz(imm5), eb = 1u << es, dst_idx = imm5 >> (es + 1);
        std::memcpy(r, d, 16);
        const bool op = (w >> 29) & 1;
        if (op) { // INS (element)
            SetLane(r, eb, dst_idx, GetLane(a, eb, imm4 >> es));
            break;
        }
        switch (imm4) {
        case 0: case 1: { // DUP element / general
            const u64 v = imm4 == 0 ? GetLane(a, eb, dst_idx) : ReadX(i.rn);
            const unsigned lanes = LN(eb);
            std::memset(r, 0, 16);
            for (unsigned k = 0; k < lanes; ++k) SetLane(r, eb, k, v & Mask(eb * 8));
            break;
        }
        case 3: SetLane(r, eb, dst_idx, ReadX(i.rn) & Mask(eb * 8)); break; // INS (general)
        case 5: case 7: { // SMOV / UMOV
            u64 v = GetLane(a, eb, dst_idx);
            if (imm4 == 5) v = static_cast<u64>(SExt(v, eb * 8));
            WriteX(i.rd, v, q);
            s_.pc += 4;
            return HaltInfo{};
        }
        default: return halt(Halt::Undefined, i.name);
        }
        break;
    }
    case VClass::ModImm: {
        const bool op = (w >> 29) & 1;
        const u32 cmode = (w >> 12) & 15;
        const u32 imm8 = (((w >> 16) & 7) << 5) | ((w >> 5) & 31);
        const bool o2 = (w >> 11) & 1;
        u64 imm = 0;
        enum { Mov, Orr } mode = Mov;
        bool invert = false;
        unsigned lane = 64; // replicate every `lane` bits (32 = per 32-bit lane etc.)
        if (o2) { // FMOV half
            imm = ((imm8 >> 7) & 1) << 15 | ((~(imm8 >> 6) & 1) << 14) | (((imm8 >> 6) & 1) ? 3u << 12 : 0) | ((imm8 & 63) << 6);
            lane = 16;
        } else if ((cmode & 8) == 0) {
            lane = 32;
            imm = static_cast<u64>(imm8) << (8 * ((cmode >> 1) & 3));
            if (cmode & 1) mode = Orr;
            invert = op;
        } else if ((cmode & 12) == 8) {
            lane = 16;
            imm = static_cast<u64>(imm8) << (8 * ((cmode >> 1) & 1));
            if (cmode & 1) mode = Orr;
            invert = op;
        } else if ((cmode & 14) == 12) {
            lane = 32;
            imm = cmode & 1 ? ((static_cast<u64>(imm8) << 16) | 0xFFFF) : ((static_cast<u64>(imm8) << 8) | 0xFF);
            invert = op;
        } else if (cmode == 14) {
            if (!op) { lane = 8; imm = imm8; }
            else { lane = 64; for (unsigned k = 0; k < 8; ++k) if ((imm8 >> k) & 1) imm |= u64{0xFF} << (8 * k); }
        } else { // cmode 15
            const u64 b6 = (imm8 >> 6) & 1, sgn = (imm8 >> 7) & 1;
            if (!op) { lane = 32; imm = (sgn << 31) | ((b6 ^ 1) << 30) | (b6 ? u64{0x1F} << 25 : 0) | (static_cast<u64>(imm8 & 63) << 19); }
            else { lane = 64; imm = (sgn << 63) | ((b6 ^ 1) << 62) | (b6 ? u64{0xFF} << 54 : 0) | (static_cast<u64>(imm8 & 63) << 48); }
        }
        const u64 pat = imm & Mask(lane);
        u64 rep = 0;
        for (unsigned k = 0; k < 64; k += lane) rep |= pat << k;
        u64 cur[2], words[2];
        std::memcpy(cur, d, 16);
        for (int k = 0; k < 2; ++k) {
            if (mode == Mov) words[k] = invert ? ~rep : rep;
            else words[k] = invert ? (cur[k] & ~rep) : (cur[k] | rep); // BIC / ORR
        }
        if (!q) words[1] = 0;
        std::memcpy(r, words, 16);
        break;
    }
    case VClass::Permute: {
        const unsigned opcode = (w >> 12) & 7, eb = 1u << size, lanes = LN(eb), part = opcode >> 2;
        const unsigned kind = opcode & 3; // 1 UZP, 2 TRN, 3 ZIP
        u8 cat[32];
        std::memcpy(cat, a, 8);
        if (q) { std::memcpy(cat + 8, a + 8, 8); }
        for (unsigned k = 0; k < lanes; ++k) {
            u64 v = 0;
            if (kind == 1) { // UZP: concatenation of Rn then Rm, take every second element
                const unsigned idx = 2 * k + part;
                v = idx < lanes ? GetLane(a, eb, idx) : GetLane(b, eb, idx - lanes);
            } else if (kind == 2) { // TRN
                const unsigned pair = k & ~1u;
                v = (k & 1) ? GetLane(b, eb, pair + part) : GetLane(a, eb, pair + part);
            } else { // ZIP
                const unsigned base = part * (lanes / 2), idx = base + k / 2;
                v = (k & 1) ? GetLane(b, eb, idx) : GetLane(a, eb, idx);
            }
            SetLane(r, eb, k, v);
        }
        break;
    }
    case VClass::Extract: {
        const unsigned pos = (w >> 11) & 15;
        u8 cat[32] = {};
        if (q) { std::memcpy(cat, a, 16); std::memcpy(cat + 16, b, 16); }
        else { std::memcpy(cat, a, 8); std::memcpy(cat + 8, b, 8); }
        std::memcpy(r, cat + pos, total);
        break;
    }
    case VClass::TwoRegMisc: {
        const unsigned opcode = (w >> 12) & 31;
        const bool hi = size >> 1, sz = size & 1;
        const unsigned eb = 1u << size, bits = eb * 8, lanes = LN(eb);
        auto zero_upper = [&] { if (!q) std::memset(r + 8, 0, 8); };
        if (opcode == 0 && !false) { // REV64 / REV32
            const unsigned cb = u ? 4 : 8, per = cb / eb;
            for (unsigned k = 0; k < lanes; ++k) SetLane(r, eb, (k / per) * per + (per - 1 - k % per), GetLane(a, eb, k));
            break;
        }
        if (opcode == 1) { // REV16
            for (unsigned k = 0; k < total; ++k) r[k ^ 1] = a[k];
            break;
        }
        if (opcode == 2 || opcode == 6) { // SADDLP/UADDLP, SADALP/UADALP
            if (eb > 4) return halt(Halt::Undefined, "xADDLP/xADALP with 64-bit lanes"); // the decoder already rejects size 3
            const unsigned dl = lanes / 2;
            for (unsigned k = 0; k < dl; ++k) {
                i128 sum = Val(GetLane(a, eb, 2 * k), bits, !u) + Val(GetLane(a, eb, 2 * k + 1), bits, !u);
                if (opcode == 6) sum += Val(GetLane(d, 2 * eb, k), 2 * bits, !u);
                SetLane(r, 2 * eb, k, static_cast<u64>(sum) & Mask(2 * bits));
            }
            break;
        }
        if (opcode == 3) { // SUQADD / USQADD
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(a, eb, k), dd = GetLane(d, eb, k);
                const i128 sum = u ? Val(dd, bits, false) + Val(x, bits, true) : Val(dd, bits, true) + Val(x, bits, false);
                SetLane(r, eb, k, Sat(sum, bits, !u, qc));
            }
            break;
        }
        if (opcode == 4) { // CLS / CLZ
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(a, eb, k);
                unsigned n = 0;
                if (u) { for (int b2 = static_cast<int>(bits) - 1; b2 >= 0 && !((x >> b2) & 1); --b2) ++n; }
                else { const unsigned top = (x >> (bits - 1)) & 1; for (int b2 = static_cast<int>(bits) - 2; b2 >= 0 && ((x >> b2) & 1) == top; --b2) ++n; }
                SetLane(r, eb, k, n);
            }
            break;
        }
        if (opcode == 5) { // CNT / NOT / RBIT (bytes)
            for (unsigned k = 0; k < total; ++k) {
                const u8 x = a[k];
                if (!u) r[k] = static_cast<u8>(__builtin_popcount(x));
                else if (size == 0) r[k] = static_cast<u8>(~x);
                else { u8 y = 0; for (int b2 = 0; b2 < 8; ++b2) if ((x >> b2) & 1) y |= 1 << (7 - b2); r[k] = y; }
            }
            break;
        }
        if (opcode == 7) { // SQABS / SQNEG
            for (unsigned k = 0; k < lanes; ++k) {
                const i128 x = SExt(GetLane(a, eb, k), bits);
                SetLane(r, eb, k, Sat(u ? -x : (x < 0 ? -x : x), bits, true, qc));
            }
            break;
        }
        if (opcode >= 8 && opcode <= 11) { // compares with zero, ABS, NEG
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(a, eb, k);
                const i128 sx = SExt(x, bits);
                u64 v;
                if (opcode == 8) v = (u ? sx >= 0 : sx > 0) ? Mask(bits) : 0;
                else if (opcode == 9) v = (u ? sx <= 0 : sx == 0) ? Mask(bits) : 0;
                else if (opcode == 10) v = sx < 0 ? Mask(bits) : 0;
                else v = static_cast<u64>(u ? -sx : (sx < 0 ? -sx : sx)) & Mask(bits);
                SetLane(r, eb, k, v);
            }
            break;
        }
        if (opcode == 18 || opcode == 20) { // XTN/SQXTUN, SQXTN/UQXTN
            const unsigned src_lanes = 16 / (2 * eb) * 1; (void)src_lanes;
            const unsigned n = NL(eb); // narrow lanes in the 64-bit destination half, of size eb
            u8 tmp[8] = {};
            for (unsigned k = 0; k < n; ++k) {
                const unsigned sb = 2 * bits;
                const u64 x = GetLane(a, 2 * eb, k);
                u64 v;
                if (opcode == 18 && !u) v = x & Mask(bits);                                   // XTN
                else if (opcode == 18) v = Sat(SExt(x, sb), bits, false, qc);                    // SQXTUN
                else v = Sat(Val(x, sb, !u), bits, !u, qc);                                      // SQXTN / UQXTN
                SetLane(tmp, eb, k, v);
            }
            if (q) { std::memcpy(r, d, 8); std::memcpy(r + 8, tmp, 8); }
            else std::memcpy(r, tmp, 8);
            break;
        }
        if (opcode == 19) { // SHLL
            const unsigned n = NL(eb);
            const u8* src = q ? a + 8 : a;
            for (unsigned k = 0; k < n; ++k) SetLane(r, 2 * eb, k, (GetLane(src, eb, k) << bits) & Mask(2 * bits));
            break;
        }
        // ---- floating point
        Ctx c;
        c.fpcr = s_.fpcr;
        auto F = [&](bool dbl) { return dbl ? Fmt::Double : Fmt::Single; };
        if (opcode == 22 || opcode == 23) {
            if (opcode == 22 && u) { // FCVTXN: double -> single, round to odd
                u8 tmp[8] = {};
                for (unsigned k = 0; k < (scalar ? 1u : 2u); ++k) SetLane(tmp, 4, k, fp::ConvertOdd(Fmt::Double, Fmt::Single, GetLane(a, 8, k), c));
                if (q) { std::memcpy(r, d, 8); std::memcpy(r + 8, tmp, 8); } else std::memcpy(r, tmp, 8);
                flags = c.flags;
                break;
            }
            if (opcode == 22) { // FCVTN: size 0 single->half, 1 double->single
                const Fmt from = sz ? Fmt::Double : Fmt::Single, to = sz ? Fmt::Single : Fmt::Half;
                const unsigned sb = sz ? 8 : 4, db = sz ? 4 : 2, n = 8 / db;
                u8 tmp[8] = {};
                for (unsigned k = 0; k < n; ++k) SetLane(tmp, db, k, fp::Convert(from, to, GetLane(a, sb, k), c));
                if (q) { std::memcpy(r, d, 8); std::memcpy(r + 8, tmp, 8); } else std::memcpy(r, tmp, 8);
            } else {            // FCVTL: size 0 half->single, 1 single->double
                const Fmt from = sz ? Fmt::Single : Fmt::Half, to = sz ? Fmt::Double : Fmt::Single;
                const unsigned sb = sz ? 4 : 2, db = sz ? 8 : 4, n = 8 / sb;
                const u8* src = q ? a + 8 : a;
                for (unsigned k = 0; k < n; ++k) SetLane(r, db, k, fp::Convert(from, to, GetLane(src, sb, k), c));
            }
            flags = c.flags;
            break;
        }
        const Fmt f = half ? Fmt::Half : F(sz);
        const unsigned fb = half ? 2 : sz ? 8 : 4, fl = LN(fb);
        const u64 full = Mask(fb * 8);
        const unsigned intbits = fb * 8;
        for (unsigned k = 0; k < fl; ++k) {
            const u64 x = GetLane(a, fb, k);
            u64 v = 0;
            switch (opcode) {
            case 12: case 13: case 14: {
                const u8 n = fp::Compare(f, x, 0, opcode != 13 || u, c);
                // FCMGT/FCMGE/FCMEQ/FCMLE/FCMLT against +0.0
                bool t;
                if (opcode == 12) t = u ? (n == 6 || n == 2) : n == 2;
                else if (opcode == 13) t = u ? (n == 6 || n == 8) : n == 6;
                else t = n == 8;
                v = t ? full : 0;
                break;
            }
            case 15: v = u ? fp::Neg(f, x) : fp::Abs(f, x); break;
            case 24: v = fp::RoundInt(f, x, u ? fp::Rnd::TieAway : (hi ? fp::Rnd::PlusInf : fp::Rnd::Nearest), false, c); break;
            case 25:
                if (!u) v = fp::RoundInt(f, x, hi ? fp::Rnd::Zero : fp::Rnd::MinusInf, false, c);
                else v = fp::RoundInt(f, x, c.rmode(), !hi, c);
                break;
            case 26: v = fp::ToFixed(f, x, 0, u, intbits, hi ? fp::Rnd::PlusInf : fp::Rnd::Nearest, c); break;
            case 27: v = fp::ToFixed(f, x, 0, u, intbits, hi ? fp::Rnd::Zero : fp::Rnd::MinusInf, c); break;
            case 28:
                if (hi) { v = u ? fp::URSqrtEstimate(static_cast<u32>(x)) : fp::URecipEstimate(static_cast<u32>(x)); break; }
                v = fp::ToFixed(f, x, 0, u, intbits, fp::Rnd::TieAway, c);
                break;
            case 29:
                if (hi) { v = u ? fp::RSqrtEstimate(f, x, c) : fp::RecipEstimate(f, x, c); break; }
                v = fp::FromFixed(f, x, 0, u, intbits, c.rmode(), c);
                break;
            case 31:
                v = u ? fp::Sqrt(f, x, c) : fp::RecipExponent(f, x, c);
                break;
            default: return halt(Halt::Unsupported, i.name);
            }
            SetLane(r, fb, k, v);
        }
        flags = c.flags;
        zero_upper();
        break;
    }
    case VClass::ScalarCopy: { // DUP (element) to a scalar register
        const u32 imm5 = (w >> 16) & 31;
        const unsigned es = __builtin_ctz(imm5), eb = 1u << es;
        SetLane(r, eb, 0, GetLane(a, eb, imm5 >> (es + 1)));
        break;
    }
    case VClass::ScalarPairwise: { // ADDP, FADDP, FMAXP, FMINP, FMAXNMP, FMINNMP on a two-element vector
        const unsigned opcode = (w >> 12) & 31;
        if (opcode == 0x1B) { SetLane(r, 8, 0, GetLane(a, 8, 0) + GetLane(a, 8, 1)); break; }
        const bool sz = size & 1, hi = size >> 1;
        const Fmt f = half ? Fmt::Half : sz ? Fmt::Double : Fmt::Single;
        const unsigned eb = half ? 2 : sz ? 8 : 4;
        Ctx c;
        c.fpcr = s_.fpcr;
        const u64 x = GetLane(a, eb, 0), y = GetLane(a, eb, 1);
        u64 v;
        if (opcode == 0x0D) v = fp::Add(f, x, y, c);
        else if (opcode == 0x0C) v = hi ? fp::MinNum(f, x, y, c) : fp::MaxNum(f, x, y, c);
        else v = hi ? fp::Min(f, x, y, c) : fp::Max(f, x, y, c);
        SetLane(r, eb, 0, v);
        flags = c.flags;
        break;
    }
    case VClass::AcrossLanes: {
        const unsigned opcode = (w >> 12) & 31;
        const unsigned eb = 1u << size, bits = eb * 8, lanes = LN(eb);
        u8 acc[16] = {};
        if (opcode == 0x0C || opcode == 0x0F) {
            Ctx c;
            c.fpcr = s_.fpcr;
            const Fmt f = half ? Fmt::Half : Fmt::Single;
            const unsigned fb = half ? 2 : 4;
            auto op = [&](u64 x, u64 y) {
                const bool mn = size >> 1;
                if (opcode == 0x0C) return mn ? fp::MinNum(f, x, y, c) : fp::MaxNum(f, x, y, c);
                return mn ? fp::Min(f, x, y, c) : fp::Max(f, x, y, c);
            };
            u64 e[8];
            unsigned n = total / fb;
            for (unsigned k = 0; k < n; ++k) e[k] = GetLane(a, fb, k);
            for (; n > 1; n /= 2) for (unsigned k = 0; k < n / 2; ++k) e[k] = op(e[2 * k], e[2 * k + 1]); // in pairs, as the architecture does
            const u64 v = e[0];
            SetLane(acc, fb, 0, v);
            flags = c.flags;
        } else {
            i128 sum = 0, best = 0;
            for (unsigned k = 0; k < lanes; ++k) {
                const i128 x = Val(GetLane(a, eb, k), bits, !u);
                sum += x;
                if (k == 0 || (opcode == 0x0A ? x > best : x < best)) best = x;
            }
            if (opcode == 0x03) SetLane(acc, 2 * eb, 0, static_cast<u64>(sum) & Mask(2 * bits));
            else if (opcode == 0x1B) SetLane(acc, eb, 0, static_cast<u64>(sum) & Mask(bits));
            else SetLane(acc, eb, 0, static_cast<u64>(best) & Mask(bits));
        }
        std::memcpy(r, acc, 16);
        break;
    }
    case VClass::ThreeDifferent: {
        const unsigned opcode = (w >> 12) & 15;
        const unsigned eb = 1u << size, bits = eb * 8, n = NL(eb); // n source lanes per 64 bits
        const u8* an = q ? a + 8 : a;
        const u8* bm = q ? b + 8 : b;
        if (opcode == 4 || opcode == 6) { // ADDHN/RADDHN, SUBHN/RSUBHN (narrow to the high half of the sum)
            u8 tmp[8] = {};
            for (unsigned k = 0; k < n; ++k) {
                const i128 x = Val(GetLane(a, 2 * eb, k), 2 * bits, false), y = Val(GetLane(b, 2 * eb, k), 2 * bits, false);
                i128 t = opcode == 4 ? x + y : x - y;
                if (u) t += static_cast<i128>(1) << (bits - 1);
                SetLane(tmp, eb, k, static_cast<u64>(t >> bits) & Mask(bits));
            }
            if (q) { std::memcpy(r, d, 8); std::memcpy(r + 8, tmp, 8); } else std::memcpy(r, tmp, 8);
            break;
        }
        if (opcode == 14 && size == 3) { // PMULL/PMULL2 .1Q (Cryptography Extension)
            u64 x, y;
            std::memcpy(&x, an, 8);
            std::memcpy(&y, bm, 8);
            crypto::Pmull64(r, x, y);
            break;
        }
        if (opcode == 14) { // PMULL (8-bit)
            for (unsigned k = 0; k < 8; ++k) {
                const u64 x = an[k], y = bm[k];
                u64 acc = 0;
                for (unsigned t = 0; t < 8; ++t) if ((y >> t) & 1) acc ^= x << t;
                SetLane(r, 2, k, acc & 0xFFFF);
            }
            break;
        }
        const unsigned wb = 2 * bits;
        for (unsigned k = 0; k < n; ++k) {
            const bool sg = !u;
            const u64 wide_n = GetLane(a, 2 * eb, k), dd = GetLane(d, 2 * eb, k);
            const i128 x = (opcode == 1 || opcode == 3) ? Val(wide_n, wb, sg) : Val(GetLane(an, eb, k), bits, sg);
            const i128 y = Val(GetLane(bm, eb, k), bits, sg);
            const i128 acc = Val(dd, wb, sg);
            u64 v;
            switch (opcode) {
            case 0: case 1: v = static_cast<u64>(x + y); break;                          // ADDL, ADDW
            case 2: case 3: v = static_cast<u64>(x - y); break;                          // SUBL, SUBW
            case 5: v = static_cast<u64>(acc + (x > y ? x - y : y - x)); break;          // ABAL
            case 7: v = static_cast<u64>(x > y ? x - y : y - x); break;                  // ABDL
            case 8: v = static_cast<u64>(acc + x * y); break;                            // MLAL
            case 10: v = static_cast<u64>(acc - x * y); break;                           // MLSL
            case 12: v = static_cast<u64>(x * y); break;                                 // MULL
            default: {                                                                  // 9, 11, 13: SQDMLAL, SQDMLSL, SQDMULL
                bool sq1 = false;
                const u64 prod = Sat(2 * x * y, wb, true, sq1);
                if (sq1) qc = true;
                if (opcode == 13) { v = prod; break; }
                const i128 pv = SExt(prod, wb);
                v = Sat(opcode == 9 ? SExt(dd, wb) + pv : SExt(dd, wb) - pv, wb, true, qc);
            }
            }
            SetLane(r, 2 * eb, k, v & Mask(wb));
        }
        break;
    }
    case VClass::ShiftImm: {
        const unsigned opcode = (w >> 11) & 31;
        const unsigned immh = (w >> 19) & 15, immhb = (w >> 16) & 127;
        const unsigned hs = 31 - __builtin_clz(immh); // log2 of the element size in bytes
        const unsigned eb = 1u << hs, bits = eb * 8, lanes = LN(eb);
        const unsigned rshift = 2 * bits - immhb, lshift = immhb - bits;
        const bool sg = !u;
        switch (opcode) {
        case 0x00: case 0x02: case 0x04: case 0x06: { // SHR, SRA, RSHR, RSRA
            const bool acc = opcode & 2, rnd = opcode & 4;
            for (unsigned k = 0; k < lanes; ++k) {
                i128 v = Val(GetLane(a, eb, k), bits, sg);
                if (rnd) v += static_cast<i128>(1) << (rshift - 1);
                v >>= rshift;
                u64 out = static_cast<u64>(v);
                if (acc) out += GetLane(d, eb, k);
                SetLane(r, eb, k, out & Mask(bits));
            }
            break;
        }
        case 0x08: // SRI
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 m = rshift >= bits ? 0 : Mask(bits) >> rshift;
                const u64 x = GetLane(a, eb, k), dd = GetLane(d, eb, k);
                SetLane(r, eb, k, (dd & ~m & Mask(bits)) | ((rshift >= bits ? 0 : x >> rshift) & m));
            }
            break;
        case 0x0A: // SHL / SLI
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(a, eb, k);
                u64 v = (x << lshift) & Mask(bits);
                if (u) v |= GetLane(d, eb, k) & ((u64{1} << lshift) - 1);
                SetLane(r, eb, k, v);
            }
            break;
        case 0x0C: case 0x0E: // SQSHLU ; SQSHL / UQSHL (immediate)
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(a, eb, k);
                const bool in_signed = opcode == 0x0C || !u;
                const i128 v = Val(x, bits, in_signed) << lshift;
                SetLane(r, eb, k, Sat(v, bits, opcode == 0x0E && !u, qc));
            }
            break;
        case 0x10: case 0x11: case 0x12: case 0x13: { // narrowing right shifts
            u8 tmp[8] = {};
            const bool rnd = opcode & 1;
            const unsigned n = NL(eb);
            for (unsigned k = 0; k < n; ++k) {
                const u64 x = GetLane(a, 2 * eb, k);
                // source signedness: SHRN/RSHRN unsigned (plain truncation); SQSHRUN/SQRSHRUN signed;
                // SQSHRN/SQRSHRN signed; UQSHRN/UQRSHRN unsigned
                const bool src_signed = opcode < 0x12 ? u : !u;
                i128 v = Val(x, 2 * bits, src_signed);
                if (rnd) v += static_cast<i128>(1) << (rshift - 1);
                v >>= rshift;
                u64 out;
                if (opcode < 0x12) out = u ? Sat(v, bits, false, qc) : static_cast<u64>(v) & Mask(bits);
                else out = Sat(v, bits, sg, qc);
                SetLane(tmp, eb, k, out);
            }
            if (q) { std::memcpy(r, d, 8); std::memcpy(r + 8, tmp, 8); } else std::memcpy(r, tmp, 8);
            break;
        }
        case 0x14: { // SSHLL / USHLL
            const u8* src = q ? a + 8 : a;
            const unsigned n = NL(eb);
            for (unsigned k = 0; k < n; ++k)
                SetLane(r, 2 * eb, k, static_cast<u64>(Val(GetLane(src, eb, k), bits, sg) << lshift) & Mask(2 * bits));
            break;
        }
        case 0x1C: case 0x1F: { // fixed-point SCVTF/UCVTF, FCVTZS/FCVTZU
            const bool dbl = immh >> 3;
            const Fmt f = half ? Fmt::Half : dbl ? Fmt::Double : Fmt::Single;
            const unsigned fb = half ? 2 : dbl ? 8 : 4, n = LN(fb), ib = fb * 8, fbits = 2 * ib - immhb;
            Ctx c;
            c.fpcr = s_.fpcr;
            for (unsigned k = 0; k < n; ++k) {
                const u64 x = GetLane(a, fb, k);
                SetLane(r, fb, k, opcode == 0x1C ? fp::FromFixed(f, x, fbits, u, ib, c.rmode(), c)
                                                  : fp::ToFixed(f, x, fbits, u, ib, fp::Rnd::Zero, c));
            }
            flags = c.flags;
            break;
        }
        default: return halt(Halt::Unsupported, i.name);
        }
        break;
    }
    case VClass::IndexedElem: {
        const unsigned opcode = (w >> 12) & 15;
        const unsigned hbit = (w >> 11) & 1, lbit = (w >> 21) & 1, mbit = (w >> 20) & 1;
        unsigned idx, mreg;
        if (size == 1 || half) { idx = (hbit << 2) | (lbit << 1) | mbit; mreg = (w >> 16) & 15; }
        else { idx = size == 3 ? hbit : (hbit << 1) | lbit; mreg = (mbit << 4) | ((w >> 16) & 15); }
        u8 e[16] = {};
        ReadVBytes(mreg, 16, e);
        if (opcode == 0x1 || opcode == 0x5 || opcode == 0x9) { // FMLA, FMLS, FMUL, FMULX
            const bool dbl = size == 3;
            const Fmt f = half ? Fmt::Half : dbl ? Fmt::Double : Fmt::Single;
            const unsigned eb = half ? 2 : dbl ? 8 : 4, lanes = LN(eb);
            const u64 m = GetLane(e, eb, idx);
            Ctx c;
            c.fpcr = s_.fpcr;
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(a, eb, k);
                u64 v;
                if (opcode == 0x9) v = u ? fp::MulX(f, x, m, c) : fp::Mul(f, x, m, c);
                else v = fp::MulAdd(f, GetLane(d, eb, k), opcode == 0x5 ? fp::Neg(f, x) : x, m, c);
                SetLane(r, eb, k, v);
            }
            flags = c.flags;
            break;
        }
        const unsigned eb = 1u << size, bits = eb * 8;
        const u64 m = GetLane(e, eb, idx);
        if (opcode == 0xE || (u && (opcode == 0xD || opcode == 0xF))) { // SDOT, UDOT ; SQRDMLAH, SQRDMLSH
            for (unsigned k = 0; k < LN(eb); ++k)
                SetLane(r, eb, k, opcode == 0xE ? Dot(GetLane(a, 4, k), m, GetLane(d, 4, k), u) : RoundingMulAcc(GetLane(d, eb, k), GetLane(a, eb, k), m, bits, opcode == 0xF, qc));
            break;
        }
        if (opcode == 0x0 || opcode == 0x4 || opcode == 0x8 || opcode == 0xC || opcode == 0xD) {
            const unsigned lanes = LN(eb);
            for (unsigned k = 0; k < lanes; ++k) {
                const u64 x = GetLane(a, eb, k);
                u64 v;
                if (opcode == 0xC || opcode == 0xD) v = DoublingMulHigh(x, m, bits, opcode == 0xD, qc);
                else {
                    const u64 p = x * m;
                    const u64 dd = GetLane(d, eb, k);
                    v = opcode == 0x8 ? p : opcode == 0x0 ? dd + p : dd - p;
                }
                SetLane(r, eb, k, v & Mask(bits));
            }
            break;
        }
        // long forms: SMLAL, SMLSL, SMULL, SQDMLAL, SQDMLSL, SQDMULL
        const u8* an = q ? a + 8 : a;
        const unsigned n = NL(eb), wb = 2 * bits;
        for (unsigned k = 0; k < n; ++k) {
            const bool sg = !u;
            const i128 x = Val(GetLane(an, eb, k), bits, sg), y = Val(m, bits, sg);
            const u64 dd = GetLane(d, 2 * eb, k);
            u64 v;
            if (opcode == 0x2) v = static_cast<u64>(Val(dd, wb, sg) + x * y);
            else if (opcode == 0x6) v = static_cast<u64>(Val(dd, wb, sg) - x * y);
            else if (opcode == 0xA) v = static_cast<u64>(x * y);
            else {
                bool s1 = false;
                const u64 prod = Sat(2 * x * y, wb, true, s1);
                if (s1) qc = true;
                if (opcode == 0xB) v = prod;
                else v = Sat(opcode == 0x3 ? SExt(dd, wb) + SExt(prod, wb) : SExt(dd, wb) - SExt(prod, wb), wb, true, qc);
            }
            SetLane(r, 2 * eb, k, v & Mask(wb));
        }
        break;
    }
    case VClass::ThreeExtra: {
        const unsigned opcode = (w >> 11) & 15, eb = 1u << size;
        for (unsigned k = 0; k < LN(eb); ++k) {
            const u64 x = GetLane(a, eb, k), y = GetLane(b, eb, k), acc = GetLane(d, eb, k);
            SetLane(r, eb, k, opcode == 2 ? Dot(x, y, acc, u) : RoundingMulAcc(acc, x, y, eb * 8, opcode == 1, qc));
        }
        break;
    }
    case VClass::TableLookup: {
        const unsigned len = (w >> 13) & 3;
        const bool tbx = (w >> 12) & 1;
        u8 tab[64];
        for (unsigned k = 0; k <= len; ++k) ReadVBytes((i.rn + k) & 31, 16, tab + 16 * k);
        const unsigned limit = 16 * (len + 1);
        for (unsigned k = 0; k < total; ++k) r[k] = b[k] < limit ? tab[b[k]] : (tbx ? d[k] : 0);
        break;
    }
    default:
        return halt(Halt::Unsupported, i.name);
    }
    if (write_dest) WriteVBytes(i.rd, r, 16);
    s_.fpsr |= (flags & kFpsrMask) | (qc ? kQC : 0u);
    s_.pc += 4;
    return HaltInfo{};
}

HaltInfo Interpreter::ExecVecLdSt(const Inst& i) {
    const u32 w = i.raw;
    const bool q = (w >> 30) & 1;
    const unsigned total = q ? 16 : 8, eb = 1u << i.size;
    const u64 base = ReadSP(i.rn);
    u8 buf[64] = {};
    unsigned nbytes;
    HaltInfo none;
    auto fault = [&](MemFault f, Access a) { return Fault(i, f, base, a); };
    if (!i.n) { // multiple structures
        const unsigned regs = i.opc, il = i.imms, lanes = total / eb;
        nbytes = regs * total;
        auto offset = [&](unsigned j, unsigned k) { return il == 1 ? j * total + k * eb : (k * il + j) * eb; };
        if (i.load) {
            if (const auto f = mem_.Read(base, buf, nbytes); f != MemFault::None) return fault(f, Access::Read);
            for (unsigned j = 0; j < regs; ++j) {
                u8 reg[16] = {};
                for (unsigned k = 0; k < lanes; ++k) std::memcpy(reg + k * eb, buf + offset(j, k), eb);
                WriteVBytes((i.rd + j) & 31, reg, 16);
            }
        } else {
            for (unsigned j = 0; j < regs; ++j) {
                u8 reg[16];
                ReadVBytes((i.rd + j) & 31, 16, reg);
                for (unsigned k = 0; k < lanes; ++k) std::memcpy(buf + offset(j, k), reg + k * eb, eb);
            }
            if (const auto f = mem_.Write(base, buf, nbytes); f != MemFault::None) return fault(f, Access::Write);
        }
    } else {
        const unsigned selem = i.opc;
        nbytes = selem * eb;
        if (i.load) {
            if (const auto f = mem_.Read(base, buf, nbytes); f != MemFault::None) return fault(f, Access::Read);
            for (unsigned j = 0; j < selem; ++j) {
                u8 reg[16] = {};
                const unsigned r = (i.rd + j) & 31;
                if (i.sub) {
                    for (unsigned k = 0; k < total / eb; ++k) std::memcpy(reg + k * eb, buf + j * eb, eb);
                } else {
                    ReadVBytes(r, 16, reg);
                    std::memcpy(reg + i.amount * eb, buf + j * eb, eb);
                }
                WriteVBytes(r, reg, 16);
            }
        } else {
            for (unsigned j = 0; j < selem; ++j) {
                u8 reg[16];
                ReadVBytes((i.rd + j) & 31, 16, reg);
                std::memcpy(buf + j * eb, reg + i.amount * eb, eb);
            }
            if (const auto f = mem_.Write(base, buf, nbytes); f != MemFault::None) return fault(f, Access::Write);
        }
    }
    if (i.index == Index::PostIndex) WriteSP(i.rn, base + (i.rm == 31 ? nbytes : ReadX(i.rm)), true);
    s_.pc += 4;
    return none;
}

} // namespace nexus::cpu
