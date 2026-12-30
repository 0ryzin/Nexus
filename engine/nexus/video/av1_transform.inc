// SPDX-License-Identifier: GPL-3.0-or-later
// Included by av1_dsp.inc inside a namespace of its own, for four numbers at a time (AV1_LANES) and for eight where the
// processor has them. The steps are those of the specification's section 7.13.
typedef i32 V __attribute__((vector_size(4 * AV1_LANES)));
AV1_IN V Set(i32 v) { return V{} + v; }
AV1_IN V Min(V a, V b) { const V m = a < b; return (a & m) | (b & ~m); }
AV1_IN V Max(V a, V b) { const V m = a > b; return (a & m) | (b & ~m); }
typedef u32 U __attribute__((vector_size(4 * AV1_LANES))); // (a damaged film's numbers can be too large: they turn over then)
AV1_IN V Mul(V a, i32 k) { return V(U(a) * U(Set(k))); }
AV1_IN V Plus(V a, V b) { return V(U(a) + U(b)); }
AV1_IN V Minus(V a, V b) { return V(U(a) - U(b)); }
struct Range { V lo, hi; };
AV1_IN V Keep(V v, const Range& r) { return Min(Max(v, r.lo), r.hi); }
template <int c, int s> AV1_IN void Turn(V& a, V& b) { // x = a cos - b sin, y = a sin + b cos
    const U p = U(a), q = U(b), round = U(Set(2048)), cu = U(Set(c)), su = U(Set(s));
    const V x = V(p * cu - q * su + round), y = V(p * su + q * cu + round);
    a = x >> 12;
    b = y >> 12;
}
template <int angle, bool flip> AV1_IN void B(V& a, V& b) { Turn<Cos(angle), Sin(angle)>(a, b); if (flip) { const V t = a; a = b; b = t; } }
AV1_IN void H(V& a, V& b, bool flip, const Range& r) {
    V& p = flip ? b : a; V& q = flip ? a : b;
    const V x = p, y = q;
    p = Keep(Plus(x, y), r);
    q = Keep(Minus(x, y), r);
}
#include "video/av1_steps.inc"
void Adst4(V* T) {
    const V a = T[0], b = T[1], c = T[2], d = T[3];
    const U s0 = U(Mul(a, 1321)) + U(Mul(c, 3803)) + U(Mul(d, 2482)), s1 = U(Mul(a, 2482)) - U(Mul(c, 1321)) - U(Mul(d, 3803));
    const U s3 = U(Mul(b, 3344)), s2 = U(Mul(Plus(Minus(a, c), d), 3344)), h = U(Set(2048));
    T[0] = V(s0 + s3 + h) >> 12;
    T[1] = V(s1 + s3 + h) >> 12;
    T[2] = V(s2 + h) >> 12;
    T[3] = V(s0 + s1 - s3 + h) >> 12;
}
void OneWay(V* T, int kind, int n, const Range& r) {
    if (kind == 0) {
        switch (n) { case 2: return Dct<2>(T, r); case 3: return Dct<3>(T, r); case 4: return Dct<4>(T, r); case 5: return Dct<5>(T, r); default: return Dct<6>(T, r); }
    }
    if (kind != 3) { if (n == 2) Adst4(T); else if (n == 3) Adst8(T, r); else Adst16(T, r); return; }
    switch (n) {
    case 2: for (int i = 0; i < 4; ++i) T[i] = Plus(Mul(T[i], 5793), Set(2048)) >> 12; return;
    case 3: for (int i = 0; i < 8; ++i) T[i] = Plus(T[i], T[i]); return;
    case 4: for (int i = 0; i < 16; ++i) T[i] = Plus(Mul(T[i], 11586), Set(2048)) >> 12; return;
    default: for (int i = 0; i < 32; ++i) T[i] = V(U(T[i]) << 2); return;
    }
}
AV1_IN void Transpose(V* t) {
#if AV1_LANES == 4
    const V x = __builtin_shufflevector(t[0], t[1], 0, 4, 1, 5), y = __builtin_shufflevector(t[0], t[1], 2, 6, 3, 7), z = __builtin_shufflevector(t[2], t[3], 0, 4, 1, 5), w = __builtin_shufflevector(t[2], t[3], 2, 6, 3, 7);
    t[0] = __builtin_shufflevector(x, z, 0, 1, 4, 5); t[1] = __builtin_shufflevector(x, z, 2, 3, 6, 7);
    t[2] = __builtin_shufflevector(y, w, 0, 1, 4, 5); t[3] = __builtin_shufflevector(y, w, 2, 3, 6, 7);
#else
    V a[8], b[8];
    for (int i = 0; i < 4; ++i) { // pairs, then fours, within the halves; then the halves
        a[2 * i] = __builtin_shufflevector(t[2 * i], t[2 * i + 1], 0, 8, 1, 9, 4, 12, 5, 13);
        a[2 * i + 1] = __builtin_shufflevector(t[2 * i], t[2 * i + 1], 2, 10, 3, 11, 6, 14, 7, 15);
    }
    for (int i = 0; i < 2; ++i)
        for (int k = 0; k < 2; ++k) {
            b[4 * i + 2 * k] = __builtin_shufflevector(a[4 * i + k], a[4 * i + 2 + k], 0, 1, 8, 9, 4, 5, 12, 13);
            b[4 * i + 2 * k + 1] = __builtin_shufflevector(a[4 * i + k], a[4 * i + 2 + k], 2, 3, 10, 11, 6, 7, 14, 15);
        }
    for (int i = 0; i < 4; ++i) {
        t[i] = __builtin_shufflevector(b[i], b[i + 4], 0, 1, 2, 3, 8, 9, 10, 11);
        t[i + 4] = __builtin_shufflevector(b[i], b[i + 4], 4, 5, 6, 7, 12, 13, 14, 15);
    }
#endif
}
template <class P> void Transform(i32* c, int lw, int lh, int ck, int rk, int row_shift, int rows, int columns, bool dc_only, void* dv, ptrdiff_t ds, int bits) {
    P* d = static_cast<P*>(dv);
    const int w = 1 << lw, h = 1 << lh, max = (1 << bits) - 1, rb = bits + 8, cb = bits + 6 > 16 ? bits + 6 : 16;
    const bool rect = lw - lh == 1 || lh - lw == 1;
    if (dc_only) {
        const i32 v = DcOnly(c, lw, lh, row_shift, cb);
        for (int y = 0; y < h; ++y, d += ds) for (int x = 0; x < w; ++x) d[x] = Clip<P>(d[x] + v, max);
        return;
    }
    const Range rr{Set(-(1 << (rb - 1))), Set((1 << (rb - 1)) - 1)}, cr{Set(-(1 << (cb - 1))), Set((1 << (cb - 1)) - 1)};
    constexpr int L = AV1_LANES;
    constexpr size_t kBytes = sizeof(V);
    alignas(32) i32 mid[64 * 64]; // the rows' results
    V T[64];
    const int in = w < 32 ? w : 32;
    rows = (rows + L - 1) & -L;
    columns = (columns + L - 1) & -L;
    for (int y = 0; y < rows; y += L) {
        for (int x = 0; x < columns; x += L) {
            for (int k = 0; k < L; ++k) { std::memcpy(&T[x + k], c + (y + k) * in + x, kBytes); std::memset(c + (y + k) * in + x, 0, kBytes); }
            Transpose(T + x);
        }
        if (rect) for (int x = 0; x < columns; ++x) T[x] = Plus(Mul(T[x], 2896), Set(2048)) >> 12;
        for (int x = columns; x < w; ++x) T[x] = Set(0);
        OneWay(T, rk, lw, rr);
        const V add = Set(1 << row_shift >> 1);
        for (int x = 0; x < w; x += L) {
            for (int k = 0; k < L; ++k) T[x + k] = Keep((T[x + k] + add) >> row_shift, cr);
            Transpose(T + x);
            for (int k = 0; k < L; ++k) std::memcpy(mid + (y + k) * w + x, &T[x + k], kBytes);
        }
    }
    const bool lr = rk == 2, ud = ck == 2;
    typedef P N __attribute__((vector_size(L * sizeof(P))));
    const V half = Set(8), zero = Set(0), most = Set(max);
    for (int x = 0; x < w; x += L) {
        for (int y = 0; y < rows; ++y) std::memcpy(&T[y], mid + y * w + x, kBytes);
        for (int y = rows; y < h; ++y) T[y] = Set(0);
        OneWay(T, ck, lh, cr);
        P* o = d + (lr ? w - L - x : x);
        for (int y = 0; y < h; ++y, o += ds) {
            V v = (T[ud ? h - 1 - y : y] + half) >> 4;
#if AV1_LANES == 4
            if (lr) v = __builtin_shufflevector(v, v, 3, 2, 1, 0);
#else
            if (lr) v = __builtin_shufflevector(v, v, 7, 6, 5, 4, 3, 2, 1, 0);
#endif
            N n;
            std::memcpy(&n, o, sizeof n);
            n = __builtin_convertvector(Min(Max(v + __builtin_convertvector(n, V), zero), most), N);
            std::memcpy(o, &n, sizeof n);
        }
    }
}
