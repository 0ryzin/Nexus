// SPDX-License-Identifier: GPL-3.0-or-later
// Included by av1_dsp.cpp and av1_dsp_avx2.cpp inside a namespace of their own.

typedef i32 V __attribute__((vector_size(16))); // four numbers at a time (what the compiler makes of it depends on the processor)
typedef i16 W __attribute__((vector_size(16)));
#define AV1_IN inline __attribute__((always_inline))
#define AV1_LAMBDA __attribute__((always_inline))

template <class P> AV1_IN P Clip(int v, int max) { return static_cast<P>(v < 0 ? 0 : v > max ? max : v); }

// ---- prediction ----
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
#if defined(__AVX2__)
AV1_IN __m256i Load16(const u8* s) { return _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s))); }
AV1_IN __m256i Load16(const u16* s) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s)); }
AV1_IN __m256i Load16(const i16* s) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s)); }
#endif
#if defined(__SSE2__)
AV1_IN __m128i Load4(const u8* s) { i32 v; std::memcpy(&v, s, 4); return _mm_unpacklo_epi8(_mm_cvtsi32_si128(v), _mm_setzero_si128()); }
AV1_IN __m128i Load4(const u16* s) { return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(s)); }
AV1_IN __m128i Load4(const i16* s) { return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(s)); }
#endif
#if defined(__AVX2__)
AV1_IN __m256i Two(__m128i a, __m128i b) { return _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1); }
// By rows, up to four results, with the four factors in the middle (blocks this small have no others), two rows at a time. Every factor is even.
AV1_IN void RowsOfFour(const u8* s, ptrdiff_t stride, const i16* f, int round, int h, i16* o, ptrdiff_t ostride) {
    const __m256i mask = _mm256_setr_epi8(0, 1, 1, 2, 2, 3, 3, 4, 2, 3, 3, 4, 4, 5, 5, 6, 8, 9, 9, 10, 10, 11, 11, 12, 10, 11, 11, 12, 12, 13, 13, 14);
    const auto pair = [&](int t) { return _mm_set1_epi16(static_cast<i16>(static_cast<u8>(f[t] / 2) | static_cast<u8>(f[t + 1] / 2) << 8)); };
    const __m256i k = _mm256_broadcastsi128_si256(_mm_unpacklo_epi64(pair(2), pair(4))), add = _mm256_set1_epi16(static_cast<i16>(1 << (round - 1) >> 1));
    const __m128i to = _mm_cvtsi32_si128(round - 1);
    const auto at = [](const u8* p) AV1_LAMBDA { return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)); };
    s -= 1;
    for (; h > 0; h -= 2, s += 2 * stride, o += 2 * ostride) {
        const __m256i m = _mm256_maddubs_epi16(_mm256_shuffle_epi8(_mm256_broadcastsi128_si256(_mm_unpacklo_epi64(at(s), h > 1 ? at(s + stride) : at(s))), mask), k);
        const __m256i v = _mm256_sra_epi16(_mm256_add_epi16(_mm256_add_epi16(m, _mm256_shuffle_epi32(m, 0x4E)), add), to);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(o), _mm256_castsi256_si128(v));
        if (h > 1) _mm_storel_epi64(reinterpret_cast<__m128i*>(o + ostride), _mm256_extracti128_si256(v, 1));
    }
}
// By columns, from words: the rows side by side in pairs, which the next rows use again. kPairs: 2 (the four factors in the middle), 3 (six) or 4.
template <int kPairs> AV1_IN void ColumnsOfFour(const i16* s, ptrdiff_t stride, const i16* f, int round, int h, i16* o, ptrdiff_t ostride) {
    const int first = 4 - kPairs; // the first factor that is used
    __m256i k[kPairs], pairs[kPairs];
    for (int t = 0; t < kPairs; ++t) k[t] = _mm256_broadcastsi128_si256(Pair(f[first + 2 * t], f[first + 2 * t + 1]));
    const __m256i add = _mm256_set1_epi32(1 << round >> 1);
    const __m128i to = _mm_cvtsi32_si128(round);
    const auto at = [](const i16* p) AV1_LAMBDA { return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)); };
    s += (first - 3) * stride;
    __m128i last = at(s);
    for (int t = 0; t + 1 < kPairs; ++t) { // rows 2t and 2t + 1, and 2t + 1 and 2t + 2
        const __m128i b = at(s + stride), c = at(s + 2 * stride);
        pairs[t] = Two(_mm_unpacklo_epi16(last, b), _mm_unpacklo_epi16(b, c));
        last = c;
        s += 2 * stride;
    }
    for (; h > 0; h -= 2, s += 2 * stride, o += 2 * ostride) {
        const __m128i b = at(s + stride), c = h > 1 ? at(s + 2 * stride) : b;
        pairs[kPairs - 1] = Two(_mm_unpacklo_epi16(last, b), _mm_unpacklo_epi16(b, c));
        last = c;
        __m256i v = add;
        for (int t = 0; t < kPairs; ++t) v = _mm256_add_epi32(v, _mm256_madd_epi16(pairs[t], k[t]));
        v = _mm256_sra_epi32(v, to);
        v = _mm256_packs_epi32(v, v);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(o), _mm256_castsi256_si128(v));
        if (h > 1) _mm_storel_epi64(reinterpret_cast<__m128i*>(o + ostride), _mm256_extracti128_si256(v, 1));
        for (int t = 0; t + 1 < kPairs; ++t) pairs[t] = pairs[t + 1];
    }
}
template <int kPairs> AV1_IN void ColumnsOfEight(const i16* s, ptrdiff_t stride, const i16* f, int round, int h, i16* o, ptrdiff_t ostride) {
    const int first = 4 - kPairs;
    __m256i k[kPairs], pairs[2 * kPairs - 1]; // (every other one is used for a row)
    for (int t = 0; t < kPairs; ++t) k[t] = _mm256_broadcastsi128_si256(Pair(f[first + 2 * t], f[first + 2 * t + 1]));
    const __m256i add = _mm256_set1_epi32(1 << round >> 1);
    const __m128i to = _mm_cvtsi32_si128(round);
    const auto mixed = [](__m128i a, __m128i b) AV1_LAMBDA { return Two(_mm_unpacklo_epi16(a, b), _mm_unpackhi_epi16(a, b)); };
    s += (first - 3) * stride;
    __m128i last = Load8(s);
    for (int t = 0; t < 2 * kPairs - 2; ++t) { const __m128i b = Load8(s += stride); pairs[t] = mixed(last, b); last = b; }
    for (; h > 0; --h, o += ostride) {
        const __m128i b = Load8(s += stride);
        pairs[2 * kPairs - 2] = mixed(last, b);
        last = b;
        __m256i v = add;
        for (int t = 0; t < kPairs; ++t) v = _mm256_add_epi32(v, _mm256_madd_epi16(pairs[2 * t], k[t]));
        v = _mm256_sra_epi32(v, to);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm_packs_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1)));
        for (int t = 0; t < 2 * kPairs - 2; ++t) pairs[t] = pairs[t + 1];
    }
}
template <int kPairs> AV1_IN void ColumnsOfSixteen(const i16* s, ptrdiff_t stride, const i16* f, int round, int h, i16* o, ptrdiff_t ostride) {
    const int first = 4 - kPairs;
    __m256i k[kPairs], lo[2 * kPairs - 1], hi[2 * kPairs - 1];
    for (int t = 0; t < kPairs; ++t) k[t] = _mm256_broadcastsi128_si256(Pair(f[first + 2 * t], f[first + 2 * t + 1]));
    const __m256i add = _mm256_set1_epi32(1 << round >> 1);
    const __m128i to = _mm_cvtsi32_si128(round);
    s += (first - 3) * stride;
    __m256i last = Load16(s);
    for (int t = 0; t < 2 * kPairs - 2; ++t) { const __m256i b = Load16(s += stride); lo[t] = _mm256_unpacklo_epi16(last, b); hi[t] = _mm256_unpackhi_epi16(last, b); last = b; }
    for (; h > 0; --h, o += ostride) {
        const __m256i b = Load16(s += stride);
        lo[2 * kPairs - 2] = _mm256_unpacklo_epi16(last, b);
        hi[2 * kPairs - 2] = _mm256_unpackhi_epi16(last, b);
        last = b;
        __m256i v = add, w = add;
        for (int t = 0; t < kPairs; ++t) { v = _mm256_add_epi32(v, _mm256_madd_epi16(lo[2 * t], k[t])); w = _mm256_add_epi32(w, _mm256_madd_epi16(hi[2 * t], k[t])); }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(o), _mm256_packs_epi32(_mm256_sra_epi32(v, to), _mm256_sra_epi32(w, to)));
        for (int t = 0; t < 2 * kPairs - 2; ++t) { lo[t] = lo[t + 1]; hi[t] = hi[t + 1]; }
    }
}
template <int kPairs> void Columns(const i16* s, ptrdiff_t stride, const i16* f, int round, int w, int h, i16* o, ptrdiff_t ostride) {
    if (w >= 16) for (int x = 0; x < w; x += 16) ColumnsOfSixteen<kPairs>(s + x, stride, f, round, h, o + x, ostride);
    else if (w == 8) ColumnsOfEight<kPairs>(s, stride, f, round, h, o, ostride);
    else ColumnsOfFour<kPairs>(s, stride, f, round, h, o, ostride);
}
#endif
template <class S> void Filter(const S* s, ptrdiff_t stride, ptrdiff_t step, const i16* f, int round, int w, int h, i16* o, ptrdiff_t ostride) {
#if defined(__AVX2__)
    // (two results wide: two more are written beside them, where there is room in every buffer of words)
    if constexpr (std::is_same_v<S, i16>) if (step == stride && (w >= 8 || w == 4 || w == 2)) {
        if (!f[0] && !f[7]) { if (!f[1] && !f[6]) Columns<2>(s, stride, f, round, w, h, o, ostride); else Columns<3>(s, stride, f, round, w, h, o, ostride); }
        else Columns<4>(s, stride, f, round, w, h, o, ostride);
        return;
    }
    if constexpr (sizeof(S) == 1) if (step == 1 && w <= 4 && round && !(f[0] | f[1] | f[6] | f[7]) && !((f[2] | f[3] | f[4] | f[5]) & 1)) return RowsOfFour(s, stride, f, round, h, o, ostride);
#endif
    s -= 3 * step;
#if defined(__SSE2__)
    const __m128i k[4] = {Pair(f[0], f[1]), Pair(f[2], f[3]), Pair(f[4], f[5]), Pair(f[6], f[7])}, add = _mm_set1_epi32(1 << round >> 1), sh = _mm_cvtsi32_si128(round);
#if defined(__AVX2__)
    if constexpr (sizeof(S) == 1) if (step == 1 && w >= 8 && round && !((f[0] | f[1] | f[2] | f[3] | f[4] | f[5] | f[6] | f[7]) & 1)) {
        // Every factor is even: half of them fit in bytes, and the sums in 16 bits.
        const auto pair = [&](int t) { return _mm256_set1_epi16(static_cast<i16>(static_cast<u8>(f[t] / 2) | static_cast<u8>(f[t + 1] / 2) << 8)); };
        const __m256i q[4] = {pair(0), pair(2), pair(4), pair(6)}, a = _mm256_set1_epi16(static_cast<i16>(1 << (round - 1) >> 1));
        const __m128i to = _mm_cvtsi32_si128(round - 1);
        const __m256i m01 = _mm256_setr_epi8(0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8);
        const __m256i two = _mm256_set1_epi8(2), m23 = _mm256_add_epi8(m01, two), m45 = _mm256_add_epi8(m23, two), m67 = _mm256_add_epi8(m45, two);
        const auto sum = [&](__m256i v) AV1_LAMBDA {
            const __m256i outer = _mm256_add_epi16(_mm256_maddubs_epi16(_mm256_shuffle_epi8(v, m01), q[0]), _mm256_maddubs_epi16(_mm256_shuffle_epi8(v, m67), q[3]));
            const __m256i inner = _mm256_add_epi16(_mm256_maddubs_epi16(_mm256_shuffle_epi8(v, m23), q[1]), _mm256_maddubs_epi16(_mm256_shuffle_epi8(v, m45), q[2]));
            return _mm256_sra_epi16(_mm256_add_epi16(_mm256_add_epi16(outer, inner), a), to);
        };
        const auto at = [](const S* p) AV1_LAMBDA { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); };
        if (!f[0] && !f[7]) { // six factors (all but the sharp filter)
            const __m256i six[3] = {pair(1), pair(3), pair(5)}, one = _mm256_set1_epi8(1), m12 = _mm256_add_epi8(m01, one), m34 = _mm256_add_epi8(m23, one), m56 = _mm256_add_epi8(m45, one);
            const auto sum6 = [&](__m256i v) AV1_LAMBDA {
                const __m256i n = _mm256_add_epi16(_mm256_maddubs_epi16(_mm256_shuffle_epi8(v, m12), six[0]), _mm256_maddubs_epi16(_mm256_shuffle_epi8(v, m56), six[2]));
                return _mm256_sra_epi16(_mm256_add_epi16(_mm256_add_epi16(n, _mm256_maddubs_epi16(_mm256_shuffle_epi8(v, m34), six[1])), a), to);
            };
            for (int y = 0; y < h; ++y, s += stride, o += ostride) {
                if (w >= 16) for (int x = 0; x < w; x += 16) _mm256_storeu_si256(reinterpret_cast<__m256i*>(o + x), sum6(_mm256_inserti128_si256(_mm256_castsi128_si256(at(s + x)), at(s + x + 8), 1)));
                else _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm256_castsi256_si128(sum6(_mm256_castsi128_si256(at(s)))));
            }
            return;
        }
        for (int y = 0; y < h; ++y, s += stride, o += ostride) { // (15 samples for 8 results: no more than there are, but for the last, which is not used)
            if (w >= 16) for (int x = 0; x < w; x += 16) _mm256_storeu_si256(reinterpret_cast<__m256i*>(o + x), sum(_mm256_inserti128_si256(_mm256_castsi128_si256(at(s + x)), at(s + x + 8), 1)));
            else _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm256_castsi256_si128(sum(_mm256_castsi128_si256(at(s)))));
        }
        return;
    }
    if (w >= 16 && !f[0] && !f[7]) { // six factors: three pairs
        const __m128i p[3] = {Pair(f[1], f[2]), Pair(f[3], f[4]), Pair(f[5], f[6])};
        const __m256i q[3] = {_mm256_broadcastsi128_si256(p[0]), _mm256_broadcastsi128_si256(p[1]), _mm256_broadcastsi128_si256(p[2])}, a = _mm256_broadcastsi128_si256(add);
        for (int y = 0; y < h; ++y, s += stride, o += ostride)
            for (int x = 0; x < w; x += 16) {
                __m256i lo = a, hi = a;
                for (int t = 0; t < 3; ++t) {
                    const __m256i u = Load16(s + x + (2 * t + 1) * step), v = Load16(s + x + (2 * t + 2) * step);
                    lo = _mm256_add_epi32(lo, _mm256_madd_epi16(_mm256_unpacklo_epi16(u, v), q[t]));
                    hi = _mm256_add_epi32(hi, _mm256_madd_epi16(_mm256_unpackhi_epi16(u, v), q[t]));
                }
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(o + x), _mm256_packs_epi32(_mm256_sra_epi32(lo, sh), _mm256_sra_epi32(hi, sh)));
            }
        return;
    }
    if (w >= 16) {
        const __m256i q[4] = {_mm256_broadcastsi128_si256(k[0]), _mm256_broadcastsi128_si256(k[1]), _mm256_broadcastsi128_si256(k[2]), _mm256_broadcastsi128_si256(k[3])}, a = _mm256_broadcastsi128_si256(add);
        for (int y = 0; y < h; ++y, s += stride, o += ostride)
            for (int x = 0; x < w; x += 16) {
                __m256i lo = a, hi = a;
                for (int t = 0; t < 4; ++t) {
                    const __m256i u = Load16(s + x + 2 * t * step), v = Load16(s + x + (2 * t + 1) * step);
                    lo = _mm256_add_epi32(lo, _mm256_madd_epi16(_mm256_unpacklo_epi16(u, v), q[t]));
                    hi = _mm256_add_epi32(hi, _mm256_madd_epi16(_mm256_unpackhi_epi16(u, v), q[t]));
                }
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(o + x), _mm256_packs_epi32(_mm256_sra_epi32(lo, sh), _mm256_sra_epi32(hi, sh)));
            }
        return;
    }
#endif
    if (w >= 8) {
        for (int y = 0; y < h; ++y, s += stride, o += ostride)
            for (int x = 0; x < w; x += 8) _mm_storeu_si128(reinterpret_cast<__m128i*>(o + x), Sum8(s + x, step, k, add, sh));
        return;
    }
    if (w == 4) {
        for (int y = 0; y < h; ++y, s += stride, o += ostride) {
            __m128i v = add;
            for (int t = 0; t < 4; ++t) v = _mm_add_epi32(v, _mm_madd_epi16(_mm_unpacklo_epi16(Load4(s + 2 * t * step), Load4(s + (2 * t + 1) * step)), k[t]));
            v = _mm_sra_epi32(v, sh);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(o), _mm_packs_epi32(v, v));
        }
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
        const int r = round1 - 7;
        Filter(s, stride, 1, fx, round0, w, h, out, kPredStride);
        if (r) for (int y = 0; y < h; ++y, out += kPredStride) for (int x = 0; x < w; ++x) out[x] = static_cast<i16>((out[x] + (1 << r >> 1)) >> r);
        return;
    }
#if defined(__AVX2__)
    if constexpr (sizeof(P) == 1) if (!fx && round0 == 3 && !((fy[0] | fy[1] | fy[2] | fy[3] | fy[4] | fy[5] | fy[6] | fy[7]) & 1)) {
        // By columns alone: rows in pairs, with half of each factor (as in Filter), and one rounding (the first pass is exact).
        const auto pair = [&](int t) { return _mm256_set1_epi16(static_cast<i16>(static_cast<u8>(fy[t] / 2) | static_cast<u8>(fy[t + 1] / 2) << 8)); };
        const __m256i q[4] = {pair(0), pair(2), pair(4), pair(6)}, a = _mm256_set1_epi16(static_cast<i16>(1 << (round1 - 5) >> 1));
        const __m128i to = _mm_cvtsi32_si128(round1 - 5);
        for (int x = 0; x < w; x += 16) {
            const bool whole = w - x >= 16;
            const P* i = s + x - 3 * stride;
            const auto row = [&](const P* v) AV1_LAMBDA { return _mm256_castsi128_si256(whole ? _mm_loadu_si128(reinterpret_cast<const __m128i*>(v)) : _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v))); };
            const auto mixed = [](__m256i u, __m256i v) AV1_LAMBDA { // two rows' samples side by side, eight in each half
                const __m128i m = _mm256_castsi256_si128(u), n = _mm256_castsi256_si128(v);
                return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi8(m, n)), _mm_unpackhi_epi8(m, n), 1);
            };
            __m256i last = row(i + 6 * stride), pairs[7], before = row(i);
            for (int k = 0; k < 6; ++k) { const __m256i next = row(i + (k + 1) * stride); pairs[k] = mixed(before, next); before = next; }
            i16* o = out + x;
            for (int y = 0; y < h; ++y, i += stride, o += kPredStride) {
                const __m256i next = row(i + 7 * stride);
                pairs[6] = mixed(last, next);
                last = next;
                const __m256i outer = _mm256_add_epi16(_mm256_maddubs_epi16(pairs[0], q[0]), _mm256_maddubs_epi16(pairs[6], q[3]));
                const __m256i inner = _mm256_add_epi16(_mm256_maddubs_epi16(pairs[2], q[1]), _mm256_maddubs_epi16(pairs[4], q[2]));
                const __m256i v = _mm256_sra_epi16(_mm256_add_epi16(_mm256_add_epi16(outer, inner), a), to);
                if (whole) _mm256_storeu_si256(reinterpret_cast<__m256i*>(o), v);
                else _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm256_castsi256_si128(v));
                for (int k = 0; k < 6; ++k) pairs[k] = pairs[k + 1];
            }
        }
        return;
    }
#endif
    alignas(16) i16 mid[(128 + 8) * 128];
    if (fx) { const int out6 = !fy[0] && !fy[7]; Filter(s - (3 - out6) * stride, stride, 1, fx, round0, w, h + 7 - 2 * out6, mid + out6 * 128, 128); } // (the outer rows are read, and count for nothing, where they are not there)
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
#if defined(__AVX2__)
    if constexpr (sizeof(P) == 1) if (w >= 8 && wa == wb && !(wa & (wa - 1))) { // as much of each (8 bits: their sum has room in 16)
        const __m256i half = _mm256_set1_epi16(static_cast<i16>(1 << (15 - shift + __builtin_ctz(static_cast<unsigned>(wa)))));
        const auto sum = [&](int x) AV1_LAMBDA { return _mm256_mulhrs_epi16(_mm256_add_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + x)), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + x))), half); };
        for (int y = 0; y < h; ++y, a += kPredStride, b += kPredStride, d += dstride) {
            if (w >= 32) for (int x = 0; x < w; x += 32) _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + x), _mm256_permute4x64_epi64(_mm256_packus_epi16(sum(x), sum(x + 16)), 0xD8));
            else if (w == 16) { const __m256i v = sum(0); _mm_storeu_si128(reinterpret_cast<__m128i*>(d), _mm_packus_epi16(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1))); }
            else { const __m128i v = _mm_mulhrs_epi16(_mm_add_epi16(Load8(a), Load8(b)), _mm256_castsi256_si128(half)); _mm_storel_epi64(reinterpret_cast<__m128i*>(d), _mm_packus_epi16(v, v)); }
        }
        return;
    }
#endif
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

// ---- inverse transforms: several at a time, the steps of the specification's section 7.13 ----
constexpr int Cos(int a) {
    a &= 255;
    return a <= 64 ? Cos128_Lookup[a] : a <= 128 ? -Cos128_Lookup[128 - a] : a <= 192 ? -Cos128_Lookup[a - 128] : Cos128_Lookup[256 - a];
}
constexpr int Sin(int a) { return Cos(a - 64); }
constexpr int Brev(int n, int x) { int t = 0; for (int i = 0; i < n; ++i) t |= (x >> i & 1) << (n - 1 - i); return t; }
// What a transform with nothing but its first coefficient adds everywhere (cb: how many bits its columns take).
AV1_IN i32 DcOnly(i32* c, int lw, int lh, int row_shift, int cb) {
    i32 v = c[0];
    c[0] = 0;
    if (lw - lh == 1 || lh - lw == 1) v = (v * 2896 + 2048) >> 12;
    v = (v * 2896 + 2048) >> 12;
    v = (v + (1 << row_shift >> 1)) >> row_shift;
    const i32 top = (1 << (cb - 1)) - 1;
    v = v > top ? top : v < -top - 1 ? -top - 1 : v;
    return (((v * 2896 + 2048) >> 12) + 8) >> 4;
}
#define AV1_LANES 4
namespace by4 {
#include "video/av1_transform.inc"
}
#undef AV1_LANES
#if defined(__AVX2__)
#define AV1_LANES 8
namespace by8 {
#include "video/av1_transform.inc"
}
#undef AV1_LANES
#define AV1_LANES 4
namespace words4 {
#include "video/av1_transform16.inc"
}
#undef AV1_LANES
#define AV1_LANES 8
namespace words8 {
#include "video/av1_transform16.inc"
}
#undef AV1_LANES
#define AV1_LANES 16
namespace words16 {
#include "video/av1_transform16.inc"
}
#undef AV1_LANES
template <class P> void Transform(i32* c, int lw, int lh, int ck, int rk, int row_shift, int rows, int columns, bool dc_only, void* d, ptrdiff_t ds, int bits) {
    if constexpr (sizeof(P) == 1) if (dc_only) { // one number for all of it
        const i32 v = DcOnly(c, lw, lh, row_shift, 16);
        const int w = 1 << lw, h = 1 << lh;
        const __m256i more = _mm256_set1_epi8(static_cast<char>(std::clamp(v, 0, 255))), less = _mm256_set1_epi8(static_cast<char>(std::clamp(-v, 0, 255)));
        u8* o = static_cast<u8*>(d);
        const __m128i more1 = _mm256_castsi256_si128(more), less1 = _mm256_castsi256_si128(less);
        const auto one = [&](__m128i q) AV1_LAMBDA { return _mm_subs_epu8(_mm_adds_epu8(q, more1), less1); };
        if (w >= 32) for (int y = 0; y < h; ++y, o += ds) for (int x = 0; x < w; x += 32) {
            __m256i* const q = reinterpret_cast<__m256i*>(o + x);
            _mm256_storeu_si256(q, _mm256_subs_epu8(_mm256_adds_epu8(_mm256_loadu_si256(q), more), less));
        } else if (w == 16) for (int y = 0; y < h; ++y, o += ds) _mm_storeu_si128(reinterpret_cast<__m128i*>(o), one(_mm_loadu_si128(reinterpret_cast<const __m128i*>(o))));
        else if (w == 8) for (int y = 0; y < h; ++y, o += ds) _mm_storel_epi64(reinterpret_cast<__m128i*>(o), one(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(o))));
        else for (int y = 0; y < h; ++y, o += ds) { int q; std::memcpy(&q, o, 4); q = _mm_cvtsi128_si32(one(_mm_cvtsi32_si128(q))); std::memcpy(o, &q, 4); }
        return;
    }
    if constexpr (sizeof(P) == 1) if (!dc_only) {
        const int least = std::min(lw, lh);
        (least >= 4 ? words16::Transform : least == 3 ? words8::Transform : words4::Transform)(c, lw, lh, ck, rk, row_shift, rows, columns, static_cast<u8*>(d), ds);
        return;
    }
    (lw >= 3 && lh >= 3 ? by8::Transform<P> : by4::Transform<P>)(c, lw, lh, ck, rk, row_shift, rows, columns, dc_only, d, ds, bits);
}
#else
using by4::Transform;
#endif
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
#if defined(__SSE2__)
AV1_IN __m128i Either(__m128i m, __m128i a, __m128i b) { return _mm_or_si128(_mm_and_si128(m, a), _mm_andnot_si128(m, b)); }
AV1_IN void Turn8(__m128i v[8]) { // rows of eight to columns
    __m128i a[8], b[8];
    for (int i = 0; i < 4; ++i) { a[2 * i] = _mm_unpacklo_epi16(v[2 * i], v[2 * i + 1]); a[2 * i + 1] = _mm_unpackhi_epi16(v[2 * i], v[2 * i + 1]); }
    for (int i = 0; i < 2; ++i) {
        b[4 * i] = _mm_unpacklo_epi32(a[4 * i], a[4 * i + 2]); b[4 * i + 1] = _mm_unpackhi_epi32(a[4 * i], a[4 * i + 2]);
        b[4 * i + 2] = _mm_unpacklo_epi32(a[4 * i + 1], a[4 * i + 3]); b[4 * i + 3] = _mm_unpackhi_epi32(a[4 * i + 1], a[4 * i + 3]);
    }
    for (int i = 0; i < 4; ++i) { v[2 * i] = _mm_unpacklo_epi64(b[i], b[i + 4]); v[2 * i + 1] = _mm_unpackhi_epi64(b[i], b[i + 4]); }
}
// The same for eight and for sixteen words.
AV1_IN __m128i Or(__m128i a, __m128i b) { return _mm_or_si128(a, b); }
AV1_IN __m128i And(__m128i a, __m128i b) { return _mm_and_si128(a, b); }
AV1_IN __m128i AndNot(__m128i a, __m128i b) { return _mm_andnot_si128(a, b); }
AV1_IN __m128i SubSat(__m128i a, __m128i b) { return _mm_subs_epu16(a, b); }
AV1_IN __m128i Max16(__m128i a, __m128i b) { return _mm_max_epi16(a, b); }
AV1_IN __m128i Min16(__m128i a, __m128i b) { return _mm_min_epi16(a, b); }
AV1_IN __m128i Greater(__m128i a, __m128i b) { return _mm_cmpgt_epi16(a, b); }
AV1_IN __m128i Add16(__m128i a, __m128i b) { return _mm_add_epi16(a, b); }
AV1_IN __m128i Sub16(__m128i a, __m128i b) { return _mm_sub_epi16(a, b); }
AV1_IN __m128i Left16(__m128i a, int n) { return _mm_slli_epi16(a, n); }
AV1_IN __m128i Right16(__m128i a, int n) { return _mm_srli_epi16(a, n); }
AV1_IN __m128i RightS16(__m128i a, int n) { return _mm_srai_epi16(a, n); }
AV1_IN __m128i Same16(__m128i, int x) { return _mm_set1_epi16(static_cast<i16>(x)); }
AV1_IN int Mask(__m128i a) { return _mm_movemask_epi8(a); }
#if defined(__AVX2__)
AV1_IN __m256i Or(__m256i a, __m256i b) { return _mm256_or_si256(a, b); }
AV1_IN __m256i And(__m256i a, __m256i b) { return _mm256_and_si256(a, b); }
AV1_IN __m256i AndNot(__m256i a, __m256i b) { return _mm256_andnot_si256(a, b); }
AV1_IN __m256i SubSat(__m256i a, __m256i b) { return _mm256_subs_epu16(a, b); }
AV1_IN __m256i Max16(__m256i a, __m256i b) { return _mm256_max_epi16(a, b); }
AV1_IN __m256i Min16(__m256i a, __m256i b) { return _mm256_min_epi16(a, b); }
AV1_IN __m256i Greater(__m256i a, __m256i b) { return _mm256_cmpgt_epi16(a, b); }
AV1_IN __m256i Add16(__m256i a, __m256i b) { return _mm256_add_epi16(a, b); }
AV1_IN __m256i Sub16(__m256i a, __m256i b) { return _mm256_sub_epi16(a, b); }
AV1_IN __m256i Left16(__m256i a, int n) { return _mm256_slli_epi16(a, n); }
AV1_IN __m256i Right16(__m256i a, int n) { return _mm256_srli_epi16(a, n); }
AV1_IN __m256i RightS16(__m256i a, int n) { return _mm256_srai_epi16(a, n); }
AV1_IN __m256i Same16(__m256i, int x) { return _mm256_set1_epi16(static_cast<i16>(x)); }
AV1_IN int Mask(__m256i a) { return _mm256_movemask_epi8(a); }
AV1_IN __m256i Either(__m256i mask, __m256i a, __m256i b) { return _mm256_blendv_epi8(b, a, mask); }
#endif
// Up to eight lines at once, or sixteen: v[0..15] are the samples from eight before the edge to eight after it, each of all lines. What is changed:
// v[8 - n .. 7 + n], n being the result (0: nothing).
template <class M> AV1_IN int DeblockLines(M v[16], int taps, int limit, int blimit, int thresh, int bits) {
    constexpr int kAll = sizeof(M) == 16 ? 0xFFFF : -1;
    const int up = bits - 8;
    const auto same = [](int x) AV1_LAMBDA { return Same16(M{}, x); };
    const auto apart = [](M a, M b) AV1_LAMBDA { return Or(SubSat(a, b), SubSat(b, a)); };
    const auto most = [](M a, M b) AV1_LAMBDA { return Max16(a, b); };
    M* const p = v + 7; // p[-k]: k + 1 before the edge
    M* const q = v + 8;
    const M lim = same(limit << up), d1 = apart(p[-1], p[0]), e1 = apart(q[1], q[0]);
    M worst = most(d1, e1);
    if (taps >= 6) worst = most(worst, most(apart(p[-2], p[-1]), apart(q[2], q[1])));
    if (taps >= 8) worst = most(worst, most(apart(p[-3], p[-2]), apart(q[3], q[2])));
    const M step = Add16(Left16(apart(p[0], q[0]), 1), Right16(apart(p[-1], q[1]), 1));
    const M off = Or(Greater(worst, lim), Greater(step, same(blimit << up)));
    if (Mask(off) == kAll) return 0;
    const M one = same(1 << up);
    M flat = M{};
    if (taps >= 6) {
        M far = most(most(d1, e1), most(apart(p[-2], p[0]), apart(q[2], q[0])));
        if (taps >= 8) far = most(far, most(apart(p[-3], p[0]), apart(q[3], q[0])));
        flat = AndNot(Or(off, Greater(far, one)), same(-1));
    }
    const int all = Mask(off), even = Mask(flat);
    M n[4] = {p[-1], p[0], q[0], q[1]}; // by the short filter
    if ((all | even) != kAll) {
        const M hev = Greater(most(d1, e1), same(thresh << up)), lo = same(-(1 << (bits - 1))), hi = same((1 << (bits - 1)) - 1), mid = same(0x80 << up);
        const auto keep = [&](M x) AV1_LAMBDA { return Min16(Max16(x, lo), hi); };
        const M ps1 = Sub16(p[-1], mid), ps0 = Sub16(p[0], mid), qs0 = Sub16(q[0], mid), qs1 = Sub16(q[1], mid), d = Sub16(qs0, ps0);
        const M f = keep(Add16(And(hev, keep(Sub16(ps1, qs1))), Add16(d, Add16(d, d))));
        const M f1 = RightS16(keep(Add16(f, same(4))), 3), f2 = RightS16(keep(Add16(f, same(3))), 3);
        const M f3 = AndNot(hev, RightS16(Add16(f1, same(1)), 1));
        n[0] = Add16(keep(Add16(ps1, f3)), mid);
        n[1] = Add16(keep(Add16(ps0, f2)), mid);
        n[2] = Add16(keep(Sub16(qs0, f1)), mid);
        n[3] = Add16(keep(Sub16(qs1, f3)), mid);
        for (int i = 0; i < 4; ++i) n[i] = Either(off, v[6 + i], n[i]);
    }
    if (!even) { for (int i = 0; i < 4; ++i) v[6 + i] = n[i]; return 2; }
    const auto sum = [](auto... x) AV1_LAMBDA { M s = M{}; ((s = Add16(s, x)), ...); return s; };
    const auto eighth = [&](M s) AV1_LAMBDA { return Right16(Add16(s, same(4)), 3); };
    const M p0 = p[0], p1 = p[-1], p2 = p[-2], q0 = q[0], q1 = q[1], q2 = q[2];
    if (taps == 6) {
        const M m[4] = {eighth(sum(p2, p2, p2, p1, p1, p0, p0, q0)), eighth(sum(p2, p1, p1, p0, p0, q0, q0, q1)), eighth(sum(p1, p0, p0, q0, q0, q1, q1, q2)), eighth(sum(p0, q0, q0, q1, q1, q2, q2, q2))};
        for (int i = 0; i < 4; ++i) v[6 + i] = Either(flat, m[i], n[i]);
        return 2;
    }
    const M p3 = p[-3], q3 = q[3], middle = sum(p2, p1, p0, q0, q1, q2);
    M m[6] = {eighth(sum(p3, p3, p3, p2, p2, p1, p0, q0)), eighth(sum(p3, p3, p2, p1, p1, p0, q0, q1)), eighth(sum(p3, middle, p0)),
                    eighth(sum(middle, q0, q3)), eighth(sum(p1, p0, q0, q1, q1, q2, q3, q3)), eighth(sum(p0, q0, q1, q2, q2, q3, q3, q3))};
    M flat2 = M{};
    if (taps == 14) {
        const M far = most(most(most(apart(p[-6], p0), apart(q[6], q0)), most(apart(p[-5], p0), apart(q[5], q0))), most(apart(p[-4], p0), apart(q[4], q0)));
        flat2 = AndNot(Greater(far, one), flat);
    }
    M wide[12];
    const bool any = Mask(flat2) != 0;
    if (any) { // thirteen samples around each, the middle three twice: the sum moves on by what comes in and goes out
        const auto at = [&](int k) AV1_LAMBDA { return v[1 + (k < 0 ? 0 : k > 13 ? 13 : k)]; };
        M s = same(8);
        for (int k = -5; k <= 7; ++k) s = Add16(s, at(k));
        for (int i = 1; i < 13; ++i) {
            wide[i - 1] = Right16(sum(s, at(i - 1), at(i), at(i + 1)), 4);
            s = Add16(s, Sub16(at(i + 7), at(i - 6)));
        }
    }
    for (int i = 0; i < 6; ++i) v[5 + i] = Either(flat, m[i], i >= 1 && i <= 4 ? n[i - 1] : v[5 + i]);
    if (!any) return 3;
    for (int i = 0; i < 12; ++i) v[2 + i] = Either(flat2, wide[i], v[2 + i]);
    return 6;
}
template <class P> AV1_IN void Store4(P* to, __m128i v) {
    if constexpr (sizeof(P) == 1) { const int w = _mm_cvtsi128_si32(_mm_packus_epi16(v, v)); std::memcpy(to, &w, 4); } else _mm_storel_epi64(reinterpret_cast<__m128i*>(to), v);
}
template <class P> AV1_IN void Store8(P* to, __m128i v) {
    if constexpr (sizeof(P) == 1) _mm_storel_epi64(reinterpret_cast<__m128i*>(to), _mm_packus_epi16(v, v)); else _mm_storeu_si128(reinterpret_cast<__m128i*>(to), v);
}
#endif
template <class P> void Deblock(void* pv, ptrdiff_t s, ptrdiff_t along, int count, int taps, int limit, int blimit, int thresh, int bits) {
    P* p = static_cast<P*>(pv);
#if defined(__SSE2__)
    if (bits <= 10) { // four or eight lines
#if defined(__AVX2__)
        if (along == 1)
            for (; count >= 16; count -= 16, p += 16) {
                __m256i v[16];
                const int reach = taps == 4 ? 2 : taps == 6 ? 3 : taps == 8 ? 4 : 7;
                for (int k = -reach; k < reach; ++k) v[8 + k] = Load16(p + k * s);
                const int n = DeblockLines(v, taps, limit, blimit, thresh, bits);
                for (int k = -n; k < n; ++k) {
                    if constexpr (sizeof(P) == 1) _mm_storeu_si128(reinterpret_cast<__m128i*>(p + k * s), _mm_packus_epi16(_mm256_castsi256_si128(v[8 + k]), _mm256_extracti128_si256(v[8 + k], 1)));
                    else _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + k * s), v[8 + k]);
                }
            }
#endif
        for (; count > 0; count -= 8, p += 8 * along) {
            const bool four = count < 8;
            __m128i v[16];
            const int reach = taps == 4 ? 2 : taps == 6 ? 3 : taps == 8 ? 4 : 7;
            if (along == 1) {
                for (int k = -reach; k < reach; ++k) v[8 + k] = four ? Load4(p + k * s) : Load8(p + k * s);
                const int n = DeblockLines(v, taps, limit, blimit, thresh, bits);
                for (int k = -n; k < n; ++k) if (four) Store4(p + k * s, v[8 + k]); else Store8(p + k * s, v[8 + k]);
            } else { // lines side by side in memory are rows here
                const int lines = four ? 4 : 8;
                const auto load = [&](int from) AV1_LAMBDA {
                    __m128i* const w = v + 8 + from;
                    for (int y = 0; y < 8; ++y) w[y] = y < lines ? Load8(p + y * along + from) : _mm_setzero_si128();
                    Turn8(w);
                };
                const auto store = [&](int from) AV1_LAMBDA {
                    __m128i w[8];
                    for (int y = 0; y < 8; ++y) w[y] = v[8 + from + y];
                    Turn8(w);
                    for (int y = 0; y < lines; ++y) Store8(p + y * along + from, w[y]);
                };
                if (reach <= 4) load(-4); else { load(-8); load(0); }
                const int n = DeblockLines(v, taps, limit, blimit, thresh, bits);
                if (n > 4) { store(-8); store(0); } else if (n) store(-4);
            }
        }
        return;
    }
#endif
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
// Sixteen samples at a time where the processor can (two rows of eight, four of four), else eight.
#if defined(__AVX2__)
constexpr int kAtOnce = 16;
#else
constexpr int kAtOnce = 8;
#endif
typedef i16 X __attribute__((vector_size(2 * kAtOnce)));
typedef u64 Parts __attribute__((vector_size(2 * kAtOnce)));
template <int Wide> AV1_IN X Rows(const u16* a, ptrdiff_t stride) {
    if constexpr (Wide == kAtOnce) { X v; std::memcpy(&v, a, sizeof v); return v; }
    else {
        const auto part = [&](int k) AV1_LAMBDA { u64 q; std::memcpy(&q, Wide == 8 ? a + (k >> 1) * stride + (k & 1) * 4 : a + k * stride, 8); return q; };
#if defined(__AVX2__)
        if constexpr (Wide == 8) return reinterpret_cast<X>(_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a))), _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + stride)), 1));
        else return reinterpret_cast<X>(Parts{part(0), part(1), part(2), part(3)});
#else
        return reinterpret_cast<X>(Parts{part(0), part(1)});
#endif
    }
}
AV1_IN X Least(X a, X b) { return a < b ? a : b; }
AV1_IN X Most(X a, X b) { return a > b ? a : b; }
// With one kind of taps alone the result lies between the sample and its neighbours by itself: only both together are held there.
template <class P, bool Pri, bool Sec, int Wide> void CdefRun(const u16* s, ptrdiff_t ss, P* d, ptrdiff_t ds, int h, int pri, int sec, int ps, int xs, i16 t0, i16 t1, const ptrdiff_t* po, const ptrdiff_t* so) {
    constexpr int rows = kAtOnce / Wide;
    const auto all = [](int q) AV1_LAMBDA { return X{} + static_cast<i16>(q); };
    const X none = all(kCdefAway), zero = all(0), vp = all(pri), vs = all(sec), p0 = all(t0), p1 = all(t1), eight = all(8);
    for (int y = 0; y < h; y += rows, s += rows * ss, d += rows * ds) {
        const X x = Rows<Wide>(s, ss);
        X hi = x, lo = x;
        const auto one = [&](ptrdiff_t at, X strength, int shift) AV1_LAMBDA {
            const X p = Rows<Wide>(s + at, ss), there = p != none;
            if constexpr (Pri && Sec) { hi = Most(hi, p & there); lo = Least(lo, p); } // (what is away is above everything)
            const X diff = (p - x) & there, neg = diff >> 15, mag = (diff ^ neg) - neg;
            const X v = Least(mag, Most(zero, strength - (mag >> shift)));
            return (v ^ neg) - neg;
        };
        X sum = zero;
        if constexpr (Pri) sum += (one(po[0], vp, ps) + one(-po[0], vp, ps)) * p0 + (one(po[1], vp, ps) + one(-po[1], vp, ps)) * p1;
        if constexpr (Sec) {
            const X near = one(so[0], vs, xs) + one(-so[0], vs, xs) + one(so[1], vs, xs) + one(-so[1], vs, xs);
            sum += near + near + one(so[2], vs, xs) + one(-so[2], vs, xs) + one(so[3], vs, xs) + one(-so[3], vs, xs);
        }
        X r = x + ((sum + eight + (sum >> 15)) >> 4);
        if constexpr (Pri && Sec) r = Most(lo, Least(hi, r));
        typedef P N __attribute__((vector_size(kAtOnce * sizeof(P))));
        const N n = __builtin_convertvector(r, N);
        P t[kAtOnce];
        std::memcpy(t, &n, sizeof t);
        for (int k = 0; k < rows; ++k) std::memcpy(d + k * ds, t + k * Wide, Wide * sizeof(P));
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

// Blocks of bytes with nothing missing around them (see Dsp::cdef_inside), in bytes throughout: four rows of eight, or four of four of two
// planes. What the taps add and what they take away is summed apart; neither gets past 228 (12 * 15 + 12 * 4), and rounding is the same for both.
#if defined(__AVX2__)
template <bool Two> AV1_IN __m256i CdefBytes(const u8* a, const u8* b, ptrdiff_t st) {
    if constexpr (Two) {
        const auto four = [st](const u8* q) AV1_LAMBDA {
            const auto at = [](const u8* w) AV1_LAMBDA { int v; std::memcpy(&v, w, 4); return v; };
            return _mm_unpacklo_epi64(_mm_insert_epi32(_mm_cvtsi32_si128(at(q)), at(q + st), 1), _mm_insert_epi32(_mm_cvtsi32_si128(at(q + 2 * st)), at(q + 3 * st), 1));
        };
        return _mm256_inserti128_si256(_mm256_castsi128_si256(four(a)), four(b), 1);
    } else {
        const auto two = [st](const u8* q) AV1_LAMBDA { long long v[2]; std::memcpy(v, q, 8); std::memcpy(v + 1, q + st, 8); return _mm_set_epi64x(v[1], v[0]); };
        return _mm256_inserti128_si256(_mm256_castsi128_si256(two(a)), two(a + 2 * st), 1);
    }
}
template <bool Two, bool Pri, bool Sec> AV1_IN void CdefInsideOne(const u8* a, const u8* b, ptrdiff_t ss, u8* d, u8* e, ptrdiff_t ds, const ptrdiff_t* po, const ptrdiff_t* so, int pri, int sec, int ps, int xs) {
    const __m256i vp = _mm256_set1_epi8(static_cast<char>(pri)), vs = _mm256_set1_epi8(static_cast<char>(sec));
    const __m256i mp = _mm256_set1_epi8(static_cast<char>(0xFF >> ps)), ms = _mm256_set1_epi8(static_cast<char>(0xFF >> xs)), eight = _mm256_set1_epi8(8), low = _mm256_set1_epi8(15);
    const __m128i np = _mm_cvtsi32_si128(ps), ns = _mm_cvtsi32_si128(xs);
    for (int y = 0; y < (Two ? 4 : 8); y += 4, a += 4 * ss, d += 4 * ds) {
        const __m256i x = CdefBytes<Two>(a, b, ss);
        __m256i hi = x, lo = x;
        struct Sum { __m256i up = _mm256_setzero_si256(), down = _mm256_setzero_si256(); };
        const auto one = [&](Sum& to, ptrdiff_t at, __m256i strength, __m128i shift, __m256i mask) AV1_LAMBDA {
            const __m256i p = CdefBytes<Two>(a + at, b + at, ss), up = _mm256_subs_epu8(p, x), down = _mm256_subs_epu8(x, p), far = _mm256_or_si256(up, down);
            if constexpr (Pri && Sec) { hi = _mm256_max_epu8(hi, p); lo = _mm256_min_epu8(lo, p); }
            const __m256i v = _mm256_subs_epu8(strength, _mm256_and_si256(_mm256_srl_epi16(far, shift), mask)); // (no more than how far it is)
            to.up = _mm256_add_epi8(to.up, _mm256_min_epu8(v, up));
            to.down = _mm256_add_epi8(to.down, _mm256_min_epu8(v, down));
        };
        Sum all;
        if constexpr (Pri) {
            Sum near, far;
            one(near, po[0], vp, np, mp); one(near, -po[0], vp, np, mp);
            one(far, po[1], vp, np, mp); one(far, -po[1], vp, np, mp);
            const auto weigh = [&](__m256i n, __m256i f) AV1_LAMBDA { // 4 and 2, or 3 and 3
                if (pri & 1) { const __m256i t = _mm256_add_epi8(n, f); return _mm256_add_epi8(t, _mm256_add_epi8(t, t)); }
                const __m256i t = _mm256_add_epi8(_mm256_add_epi8(n, n), f);
                return _mm256_add_epi8(t, t);
            };
            all = {weigh(near.up, far.up), weigh(near.down, far.down)};
        }
        if constexpr (Sec) {
            Sum near;
            one(near, so[0], vs, ns, ms); one(near, -so[0], vs, ns, ms); one(near, so[1], vs, ns, ms); one(near, -so[1], vs, ns, ms);
            all.up = _mm256_add_epi8(all.up, _mm256_add_epi8(near.up, near.up));
            all.down = _mm256_add_epi8(all.down, _mm256_add_epi8(near.down, near.down));
            one(all, so[2], vs, ns, ms); one(all, -so[2], vs, ns, ms); one(all, so[3], vs, ns, ms); one(all, -so[3], vs, ns, ms);
        }
        const auto round = [&](__m256i v) AV1_LAMBDA { return _mm256_and_si256(_mm256_srli_epi16(_mm256_add_epi8(v, eight), 4), low); };
        __m256i r = _mm256_subs_epu8(_mm256_adds_epu8(x, round(_mm256_subs_epu8(all.up, all.down))), round(_mm256_subs_epu8(all.down, all.up)));
        if constexpr (Pri && Sec) r = _mm256_max_epu8(lo, _mm256_min_epu8(hi, r));
        const __m128i first = _mm256_castsi256_si128(r), second = _mm256_extracti128_si256(r, 1);
        if constexpr (Two) {
            alignas(16) u8 t[32];
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(t), r);
            for (int k = 0; k < 4; ++k) { std::memcpy(d + k * ds, t + 4 * k, 4); std::memcpy(e + k * ds, t + 16 + 4 * k, 4); }
        } else {
            const auto put = [](u8* to, __m128i v) AV1_LAMBDA { _mm_storel_epi64(reinterpret_cast<__m128i*>(to), v); };
            const auto put_high = [](u8* to, __m128i v) AV1_LAMBDA { _mm_storel_epi64(reinterpret_cast<__m128i*>(to), _mm_unpackhi_epi64(v, v)); };
            put(d, first); put_high(d + ds, first); put(d + 2 * ds, second); put_high(d + 3 * ds, second);
        }
    }
}
template <bool Two> void CdefInsideOf(const u8* s, const u8* s2, ptrdiff_t ss, u8* d, u8* d2, ptrdiff_t ds, const CdefPlace* at, int n, int sec, int damping) {
    ptrdiff_t off[12][2]; // by direction, with two more on each side
    for (int q = 0; q < 12; ++q) for (int k = 0; k < 2; ++k) off[q][k] = Cdef_Directions[(q - 2) & 7][k][0] * ss + Cdef_Directions[(q - 2) & 7][k][1];
    const auto log2 = [](int v) { return 31 - __builtin_clz(static_cast<unsigned>(v)); };
    const int xs = sec ? std::max(0, damping - log2(sec)) : 0;
    for (int i = 0; i < n; ++i) {
        const CdefPlace& c = at[i];
        const int pri = c.pri, ps = pri ? std::max(0, damping - log2(pri)) : 0;
        const ptrdiff_t from = c.y * ss + c.x, to = c.y * ds + c.x, *const po = off[c.dir + 2];
        const ptrdiff_t so[4] = {off[c.dir + 4][0], off[c.dir][0], off[c.dir + 4][1], off[c.dir][1]};
        const u8* const b = Two ? s2 + from : s + from; // (one plane: not looked at)
        u8* const e = Two ? d2 + to : nullptr;
        if (pri && sec) CdefInsideOne<Two, true, true>(s + from, b, ss, d + to, e, ds, po, so, pri, sec, ps, xs);
        else if (pri) CdefInsideOne<Two, true, false>(s + from, b, ss, d + to, e, ds, po, so, pri, sec, ps, xs);
        else if (sec) CdefInsideOne<Two, false, true>(s + from, b, ss, d + to, e, ds, po, so, pri, sec, ps, xs);
    }
}
void CdefInside(const void* s, const void* s2, ptrdiff_t ss, void* d, void* d2, ptrdiff_t ds, const CdefPlace* at, int n, int sec, int damping) {
    const auto in = [](const void* p) { return static_cast<const u8*>(p); };
    const auto out = [](void* p) { return static_cast<u8*>(p); };
    if (s2) CdefInsideOf<true>(in(s), in(s2), ss, out(d), out(d2), ds, at, n, sec, damping);
    else CdefInsideOf<false>(in(s), nullptr, ss, out(d), nullptr, ds, at, n, sec, damping);
}
constexpr auto kCdefInside = CdefInside;
#else
constexpr void (*kCdefInside)(const void*, const void*, ptrdiff_t, void*, void*, ptrdiff_t, const CdefPlace*, int, int, int) = nullptr;
#endif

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

template <class P> void Words(const void* s, u16* __restrict d, int n) { const P* __restrict const p = static_cast<const P*>(s); for (int i = 0; i < n; ++i) d[i] = p[i]; }

template <class P> constexpr Dsp Table() {
    return {Predict<P>, PredictPut<P>, Put<P>, Average<P>, Masked<P>, Blend<P>, BlendRows<P>, BlendColumns<P>, Transform<P>, Hadamard<P>, Deblock<P>, Direction<P>, Cdef<P>, sizeof(P) == 1 ? kCdefInside : nullptr, Words<P>, Restore<P>};
}
constexpr Dsp kTables[2] = {Table<u8>(), Table<u16>()};
