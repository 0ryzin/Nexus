// SPDX-License-Identifier: GPL-3.0-or-later
// Included by av1_dsp.inc inside a namespace of its own, for pictures of 8 bits and processors with AVX2: the inverse transforms over
// 16-bit numbers, AV1_LANES (4, 8 or 16) at a time. All that a film's transforms make on the way fits into 16 bits (the specification asks
// that of it, section 7.13.3); a damaged film's numbers stop at the ends. Original NEXUS code.
#if AV1_LANES == 16
typedef __m256i V;
#define AV1_M(name) _mm256_##name
AV1_IN V Zero() { return _mm256_setzero_si256(); }
#else
typedef __m128i V;
#define AV1_M(name) _mm_##name
AV1_IN V Zero() { return _mm_setzero_si128(); }
#endif
AV1_IN V Set(int v) { return AV1_M(set1_epi16)(static_cast<i16>(v)); }
AV1_IN V Plus(V a, V b) { return AV1_M(adds_epi16)(a, b); }
AV1_IN V Minus(V a, V b) { return AV1_M(subs_epi16)(a, b); }
AV1_IN V Scaled(V a, int k) { return AV1_M(mulhrs_epi16)(a, Set(k)); } // (a k + 2^14) >> 15
struct Range {};
AV1_IN V Two(int a, int b) { return AV1_M(set1_epi32)(static_cast<int>(static_cast<u32>(a & 0xFFFF) | static_cast<u32>(b) << 16)); }
AV1_IN V Down(V lo, V hi) { // products' sums: rounded, and as 16 bits again
    const V half = AV1_M(set1_epi32)(2048);
    lo = AV1_M(srai_epi32)(AV1_M(add_epi32)(lo, half), 12);
#if AV1_LANES == 4
    (void)hi;
    return _mm_packs_epi32(lo, lo);
#else
    return AV1_M(packs_epi32)(lo, AV1_M(srai_epi32)(AV1_M(add_epi32)(hi, half), 12));
#endif
}
AV1_IN V High(V a, V b) {
#if AV1_LANES == 4
    (void)b; return a;
#else
    return AV1_M(unpackhi_epi16)(a, b);
#endif
}
template <int angle, bool flip> AV1_IN void B(V& a, V& b) { // x = a cos - b sin, y = a sin + b cos
    constexpr int c = Cos(angle), s = Sin(angle);
    const V lo = AV1_M(unpacklo_epi16)(a, b), hi = High(a, b), p = Two(c, -s), q = Two(s, c);
    const V x = Down(AV1_M(madd_epi16)(lo, p), AV1_M(madd_epi16)(hi, p)), y = Down(AV1_M(madd_epi16)(lo, q), AV1_M(madd_epi16)(hi, q));
    a = flip ? y : x;
    b = flip ? x : y;
}
AV1_IN void H(V& a, V& b, bool flip, const Range&) {
    V& p = flip ? b : a; V& q = flip ? a : b;
    const V x = p, y = q;
    p = Plus(x, y);
    q = Minus(x, y);
}
#include "video/av1_steps.inc"
void Adst4(V* T) {
    const V a = T[0], b = T[1], c = T[2], d = T[3];
    const V acl = AV1_M(unpacklo_epi16)(a, c), ach = High(a, c), bdl = AV1_M(unpacklo_epi16)(b, d), bdh = High(b, d);
    const auto of = [&](int ka, int kb, int kc, int kd) AV1_LAMBDA {
        const V p = Two(ka, kc), q = Two(kb, kd);
        return Down(AV1_M(add_epi32)(AV1_M(madd_epi16)(acl, p), AV1_M(madd_epi16)(bdl, q)), AV1_M(add_epi32)(AV1_M(madd_epi16)(ach, p), AV1_M(madd_epi16)(bdh, q)));
    };
    T[0] = of(1321, 3344, 3803, 2482);
    T[1] = of(2482, 3344, -1321, -3803);
    T[2] = of(3344, 0, -3344, 3344);
    T[3] = of(1321 + 2482, -3344, 3803 - 1321, 2482 - 3803);
}
void OneWay(V* T, int kind, int n) {
    const Range r;
    if (kind == 0) {
        switch (n) { case 2: return Dct<2>(T, r); case 3: return Dct<3>(T, r); case 4: return Dct<4>(T, r); case 5: return Dct<5>(T, r); default: return Dct<6>(T, r); }
    }
    if (kind != 3) { if (n == 2) Adst4(T); else if (n == 3) Adst8(T, r); else Adst16(T, r); return; }
    switch (n) { // times the square root of 2 by n - 1, as whole ones and a rest
    case 2: for (int i = 0; i < 4; ++i) T[i] = Plus(T[i], Scaled(T[i], (5793 - 4096) * 8)); return;
    case 3: for (int i = 0; i < 8; ++i) T[i] = Plus(T[i], T[i]); return;
    case 4: for (int i = 0; i < 16; ++i) T[i] = Plus(Plus(T[i], T[i]), Scaled(T[i], (11586 - 8192) * 8)); return;
    default: for (int i = 0; i < 32; ++i) { const V v = Plus(T[i], T[i]); T[i] = Plus(v, v); } return;
    }
}
AV1_IN void Transpose(V* t) {
#if AV1_LANES == 4
    const V a = _mm_unpacklo_epi16(t[0], t[1]), b = _mm_unpacklo_epi16(t[2], t[3]), x = _mm_unpacklo_epi32(a, b), y = _mm_unpackhi_epi32(a, b);
    t[0] = x; t[1] = _mm_unpackhi_epi64(x, x); t[2] = y; t[3] = _mm_unpackhi_epi64(y, y);
#else
    constexpr int L = AV1_LANES;
    V a[L], b[L], c[L];
    for (int i = 0; i < L; i += 2) { a[i] = AV1_M(unpacklo_epi16)(t[i], t[i + 1]); a[i + 1] = AV1_M(unpackhi_epi16)(t[i], t[i + 1]); }
    for (int i = 0; i < L; i += 4) for (int k = 0; k < 2; ++k) { b[i + 2 * k] = AV1_M(unpacklo_epi32)(a[i + k], a[i + 2 + k]); b[i + 2 * k + 1] = AV1_M(unpackhi_epi32)(a[i + k], a[i + 2 + k]); }
    for (int i = 0; i < L; i += 8) for (int k = 0; k < 4; ++k) { c[i + 2 * k] = AV1_M(unpacklo_epi64)(b[i + k], b[i + 4 + k]); c[i + 2 * k + 1] = AV1_M(unpackhi_epi64)(b[i + k], b[i + 4 + k]); }
#if AV1_LANES == 8
    for (int i = 0; i < 8; ++i) t[i] = c[i];
#else
    for (int i = 0; i < 8; ++i) { t[i] = _mm256_permute2x128_si256(c[i], c[i + 8], 0x20); t[i + 8] = _mm256_permute2x128_si256(c[i], c[i + 8], 0x31); }
#endif
#endif
}
AV1_IN V Take(i32* c) { // coefficients, which are zeroed
#if AV1_LANES == 16
    __m256i* const p = reinterpret_cast<__m256i*>(c);
    const V v = _mm256_permute4x64_epi64(_mm256_packs_epi32(_mm256_loadu_si256(p), _mm256_loadu_si256(p + 1)), 0xD8);
    _mm256_storeu_si256(p, Zero()); _mm256_storeu_si256(p + 1, Zero());
#else
    __m128i* const p = reinterpret_cast<__m128i*>(c);
    const V v = _mm_packs_epi32(_mm_loadu_si128(p), AV1_LANES == 8 ? _mm_loadu_si128(p + 1) : Zero());
    _mm_storeu_si128(p, Zero()); if (AV1_LANES == 8) _mm_storeu_si128(p + 1, Zero());
#endif
    return v;
}
AV1_IN V Load(const i16* p) {
#if AV1_LANES == 16
    return _mm256_load_si256(reinterpret_cast<const __m256i*>(p));
#elif AV1_LANES == 8
    return _mm_load_si128(reinterpret_cast<const __m128i*>(p));
#else
    return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p));
#endif
}
AV1_IN void Store(i16* p, V v) {
#if AV1_LANES == 16
    _mm256_store_si256(reinterpret_cast<__m256i*>(p), v);
#elif AV1_LANES == 8
    _mm_store_si128(reinterpret_cast<__m128i*>(p), v);
#else
    _mm_storel_epi64(reinterpret_cast<__m128i*>(p), v);
#endif
}
AV1_IN V Reversed(V v) {
#if AV1_LANES == 4
    return _mm_shufflelo_epi16(v, 0x1B);
#else
    const __m128i turn = _mm_set_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
#if AV1_LANES == 8
    return _mm_shuffle_epi8(v, turn);
#else
    return _mm256_permute4x64_epi64(_mm256_shuffle_epi8(v, _mm256_broadcastsi128_si256(turn)), 0x4E);
#endif
#endif
}
AV1_IN void Onto(u8* o, V v) {
#if AV1_LANES == 16
    const V s = _mm256_adds_epi16(v, _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(o))));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm_packus_epi16(_mm256_castsi256_si128(s), _mm256_extracti128_si256(s, 1)));
#elif AV1_LANES == 8
    const V s = _mm_adds_epi16(v, _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(o))));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(o), _mm_packus_epi16(s, s));
#else
    int q;
    std::memcpy(&q, o, 4);
    const V s = _mm_adds_epi16(v, _mm_cvtepu8_epi16(_mm_cvtsi32_si128(q)));
    q = _mm_cvtsi128_si32(_mm_packus_epi16(s, s));
    std::memcpy(o, &q, 4);
#endif
}
void Transform(i32* c, int lw, int lh, int ck, int rk, int row_shift, int rows, int columns, u8* d, ptrdiff_t ds) {
    const int w = 1 << lw, h = 1 << lh, in = w < 32 ? w : 32;
    constexpr int L = AV1_LANES;
    alignas(32) i16 mid[64 * 64]; // the rows' results
    V T[64];
    rows = (rows + L - 1) & -L;
    columns = (columns + L - 1) & -L;
    for (int y = 0; y < rows; y += L) {
        for (int x = 0; x < columns; x += L) {
            for (int k = 0; k < L; ++k) T[x + k] = Take(c + (y + k) * in + x);
            Transpose(T + x);
        }
        if (lw - lh == 1 || lh - lw == 1) for (int x = 0; x < columns; ++x) T[x] = Scaled(T[x], 2896 * 8);
        for (int x = columns; x < w; ++x) T[x] = Zero();
        OneWay(T, rk, lw);
        for (int x = 0; x < w; x += L) {
            if (row_shift) for (int k = 0; k < L; ++k) T[x + k] = Scaled(T[x + k], 1 << (15 - row_shift));
            Transpose(T + x);
            for (int k = 0; k < L; ++k) Store(mid + (y + k) * w + x, T[x + k]);
        }
    }
    const bool lr = rk == 2, ud = ck == 2;
    for (int x = 0; x < w; x += L) {
        for (int y = 0; y < rows; ++y) T[y] = Load(mid + y * w + x);
        for (int y = rows; y < h; ++y) T[y] = Zero();
        OneWay(T, ck, lh);
        u8* o = d + (lr ? w - L - x : x);
        for (int y = 0; y < h; ++y, o += ds) {
            const V v = Scaled(T[ud ? h - 1 - y : y], 2048); // (v + 8) >> 4
            Onto(o, lr ? Reversed(v) : v);
        }
    }
}
#undef AV1_M
