// SPDX-FileCopyrightText: 2026 NEXUS Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Eight samples at a time, for the inner loops of the decoders: VP9's eight-tap filters and loop filter, H.264's half samples.
// Every function gives what its plain counterpart in vp9.cpp or h264.cpp gives, bit for bit. Original NEXUS code.
#pragma once
#include <cstddef>
#include <cstring>

#include "common/types.h"

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace nexus::video::pixels {

#if (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__)) && (defined(__GNUC__) || defined(__clang__))
constexpr bool kFast = true;

// o[i] = the sum over t of s[i + t * step] * f[t], rounded, by 128, kept in 0..255; with `average`, its mean with what is there.
// n: 4 or 8 samples. Nothing past the last sample needed is read.
template <int n> inline void Taps(const u8* s, ptrdiff_t step, const i16* f, u8* o, bool average) {
#if defined(__aarch64__)
    int32x4_t lo = vdupq_n_s32(0), hi = lo;
    for (int t = 0; t < 8; ++t, s += step) {
        u64 b = 0;
        std::memcpy(&b, s, n);
        const int16x8_t v = vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(b)));
        lo = vmlal_n_s16(lo, vget_low_s16(v), f[t]);
        hi = vmlal_n_s16(hi, vget_high_s16(v), f[t]);
    }
    uint8x8_t r = vqmovn_u16(vcombine_u16(vqrshrun_n_s32(lo, 7), vqrshrun_n_s32(hi, 7)));
    u64 b = 0;
    if (average) { std::memcpy(&b, o, n); r = vrhadd_u8(r, vcreate_u8(b)); }
    b = vget_lane_u64(vreinterpret_u64_u8(r), 0);
#else
    const __m128i zero = _mm_setzero_si128();
    __m128i lo = _mm_set1_epi32(64), hi = lo;
    const auto load = [&](const u8* p) {
        long long b = 0;
        std::memcpy(&b, p, n);
        return _mm_cvtsi64_si128(b);
    };
    for (int t = 0; t < 8; t += 2, s += 2 * step) { // two taps in one multiplication
        const __m128i two = _mm_unpacklo_epi8(load(s), load(s + step));
        const __m128i k = _mm_set1_epi32(static_cast<int>(static_cast<u32>(static_cast<u16>(f[t])) | static_cast<u32>(static_cast<u16>(f[t + 1])) << 16));
        lo = _mm_add_epi32(lo, _mm_madd_epi16(_mm_unpacklo_epi8(two, zero), k));
        hi = _mm_add_epi32(hi, _mm_madd_epi16(_mm_unpackhi_epi8(two, zero), k));
    }
    __m128i r = _mm_packs_epi32(_mm_srai_epi32(lo, 7), _mm_srai_epi32(hi, 7));
    r = _mm_packus_epi16(r, r);
    if (average) r = _mm_avg_epu8(r, load(o));
    const long long b = _mm_cvtsi128_si64(r);
#endif
    std::memcpy(o, &b, n);
}

// ---- the loop filter: eight places along an edge ----
typedef i16 V __attribute__((vector_size(16)));
typedef u8 B8 __attribute__((vector_size(8)));
typedef u8 B16 __attribute__((vector_size(16)));

inline V Load(const u8* p) { B8 b; std::memcpy(&b, p, 8); return __builtin_convertvector(b, V); }
inline void Store(u8* p, V v) { const B8 b = __builtin_convertvector(v, B8); std::memcpy(p, &b, 8); } // (values of 0..255)
inline V Pick(V m, V a, V b) { return (a & m) | (b & ~m); } // where m: a, else b
inline V Most(V a, V b) { return Pick(a > b, a, b); }
inline V Far(V a, V b) { const V d = a - b; return Most(d, -d); }
inline V Signed8(V v) { const V lo = v - v - 128, hi = v - v + 127; v = Pick(v < lo, lo, v); return Pick(v > hi, hi, v); }
inline bool Any(V m) { u64 w[2]; std::memcpy(w, &m, 16); return w[0] | w[1]; }

// Rows and columns of 8x8 bytes changed for each other.
inline void Turn(const u8* s, ptrdiff_t st, V (&out)[8]) {
    B16 r[4];
    for (int k = 0; k < 4; ++k) { u64 two[2]; std::memcpy(&two[0], s + k * st, 8); std::memcpy(&two[1], s + (k + 4) * st, 8); std::memcpy(&r[k], two, 16); }
    // r[k]: rows k and k + 4; three rounds of taking bytes in turns
    const auto low = [](B16 a, B16 b) { return __builtin_shufflevector(a, b, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23); };
    const auto high = [](B16 a, B16 b) { return __builtin_shufflevector(a, b, 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31); };
    const auto halves = [](B16 a) { return __builtin_shufflevector(a, a, 0, 8, 1, 9, 2, 10, 3, 11, 4, 12, 5, 13, 6, 14, 7, 15); };
    const B16 a = halves(r[0]), b = halves(r[1]), c = halves(r[2]), d = halves(r[3]); // rows (0,4), (1,5), (2,6), (3,7) by columns
    const B16 e = low(a, c), f = high(a, c), g = low(b, d), h = high(b, d);           // (0,2,4,6), (1,3,5,7): columns 0..3, 4..7
    const B16 q[4] = {low(e, g), high(e, g), low(f, h), high(f, h)};
    u8 bytes[64];
    std::memcpy(bytes, q, 64);
    for (int k = 0; k < 8; ++k) out[k] = Load(bytes + 8 * k);
}

// size: how far the filter may reach (4, 8, 16). The samples lie `across` apart over the edge and `along` apart along it.
inline void Edge(u8* p, ptrdiff_t across, ptrdiff_t along, int size, int limit, int blimit, int thresh) {
    V p3, p2, p1, p0, q0, q1, q2, q3;
    if (across == 1) {
        V t[8];
        Turn(p - 4, along, t);
        p3 = t[0]; p2 = t[1]; p1 = t[2]; p0 = t[3]; q0 = t[4]; q1 = t[5]; q2 = t[6]; q3 = t[7];
    } else {
        p3 = Load(p - 4 * across); p2 = Load(p - 3 * across); p1 = Load(p - 2 * across); p0 = Load(p - across);
        q0 = Load(p); q1 = Load(p + across); q2 = Load(p + 2 * across); q3 = Load(p + 3 * across);
    }
    const V nothing = p0 - p0, one = nothing + 1;
    const V steep = Most(Far(p1, p0), Far(q1, q0));
    const V rough = Most(Most(Most(Far(p3, p2), Far(p2, p1)), Most(Far(q2, q1), Far(q3, q2))), steep);
    const V on = (rough <= nothing + static_cast<i16>(limit)) & (Far(p0, q0) * 2 + (Far(p1, q1) >> 1) <= nothing + static_cast<i16>(blimit));
    if (!Any(on)) return;
    // the short filter
    const V hev = steep > nothing + static_cast<i16>(thresh);
    const V a = p1 - 128, b = p0 - 128, c = q0 - 128, d = q1 - 128;
    const V f = Signed8((Signed8(a - d) & hev) + 3 * (c - b));
    const V f1 = Signed8(f + 4) >> 3, f2 = Signed8(f + 3) >> 3, g = ((f1 + 1) >> 1) & ~hev;
    V out[8] = {p3, p2, Pick(on, Signed8(a + g) + 128, p1), Pick(on, Signed8(b + f2) + 128, p0), Pick(on, Signed8(c - f1) + 128, q0), Pick(on, Signed8(d - g) + 128, q1), q2, q3};
    int from = 2, to = 6; // of `out`, what may have changed
    V flat = nothing;
    if (size > 4) {
        flat = on & (Most(Most(steep, Most(Far(p2, p0), Far(q2, q0))), Most(Far(p3, p0), Far(q3, q0))) <= one);
        if (Any(flat)) {
            from = 1; to = 7;
            out[1] = Pick(flat, (3 * p3 + 2 * p2 + p1 + p0 + q0 + 4) >> 3, out[1]);
            out[2] = Pick(flat, (2 * p3 + p2 + 2 * p1 + p0 + q0 + q1 + 4) >> 3, out[2]);
            out[3] = Pick(flat, (p3 + p2 + p1 + 2 * p0 + q0 + q1 + q2 + 4) >> 3, out[3]);
            out[4] = Pick(flat, (p2 + p1 + p0 + 2 * q0 + q1 + q2 + q3 + 4) >> 3, out[4]);
            out[5] = Pick(flat, (p1 + p0 + q0 + 2 * q1 + q2 + 2 * q3 + 4) >> 3, out[5]);
            out[6] = Pick(flat, (p0 + q0 + q1 + 2 * q2 + 3 * q3 + 4) >> 3, out[6]);
        }
    }
    if (size == 16 && Any(flat)) {
        V v[16];
        if (across == 1) {
            V left[8], right[8];
            Turn(p - 8, along, left);
            Turn(p, along, right);
            for (int k = 0; k < 8; ++k) { v[k] = left[k]; v[k + 8] = right[k]; }
        } else for (int k = 0; k < 16; ++k) v[k] = Load(p + (k - 8) * across);
        V far = nothing;
        for (int k = 0; k < 4; ++k) far = Most(far, Most(Far(v[k], p0), Far(v[15 - k], q0)));
        const V wide = flat & (far <= one);
        if (Any(wide)) {
            V all[16];
            for (int k = 0; k < 16; ++k) all[k] = k >= 4 && k < 12 ? out[k - 4] : v[k];
            V sum = v[0] * 7 + v[1] * 2 + v[2] + v[3] + v[4] + v[5] + v[6] + v[7] + v[8];
            for (int k = 1; k < 15; ++k) { // the mean of fifteen around it, itself twice, edges repeated
                all[k] = Pick(wide, (sum + 8) >> 4, all[k]);
                sum += v[k + 8 < 15 ? k + 8 : 15] - v[k > 7 ? k - 7 : 0] + v[k + 1 < 15 ? k + 1 : 15] - v[k];
            }
            if (across == 1) {
                for (int half = 0; half < 2; ++half) {
                    u8 b8[64], turned[64];
                    for (int k = 0; k < 8; ++k) Store(b8 + 8 * k, all[half * 8 + k]);
                    V t[8];
                    Turn(b8, 8, t);
                    for (int k = 0; k < 8; ++k) Store(turned + 8 * k, t[k]);
                    for (int k = 0; k < 8; ++k) std::memcpy(p + k * along + (half ? 0 : -8), turned + 8 * k, 8);
                }
            } else for (int k = 1; k < 15; ++k) Store(p + (k - 8) * across, all[k]);
            return;
        }
    }
    if (across == 1) {
        u8 b8[64];
        for (int k = 0; k < 8; ++k) Store(b8 + 8 * k, out[k]);
        V t[8];
        Turn(b8, 8, t);
        for (int k = 0; k < 8; ++k) Store(p + k * along - 4, t[k]);
    } else for (int k = from; k < to; ++k) Store(p + (k - 4) * across, out[k]);
}
// ---- H.264's half samples: `n` (2, 4 or 8) at a time, nothing read past the last one needed ----
template <int n> inline V Few(const u8* p) { B8 b = {}; std::memcpy(&b, p, n); return __builtin_convertvector(b, V); }
template <int n> inline void Put(u8* p, V v) { const B8 b = __builtin_convertvector(v, B8); std::memcpy(p, &b, n); }
inline V Clip8(V v) { v = v & ~(v < 0); return Pick(v > 255, v - v + 255, v); }
inline V Six(V a, V b, V c, V d, V e, V f) { return a + f - 5 * (b + e) + 20 * (c + d); }
template <int n> inline void HalfRow(const u8* s, ptrdiff_t step, u8* d) { // between s[0] and s[step]
    Put<n>(d, Clip8((Six(Few<n>(s - 2 * step), Few<n>(s - step), Few<n>(s), Few<n>(s + step), Few<n>(s + 2 * step), Few<n>(s + 3 * step)) + 16) >> 5));
}
template <int n> inline void SixRow(const u8* s, i16* t) { // the same, not yet rounded, for the ones in the middle of four
    const V v = Six(Few<n>(s - 2), Few<n>(s - 1), Few<n>(s), Few<n>(s + 1), Few<n>(s + 2), Few<n>(s + 3));
    std::memcpy(t, &v, 2 * n);
}
template <int n> inline void MiddleRow(const i16* t, u8* d) { // t: six rows of 16
    typedef i32 W __attribute__((vector_size(16)));
    typedef i16 H4 __attribute__((vector_size(8)));
    i32 r[8] = {};
    for (int half = 0; half < n; half += 4) {
        W w[6];
        for (int k = 0; k < 6; ++k) { H4 h = {}; std::memcpy(&h, t + 16 * k + half, 2 * (n < 4 ? n : 4)); w[k] = __builtin_convertvector(h, W); }
        const W five = w[1] + w[4], twenty = w[2] + w[3];
        const W v = (w[0] + w[5] - ((five << 2) + five) + (twenty << 4) + (twenty << 2) + 512) >> 10;
        std::memcpy(r + half, &v, 16);
    }
    V v;
    for (int k = 0; k < 8; ++k) v[k] = static_cast<i16>(r[k]);
    Put<n>(d, Clip8(v));
}
template <int n> inline void MeanRow(const u8* a, const u8* b, u8* d) { Put<n>(d, (Few<n>(a) + Few<n>(b) + 1) >> 1); }
template <int n> inline void ChromaRow(const u8* s, ptrdiff_t below, int a, int b, int c, int e, u8* d) { // weights of the four around, 64 in all
    const auto by = [](V v, int k) { return v * (v - v + static_cast<i16>(k)); };
    Put<n>(d, (by(Few<n>(s), a) + by(Few<n>(s + 1), b) + by(Few<n>(s + below), c) + by(Few<n>(s + below + 1), e) + 32) >> 6);
}
// Calls f with the number of samples in the type (2, 4, 8) for each part of a row of w = 2, 4, 8 or 16.
template <typename F> inline void Parts(int w, const F& f) {
    if (w == 2) f.template operator()<2>(0);
    else if (w == 4) f.template operator()<4>(0);
    else for (int x = 0; x < w; x += 8) f.template operator()<8>(x);
}
#else
constexpr bool kFast = false;
template <int n> inline void Taps(const u8*, ptrdiff_t, const i16*, u8*, bool) {}
inline void Edge(u8*, ptrdiff_t, ptrdiff_t, int, int, int, int) {}
template <int n> inline void HalfRow(const u8*, ptrdiff_t, u8*) {}
template <int n> inline void SixRow(const u8*, i16*) {}
template <int n> inline void MiddleRow(const i16*, u8*) {}
template <int n> inline void MeanRow(const u8*, const u8*, u8*) {}
template <int n> inline void ChromaRow(const u8*, ptrdiff_t, int, int, int, int, u8*) {}
template <typename F> inline void Parts(int, const F&) {}
#endif

} // namespace nexus::video::pixels
