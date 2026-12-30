// SPDX-License-Identifier: GPL-3.0-or-later
// The arithmetic of AV1 (see av1.h): what is done to samples, apart from the reading of the stream. av1_dsp.inc is compiled
// once for every x86-64 processor (or ARM64) and once more for those with AVX2; Av1Dsp::For picks. Original NEXUS code.
#pragma once

#include <cstddef>

#include "common/types.h"

namespace nexus::video::av1 {

constexpr int kPredStride = 128;

struct Lr { // what the restoration filters need of a unit
    int type = 0;           // 1 Wiener, 2 self guided
    i8 wiener[2][3] = {};   // vertical, horizontal
    u8 set = 0;
    i8 xqd[2] = {};
};

// Strides in samples. `p` points to samples: bytes or, in the tables for more than 8 bits, words.
struct CdefPlace { u16 x, y; u8 dir, pri; }; // a block of 8x8 (4x4) samples of a plane, and what is done to it

struct Dsp {
    // An eight-tap prediction of w x h into 16-bit words with kPredStride (rounding: after the first pass, after the second). fx, fy: the filters, or null for whole samples.
    // The source has 3 samples before and 4 after in each direction that has a filter.
    void (*predict)(const void* s, ptrdiff_t stride, int w, int h, const i16* fx, const i16* fy, int round0, int round1, i16* out);
    // The same for one prediction, straight into the picture.
    void (*predict_put)(const void* s, ptrdiff_t stride, int w, int h, const i16* fx, const i16* fy, int round0, int round1, void* d, ptrdiff_t dstride, int max);
    void (*put)(const i16* a, int w, int h, void* d, ptrdiff_t dstride, int max); // clipped
    void (*average)(const i16* a, const i16* b, int w, int h, int wa, int wb, int shift, void* d, ptrdiff_t dstride, int max); // a*wa + b*wb
    void (*masked)(const i16* a, const i16* b, const u8* mask, ptrdiff_t mstride, int sx, int sy, int w, int h, int shift, void* d, ptrdiff_t dstride, int max);
    void (*blend)(void* d, ptrdiff_t dstride, const void* s, ptrdiff_t sstride, const u8* mask, ptrdiff_t mstride, int sx, int sy, int w, int h); // d = (m*d + (64-m)*s) / 64
    void (*blend_rows)(void* d, ptrdiff_t dstride, const void* s, ptrdiff_t sstride, const u8* m, int w, int h);    // a weight for each row
    void (*blend_columns)(void* d, ptrdiff_t dstride, const void* s, ptrdiff_t sstride, const u8* m, int w, int h);
    // Adds the inverse transform of `c` (32 words a row; zeroed afterwards) to the picture.
    // kinds: 0 DCT, 1 ADST, 2 flipped ADST, 3 identity; rows, columns: how far there is something in it.
    void (*transform)(i32* c, int log2w, int log2h, int column_kind, int row_kind, int row_shift, int rows, int columns, bool dc_only, void* d, ptrdiff_t dstride, int bits);
    void (*hadamard)(i32* c, void* d, ptrdiff_t dstride, int bits); // lossless
    // An edge of 4 samples: `step` over the edge, `along` it. taps: 4, 6, 8 or 14.
    void (*deblock)(void* p, ptrdiff_t step, ptrdiff_t along, int count, int taps, int limit, int blimit, int thresh, int bits);
    int (*direction)(const void* p, ptrdiff_t stride, int bits, u32* variance);
    // s: words, kCdefAway where nothing is; a block of w x h.
    void (*cdef)(const u16* s, ptrdiff_t sstride, void* d, ptrdiff_t dstride, int w, int h, int pri, int sec, int damping, int dir, int bits);
    // The same for blocks of bytes that have all of their neighbours in the picture, many at once, straight from there: 8x8 of one
    // plane, or (s2, d2 given) 4x4 of two planes that are filtered alike. Null: not here.
    void (*cdef_inside)(const void* s, const void* s2, ptrdiff_t sstride, void* d, void* d2, ptrdiff_t dstride, const CdefPlace* at, int n, int sec, int damping);
    void (*words)(const void* s, u16* d, int n); // samples as words
    // s: words with 3 samples and rows around; w up to 256 + 8, h up to 64.
    void (*restore)(const u16* s, ptrdiff_t sstride, void* d, ptrdiff_t dstride, int w, int h, const Lr& u, int bits);
};
constexpr u16 kCdefAway = 0x7FFF;

const Dsp& DspFor(int bits); // for this processor
void UsePlainDsp(bool on); // for tests: what processors without AVX2 use

} // namespace nexus::video::av1
