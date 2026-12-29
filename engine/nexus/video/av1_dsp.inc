// SPDX-License-Identifier: GPL-3.0-or-later
// Included by av1_dsp.cpp and av1_dsp_avx2.cpp inside a namespace of their own.

typedef i32 V __attribute__((vector_size(16))); // four numbers at a time (what the compiler makes of it depends on the processor)
typedef i16 W __attribute__((vector_size(16)));
#define AV1_IN inline __attribute__((always_inline))
#define AV1_LAMBDA __attribute__((always_inline))

template <class P> AV1_IN P Clip(int v, int max) { return static_cast<P>(v < 0 ? 0 : v > max ? max : v); }

// ---- prediction ----
template <class P> AV1_IN void Row8(const P* __restrict s, const i16* f, int round, int n, i16* __restrict o) {
    const int add = 1 << round >> 1;
    for (int x = 0; x < n; ++x) {
        int v = add;
        for (int t = 0; t < 8; ++t) v += f[t] * s[x + t - 3];
        o[x] = static_cast<i16>(v >> round);
    }
}
#if defined(__SSE2__)
AV1_IN __m128i Pair(i16 a, i16 b) { return _mm_set1_epi32(static_cast<int>(static_cast<u32>(static_cast<u16>(a)) | static_cast<u32>(static_cast<u16>(b)) << 16)); }
AV1_IN __m128i Load8(const u8* s) { return _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s)), _mm_setzero_si128()); }
AV1_IN __m128i Load8(const u16* s) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(s)); }
AV1_IN __m128i Load8(const i16* s) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(s)); }
// eight sums of eight products
template <class P> AV1_IN __m128i Sum8(const P* s, ptrdiff_t step, const __m128i k[4], __m128i add, __m128i sh) {
    __m128i lo = add, hi = add;
    for (int t = 0; t < 4; ++t) {
        const __m128i a = Load8(s + 2 * t * step), b = Load8(s + (2 * t + 1) * step);
        lo = _mm_add_epi32(lo, _mm_madd_epi16(_mm_unpacklo_epi16(a, b), k[t]));
        hi = _mm_add_epi32(hi, _mm_madd_epi16(_mm_unpackhi_epi16(a, b), k[t]));
    }
    return _mm_packs_epi32(_mm_sra_epi32(lo, sh), _mm_sra_epi32(hi, sh));
}
#endif
template <class S> void Filter(const S* s, ptrdiff_t stride, ptrdiff_t step, const i16* f, int round, int w, int h, i16* o, ptrdiff_t ostride) {
    s -= 3 * step;
#if defined(__SSE2__)
    const __m128i k[4] = {Pair(f[0], f[1]), Pair(f[2], f[3]), Pair(f[4], f[5]), Pair(f[6], f[7])}, add = _mm_set1_epi32(1 << round >> 1), sh = _mm_cvtsi32_si128(round);
    if (w >= 8) {
        for (int y = 0; y < h; ++y, s += stride, o += ostride)
            for (int x = 0; x < w; x += 8) _mm_storeu_si128(reinterpret_cast<__m128i*>(o + x), Sum8(s + x, step, k, add, sh));
        return;
    }
#endif
    const int add1 = 1 << round >> 1;
    for (int y = 0; y < h; ++y, s += stride, o += ostride)
        for (int x = 0; x < w; ++x) {
            int v = add1;
            for (int t = 0; t < 8; ++t) v += f[t] * s[x + t * step];
            o[x] = static_cast<i16>(v >> round);
        }
}
template <class P> void Predict(const void* sv, ptrdiff_t stride, int w, int h, const i16* fx, const i16* fy, int round0, int round1, i16* out) {
    const P* s = static_cast<const P*>(sv);
    if (!fx && !fy) { // whole samples: 128 * 128, rounded twice
        const int up = 14 - round0 - round1;
        for (int y = 0; y < h; ++y, s += stride, out += kPredStride) for (int x = 0; x < w; ++x) out[x] = static_cast<i16>(s[x] << up);
        return;
    }
    if (!fy) { // the second pass is a multiplication by 128
        i16 mid[128];
        const int r = round1 - 7;
        for (int y = 0; y < h; ++y, s += stride, out += kPredStride) {
            Filter(s, stride, 1, fx, round0, w, 1, mid, 128);
            if (!r) std::memcpy(out, mid, static_cast<size_t>(w) * 2);
            else for (int x = 0; x < w; ++x) out[x] = static_cast<i16>((mid[x] + (1 << r >> 1)) >> r);
        }
        return;
    }
    alignas(16) i16 mid[(128 + 8) * 128];
    if (fx) Filter(s - 3 * stride, stride, 1, fx, round0, w, h + 7, mid, 128);
    else for (int y = 0; y < h + 7; ++y) for (int x = 0; x < w; ++x) mid[y * 128 + x] = static_cast<i16>(s[(y - 3) * stride + x] << (7 - round0));
    Filter(mid + 3 * 128, 128, 128, fy, round1, w, h, out, kPredStride);
}
template <class P> void Put(const i16* __restrict a, int w, int h, void* dv, ptrdiff_t dstride, int max) {
    P* __restrict d = static_cast<P*>(dv);
    for (int y = 0; y < h; ++y, a += kPredStride, d += dstride) {
        if (w >= 8) for (int x = 0; x < (w & ~7); ++x) d[x] = Clip<P>(a[x], max);
        for (int x = w >= 8 ? w & ~7 : 0; x < w; ++x) d[x] = Clip<P>(a[x], max);
    }
}
template <class P> void PredictPut(const void* sv, ptrdiff_t stride, int w, int h, const i16* fx, const i16* fy, int round0, int round1, void* dv, ptrdiff_t dstride, int max) {
    if (!fx && !fy) {
        const P* s = static_cast<const P*>(sv);
        P* d = static_cast<P*>(dv);
        for (int y = 0; y < h; ++y, s += stride, d += dstride) std::memcpy(d, s, static_cast<size_t>(w) * sizeof(P));
        return;
    }
    alignas(16) i16 t[128 * 128];
    Predict<P>(sv, stride, w, h, fx, fy, round0, round1, t);
    Put<P>(t, w, h, dv, dstride, max);
}
template <class P> void Average(const i16* __restrict a, const i16* __restrict b, int w, int h, int wa, int wb, int shift, void* dv, ptrdiff_t dstride, int max) {
    P* __restrict d = static_cast<P*>(dv);
    const int add = 1 << shift >> 1;
    for (int y = 0; y < h; ++y, a += kPredStride, b += kPredStride, d += dstride) {
#if defined(__SSE2__)
        if (w >= 8) {
            const __m128i k = Pair(static_cast<i16>(wa), static_cast<i16>(wb)), ad = _mm_set1_epi32(add), sh = _mm_cvtsi32_si128(shift), mx = _mm_set1_epi16(static_cast<i16>(max));
            for (int x = 0; x < w; x += 8) {
                const __m128i p = Load8(a + x), q = Load8(b + x);
                const __m128i lo = _mm_sra_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(p, q), k), ad), sh), hi = _mm_sra_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(p, q), k), ad), sh);
                const __m128i r = _mm_min_epi16(_mm_max_epi16(_mm_packs_epi32(lo, hi), _mm_setzero_si128()), mx);
                if constexpr (sizeof(P) == 1) _mm_storel_epi64(reinterpret_cast<__m128i*>(d + x), _mm_packus_epi16(r, r));
                else _mm_storeu_si128(reinterpret_cast<__m128i*>(d + x), r);
            }
            continue;
        }
#endif
        for (int x = 0; x < w; ++x) d[x] = Clip<P>((a[x] * wa + b[x] * wb + add) >> shift, max);
    }
}
AV1_IN int MaskAt(const u8* m, ptrdiff_t s, int sx, int sy, int x) {
    if (!sx) return m[x];
    if (!sy) return (m[2 * x] + m[2 * x + 1] + 1) >> 1;
    return (m[2 * x] + m[2 * x + 1] + m[s + 2 * x] + m[s + 2 * x + 1] + 2) >> 2;
}
template <class P> void Masked(const i16* __restrict a, const i16* __restrict b, const u8* __restrict m, ptrdiff_t ms, int sx, int sy, int w, int h, int shift, void* dv, ptrdiff_t dstride, int max) {
    P* __restrict d = static_cast<P*>(dv);
    for (int y = 0; y < h; ++y, a += kPredStride, b += kPredStride, m += ms << sy, d += dstride)
        for (int x = 0; x < w; ++x) { const int k = MaskAt(m, ms, sx, sy, x); d[x] = Clip<P>((k * a[x] + (64 - k) * b[x] + (1 << shift >> 1)) >> shift, max); }
}
template <class P> void Blend(void* dv, ptrdiff_t ds, const void* sv, ptrdiff_t ss, const u8* __restrict m, ptrdiff_t ms, int sx, int sy, int w, int h) {
    P* __restrict d = static_cast<P*>(dv);
    const P* __restrict s = static_cast<const P*>(sv);
    for (int y = 0; y < h; ++y, d += ds, s += ss, m += ms << sy)
        for (int x = 0; x < w; ++x) { const int k = MaskAt(m, ms, sx, sy, x); d[x] = static_cast<P>((k * d[x] + (64 - k) * s[x] + 32) >> 6); }
}
template <class P> void BlendRows(void* dv, ptrdiff_t ds, const void* sv, ptrdiff_t ss, const u8* m, int w, int h) {
    P* __restrict d = static_cast<P*>(dv);
    const P* __restrict s = static_cast<const P*>(sv);
    for (int y = 0; y < h; ++y, d += ds, s += ss) { const int k = m[y]; for (int x = 0; x < w; ++x) d[x] = static_cast<P>((k * d[x] + (64 - k) * s[x] + 32) >> 6); }
}
template <class P> void BlendColumns(void* dv, ptrdiff_t ds, const void* sv, ptrdiff_t ss, const u8* __restrict m, int w, int h) {
    P* __restrict d = static_cast<P*>(dv);
    const P* __restrict s = static_cast<const P*>(sv);
    for (int y = 0; y < h; ++y, d += ds, s += ss) for (int x = 0; x < w; ++x) d[x] = static_cast<P>((m[x] * d[x] + (64 - m[x]) * s[x] + 32) >> 6);
}

// ---- inverse transforms: four at a time, the steps of the specification's section 7.13 ----
constexpr int Cos(int a) {
    a &= 255;
    return a <= 64 ? Cos128_Lookup[a] : a <= 128 ? -Cos128_Lookup[128 - a] : a <= 192 ? -Cos128_Lookup[a - 128] : Cos128_Lookup[256 - a];
}
constexpr int Sin(int a) { return Cos(a - 64); }
constexpr int Brev(int n, int x) { int t = 0; for (int i = 0; i < n; ++i) t |= (x >> i & 1) << (n - 1 - i); return t; }
AV1_IN V Set(i32 v) { return V{v, v, v, v}; }
AV1_IN V Min(V a, V b) { const V m = a < b; return (a & m) | (b & ~m); }
AV1_IN V Max(V a, V b) { const V m = a > b; return (a & m) | (b & ~m); }
#if defined(__SSE2__) && !defined(__SSE4_1__)
// the numbers fit in 24 bits and the factors in 13: products of halves are cheaper than what there is for whole ones
AV1_IN V Mul(V a, i32 k) { return a * Set(k); }
#else
AV1_IN V Mul(V a, i32 k) { return a * Set(k); }
#endif
struct Range { V lo, hi; };
AV1_IN V Keep(V v, const Range& r) { return Min(Max(v, r.lo), r.hi); }
template <int c, int s> AV1_IN void Turn(V& a, V& b) { // x = a cos - b sin, y = a sin + b cos
    typedef u32 U __attribute__((vector_size(sizeof(V)))); // (a damaged film's numbers can be too large: they turn over then)
    const U p = U(a), q = U(b), round = U(Set(2048)), cu = U(Set(c)), su = U(Set(s));
    const V x = V(p * cu - q * su + round), y = V(p * su + q * cu + round);
    a = x >> 12;
    b = y >> 12;
}
template <int angle, bool flip> AV1_IN void B(V& a, V& b) { Turn<Cos(angle), Sin(angle)>(a, b); if (flip) { const V t = a; a = b; b = t; } }
AV1_IN void H(V& a, V& b, bool flip, const Range& r) {
    V& p = flip ? b : a; V& q = flip ? a : b;
    const V x = p, y = q;
    p = Keep(x + y, r);
    q = Keep(x - y, r);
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
    const V s0 = Mul(a, 1321) + Mul(c, 3803) + Mul(d, 2482), s1 = Mul(a, 2482) - Mul(c, 1321) - Mul(d, 3803), s3 = Mul(b, 3344), s2 = Mul(a - c + d, 3344), h = Set(2048);
    T[0] = (s0 + s3 + h) >> 12;
    T[1] = (s1 + s3 + h) >> 12;
    T[2] = (s2 + h) >> 12;
    T[3] = (s0 + s1 - s3 + h) >> 12;
}
template <int n> AV1_IN void AdstIn(V* T) { V c[1 << n]; for (int i = 0; i < 1 << n; ++i) c[i] = T[i]; Each<(1 << n)>([&](auto i) { T[i] = c[i & 1 ? i - 1 : (1 << n) - i - 1]; }); }
template <int n> AV1_IN void AdstOut(V* T) {
    V c[1 << n];
    for (int i = 0; i < 1 << n; ++i) c[i] = T[i];
    Each<(1 << n)>([&](auto k) {
        constexpr int i = k, x = ((((i & 1) ^ (i >> 1 & 1)) << 3) | (((i >> 1 & 1) ^ (i >> 2 & 1)) << 2) | (((i >> 2 & 1) ^ (i >> 3 & 1)) << 1) | (i >> 3 & 1)) >> (4 - n);
        T[i] = i & 1 ? -c[x] : c[x];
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
    case 2: for (int i = 0; i < 4; ++i) T[i] = (Mul(T[i], 5793) + Set(2048)) >> 12; return;
    case 3: for (int i = 0; i < 8; ++i) T[i] = T[i] + T[i]; return;
    case 4: for (int i = 0; i < 16; ++i) T[i] = (Mul(T[i], 11586) + Set(2048)) >> 12; return;
    default: for (int i = 0; i < 32; ++i) T[i] = T[i] << 2; return;
    }
}
AV1_IN void Transpose(V& a, V& b, V& c, V& d) {
    const V x = __builtin_shufflevector(a, b, 0, 4, 1, 5), y = __builtin_shufflevector(a, b, 2, 6, 3, 7), z = __builtin_shufflevector(c, d, 0, 4, 1, 5), w = __builtin_shufflevector(c, d, 2, 6, 3, 7);
    a = __builtin_shufflevector(x, z, 0, 1, 4, 5); b = __builtin_shufflevector(x, z, 2, 3, 6, 7);
    c = __builtin_shufflevector(y, w, 0, 1, 4, 5); d = __builtin_shufflevector(y, w, 2, 3, 6, 7);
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
    alignas(16) i32 mid[64 * 64]; // the rows' results
    V T[64];
    const int in = w < 32 ? w : 32;
    rows = (rows + 3) & ~3;
    columns = (columns + 3) & ~3;
    for (int y = 0; y < rows; y += 4) {
        for (int x = 0; x < columns; x += 4) {
            for (int k = 0; k < 4; ++k) { std::memcpy(&T[x + k], c + (y + k) * in + x, 16); std::memset(c + (y + k) * in + x, 0, 16); }
            Transpose(T[x], T[x + 1], T[x + 2], T[x + 3]);
        }
        if (rect) for (int x = 0; x < columns; ++x) T[x] = (Mul(T[x], 2896) + Set(2048)) >> 12;
        for (int x = columns; x < w; ++x) T[x] = Set(0);
        OneWay(T, rk, lw, rr);
        const V add = Set(1 << row_shift >> 1);
        for (int x = 0; x < w; x += 4) {
            for (int k = 0; k < 4; ++k) T[x + k] = Keep((T[x + k] + add) >> row_shift, cr);
            V a[4] = {T[x], T[x + 1], T[x + 2], T[x + 3]};
            Transpose(a[0], a[1], a[2], a[3]);
            for (int k = 0; k < 4; ++k) std::memcpy(mid + (y + k) * w + x, &a[k], 16);
        }
    }
    const bool lr = rk == 2, ud = ck == 2;
    for (int x = 0; x < w; x += 4) {
        for (int y = 0; y < rows; ++y) std::memcpy(&T[y], mid + y * w + x, 16);
        for (int y = rows; y < h; ++y) T[y] = Set(0);
        OneWay(T, ck, lh, cr);
        P* o = d + (lr ? w - 4 - x : x);
        for (int y = 0; y < h; ++y, o += ds) {
            V v = (T[ud ? h - 1 - y : y] + Set(8)) >> 4;
            if (lr) v = __builtin_shufflevector(v, v, 3, 2, 1, 0);
            v = Min(Max(v + V{o[0], o[1], o[2], o[3]}, Set(0)), Set(max));
            for (int k = 0; k < 4; ++k) o[k] = static_cast<P>(v[k]);
        }
    }
}
template <class P> void Hadamard(i32* c, void* dv, ptrdiff_t ds, int bits) {
    P* o = static_cast<P*>(dv);
    const auto one = [](i32* t, int step, int shift) {
        i32 a = t[0] >> shift, c1 = t[step] >> shift, d = t[2 * step] >> shift, b = t[3 * step] >> shift;
        a += c1; d -= b;
        const i32 e = (a - d) >> 1;
        b = e - b; c1 = e - c1; a -= b; d += c1;
        t[0] = a; t[step] = b; t[2 * step] = c1; t[3 * step] = d;
    };
    for (int y = 0; y < 4; ++y) one(c + 4 * y, 1, 2);
    for (int x = 0; x < 4; ++x) one(c + x, 4, 0);
    for (int y = 0; y < 4; ++y, o += ds) for (int x = 0; x < 4; ++x) o[x] = Clip<P>(o[x] + c[y * 4 + x], (1 << bits) - 1);
    std::memset(c, 0, 16 * 4);
}

// ---- deblocking ----
template <class P> void Deblock(void* pv, ptrdiff_t s, ptrdiff_t along, int count, int taps, int limit, int blimit, int thresh, int bits) {
    P* p = static_cast<P*>(pv);
    const int up = bits - 8, one = 1 << up;
    limit <<= up; blimit <<= up; thresh <<= up;
    const auto far = [](int a, int b, int t) { return (a > b ? a - b : b - a) > t; };
    for (int n = 0; n < count; ++n, p += along) {
        const int p0 = p[-s], p1 = p[-2 * s], q0 = p[0], q1 = p[s];
        const int d0 = p0 > q0 ? p0 - q0 : q0 - p0, d1 = p1 > q1 ? p1 - q1 : q1 - p1;
        if (far(p1, p0, limit) || far(q1, q0, limit) || d0 * 2 + d1 / 2 > blimit) continue;
        if (taps >= 6 && (far(p[-3 * s], p1, limit) || far(p[2 * s], q1, limit))) continue;
        if (taps >= 8 && (far(p[-4 * s], p[-3 * s], limit) || far(p[3 * s], p[2 * s], limit))) continue;
        const bool flat = taps >= 6 && !far(p1, p0, one) && !far(q1, q0, one) && !far(p[-3 * s], p0, one) && !far(p[2 * s], q0, one) &&
                          (taps < 8 || (!far(p[-4 * s], p0, one) && !far(p[3 * s], q0, one)));
        if (!flat) {
            const bool hev = far(p1, p0, thresh) || far(q1, q0, thresh);
            const int mid = 0x80 << up, hi = (1 << (bits - 1)) - 1, lo = -(1 << (bits - 1));
            const auto keep = [&](int v) { return v < lo ? lo : v > hi ? hi : v; };
            const int ps1 = p1 - mid, ps0 = p0 - mid, qs0 = q0 - mid, qs1 = q1 - mid;
            int f = keep((hev ? keep(ps1 - qs1) : 0) + 3 * (qs0 - ps0));
            const int f1 = keep(f + 4) >> 3, f2 = keep(f + 3) >> 3;
            p[0] = static_cast<P>(keep(qs0 - f1) + mid);
            p[-s] = static_cast<P>(keep(ps0 + f2) + mid);
            if (!hev) { f = (f1 + 1) >> 1; p[s] = static_cast<P>(keep(qs1 - f) + mid); p[-2 * s] = static_cast<P>(keep(ps1 + f) + mid); }
            continue;
        }
        if (taps == 6) {
            const int p2 = p[-3 * s], q2 = p[2 * s];
            p[-2 * s] = static_cast<P>((p2 * 3 + p1 * 2 + p0 * 2 + q0 + 4) >> 3);
            p[-s] = static_cast<P>((p2 + p1 * 2 + p0 * 2 + q0 * 2 + q1 + 4) >> 3);
            p[0] = static_cast<P>((p1 + p0 * 2 + q0 * 2 + q1 * 2 + q2 + 4) >> 3);
            p[s] = static_cast<P>((p0 + q0 * 2 + q1 * 2 + q2 * 3 + 4) >> 3);
            continue;
        }
        const int p2 = p[-3 * s], p3 = p[-4 * s], q2 = p[2 * s], q3 = p[3 * s];
        if (taps == 14) {
            const int p4 = p[-5 * s], p5 = p[-6 * s], p6 = p[-7 * s], q4 = p[4 * s], q5 = p[5 * s], q6 = p[6 * s];
            if (!far(p6, p0, one) && !far(q6, q0, one) && !far(p5, p0, one) && !far(q5, q0, one) && !far(p4, p0, one) && !far(q4, q0, one)) {
                const int v[14] = {p6, p5, p4, p3, p2, p1, p0, q0, q1, q2, q3, q4, q5, q6};
                for (int i = 1; i < 13; ++i) { // thirteen samples around each, the middle three twice
                    int t = 8;
                    for (int j = -6; j <= 6; ++j) { const int k = i + j; t += v[k < 0 ? 0 : k > 13 ? 13 : k] * (j >= -1 && j <= 1 ? 2 : 1); }
                    p[(i - 7) * s] = static_cast<P>(t >> 4);
                }
                continue;
            }
        }
        p[-3 * s] = static_cast<P>((3 * p3 + 2 * p2 + p1 + p0 + q0 + 4) >> 3);
        p[-2 * s] = static_cast<P>((2 * p3 + p2 + 2 * p1 + p0 + q0 + q1 + 4) >> 3);
        p[-s] = static_cast<P>((p3 + p2 + p1 + 2 * p0 + q0 + q1 + q2 + 4) >> 3);
        p[0] = static_cast<P>((p2 + p1 + p0 + 2 * q0 + q1 + q2 + q3 + 4) >> 3);
        p[s] = static_cast<P>((p1 + p0 + q0 + 2 * q1 + q2 + 2 * q3 + 4) >> 3);
        p[2 * s] = static_cast<P>((p0 + q0 + q1 + 2 * q2 + 3 * q3 + 4) >> 3);
    }
}

// ---- CDEF ----
// A row moved up by K places within sixteen: the lower and the upper eight.
template <int K, int... I> AV1_IN W Lower(W v, std::integer_sequence<int, I...>) { return __builtin_shufflevector(v, W{}, (I < K ? 8 : I - K)...); }
template <int K, int... I> AV1_IN W Upper(W v, std::integer_sequence<int, I...>) { return __builtin_shufflevector(v, W{}, (I < K ? 8 - K + I : 8)...); }
using Eight = std::make_integer_sequence<int, 8>;
template <int K> AV1_IN void Slide(W v, W& lo, W& hi) { lo += Lower<K>(v, Eight{}); hi += Upper<K>(v, Eight{}); }
AV1_IN u32 Weighed(W a, V weight) { // the sum of the squares, each times its weight
#if defined(__SSE2__)
    const __m128i z = _mm_setzero_si128(), v = reinterpret_cast<__m128i>(a);
    const __m128i l = _mm_unpacklo_epi16(v, z), h = _mm_unpackhi_epi16(v, z);
    const V p = reinterpret_cast<V>(_mm_madd_epi16(l, l)) * weight + reinterpret_cast<V>(_mm_madd_epi16(h, h)) * weight;
#else
    const V l = __builtin_convertvector(__builtin_shufflevector(a, a, 0, 1, 2, 3), V), h = __builtin_convertvector(__builtin_shufflevector(a, a, 4, 5, 6, 7), V);
    const V p = l * l * weight + h * h * weight;
#endif
    return static_cast<u32>(p[0]) + static_cast<u32>(p[1]) + static_cast<u32>(p[2]) + static_cast<u32>(p[3]);
}
AV1_IN u32 Weighed(W a, W b, V w0, V w1) { // the squares of both, in pairs, times a weight for each pair
#if defined(__SSE2__)
    const __m128i x = reinterpret_cast<__m128i>(a), y = reinterpret_cast<__m128i>(b);
    const __m128i l = _mm_unpacklo_epi16(x, y), h = _mm_unpackhi_epi16(x, y);
    const V p = reinterpret_cast<V>(_mm_madd_epi16(l, l)) * w0 + reinterpret_cast<V>(_mm_madd_epi16(h, h)) * w1;
#else
    const auto sq = [](W v, int up) { const V q = up ? __builtin_convertvector(__builtin_shufflevector(v, v, 4, 5, 6, 7), V) : __builtin_convertvector(__builtin_shufflevector(v, v, 0, 1, 2, 3), V); return q * q; };
    const V p = (sq(a, 0) + sq(b, 0)) * w0 + (sq(a, 1) + sq(b, 1)) * w1;
#endif
    return static_cast<u32>(p[0]) + static_cast<u32>(p[1]) + static_cast<u32>(p[2]) + static_cast<u32>(p[3]);
}
// The sums along lines of 45 degrees; 15 of them: the i-th from either end has the same number of samples.
AV1_IN u32 Diagonal(const W* r) {
    W lo = r[0], hi{};
    Slide<1>(r[1], lo, hi); Slide<2>(r[2], lo, hi); Slide<3>(r[3], lo, hi); Slide<4>(r[4], lo, hi); Slide<5>(r[5], lo, hi); Slide<6>(r[6], lo, hi); Slide<7>(r[7], lo, hi);
    hi = __builtin_shufflevector(hi, hi, 6, 5, 4, 3, 2, 1, 0, 7); // (the last is 0)
    return Weighed(lo, hi, V{840, 420, 280, 210}, V{168, 140, 120, 105});
}
// ... of 22 degrees: 11 sums, the middle five of eight samples. `r`: rows (or pairs of rows) of which each is moved by one more.
AV1_IN u32 Slanted(W lo, W hi) {
    const W ends = __builtin_shufflevector(lo, hi, 0, 1, 2, 10, 9, 8, 0, 0), middle = __builtin_shufflevector(lo, hi, 3, 4, 5, 6, 7, 7, 7, 7) & W{-1, -1, -1, -1, -1, 0, 0, 0};
    const W a = __builtin_shufflevector(ends, W{}, 0, 1, 2, 8, 8, 8, 8, 8), b = __builtin_shufflevector(ends, W{}, 3, 4, 5, 8, 8, 8, 8, 8);
    return Weighed(a, b, V{420, 210, 140, 0}, V{}) + Weighed(middle, V{105, 105, 105, 105});
}
template <class P> int Direction(const void* pv, ptrdiff_t stride, int bits, u32* variance) {
    const P* p = static_cast<const P*>(pv);
    W r[8], turned[8];
    for (int i = 0; i < 8; ++i, p += stride) {
        typedef P N __attribute__((vector_size(8 * sizeof(P))));
        N n;
        std::memcpy(&n, p, sizeof n);
        r[i] = (__builtin_convertvector(n, W) >> (bits - 8)) - W{128, 128, 128, 128, 128, 128, 128, 128};
        turned[i] = __builtin_shufflevector(r[i], r[i], 7, 6, 5, 4, 3, 2, 1, 0);
    }
    u32 cost[8];
    cost[0] = Diagonal(r);
    cost[4] = Diagonal(turned);
    const V full = {105, 105, 105, 105};
    // by columns, and by pairs of rows
    const W two[4] = {r[0] + r[1], r[2] + r[3], r[4] + r[5], r[6] + r[7]};
    cost[6] = Weighed(two[0] + two[1] + two[2] + two[3], full);
    { W lo = two[0], hi{}; Slide<1>(two[1], lo, hi); Slide<2>(two[2], lo, hi); Slide<3>(two[3], lo, hi); cost[7] = Slanted(lo, hi); }
    { W lo = two[3], hi{}; Slide<1>(two[2], lo, hi); Slide<2>(two[1], lo, hi); Slide<3>(two[0], lo, hi); cost[5] = Slanted(lo, hi); }
    // the same by rows, of the block turned about its diagonal
    W c[8];
    {
        const auto mix = [](const W* f, W* t) { for (int i = 0; i < 4; ++i) { t[2 * i] = __builtin_shufflevector(f[i], f[i + 4], 0, 8, 1, 9, 2, 10, 3, 11); t[2 * i + 1] = __builtin_shufflevector(f[i], f[i + 4], 4, 12, 5, 13, 6, 14, 7, 15); } };
        W a[8], b[8];
        mix(r, a); mix(a, b); mix(b, c);
    }
    const W across[4] = {c[0] + c[1], c[2] + c[3], c[4] + c[5], c[6] + c[7]};
    cost[2] = Weighed(across[0] + across[1] + across[2] + across[3], full);
    { W lo = across[0], hi{}; Slide<1>(across[1], lo, hi); Slide<2>(across[2], lo, hi); Slide<3>(across[3], lo, hi); cost[1] = Slanted(lo, hi); }
    { W lo = across[3], hi{}; Slide<1>(across[2], lo, hi); Slide<2>(across[1], lo, hi); Slide<3>(across[0], lo, hi); cost[3] = Slanted(lo, hi); }
    int best = 0;
    for (int i = 1; i < 8; ++i) if (cost[i] > cost[best]) best = i;
    *variance = (cost[best] - cost[(best + 4) & 7]) >> 10;
    return best;
}
AV1_IN W Load4x2(const u16* a, ptrdiff_t stride, int w) {
    W v;
    if (w == 8) std::memcpy(&v, a, 16);
    else { std::memcpy(&v, a, 8); std::memcpy(reinterpret_cast<char*>(&v) + 8, a + stride, 8); }
    return v;
}
AV1_IN W Least(W a, W b) { return a < b ? a : b; }
AV1_IN W Most(W a, W b) { return a > b ? a : b; }
// With one kind of taps alone the result lies between the sample and its neighbours by itself: only both together are held there.
template <class P, bool Pri, bool Sec, int Wide> void CdefRun(const u16* s, ptrdiff_t ss, P* d, ptrdiff_t ds, int h, int pri, int sec, int ps, int xs, i16 t0, i16 t1, const ptrdiff_t* po, const ptrdiff_t* so) {
    constexpr int rows = Wide == 8 ? 1 : 2; // eight samples: a row of eight, or two of four
    const auto all = [](int q) { const i16 v = static_cast<i16>(q); return W{v, v, v, v, v, v, v, v}; };
    const W none = all(kCdefAway), zero = all(0), vp = all(pri), vs = all(sec), p0 = all(t0), p1 = all(t1);
    for (int y = 0; y < h; y += rows, s += rows * ss, d += rows * ds) {
        const W x = Load4x2(s, ss, Wide);
        W hi = x, lo = x;
        const auto one = [&](ptrdiff_t at, W strength, int shift) AV1_LAMBDA {
            const W p = Load4x2(s + at, ss, Wide), there = p != none;
            if constexpr (Pri && Sec) { hi = Most(hi, p & there); lo = Least(lo, p); } // (what is away is above everything)
            const W diff = (p - x) & there, neg = diff >> 15, mag = (diff ^ neg) - neg;
            const W v = Least(mag, Most(zero, strength - (mag >> shift)));
            return (v ^ neg) - neg;
        };
        W sum = zero;
        if constexpr (Pri) sum += (one(po[0], vp, ps) + one(-po[0], vp, ps)) * p0 + (one(po[1], vp, ps) + one(-po[1], vp, ps)) * p1;
        if constexpr (Sec) {
            const W near = one(so[0], vs, xs) + one(-so[0], vs, xs) + one(so[1], vs, xs) + one(-so[1], vs, xs);
            sum += near + near + one(so[2], vs, xs) + one(-so[2], vs, xs) + one(so[3], vs, xs) + one(-so[3], vs, xs);
        }
        W r = x + ((sum + all(8) + (sum >> 15)) >> 4);
        if constexpr (Pri && Sec) r = Most(lo, Least(hi, r));
        typedef P N __attribute__((vector_size(8 * sizeof(P))));
        const N n = __builtin_convertvector(r, N);
        if constexpr (Wide == 8) std::memcpy(d, &n, sizeof n);
        else { std::memcpy(d, &n, sizeof n / 2); std::memcpy(d + ds, reinterpret_cast<const char*>(&n) + sizeof n / 2, sizeof n / 2); }
    }
}
template <class P> void Cdef(const u16* s, ptrdiff_t ss, void* dv, ptrdiff_t ds, int w, int h, int pri, int sec, int damping, int dir, int bits) {
    P* const d = static_cast<P*>(dv);
    const auto log2 = [](int v) { return 31 - __builtin_clz(static_cast<unsigned>(v)); };
    const int ps = pri ? std::max(0, damping - log2(pri)) : 0, xs = sec ? std::max(0, damping - log2(sec)) : 0;
    const bool odd = pri >> (bits - 8) & 1;
    const auto away = [&](int q, int k) { return Cdef_Directions[q & 7][k][0] * ss + Cdef_Directions[q & 7][k][1]; };
    const ptrdiff_t po[2] = {away(dir, 0), away(dir, 1)}, so[4] = {away(dir + 2, 0), away(dir - 2, 0), away(dir + 2, 1), away(dir - 2, 1)};
    const i16 t0 = odd ? 3 : 4, t1 = odd ? 3 : 2;
    const auto run = pri && sec ? (w == 8 ? CdefRun<P, true, true, 8> : CdefRun<P, true, true, 4>) : pri ? (w == 8 ? CdefRun<P, true, false, 8> : CdefRun<P, true, false, 4>)
                     : (w == 8 ? CdefRun<P, false, true, 8> : CdefRun<P, false, true, 4>);
    run(s, ss, d, ds, h, pri, sec, ps, xs, t0, t1, po, so);
}

// ---- restoration ----
template <class P> void Wiener(const u16* s, ptrdiff_t ss, P* d, ptrdiff_t ds, int w, int h, const Lr& u, int bits) {
    i16 f[2][8] = {};
    for (int k = 0; k < 2; ++k) {
        f[k][3] = 128;
        for (int i = 0; i < 3; ++i) { f[k][i] = f[k][6 - i] = u.wiener[k][i]; f[k][3] = static_cast<i16>(f[k][3] - 2 * u.wiener[k][i]); }
    }
    const int r0 = bits == 12 ? 5 : 3, r1 = bits == 12 ? 9 : 11, off = 1 << (bits + 6 - r0), top = (1 << (bits + 8 - r0)) - 1 - off, max = (1 << bits) - 1;
    constexpr int kW = 64;
    alignas(16) i16 mid[(64 + 8) * kW];
    for (int x0 = 0; x0 < w; x0 += kW) {
        const int n = std::min(kW, w - x0);
        for (int y = 0; y < h + 6; ++y) {
            const u16* __restrict q = s + (y - 3) * ss + x0 - 3;
            i16* __restrict o = mid + y * kW;
            for (int x = 0; x < n; ++x) {
                const int v = (f[1][0] * (q[x] + q[x + 6]) + f[1][1] * (q[x + 1] + q[x + 5]) + f[1][2] * (q[x + 2] + q[x + 4]) + f[1][3] * q[x + 3] + (1 << r0 >> 1)) >> r0;
                o[x] = static_cast<i16>(v < -off ? -off : v > top ? top : v);
            }
        }
        for (int y = 0; y < h; ++y) {
            const i16* __restrict m = mid + y * kW;
            P* __restrict o = d + y * ds + x0;
            for (int x = 0; x < n; ++x) {
                const int v = (f[0][0] * (m[x] + m[x + 6 * kW]) + f[0][1] * (m[x + kW] + m[x + 5 * kW]) + f[0][2] * (m[x + 2 * kW] + m[x + 4 * kW]) + f[0][3] * m[x + 3 * kW] + (1 << r1 >> 1)) >> r1;
                o[x] = Clip<P>(v, max);
            }
        }
    }
}
constexpr int kGuidedStride = 64 + 16;
// One of the two box filters (section 7.17.3), for a piece at most 64 samples wide.
void Box(const u16* s, ptrdiff_t ss, int w, int h, int r, int eps, int bits, i32* F) {
    static_assert(kGuidedStride >= 64 + 2);
    i32 A[(64 + 2) * kGuidedStride], Bb[(64 + 2) * kGuidedStride];
    const int n = (2 * r + 1) * (2 * r + 1), n2e = n * n * eps, scale = ((1 << 20) + n2e / 2) / n2e, over = (4096 + n / 2) / n;
    const bool half = r == 2; // only every other row counts
    // sums over columns first
    for (int y = -1; y < h + 1; ++y) {
        if (half && !(y & 1)) continue;
        i32 sa[64 + 8] = {}, sb[64 + 8] = {};
        for (int dy = -r; dy <= r; ++dy) {
            const u16* __restrict q = s + (y + dy) * ss - 3;
            for (int x = 0; x < w + 6; ++x) { sa[x] += q[x] * q[x]; sb[x] += q[x]; }
        }
        i32* __restrict oa = A + (y + 1) * kGuidedStride;
        i32* __restrict ob = Bb + (y + 1) * kGuidedStride;
        for (int x = 0; x < w + 2; ++x) {
            u32 a = 0, b = 0;
            for (int k = -r; k <= r; ++k) { a += static_cast<u32>(sa[x + 2 + k]); b += static_cast<u32>(sb[x + 2 + k]); }
            const int up = bits - 8;
            const u32 ra = up ? (a + (1u << (2 * up) >> 1)) >> (2 * up) : a, rd = up ? (b + (1u << up >> 1)) >> up : b;
            const u32 p = ra * static_cast<u32>(n) > rd * rd ? ra * static_cast<u32>(n) - rd * rd : 0;
            const u32 z = static_cast<u32>((u64{p} * static_cast<u32>(scale) + (1u << 19)) >> 20);
            const u32 a2 = z >= 255 ? 256 : z == 0 ? 1 : ((z << 8) + z / 2) / (z + 1);
            oa[x] = static_cast<i32>(a2);
            ob[x] = static_cast<i32>(((256 - a2) * b * static_cast<u32>(over) + 2048) >> 12);
        }
    }
    for (int y = 0; y < h; ++y) {
        const i32* __restrict a = A + (y + 1) * kGuidedStride + 1;
        const i32* __restrict b = Bb + (y + 1) * kGuidedStride + 1;
        const u16* __restrict q = s + y * ss;
        i32* __restrict o = F + y * 64;
        constexpr int S = kGuidedStride;
        if (half && !(y & 1)) for (int x = 0; x < w; ++x) {
            const i32 ka = 6 * (a[x - S] + a[x + S]) + 5 * (a[x - S - 1] + a[x - S + 1] + a[x + S - 1] + a[x + S + 1]);
            const i32 kb = 6 * (b[x - S] + b[x + S]) + 5 * (b[x - S - 1] + b[x - S + 1] + b[x + S - 1] + b[x + S + 1]);
            o[x] = (ka * q[x] + kb + 256) >> 9;
        } else if (half) for (int x = 0; x < w; ++x) o[x] = ((6 * a[x] + 5 * (a[x - 1] + a[x + 1])) * q[x] + 6 * b[x] + 5 * (b[x - 1] + b[x + 1]) + 128) >> 8;
        else for (int x = 0; x < w; ++x) {
            const i32 ka = 4 * (a[x] + a[x - 1] + a[x + 1] + a[x - S] + a[x + S]) + 3 * (a[x - S - 1] + a[x - S + 1] + a[x + S - 1] + a[x + S + 1]);
            const i32 kb = 4 * (b[x] + b[x - 1] + b[x + 1] + b[x - S] + b[x + S]) + 3 * (b[x - S - 1] + b[x - S + 1] + b[x + S - 1] + b[x + S + 1]);
            o[x] = (ka * q[x] + kb + 256) >> 9;
        }
    }
}
template <class P> void Guided(const u16* s, ptrdiff_t ss, P* d, ptrdiff_t ds, int w, int h, const Lr& u, int bits) {
    const u8* const k = Sgr_Params[u.set];
    const int w0 = u.xqd[0], w1 = u.xqd[1], w2 = 128 - w0 - w1, max = (1 << bits) - 1;
    i32 f0[64 * 64], f1[64 * 64];
    for (int x0 = 0; x0 < w; x0 += 64) {
        const int n = std::min(64, w - x0);
        if (k[0]) Box(s + x0, ss, n, h, k[0], k[1], bits, f0);
        if (k[2]) Box(s + x0, ss, n, h, k[2], k[3], bits, f1);
        for (int y = 0; y < h; ++y) {
            const u16* __restrict q = s + y * ss + x0;
            P* __restrict o = d + y * ds + x0;
            for (int x = 0; x < n; ++x) {
                const i32 v = q[x] << 4;
                const i32 t = w1 * v + w0 * (k[0] ? f0[y * 64 + x] : v) + w2 * (k[2] ? f1[y * 64 + x] : v);
                o[x] = Clip<P>((t + 1024) >> 11, max);
            }
        }
    }
}
template <class P> void Restore(const u16* s, ptrdiff_t ss, void* d, ptrdiff_t ds, int w, int h, const Lr& u, int bits) {
    if (u.type == 1) Wiener<P>(s, ss, static_cast<P*>(d), ds, w, h, u, bits);
    else Guided<P>(s, ss, static_cast<P*>(d), ds, w, h, u, bits);
}

template <class P> constexpr Dsp Table() {
    return {Predict<P>, PredictPut<P>, Put<P>, Average<P>, Masked<P>, Blend<P>, BlendRows<P>, BlendColumns<P>, Transform<P>, Hadamard<P>, Deblock<P>, Direction<P>, Cdef<P>, Restore<P>};
}
constexpr Dsp kTables[2] = {Table<u8>(), Table<u16>()};
