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
template <int n, class F, int... i> AV1_IN void EachIn(F&& f, std::integer_sequence<int, i...>) { (f(std::integral_constant<int, i>{}), ...); }
template <int n, class F> AV1_IN void Each(F&& f) { EachIn<n>(f, std::make_integer_sequence<int, n>{}); }

template <int n> void Dct(V* T, const Range& r) {
    { V c[1 << n]; for (int i = 0; i < 1 << n; ++i) c[i] = T[i]; Each<(1 << n)>([&](auto i) { T[i] = c[Brev(n, i)]; }); }
    if constexpr (n == 6) Each<16>([&](auto i) { B<63 - 4 * Brev(4, i), false>(T[32 + i], T[63 - i]); });
    if constexpr (n >= 5) Each<8>([&](auto i) { B<6 + (Brev(3, 7 - i) << 3), false>(T[16 + i], T[31 - i]); });
    if constexpr (n == 6) Each<16>([&](auto i) { H(T[32 + i * 2], T[33 + i * 2], i & 1, r); });
    if constexpr (n >= 4) Each<4>([&](auto i) { B<12 + (Brev(2, 3 - i) << 4), false>(T[8 + i], T[15 - i]); });
    if constexpr (n >= 5) Each<8>([&](auto i) { H(T[16 + 2 * i], T[17 + 2 * i], i & 1, r); });
    if constexpr (n == 6) Each<4>([&](auto i) { Each<2>([&](auto j) { B<60 - 16 * Brev(2, i) + 64 * j, true>(T[62 - i * 4 - j], T[33 + i * 4 + j]); }); });
    if constexpr (n >= 3) Each<2>([&](auto i) { B<56 - 32 * i, false>(T[4 + i], T[7 - i]); });
    if constexpr (n >= 4) Each<4>([&](auto i) { H(T[8 + 2 * i], T[9 + 2 * i], i & 1, r); });
    if constexpr (n >= 5) Each<2>([&](auto i) { Each<2>([&](auto j) { B<24 + (j << 6) + ((1 - i) << 5), true>(T[30 - 4 * i - j], T[17 + 4 * i + j]); }); });
    if constexpr (n == 6) Each<8>([&](auto i) { Each<2>([&](auto j) { H(T[32 + i * 4 + j], T[35 + i * 4 - j], i & 1, r); }); });
    B<32, true>(T[0], T[1]);
    B<48, false>(T[2], T[3]);
    if constexpr (n >= 3) { H(T[4], T[5], false, r); H(T[6], T[7], true, r); }
    if constexpr (n >= 4) Each<2>([&](auto i) { B<48 + 64 * i, true>(T[14 - i], T[9 + i]); });
    if constexpr (n >= 5) Each<4>([&](auto i) { Each<2>([&](auto j) { H(T[16 + 4 * i + j], T[19 + 4 * i - j], i & 1, r); }); });
    if constexpr (n == 6) Each<2>([&](auto i) { Each<4>([&](auto j) { B<56 - i * 32 + (j >> 1) * 64, true>(T[61 - i * 8 - j], T[34 + i * 8 + j]); }); });
    H(T[0], T[3], false, r); H(T[1], T[2], false, r);
    if constexpr (n >= 3) B<32, true>(T[6], T[5]);
    if constexpr (n >= 4) Each<2>([&](auto i) { Each<2>([&](auto j) { H(T[8 + 4 * i + j], T[11 + 4 * i - j], i, r); }); });
    if constexpr (n >= 5) Each<4>([&](auto i) { B<48 + (i >> 1) * 64, true>(T[29 - i], T[18 + i]); });
    if constexpr (n == 6) Each<4>([&](auto i) { Each<4>([&](auto j) { H(T[32 + 8 * i + j], T[39 + 8 * i - j], i & 1, r); }); });
    if constexpr (n >= 3) Each<4>([&](auto i) { H(T[i], T[7 - i], false, r); });
    if constexpr (n >= 4) Each<2>([&](auto i) { B<32, true>(T[13 - i], T[10 + i]); });
    if constexpr (n >= 5) Each<2>([&](auto i) { Each<4>([&](auto j) { H(T[16 + i * 8 + j], T[23 + i * 8 - j], i, r); }); });
    if constexpr (n == 6) Each<8>([&](auto i) { B<(i < 4 ? 48 : 112), true>(T[59 - i], T[36 + i]); });
    if constexpr (n >= 4) Each<8>([&](auto i) { H(T[i], T[15 - i], false, r); });
    if constexpr (n >= 5) Each<4>([&](auto i) { B<32, true>(T[27 - i], T[20 + i]); });
    if constexpr (n == 6) Each<8>([&](auto i) { H(T[32 + i], T[47 - i], false, r); H(T[48 + i], T[63 - i], true, r); });
    if constexpr (n >= 5) Each<16>([&](auto i) { H(T[i], T[31 - i], false, r); });
    if constexpr (n == 6) Each<8>([&](auto i) { B<32, true>(T[55 - i], T[40 + i]); });
    if constexpr (n == 6) Each<32>([&](auto i) { H(T[i], T[63 - i], false, r); });
}
void Adst4(V* T) {
    const V a = T[0], b = T[1], c = T[2], d = T[3];
    const U s0 = U(Mul(a, 1321)) + U(Mul(c, 3803)) + U(Mul(d, 2482)), s1 = U(Mul(a, 2482)) - U(Mul(c, 1321)) - U(Mul(d, 3803));
    const U s3 = U(Mul(b, 3344)), s2 = U(Mul(Plus(Minus(a, c), d), 3344)), h = U(Set(2048));
    T[0] = V(s0 + s3 + h) >> 12;
    T[1] = V(s1 + s3 + h) >> 12;
    T[2] = V(s2 + h) >> 12;
    T[3] = V(s0 + s1 - s3 + h) >> 12;
}
template <int n> AV1_IN void AdstIn(V* T) { V c[1 << n]; for (int i = 0; i < 1 << n; ++i) c[i] = T[i]; Each<(1 << n)>([&](auto i) { T[i] = c[i & 1 ? i - 1 : (1 << n) - i - 1]; }); }
template <int n> AV1_IN void AdstOut(V* T) {
    V c[1 << n];
    for (int i = 0; i < 1 << n; ++i) c[i] = T[i];
    Each<(1 << n)>([&](auto k) {
        constexpr int i = k, x = ((((i & 1) ^ (i >> 1 & 1)) << 3) | (((i >> 1 & 1) ^ (i >> 2 & 1)) << 2) | (((i >> 2 & 1) ^ (i >> 3 & 1)) << 1) | (i >> 3 & 1)) >> (4 - n);
        T[i] = i & 1 ? Minus(Set(0), c[x]) : c[x];
    });
}
void Adst8(V* T, const Range& r) {
    AdstIn<3>(T);
    Each<4>([&](auto i) { B<60 - 16 * i, true>(T[2 * i], T[2 * i + 1]); });
    for (int i = 0; i < 4; ++i) H(T[i], T[4 + i], false, r);
    Each<2>([&](auto i) { B<48 - 32 * i, true>(T[4 + 3 * i], T[5 + i]); });
    for (int i = 0; i < 2; ++i) for (int j = 0; j < 2; ++j) H(T[4 * j + i], T[2 + 4 * j + i], false, r);
    B<32, true>(T[2], T[3]);
    B<32, true>(T[6], T[7]);
    AdstOut<3>(T);
}
void Adst16(V* T, const Range& r) {
    AdstIn<4>(T);
    Each<8>([&](auto i) { B<62 - 8 * i, true>(T[2 * i], T[2 * i + 1]); });
    for (int i = 0; i < 8; ++i) H(T[i], T[8 + i], false, r);
    Each<2>([&](auto i) { B<56 - 32 * i, true>(T[8 + 2 * i], T[9 + 2 * i]); B<8 + 32 * i, true>(T[13 + 2 * i], T[12 + 2 * i]); });
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 2; ++j) H(T[8 * j + i], T[4 + 8 * j + i], false, r);
    Each<2>([&](auto i) { Each<2>([&](auto j) { B<48 - 32 * i, true>(T[4 + 8 * j + 3 * i], T[5 + 8 * j + i]); }); });
    for (int i = 0; i < 2; ++i) for (int j = 0; j < 4; ++j) H(T[4 * j + i], T[2 + 4 * j + i], false, r);
    Each<4>([&](auto i) { B<32, true>(T[2 + 4 * i], T[3 + 4 * i]); });
    AdstOut<4>(T);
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
        i32 v = c[0];
        c[0] = 0;
        if (rect) v = (v * 2896 + 2048) >> 12;
        v = (v * 2896 + 2048) >> 12;
        v = (v + (1 << row_shift >> 1)) >> row_shift;
        const i32 top = (1 << (cb - 1)) - 1;
        v = v > top ? top : v < -top - 1 ? -top - 1 : v;
        v = (((v * 2896 + 2048) >> 12) + 8) >> 4;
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
