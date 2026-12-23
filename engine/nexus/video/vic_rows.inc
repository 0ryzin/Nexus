// SPDX-License-Identifier: GPL-3.0-or-later
// The loops over a row of VIC (vic.cpp includes this once for any processor, and once more for x86 with AVX2).

// One row of a plane, scaled: n samples from place `at`, `step` apart, between two rows of the plane.
void NEXUS_ROW(PlaneRow)(const std::vector<u8>& p, u32 w, const Taps& y, i64 at, i64 step, u32 n, std::vector<i32>& mid, i32* __restrict out) {
    const u8 *__restrict a = &p[size_t{y.a} * w], *__restrict b = &p[size_t{y.b} * w];
    mid.resize(w);
    i32* __restrict m = mid.data();
    const i32 f = y.f;
    for (u32 x = 0; x < w; ++x) { // 10 bits, and 8 of fraction
        const i32 u = a[x] << 2 | a[x] >> 6, v = b[x] << 2 | b[x] >> 6;
        m[x] = u * (256 - f) + v * f;
    }
    if (step == 65536 && !(at & 0xFFFF) && at >= 0 && (at >> 16) + n <= w) {
        m += at >> 16;
        for (u32 x = 0; x < n; ++x) out[x] = (m[x] + 128) >> 8;
        return;
    }
    if (step == 32768 && !(at & 0x7FFF) && at >= 0 && w > 1) { // chroma at the size of its luma: the samples, and halfway between them
        u32 x = 0;
        if (at & 0x8000) { const Taps t = TapsAt(at, w); out[x++] = ((m[t.a] + m[t.b]) * 128 + 32768) >> 16; at += step; }
        const u32 from = static_cast<u32>(at >> 16), pairs = std::min((n - x) / 2, w - 1 > from ? w - 1 - from : 0);
        i32* __restrict o = out + x;
        for (u32 k = 0; k < pairs; ++k) { o[2 * k] = (m[from + k] + 128) >> 8; o[2 * k + 1] = ((m[from + k] + m[from + k + 1]) * 128 + 32768) >> 16; }
        x += pairs * 2;
        at += i64{pairs} << 16;
        for (; x < n; ++x, at += step) { const Taps t = TapsAt(at, w); out[x] = (m[t.a] * (256 - t.f) + m[t.b] * t.f + 32768) >> 16; }
        return;
    }
    for (u32 x = 0; x < n; ++x, at += step) { const Taps t = TapsAt(at, w); out[x] = (m[t.a] * (256 - t.f) + m[t.b] * t.f + 32768) >> 16; }
}

// (20-bit factors and 10-bit colours: the sum of three fits in 32 bits)
void NEXUS_ROW(MatrixRow)(const i32 (&m)[3][4], int by, i32* __restrict x, i32* __restrict y, i32* __restrict z, u32 n) {
    for (u32 i = 0; i < n; ++i) {
        const i32 a = x[i], b = y[i], d = z[i];
        const i32 u = (((m[0][0] * a + m[0][1] * b + m[0][2] * d) >> by) + m[0][3]) >> 8;
        const i32 v = (((m[1][0] * a + m[1][1] * b + m[1][2] * d) >> by) + m[1][3]) >> 8;
        const i32 w = (((m[2][0] * a + m[2][1] * b + m[2][2] * d) >> by) + m[2][3]) >> 8;
        x[i] = u < 0 ? 0 : u > 1023 ? 1023 : u;
        y[i] = v < 0 ? 0 : v > 1023 ? 1023 : v;
        z[i] = w < 0 ? 0 : w > 1023 ? 1023 : w;
    }
}

// To 32 bits a pixel: each component at its shift; alpha the row's, or one value.
void NEXUS_ROW(PackRow)(const i32* __restrict r, const i32* __restrict g, const i32* __restrict b, const i32* __restrict a, u32* __restrict o, u32 n, int sr, int sg, int sb, int sa, bool one, u32 alpha) {
    const u32 fixed = alpha << sa;
    if (one) for (u32 k = 0; k < n; ++k) o[k] = static_cast<u32>(r[k] >> 2) << sr | static_cast<u32>(g[k] >> 2) << sg | static_cast<u32>(b[k] >> 2) << sb | fixed;
    else for (u32 k = 0; k < n; ++k) o[k] = static_cast<u32>(r[k] >> 2) << sr | static_cast<u32>(g[k] >> 2) << sg | static_cast<u32>(b[k] >> 2) << sb | static_cast<u32>(a[k] >> 2) << sa;
}
