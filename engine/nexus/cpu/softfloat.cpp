// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS floating-point core. Original NEXUS code: written from the Arm Architecture Reference
// Manual's floating-point pseudocode rules, in integer arithmetic only.
#include "cpu/softfloat.h"

#include <utility>

namespace nexus::cpu::fp {

namespace {

using u128 = unsigned __int128;
using i32 = std::int32_t;

struct Info {
    unsigned F;        // fraction bits
    unsigned E;        // exponent bits
    int bias;
    int emin;          // minimum normal exponent (unbiased)
    u64 maxfield;      // all-ones exponent field
};
Info Inf(Fmt f) {
    switch (f) {
    case Fmt::Half: return {10, 5, 15, -14, 31};
    case Fmt::Single: return {23, 8, 127, -126, 255};
    default: return {52, 11, 1023, -1022, 2047};
    }
}

// Unsigned 128-bit division by restoring shift-and-subtract. Written out because the compiler's 128-bit
// division calls a runtime helper (__udivti3/__umodti3) that the Windows engine toolchain (clang-cl
// with the MSVC runtime) does not provide. d != 0.
u128 DivMod(u128 n, u128 d, u128& rem) {
    u128 q = 0, r = 0;
    for (int i = 127; i >= 0; --i) {
        const bool top = (r >> 127) != 0;
        r = (r << 1) | ((n >> i) & 1);
        if (top || r >= d) {
            r -= d;
            q |= u128{1} << i;
        }
    }
    rem = r;
    return q;
}

int Msb(u128 v) { // index of the highest set bit; v != 0
    const u64 hi = static_cast<u64>(v >> 64);
    return hi ? 127 - __builtin_clzll(hi) : 63 - __builtin_clzll(static_cast<u64>(v));
}

// ---- 256-bit unsigned helper for exact addition with alignment ----
struct U256 {
    u128 lo = 0, hi = 0;
    bool zero() const { return !lo && !hi; }
};
U256 Shl(U256 v, unsigned n) {
    if (n == 0) return v;
    if (n >= 256) return {};
    if (n >= 128) return {0, v.lo << (n - 128)};
    return {v.lo << n, (v.hi << n) | (v.lo >> (128 - n))};
}
U256 Shr(U256 v, unsigned n, bool& sticky) {
    if (n == 0) return v;
    if (n >= 256) { sticky = sticky || !v.zero(); return {}; }
    if (n >= 128) {
        const unsigned s = n - 128;
        sticky = sticky || v.lo != 0 || (s && (v.hi & ((u128{1} << s) - 1)));
        return {s ? v.hi >> s : v.hi, 0};
    }
    sticky = sticky || (v.lo & ((u128{1} << n) - 1)) != 0;
    return {(v.lo >> n) | (v.hi << (128 - n)), v.hi >> n};
}
U256 Add(U256 a, U256 b) {
    U256 r{a.lo + b.lo, a.hi + b.hi};
    if (r.lo < a.lo) ++r.hi;
    return r;
}
U256 Sub(U256 a, U256 b) { // a >= b
    U256 r{a.lo - b.lo, a.hi - b.hi};
    if (a.lo < b.lo) --r.hi;
    return r;
}
int Cmp(const U256& a, const U256& b) {
    if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
    if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
    return 0;
}
int Msb(const U256& v) { return v.hi ? 128 + Msb(v.hi) : Msb(v.lo); }

// ---- unpacked operands ----
enum class K : u8 { Zero, Fin, Inf, QNaN, SNaN };
struct Un {
    K k = K::Zero;
    bool sign = false;
    i32 e = 0;      // value = m * 2^e for finite non-zero
    u128 m = 0;     // normalised: bit 63 set, bits above clear
};

Un Unpack(Fmt f, u64 bits, Ctx& c, bool conversion = false) {
    const Info fi = Inf(f);
    Un u;
    u.sign = (bits >> (fi.F + fi.E)) & 1;
    const u64 frac = bits & ((u64{1} << fi.F) - 1);
    const u64 ex = (bits >> fi.F) & ((u64{1} << fi.E) - 1);
    const bool ahp = conversion && f == Fmt::Half && c.ahp();
    u64 m;
    i32 e;
    if (ex == fi.maxfield && !ahp) {
        if (frac == 0) u.k = K::Inf;
        else u.k = (frac >> (fi.F - 1)) & 1 ? K::QNaN : K::SNaN;
        return u;
    }
    if (ex == 0) {
        if (frac == 0) { u.k = K::Zero; return u; }
        if (c.fz(f)) { if (f != Fmt::Half) c.flags |= kIDC; u.k = K::Zero; return u; }
        m = frac;
        e = fi.emin - static_cast<int>(fi.F);
    } else {
        m = frac | (u64{1} << fi.F);
        e = static_cast<int>(ex) - fi.bias - static_cast<int>(fi.F);
    }
    const int sh = 63 - Msb(m);
    u.k = K::Fin;
    u.m = static_cast<u128>(m) << sh;
    u.e = e - sh;
    return u;
}

u64 Pack(Fmt f, bool sign, u64 expfield, u64 frac) {
    const Info fi = Inf(f);
    return (u64{sign} << (fi.F + fi.E)) | (expfield << fi.F) | frac;
}
u64 Zero(Fmt f, bool sign) { return Pack(f, sign, 0, 0); }
u64 Infinity(Fmt f, bool sign) { return Pack(f, sign, Inf(f).maxfield, 0); }
u64 MaxNormal(Fmt f, bool sign) { return Pack(f, sign, Inf(f).maxfield - 1, (u64{1} << Inf(f).F) - 1); }
u64 QuietBit(Fmt f) { return u64{1} << (Inf(f).F - 1); }

// FPRound: m * 2^e (+ a sticky fraction) to the destination format. m != 0.
u64 RoundPack(Fmt f, bool sign, u128 m, i32 e, bool sticky, Rnd rm, Ctx& c, bool ahp = false) {
    const Info fi = Inf(f);
    const int exp = Msb(m) + e; // the value lies in [2^exp, 2^(exp+1))
    if (exp < fi.emin && c.fz(f)) { // flush to zero before rounding: only Underflow is signalled
        c.flags |= kUFC;
        return Zero(f, sign);
    }
    int biased = exp - fi.emin + 1;
    if (biased < 0) biased = 0;
    const int eff = biased == 0 ? fi.emin : exp;
    const int shift = (eff - static_cast<int>(fi.F)) - e; // low bits of m below the destination LSB
    u128 im; // integer mantissa
    enum { Zero0, Below, Half, Above } err;
    if (shift <= 0) {
        im = m << (-shift);
        err = sticky ? Below : Zero0;
    } else if (shift > 128) {
        im = 0;
        err = Below;
    } else if (shift == 128) {
        im = 0;
        const u128 half = u128{1} << 127;
        err = m > half ? Above : m == half ? (sticky ? Above : Half) : Below;
    } else {
        im = m >> shift;
        const u128 rem = m & ((u128{1} << shift) - 1);
        const u128 half = u128{1} << (shift - 1);
        if (rem > half) err = Above;
        else if (rem == half) err = sticky ? Above : Half;
        else err = (rem != 0 || sticky) ? Below : Zero0;
    }
    const bool inexact = err != Zero0;
    bool up = false, to_inf = false;
    switch (rm) {
    case Rnd::Nearest: case Rnd::TieAway:
        up = err == Above || (err == Half && (rm == Rnd::TieAway || (im & 1)));
        to_inf = true;
        break;
    case Rnd::PlusInf: up = inexact && !sign; to_inf = !sign; break;
    case Rnd::MinusInf: up = inexact && sign; to_inf = sign; break;
    case Rnd::Zero: break;
    case Rnd::Odd: if (inexact) im |= 1; break;
    }
    if (biased == 0 && inexact) c.flags |= kUFC; // tininess before rounding, only if inexact
    if (up) {
        ++im;
        if (im == (u128{1} << fi.F)) biased = 1;   // a subnormal rounded up to the minimum normal
        else if (im == (u128{1} << (fi.F + 1))) { ++biased; im >>= 1; }
    }
    u64 result;
    bool inexact_out = inexact;
    const u64 frac = static_cast<u64>(im) & ((u64{1} << fi.F) - 1);
    if (ahp && f == Fmt::Half) {
        if (biased >= 32) { // alternative half precision has no infinities: saturate
            result = Pack(f, sign, 31, (u64{1} << 10) - 1);
            c.flags |= kIOC;
            inexact_out = false;
        } else {
            result = Pack(f, sign, static_cast<u64>(biased), frac);
        }
    } else if (static_cast<u64>(biased) >= fi.maxfield) {
        result = to_inf ? Infinity(f, sign) : MaxNormal(f, sign);
        c.flags |= kOFC;
        inexact_out = true;
    } else {
        result = Pack(f, sign, static_cast<u64>(biased), frac);
    }
    if (inexact_out) c.flags |= kIXC;
    return result;
}

u64 ProcessNaN(Fmt f, K k, u64 bits, Ctx& c) {
    if (k == K::SNaN) c.flags |= kIOC;
    return c.dn() ? DefaultNaN(f) : (bits | QuietBit(f));
}
bool IsNaN(K k) { return k == K::QNaN || k == K::SNaN; }

// two-operand NaN propagation: a signalling NaN beats a quiet one, first operand beats second
bool Nans(Fmt f, const Un& a, u64 ra, const Un& b, u64 rb, Ctx& c, u64& out) {
    if (a.k == K::SNaN) { out = ProcessNaN(f, a.k, ra, c); return true; }
    if (b.k == K::SNaN) { out = ProcessNaN(f, b.k, rb, c); return true; }
    if (a.k == K::QNaN) { out = ProcessNaN(f, a.k, ra, c); return true; }
    if (b.k == K::QNaN) { out = ProcessNaN(f, b.k, rb, c); return true; }
    return false;
}
bool Nans3(Fmt f, const Un& a, u64 ra, const Un& b, u64 rb, const Un& d, u64 rd, Ctx& c, u64& out) {
    const Un* u[3] = {&a, &b, &d};
    const u64 r[3] = {ra, rb, rd};
    for (int i = 0; i < 3; ++i) if (u[i]->k == K::SNaN) { out = ProcessNaN(f, u[i]->k, r[i], c); return true; }
    for (int i = 0; i < 3; ++i) if (u[i]->k == K::QNaN) { out = ProcessNaN(f, u[i]->k, r[i], c); return true; }
    return false;
}

// a + b of two exact values (each non-zero, any msb); result sign/magnitude/exponent/sticky
struct Exact {
    bool zero = false;
    bool sign = false;
    u128 m = 0;
    i32 e = 0;
    bool sticky = false;
};
Exact AddExact(bool s1, u128 m1, i32 e1, bool s2, u128 m2, i32 e2) {
    const int x1 = Msb(m1) + e1, x2 = Msb(m2) + e2;
    if (x2 > x1) { std::swap(s1, s2); std::swap(m1, m2); std::swap(e1, e2); }
    // place the larger operand with its msb at bit 200 of a 256-bit window
    const int sa = 200 - Msb(m1);
    const i32 ea = e1 - sa;
    U256 A = Shl(U256{m1, 0}, static_cast<unsigned>(sa));
    U256 B{m2, 0};
    bool sticky = false;
    const int d = e2 - ea;
    if (d >= 0) B = Shl(B, static_cast<unsigned>(d)); else B = Shr(B, static_cast<unsigned>(-d), sticky);
    Exact r;
    U256 R;
    if (s1 == s2) {
        R = Add(A, B); r.sign = s1;
    } else {
        const int cmp = Cmp(A, B);
        if (cmp == 0 && !sticky) { r.zero = true; return r; }
        if (cmp >= 0) { R = Sub(A, B); r.sign = s1; }
        else { R = Sub(B, A); r.sign = s2; }
        // B's discarded bits make the true subtrahend slightly larger than B: the exact result is
        // R minus a fraction of a unit, i.e. (R - 1) plus a sticky fraction
        if (sticky) R = Sub(R, U256{1, 0});
    }
    const int p = Msb(R);
    if (p > 126) {
        const unsigned sh = static_cast<unsigned>(p - 126);
        R = Shr(R, sh, sticky);
        r.e = ea + static_cast<i32>(sh);
    } else {
        r.e = ea;
    }
    r.m = R.lo;
    r.sticky = sticky;
    return r;
}

u128 ISqrt(u128 v, bool& inexact) {
    u128 res = 0, bit = u128{1} << 126;
    u128 x = v;
    while (bit > x) bit >>= 2;
    while (bit) {
        if (x >= res + bit) { x -= res + bit; res = (res >> 1) + bit; }
        else res >>= 1;
        bit >>= 2;
    }
    inexact = x != 0;
    return res;
}

// value comparison for non-NaN operands: -1, 0, 1
int CmpVal(const Un& a, const Un& b) {
    auto neg = [](const Un& u) { return u.k != K::Zero && u.sign; };
    const bool na = neg(a), nb = neg(b);
    if (a.k == K::Zero && b.k == K::Zero) return 0;
    if (na != nb) return na ? -1 : 1;
    int mag; // compare |a| with |b|
    if (a.k == K::Zero) mag = -1;
    else if (b.k == K::Zero) mag = 1;
    else if (a.k == K::Inf || b.k == K::Inf) mag = a.k == b.k ? 0 : (a.k == K::Inf ? 1 : -1);
    else if (a.e != b.e) mag = a.e < b.e ? -1 : 1;
    else mag = a.m < b.m ? -1 : a.m > b.m ? 1 : 0;
    return na ? -mag : mag;
}

// Round |value| = m * 2^e2 to an integer according to `mode`. Returns false if the integer would not
// fit comfortably in 120 bits (then it is certainly out of range of any 64-bit result).
bool IntRound(u128 m, int e2, bool sign, Rnd mode, u128& q, bool& inexact) {
    if (e2 >= 0) {
        if (Msb(m) + e2 > 120) return false;
        q = m << e2; inexact = false;
        return true;
    }
    const int sh = -e2;
    enum { Zero0, Below, Half, Above } err;
    if (sh >= 128) {
        q = 0;
        err = Below;
    } else {
        q = m >> sh;
        const u128 rem = m & ((u128{1} << sh) - 1);
        const u128 half = u128{1} << (sh - 1);
        err = rem > half ? Above : rem == half ? Half : rem != 0 ? Below : Zero0;
    }
    inexact = err != Zero0;
    bool up = false;
    switch (mode) {
    case Rnd::Nearest: up = err == Above || (err == Half && (q & 1)); break;
    case Rnd::TieAway: up = err == Above || err == Half; break;
    case Rnd::PlusInf: up = inexact && !sign; break;
    case Rnd::MinusInf: up = inexact && sign; break;
    case Rnd::Zero: case Rnd::Odd: break;
    }
    if (up) ++q;
    return true;
}

} // namespace

u64 DefaultNaN(Fmt f) { return Pack(f, false, Inf(f).maxfield, QuietBit(f)); }
u64 Abs(Fmt f, u64 v) { return v & ~(u64{1} << (TotalBits(f) - 1)); }
u64 Neg(Fmt f, u64 v) { return v ^ (u64{1} << (TotalBits(f) - 1)); }

static u64 AddSub(Fmt f, u64 a, u64 b, bool sub, Ctx& c) {
    Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    u64 out;
    if (Nans(f, x, a, y, b, c, out)) return out;
    if (sub) y.sign = !y.sign;
    const bool xi = x.k == K::Inf, yi = y.k == K::Inf, xz = x.k == K::Zero, yz = y.k == K::Zero;
    if (xi && yi && x.sign != y.sign) { c.flags |= kIOC; return DefaultNaN(f); }
    if ((xi && !x.sign) || (yi && !y.sign)) return Infinity(f, false);
    if ((xi && x.sign) || (yi && y.sign)) return Infinity(f, true);
    if (xz && yz) return Zero(f, x.sign == y.sign ? x.sign : c.rmode() == Rnd::MinusInf);
    if (xz) return RoundPack(f, y.sign, y.m, y.e, false, c.rmode(), c);
    if (yz) return RoundPack(f, x.sign, x.m, x.e, false, c.rmode(), c);
    const Exact r = AddExact(x.sign, x.m, x.e, y.sign, y.m, y.e);
    if (r.zero) return Zero(f, c.rmode() == Rnd::MinusInf);
    return RoundPack(f, r.sign, r.m, r.e, r.sticky, c.rmode(), c);
}
u64 Add(Fmt f, u64 a, u64 b, Ctx& c) { return AddSub(f, a, b, false, c); }
u64 Sub(Fmt f, u64 a, u64 b, Ctx& c) { return AddSub(f, a, b, true, c); }

u64 Mul(Fmt f, u64 a, u64 b, Ctx& c) {
    const Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    u64 out;
    if (Nans(f, x, a, y, b, c, out)) return out;
    const bool xi = x.k == K::Inf, yi = y.k == K::Inf, xz = x.k == K::Zero, yz = y.k == K::Zero;
    const bool sign = x.sign != y.sign;
    if ((xi && yz) || (xz && yi)) { c.flags |= kIOC; return DefaultNaN(f); }
    if (xi || yi) return Infinity(f, sign);
    if (xz || yz) return Zero(f, sign);
    return RoundPack(f, sign, x.m * y.m, x.e + y.e, false, c.rmode(), c);
}

// FMULX: like FMUL, except that infinity * zero gives +/-2.0 and raises nothing.
u64 MulX(Fmt f, u64 a, u64 b, Ctx& c) {
    const Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    u64 out;
    if (Nans(f, x, a, y, b, c, out)) return out;
    const bool xi = x.k == K::Inf, yi = y.k == K::Inf, xz = x.k == K::Zero, yz = y.k == K::Zero;
    const bool sign = x.sign != y.sign;
    if ((xi && yz) || (xz && yi)) {
        const unsigned fb = FracBits(f), eb = ExpBits(f);
        const u64 bias = (u64{1} << (eb - 1)) - 1;
        return (u64{sign} << (fb + eb)) | ((bias + 1) << fb); // 2.0
    }
    if (xi || yi) return Infinity(f, sign);
    if (xz || yz) return Zero(f, sign);
    return RoundPack(f, sign, x.m * y.m, x.e + y.e, false, c.rmode(), c);
}

u64 Div(Fmt f, u64 a, u64 b, Ctx& c) {
    const Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    u64 out;
    if (Nans(f, x, a, y, b, c, out)) return out;
    const bool xi = x.k == K::Inf, yi = y.k == K::Inf, xz = x.k == K::Zero, yz = y.k == K::Zero;
    const bool sign = x.sign != y.sign;
    if ((xi && yi) || (xz && yz)) { c.flags |= kIOC; return DefaultNaN(f); }
    if (xi || yz) {
        if (!xi) c.flags |= kDZC;
        return Infinity(f, sign);
    }
    if (xz || yi) return Zero(f, sign);
    constexpr int S = 62;
    const u128 num = x.m << S;
    u128 r = 0;
    const u128 q = DivMod(num, y.m, r);
    return RoundPack(f, sign, q, x.e - y.e - S, r != 0, c.rmode(), c);
}

u64 MulAdd(Fmt f, u64 addend, u64 a, u64 b, Ctx& c) {
    const Un A = Unpack(f, addend, c), x = Unpack(f, a, c), y = Unpack(f, b, c);
    const bool xi = x.k == K::Inf, yi = y.k == K::Inf, xz = x.k == K::Zero, yz = y.k == K::Zero;
    const bool bad_product = (xi && yz) || (xz && yi);
    u64 out;
    if (A.k == K::QNaN && bad_product) { c.flags |= kIOC; return DefaultNaN(f); }
    if (Nans3(f, A, addend, x, a, y, b, c, out)) return out;
    const bool Ai = A.k == K::Inf, Az = A.k == K::Zero;
    const bool sp = x.sign != y.sign;
    const bool Pi = xi || yi, Pz = xz || yz;
    if (bad_product || (Ai && Pi && A.sign != sp)) { c.flags |= kIOC; return DefaultNaN(f); }
    if ((Ai && !A.sign) || (Pi && !sp)) return Infinity(f, false);
    if ((Ai && A.sign) || (Pi && sp)) return Infinity(f, true);
    if (Az && Pz && A.sign == sp) return Zero(f, A.sign);
    if (Pz) { // zero product: the result is the addend (non-zero here, or opposite-signed zeros)
        if (Az) return Zero(f, c.rmode() == Rnd::MinusInf);
        return RoundPack(f, A.sign, A.m, A.e, false, c.rmode(), c);
    }
    const u128 pm = x.m * y.m;
    const i32 pe = x.e + y.e;
    if (Az) return RoundPack(f, sp, pm, pe, false, c.rmode(), c);
    const Exact r = AddExact(A.sign, A.m, A.e, sp, pm, pe);
    if (r.zero) return Zero(f, c.rmode() == Rnd::MinusInf);
    return RoundPack(f, r.sign, r.m, r.e, r.sticky, c.rmode(), c);
}

u64 Sqrt(Fmt f, u64 a, Ctx& c) {
    const Un x = Unpack(f, a, c);
    if (IsNaN(x.k)) return ProcessNaN(f, x.k, a, c);
    if (x.k == K::Zero) return Zero(f, x.sign);
    if (x.k == K::Inf && !x.sign) return Infinity(f, false);
    if (x.sign) { c.flags |= kIOC; return DefaultNaN(f); }
    u128 m = x.m;
    i32 e = x.e;
    if (e & 1) { m <<= 1; --e; }
    bool inexact;
    const u128 root = ISqrt(m << 60, inexact);
    return RoundPack(f, false, root, (e - 60) / 2, inexact, c.rmode(), c);
}

u8 Compare(Fmt f, u64 a, u64 b, bool signalling, Ctx& c) {
    const Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    if (IsNaN(x.k) || IsNaN(y.k)) {
        if (x.k == K::SNaN || y.k == K::SNaN || signalling) c.flags |= kIOC;
        return 0b0011;
    }
    const int r = CmpVal(x, y);
    return r == 0 ? 0b0110 : r < 0 ? 0b1000 : 0b0010;
}

static u64 MaxMin(Fmt f, u64 a, u64 b, bool is_max, Ctx& c) {
    const Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    u64 out;
    if (Nans(f, x, a, y, b, c, out)) return out;
    const int r = CmpVal(x, y);
    const Un& sel = is_max ? (r > 0 ? x : y) : (r < 0 ? x : y);
    if (sel.k == K::Inf) return Infinity(f, sel.sign);
    if (sel.k == K::Zero) return Zero(f, is_max ? (x.sign && y.sign) : (x.sign || y.sign));
    return RoundPack(f, sel.sign, sel.m, sel.e, false, c.rmode(), c);
}
u64 Max(Fmt f, u64 a, u64 b, Ctx& c) { return MaxMin(f, a, b, true, c); }
u64 Min(Fmt f, u64 a, u64 b, Ctx& c) { return MaxMin(f, a, b, false, c); }

static u64 MaxMinNum(Fmt f, u64 a, u64 b, bool is_max, Ctx& c) {
    Ctx probe{c.fpcr, 0}; // classification only: no flags
    const Un x = Unpack(f, a, probe), y = Unpack(f, b, probe);
    const u64 repl = Infinity(f, is_max); // a quiet NaN is replaced by -inf for max, +inf for min
    if (x.k == K::QNaN && y.k != K::QNaN) a = repl;
    else if (y.k == K::QNaN && x.k != K::QNaN) b = repl;
    return MaxMin(f, a, b, is_max, c);
}
u64 MaxNum(Fmt f, u64 a, u64 b, Ctx& c) { return MaxMinNum(f, a, b, true, c); }
u64 MinNum(Fmt f, u64 a, u64 b, Ctx& c) { return MaxMinNum(f, a, b, false, c); }

u64 RoundInt(Fmt f, u64 a, Rnd mode, bool exact, Ctx& c) {
    const Un x = Unpack(f, a, c);
    if (IsNaN(x.k)) return ProcessNaN(f, x.k, a, c);
    if (x.k == K::Inf) return Infinity(f, x.sign);
    if (x.k == K::Zero) return Zero(f, x.sign);
    u128 q;
    bool inexact;
    if (!IntRound(x.m, x.e, x.sign, mode, q, inexact)) return a; // already integral
    u64 r;
    if (q == 0) r = Zero(f, x.sign);
    else {
        Ctx quiet{c.fpcr & ~(kFZ | kFZ16), 0}; // the result is exact; no flush, no flags
        r = RoundPack(f, x.sign, q, 0, false, Rnd::Zero, quiet);
    }
    if (exact && inexact) c.flags |= kIXC;
    return r;
}

u64 ConvertMode(Fmt from, Fmt to, u64 a, Ctx& outer, Rnd mode) {
    // conversions take and give half-precision denormals whatever FPCR.FZ16 is (FPUnpackCV, FPRoundCV)
    struct Local : Ctx { Ctx& o; explicit Local(Ctx& x) : Ctx{x.fpcr & ~kFZ16, 0}, o(x) {} ~Local() { o.flags |= flags; } } c(outer);
    const Un x = Unpack(from, a, c, true);
    const bool to_ahp = to == Fmt::Half && c.ahp();
    const Info fs = Inf(from), fd = Inf(to);
    switch (x.k) {
    case K::QNaN: case K::SNaN: {
        if (x.k == K::SNaN) c.flags |= kIOC;
        if (to_ahp) { c.flags |= kIOC; return Zero(to, x.sign); } // FPConvert: FPZero(sign), sign kept
        if (c.dn()) return DefaultNaN(to);
        u64 frac = (a & ((u64{1} << fs.F) - 1)) | (u64{1} << (fs.F - 1));
        frac = fd.F >= fs.F ? frac << (fd.F - fs.F) : frac >> (fs.F - fd.F);
        return Pack(to, x.sign, fd.maxfield, frac);
    }
    case K::Inf:
        if (to_ahp) { c.flags |= kIOC; return Pack(to, x.sign, 31, (u64{1} << 10) - 1); }
        return Infinity(to, x.sign);
    case K::Zero: return Zero(to, x.sign);
    default: return RoundPack(to, x.sign, x.m, x.e, false, mode, c, to_ahp);
    }
}

u64 Convert(Fmt from, Fmt to, u64 a, Ctx& c) { return ConvertMode(from, to, a, c, c.rmode()); }
u64 ConvertOdd(Fmt from, Fmt to, u64 a, Ctx& c) { return ConvertMode(from, to, a, c, Rnd::Odd); }

u64 ToFixed(Fmt f, u64 a, unsigned fbits, bool is_unsigned, unsigned intbits, Rnd mode, Ctx& c) {
    const Un x = Unpack(f, a, c);
    const u64 mask = intbits == 64 ? ~u64{0} : (u64{1} << intbits) - 1;
    const u64 umax = mask;
    const u64 smax = mask >> 1;          // 2^(n-1) - 1
    const u64 smin_mag = smax + 1;       // 2^(n-1)
    auto saturate = [&](bool neg) -> u64 {
        c.flags |= kIOC;
        if (is_unsigned) return neg ? 0 : umax;
        return neg ? (u64{0} - smin_mag) & mask : smax;
    };
    if (IsNaN(x.k)) { c.flags |= kIOC; return 0; }
    if (x.k == K::Inf) return saturate(x.sign);
    if (x.k == K::Zero) return 0;
    u128 q;
    bool inexact;
    if (!IntRound(x.m, x.e + static_cast<int>(fbits), x.sign, mode, q, inexact)) return saturate(x.sign);
    u64 result;
    if (is_unsigned) {
        if (x.sign) {
            if (q != 0) return saturate(true);
            result = 0;
        } else {
            if (q > umax) return saturate(false);
            result = static_cast<u64>(q);
        }
    } else if (x.sign) {
        if (q > smin_mag) return saturate(true);
        result = (u64{0} - static_cast<u64>(q)) & mask;
    } else {
        if (q > smax) return saturate(false);
        result = static_cast<u64>(q);
    }
    if (inexact) c.flags |= kIXC;
    return result;
}

u64 FromFixed(Fmt f, u64 raw, unsigned fbits, bool is_unsigned, unsigned intbits, Rnd mode, Ctx& c) {
    const u64 mask = intbits == 64 ? ~u64{0} : (u64{1} << intbits) - 1;
    raw &= mask;
    bool sign = false;
    u64 mag = raw;
    if (!is_unsigned && ((raw >> (intbits - 1)) & 1)) {
        sign = true;
        mag = (u64{0} - raw) & mask;
    }
    if (mag == 0) return Zero(f, false);
    return RoundPack(f, sign, mag, -static_cast<i32>(fbits), false, mode, c);
}

// ---- reciprocal and reciprocal square root: steps and estimates (single and double precision) ----
namespace {
u64 TwoOf(Fmt f) { return Pack(f, false, Inf(f).bias + 1, 0); }
u64 OnePointFiveOf(Fmt f) { return Pack(f, false, Inf(f).bias - 1 + 1, u64{1} << (Inf(f).F - 1)); }

unsigned RecipEstimateTable(unsigned a) { // a in 256..511 -> 256..511
    a = a * 2 + 1;
    const unsigned b = (1u << 19) / a;
    return (b + 1) / 2;
}
unsigned RecipSqrtEstimateTable(unsigned a) { // a in 128..511 -> 256..511
    if (a < 256) a = a * 2 + 1;
    else { a = (a >> 1) << 1; a = (a + 1) * 2; }
    u64 b = 512;
    while (static_cast<u64>(a) * (b + 1) * (b + 1) < (u64{1} << 28)) ++b;
    return static_cast<unsigned>((b + 1) / 2);
}
} // namespace

u64 RecipStep(Fmt f, u64 a, u64 b, Ctx& c) {
    a = Neg(f, a);
    const Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    u64 out;
    if (Nans(f, x, a, y, b, c, out)) return out;
    const bool xi = x.k == K::Inf, yi = y.k == K::Inf, xz = x.k == K::Zero, yz = y.k == K::Zero;
    if ((xi && yz) || (xz && yi)) return TwoOf(f);
    if (xi || yi) return Infinity(f, x.sign != y.sign);
    return MulAdd(f, TwoOf(f), a, b, c);
}

u64 RSqrtStep(Fmt f, u64 a, u64 b, Ctx& c) {
    a = Neg(f, a);
    const Un x = Unpack(f, a, c), y = Unpack(f, b, c);
    u64 out;
    if (Nans(f, x, a, y, b, c, out)) return out;
    const bool xi = x.k == K::Inf, yi = y.k == K::Inf, xz = x.k == K::Zero, yz = y.k == K::Zero;
    if ((xi && yz) || (xz && yi)) return OnePointFiveOf(f);
    if (xi || yi) return Infinity(f, x.sign != y.sign);
    // (3 + a*b) / 2 == 1.5 + a * (b / 2), rounded once. Halve whichever operand is a normal number
    // with room to spare (exact). If neither is, a*b is below 2^-200 and cannot change the result
    // beyond the rounding of 1.5 itself, so the plain product is used.
    const Info fi = Inf(f);
    const u64 onep5 = OnePointFiveOf(f);
    const u64 one_exp = u64{1} << fi.F;
    auto halvable = [&](u64 v) { const u64 e = (v >> fi.F) & fi.maxfield; return e > 1 && e < fi.maxfield; };
    if (halvable(b)) return MulAdd(f, onep5, a, b - one_exp, c);
    if (halvable(a)) return MulAdd(f, onep5, a - one_exp, b, c);
    return MulAdd(f, onep5, a, b, c);
}

u64 RecipExponent(Fmt f, u64 a, Ctx& c) {
    const Info fi = Inf(f);
    const Un x = Unpack(f, a, c); // for its side effects: IDC when a denormal is flushed
    if (x.k == K::QNaN || x.k == K::SNaN) return ProcessNaN(f, x.k, a, c);
    const u64 sign = (a >> (fi.F + fi.E)) & 1;
    const u64 exp = (a >> fi.F) & fi.maxfield; // the raw exponent field, as the pseudocode reads it
    const u64 out_exp = exp == 0 ? fi.maxfield - 1 : (~exp & fi.maxfield);
    return (sign << (fi.F + fi.E)) | (out_exp << fi.F);
}

u64 RecipEstimate(Fmt f, u64 op, Ctx& c) {
    const Un x = Unpack(f, op, c);
    const Info fi = Inf(f);
    const bool sign = (op >> (fi.F + fi.E)) & 1;
    if (IsNaN(x.k)) return ProcessNaN(f, x.k, op, c);
    if (x.k == K::Inf) return Zero(f, sign);
    if (x.k == K::Zero) { c.flags |= kDZC; return Infinity(f, sign); }
    const int uexp = x.e + 63; // floor(log2 |value|)
    const int half_range = 1 << (fi.E - 1);
    if (uexp < -half_range) {
        bool to_inf;
        switch (c.rmode()) {
        case Rnd::Nearest: to_inf = true; break;
        case Rnd::PlusInf: to_inf = !sign; break;
        case Rnd::MinusInf: to_inf = sign; break;
        default: to_inf = false;
        }
        c.flags |= kOFC | kIXC;
        return to_inf ? Infinity(f, sign) : MaxNormal(f, sign);
    }
    if (c.fz(f) && uexp >= half_range - 2) { c.flags |= kUFC; return Zero(f, sign); }
    i64 exp = (op >> fi.F) & fi.maxfield;
    u64 frac = (op & ((u64{1} << fi.F) - 1)) << (52 - fi.F);
    const u64 m52 = (u64{1} << 52) - 1;
    if (exp == 0) {
        if (!((frac >> 51) & 1)) { exp = -1; frac = (frac << 2) & m52; }
        else frac = (frac << 1) & m52;
    }
    const unsigned scaled = 256 | static_cast<unsigned>((frac >> 44) & 0xFF);
    i64 result_exp = 2 * static_cast<i64>(fi.bias) - 1 - exp;
    const unsigned est = RecipEstimateTable(scaled);
    u64 rf = static_cast<u64>(est & 0xFF) << 44;
    if (result_exp == 0) rf = (u64{1} << 51) | (rf >> 1);
    else if (result_exp == -1) { rf = (u64{1} << 50) | (rf >> 2); result_exp = 0; }
    return Pack(f, sign, static_cast<u64>(result_exp), rf >> (52 - fi.F));
}

u64 RSqrtEstimate(Fmt f, u64 op, Ctx& c) {
    const Un x = Unpack(f, op, c);
    const Info fi = Inf(f);
    const bool sign = (op >> (fi.F + fi.E)) & 1;
    if (IsNaN(x.k)) return ProcessNaN(f, x.k, op, c);
    if (x.k == K::Zero) { c.flags |= kDZC; return Infinity(f, sign); }
    if (sign) { c.flags |= kIOC; return DefaultNaN(f); }
    if (x.k == K::Inf) return Zero(f, false);
    i64 exp = (op >> fi.F) & fi.maxfield;
    u64 frac = (op & ((u64{1} << fi.F) - 1)) << (52 - fi.F);
    const u64 m52 = (u64{1} << 52) - 1;
    if (exp == 0) {
        while (!((frac >> 51) & 1)) { frac = (frac << 1) & m52; --exp; }
        frac = (frac << 1) & m52;
    }
    unsigned scaled;
    if (!(exp & 1)) scaled = 256 | static_cast<unsigned>((frac >> 44) & 0xFF);
    else scaled = 128 | static_cast<unsigned>((frac >> 45) & 0x7F);
    const i64 result_exp = (3 * static_cast<i64>(fi.bias) - 1 - exp) / 2; // (380 - exp) / 2 for single
    const unsigned est = RecipSqrtEstimateTable(scaled);
    return Pack(f, false, static_cast<u64>(result_exp), static_cast<u64>(est & 0xFF) << (fi.F - 8));
}

// URECPE / URSQRTE on one 32-bit element
u32 URecipEstimate(u32 v) { return (v >> 31) ? (RecipEstimateTable(v >> 23) & 0x1FF) << 23 : 0xFFFFFFFFu; }
u32 URSqrtEstimate(u32 v) { return (v >> 30) ? (RecipSqrtEstimateTable(v >> 23) & 0x1FF) << 23 : 0xFFFFFFFFu; }

} // namespace nexus::cpu::fp
