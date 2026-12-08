// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Advanced SIMD (NEON) execution. Original NEXUS code written from the Arm Architecture
// Reference Manual's operation pseudocode. Covered so far: three-register same (integer and
// single/double FP), copy (DUP/INS/SMOV/UMOV), modified immediate, permute (ZIP/UZP/TRN), EXT.
// Anything the decoder accepts but this file does not implement yet halts as Unsupported.
#include "cpu/a64_interp.h"
#include "cpu/softfloat.h"
#include <cstring>

namespace nexus::cpu {
namespace {
using fp::Fmt;
using fp::Ctx;
typedef __int128 i128;
typedef unsigned __int128 u128;

constexpr u32 kQC = 1u << 27;

u64 GetLane(const u8* v, unsigned bytes, unsigned idx) {
    u64 r = 0;
    std::memcpy(&r, v + idx * bytes, bytes);
    return r;
}
void SetLane(u8* v, unsigned bytes, unsigned idx, u64 val) { std::memcpy(v + idx * bytes, &val, bytes); }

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
    const bool q = (w >> 30) & 1, u = (w >> 29) & 1;
    const unsigned size = (w >> 22) & 3;
    const unsigned total = q ? 16 : 8;
    u8 a[16] = {}, b[16] = {}, d[16] = {};
    bool qc = false;
    u32 flags = 0;
    ReadVBytes(i.rn, 16, a);
    ReadVBytes(i.rm, 16, b);
    ReadVBytes(i.rd, 16, d);
    if (!q && i.vclass != VClass::Copy) { std::memset(a + 8, 0, 8); std::memset(b + 8, 0, 8); }
    u8 r[16] = {};
    bool write_dest = true;

    switch (i.vclass) {
    case VClass::ThreeSame: {
        const unsigned opcode = (w >> 11) & 31;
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
            const Fmt f = sz ? Fmt::Double : Fmt::Single;
            const unsigned eb = sz ? 8 : 4, lanes = total / eb;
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
                case 27: if (!u) { ok = false; return 0; } return fp::Mul(f, x, y, c);
                case 28: { const u8 n = cmp(x, y, u); return boolmask(u ? (hi ? n == 2 : (n == 6 || n == 2)) : n == 6); }
                case 29: { const u8 n = cmp(fp::Abs(f, x), fp::Abs(f, y), true); return boolmask(hi ? n == 2 : (n == 6 || n == 2)); }
                case 30: return hi ? fp::Min(f, x, y, c) : fp::Max(f, x, y, c);
                case 31: if (u) return fp::Div(f, x, y, c); ok = false; return 0;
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
        const unsigned eb = 1u << size, bits = eb * 8, lanes = total / eb;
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
            const unsigned lanes = total / eb;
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
        const unsigned opcode = (w >> 12) & 7, eb = 1u << size, lanes = total / eb, part = opcode >> 2;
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
    default:
        return halt(Halt::Unsupported, i.name);
    }
    if (write_dest) WriteVBytes(i.rd, r, 16);
    s_.fpsr |= (flags & kFpsrMask) | (qc ? kQC : 0u);
    s_.pc += 4;
    return HaltInfo{};
}

} // namespace nexus::cpu
