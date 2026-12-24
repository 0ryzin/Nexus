// SPDX-License-Identifier: GPL-3.0-or-later
// ASTC decoding. Original NEXUS code from the Khronos Data Format Specification; see astc.h.
#include "gpu/astc.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

#include "gpu/block_rows.h"

namespace nexus::gpu {

namespace {

// 128 bits, little-endian; reads past the end give zeros.
struct Bits128 {
    u64 lo = 0, hi = 0;
    u32 Get(u32 at, u32 n) const {
        if (!n || at >= 128) return 0;
        const u64 v = at >= 64 ? hi >> (at - 64) : at ? lo >> at | hi << (64 - at) : lo;
        return static_cast<u32>(v & ((u64{1} << n) - 1));
    }
};
u64 Reverse64(u64 v) {
    v = (v >> 1 & 0x5555555555555555ull) | (v & 0x5555555555555555ull) << 1;
    v = (v >> 2 & 0x3333333333333333ull) | (v & 0x3333333333333333ull) << 2;
    v = (v >> 4 & 0x0F0F0F0F0F0F0F0Full) | (v & 0x0F0F0F0F0F0F0F0Full) << 4;
    v = (v >> 8 & 0x00FF00FF00FF00FFull) | (v & 0x00FF00FF00FF00FFull) << 8;
    v = (v >> 16 & 0x0000FFFF0000FFFFull) | (v & 0x0000FFFF0000FFFFull) << 16;
    return v >> 32 | v << 32;
}

// ---- integer sequence encoding ----
// The ranges, by number of levels: bits, and a trit or a quint.
struct Range { u16 levels; u8 bits, trits, quints; };
constexpr Range kRanges[21] = {{2, 1, 0, 0},  {3, 0, 1, 0},  {4, 2, 0, 0},  {5, 0, 0, 1},  {6, 1, 1, 0},  {8, 3, 0, 0},   {10, 1, 0, 1},
                               {12, 2, 1, 0}, {16, 4, 0, 0}, {20, 2, 0, 1}, {24, 3, 1, 0}, {32, 5, 0, 0}, {40, 3, 0, 1},  {48, 4, 1, 0},
                               {64, 6, 0, 0}, {80, 4, 0, 1}, {96, 5, 1, 0}, {128, 7, 0, 0}, {160, 5, 0, 1}, {192, 6, 1, 0}, {256, 8, 0, 0}};
u32 SequenceBits(const Range& r, u32 n) { return n * r.bits + (r.trits ? (8 * n + 4) / 5 : 0) + (r.quints ? (7 * n + 2) / 3 : 0); }

struct Value { u8 bits, digit; }; // the low bits; the trit or quint above them

// The five trits of a packed byte, the three quints of seven bits (the specification's formulas), as tables.
std::array<std::array<u8, 5>, 256> MakeTrits() {
    std::array<std::array<u8, 5>, 256> t{};
    for (u32 v = 0; v < 256; ++v) {
        const auto b = [&](u32 k) { return v >> k & 1; };
        u32 c;
        auto& o = t[v];
        if ((v >> 2 & 7) == 7) { c = (v >> 5) << 2 | (v & 3); o[4] = o[3] = 2; }
        else {
            c = v & 31;
            if ((v >> 5 & 3) == 3) { o[4] = 2; o[3] = static_cast<u8>(b(7)); }
            else { o[4] = static_cast<u8>(b(7)); o[3] = static_cast<u8>(v >> 5 & 3); }
        }
        const auto k = [&](u32 i) { return c >> i & 1; };
        if ((c & 3) == 3) { o[2] = 2; o[1] = static_cast<u8>(k(4)); o[0] = static_cast<u8>(k(3) << 1 | (k(2) & ~k(3) & 1)); }
        else if ((c >> 2 & 3) == 3) { o[2] = 2; o[1] = 2; o[0] = static_cast<u8>(c & 3); }
        else { o[2] = static_cast<u8>(k(4)); o[1] = static_cast<u8>(c >> 2 & 3); o[0] = static_cast<u8>(k(1) << 1 | (k(0) & ~k(1) & 1)); }
    }
    return t;
}
std::array<std::array<u8, 3>, 128> MakeQuints() {
    std::array<std::array<u8, 3>, 128> t{};
    for (u32 v = 0; v < 128; ++v) {
        const auto b = [&](u32 k) { return v >> k & 1; };
        auto& o = t[v];
        if ((v >> 1 & 3) == 3 && (v >> 5 & 3) == 0) {
            const u32 n = ~b(0) & 1;
            o[2] = static_cast<u8>(b(0) << 2 | (b(4) & n) << 1 | (b(3) & n));
            o[1] = o[0] = 4;
            continue;
        }
        u32 c;
        if ((v >> 1 & 3) == 3) { o[2] = 4; c = (v >> 3 & 3) << 3 | (~(v >> 5) & 3) << 1 | b(0); }
        else { o[2] = static_cast<u8>(v >> 5 & 3); c = v & 31; }
        if ((c & 7) == 5) { o[1] = 4; o[0] = static_cast<u8>(c >> 3); }
        else { o[1] = static_cast<u8>(c >> 3); o[0] = static_cast<u8>(c & 7); }
    }
    return t;
}
const auto kTrits = MakeTrits();
const auto kQuints = MakeQuints();

// n values of a range from `at` on, of a sequence that ends at `end` (bits past it are zeros); each as digit << bits | bits.
void ReadSequence(const Bits128& data, u32 at, u32 end, const Range& r, u32 n, u8* out) {
    // what is left, from its lowest bit
    u64 lo = at >= 64 ? data.hi >> (at - 64) : at ? data.lo >> at | data.hi << (64 - at) : data.lo, hi = at >= 64 ? 0 : data.hi >> at;
    const u32 left = end - at;
    if (left < 64) { lo &= (u64{1} << left) - 1; hi = 0; } else if (left < 128) hi &= (u64{1} << (left - 64)) - 1;
    const auto take = [&](u32 k) { // 1 to 8 bits
        const u32 v = static_cast<u32>(lo) & ((1u << k) - 1);
        lo = lo >> k | hi << (64 - k);
        hi >>= k;
        return v;
    };
    const u32 bits = r.bits;
    if (r.trits) {
        for (u32 i = 0; i < n; i += 5) {
            u32 low[5] = {}, t = 0;
            const auto one = [&](u32 k, u32 from, u32 digits) { if (bits) low[k] = take(bits); t |= take(digits) << from; };
            one(0, 0, 2); one(1, 2, 2); one(2, 4, 1); one(3, 5, 2); one(4, 7, 1);
            const auto& d = kTrits[t];
            for (u32 k = 0; k < 5 && i + k < n; ++k) out[i + k] = static_cast<u8>(u32{d[k]} << bits | low[k]);
        }
    } else if (r.quints) {
        for (u32 i = 0; i < n; i += 3) {
            u32 low[3] = {}, q = 0;
            const auto one = [&](u32 k, u32 from, u32 digits) { if (bits) low[k] = take(bits); q |= take(digits) << from; };
            one(0, 0, 3); one(1, 3, 2); one(2, 5, 2);
            const auto& d = kQuints[q];
            for (u32 k = 0; k < 3 && i + k < n; ++k) out[i + k] = static_cast<u8>(u32{d[k]} << bits | low[k]);
        }
    } else {
        for (u32 i = 0; i < n; ++i) out[i] = static_cast<u8>(take(bits));
    }
}

// ---- unquantisation ----
u32 Replicate(u32 v, u32 bits, u32 to) { // v's bits repeated from the top
    u32 out = 0;
    for (i32 at = static_cast<i32>(to) - static_cast<i32>(bits); ; at -= static_cast<i32>(bits)) {
        out |= at >= 0 ? v << at : v >> -at;
        if (at <= 0) return out;
    }
}
u8 ColourValue(const Range& r, Value v) { // to 0..255
    if (!r.trits && !r.quints) return static_cast<u8>(Replicate(v.bits, r.bits, 8));
    const u32 a = v.bits & 1 ? 0x1FF : 0, x = v.bits >> 1;
    u32 b = 0, c = 0;
    const auto bit = [&](u32 k) { return x >> k & 1; }; // bit(0) is the specification's b, bit(1) c, ...
    if (r.trits)
        switch (r.bits) {
        case 1: c = 204; break;
        case 2: c = 93; b = bit(0) * 0x116; break;                                                 // b000b0bb0
        case 3: c = 44; b = x << 7 | x << 2 | x; break;                                            // cb000cbcb
        case 4: c = 22; b = x << 6 | x; break;                                                     // dcb000dcb
        case 5: c = 11; b = x << 5 | x >> 2; break;                                                // edcb000ed
        default: c = 5; b = x << 4 | x >> 4; break;                                                // fedcb000f
        }
    else
        switch (r.bits) {
        case 1: c = 113; break;
        case 2: c = 54; b = bit(0) * 0x10C; break;                                                 // b0000bb00
        case 3: c = 26; b = x << 7 | x << 1 | x >> 1; break;                                       // cb0000cbc
        case 4: c = 13; b = x << 6 | x >> 1; break;                                                // dcb0000dc
        default: c = 6; b = x << 5 | x >> 3; break;                                                // edcb0000e
        }
    const u32 t = (v.digit * c + b) ^ a;
    return static_cast<u8>((a & 0x80) | t >> 2);
}
u8 WeightValue(const Range& r, Value v) { // to 0..64
    u32 w;
    if (!r.trits && !r.quints) w = Replicate(v.bits, r.bits, 6);
    else if (!r.bits) {
        static constexpr u8 kThree[3] = {0, 32, 63}, kFive[5] = {0, 16, 32, 47, 63};
        w = r.trits ? kThree[v.digit] : kFive[v.digit];
    } else {
        const u32 a = v.bits & 1 ? 0x7F : 0, x = v.bits >> 1;
        u32 b = 0, c;
        if (r.trits) {
            c = r.bits == 1 ? 50 : r.bits == 2 ? 23 : 11;
            if (r.bits == 2) b = x * 0x45;               // b000b0b
            else if (r.bits == 3) b = x << 5 | x;        // cb000cb
        } else {
            c = r.bits == 1 ? 28 : 13;
            if (r.bits == 2) b = x * 0x42;               // b0000b0
        }
        const u32 t = (v.digit * c + b) ^ a;
        w = (a & 0x20) | t >> 2;
    }
    return static_cast<u8>(w > 32 ? w + 1 : w);
}
struct Tables { u8 colour[21][256], weight[12][32]; }; // by (digit << bits | bits)
const Tables kTables = [] {
    Tables t{};
    for (u32 r = 0; r < 21; ++r)
        for (u32 v = 0; v < kRanges[r].levels; ++v) {
            const Value x{static_cast<u8>(v & ((1u << kRanges[r].bits) - 1)), static_cast<u8>(v >> kRanges[r].bits)};
            t.colour[r][v] = r >= 4 ? ColourValue(kRanges[r], x) : 0;
            if (r < 12) t.weight[r][v] = WeightValue(kRanges[r], x);
        }
    return t;
}();

// ---- block modes ----
struct Mode { u32 w = 0, h = 0, range = 0; bool dual = false; }; // w 0: reserved
Mode ReadMode(u32 m) {
    Mode o;
    u32 r = m >> 4 & 1;
    const u32 a = m >> 5 & 3;
    bool high = m >> 9 & 1;
    o.dual = m >> 10 & 1;
    if (m & 3) {
        r |= (m & 3) << 1;
        const u32 b = m >> 7 & 3;
        switch (m >> 2 & 3) {
        case 0: o.w = b + 4; o.h = a + 2; break;
        case 1: o.w = b + 8; o.h = a + 2; break;
        case 2: o.w = a + 2; o.h = b + 8; break;
        default: if (b & 2) { o.w = (b & 1) + 2; o.h = a + 2; } else { o.w = a + 2; o.h = (b & 1) + 6; } break;
        }
    } else {
        if (!(m & 0xC)) return {};
        r |= (m >> 2 & 3) << 1;
        switch (m >> 7 & 3) {
        case 0: o.w = 12; o.h = a + 2; break;
        case 1: o.w = a + 2; o.h = 12; break;
        case 2: o.w = a + 6; o.h = (m >> 9 & 3) + 6; o.dual = high = false; break;
        default:
            if (a == 0) { o.w = 6; o.h = 10; }
            else if (a == 1) { o.w = 10; o.h = 6; }
            else return {};
            break;
        }
    }
    if (r < 2) return {};
    o.range = r - 2 + (high ? 6 : 0);
    return o;
}

// ---- partitions ----
u32 Hash(u32 p) {
    p ^= p >> 15; p -= p << 17; p += p << 7; p += p << 4; p ^= p >> 5;
    p += p << 16; p ^= p >> 7; p ^= p >> 3; p ^= p << 6; p ^= p >> 17;
    return p;
}
struct Partitioner { // which partition a texel is in: the largest of up to four linear functions modulo 64
    u32 dx[4] = {}, dy[4] = {}, base[4] = {};
    Partitioner(u32 seed, u32 count, bool small) {
        const u32 h = Hash(seed + (count - 1) * 1024);
        const u32 odd = seed & 2 ? 4 : 5, other = count == 3 ? 6 : 5;
        const u32 s1 = seed & 1 ? odd : other, s2 = seed & 1 ? other : odd;
        for (u32 k = 0; k < count; ++k) {
            const u32 x = h >> (8 * k) & 15, y = h >> (8 * k + 4) & 15;
            dx[k] = x * x >> s1 << small;
            dy[k] = y * y >> s2 << small;
            base[k] = h >> (14 - 4 * k); // (the third coordinate is 0: 2D blocks)
        }
        n = count;
    }
    u32 n;
    u32 Of(u32 x, u32 y) const {
        u32 best = 0, top = 0;
        for (u32 k = 0; k < n; ++k) {
            const u32 v = (dx[k] * x + dy[k] * y + base[k]) & 63;
            if (k == 0 || v > top) { best = k; top = v; }
        }
        return best;
    }
};

// ---- colour endpoints ----
struct Pair { i32 e[2][4]; };
void TransferSigned(i32& offset, i32& base) { // moves a bit from the offset to the base; the offset becomes signed
    base = base >> 1 | (offset & 0x80);
    offset = offset >> 1 & 0x3F;
    if (offset & 0x20) offset -= 0x40;
}
bool ReadEndpoints(u32 mode, const u8* raw, Pair& o) { // false: an HDR mode
    i32 v[8];
    for (u32 k = 0; k < (mode / 4 + 1) * 2; ++k) v[k] = raw[k];
    const auto set = [&](u32 k, i32 r, i32 g, i32 b, i32 a) {
        const i32 c[4] = {r, g, b, a};
        for (u32 i = 0; i < 4; ++i) o.e[k][i] = std::clamp(c[i], 0, 255);
    };
    const auto contracted = [&](u32 k, i32 r, i32 g, i32 b, i32 a) { set(k, (r + b) >> 1, (g + b) >> 1, b, a); };
    switch (mode) {
    case 0: set(0, v[0], v[0], v[0], 255); set(1, v[1], v[1], v[1], 255); return true;
    case 1: {
        const i32 l0 = v[0] >> 2 | (v[1] & 0xC0), l1 = l0 + (v[1] & 0x3F);
        set(0, l0, l0, l0, 255);
        set(1, l1, l1, l1, 255);
        return true;
    }
    case 4: set(0, v[0], v[0], v[0], v[2]); set(1, v[1], v[1], v[1], v[3]); return true;
    case 5:
        TransferSigned(v[1], v[0]);
        TransferSigned(v[3], v[2]);
        set(0, v[0], v[0], v[0], v[2]);
        set(1, v[0] + v[1], v[0] + v[1], v[0] + v[1], v[2] + v[3]);
        return true;
    case 6: case 10:
        set(0, v[0] * v[3] >> 8, v[1] * v[3] >> 8, v[2] * v[3] >> 8, mode == 10 ? v[4] : 255);
        set(1, v[0], v[1], v[2], mode == 10 ? v[5] : 255);
        return true;
    case 8: case 12: {
        const i32 a0 = mode == 12 ? v[6] : 255, a1 = mode == 12 ? v[7] : 255;
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) { set(0, v[0], v[2], v[4], a0); set(1, v[1], v[3], v[5], a1); }
        else { contracted(0, v[1], v[3], v[5], a1); contracted(1, v[0], v[2], v[4], a0); }
        return true;
    }
    case 9: case 13: {
        for (u32 k = 0; k < (mode == 13 ? 4u : 3u); ++k) TransferSigned(v[2 * k + 1], v[2 * k]);
        const i32 a0 = mode == 13 ? v[6] : 255, a1 = mode == 13 ? v[6] + v[7] : 255;
        if (v[1] + v[3] + v[5] >= 0) { set(0, v[0], v[2], v[4], a0); set(1, v[0] + v[1], v[2] + v[3], v[4] + v[5], a1); }
        else { contracted(0, v[0] + v[1], v[2] + v[3], v[4] + v[5], a1); contracted(1, v[0], v[2], v[4], a0); }
        return true;
    }
    default: return false;
    }
}

} // namespace

void DecodeAstcBlock(const u8 in[16], u32 bw, u32 bh, bool srgb, u8* out, u64 stride, u32 w, u32 h) {
    w = std::min(w, bw);
    h = std::min(h, bh);
    const auto fill = [&](const u8 c[4]) { for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x) std::memcpy(out + y * stride + x * 4, c, 4); };
    static constexpr u8 kError[4] = {255, 0, 255, 255};
    Bits128 b;
    std::memcpy(&b.lo, in, 8);
    std::memcpy(&b.hi, in + 8, 8);
    const u32 mode_bits = b.Get(0, 11);
    if ((mode_bits & 0x1FF) == 0x1FC) { // a block of one colour
        if (mode_bits & 0x200 || b.Get(10, 2) != 3) return fill(kError); // HDR; reserved bits
        const u32 s0 = b.Get(12, 13), s1 = b.Get(25, 13), t0 = b.Get(38, 13), t1 = b.Get(51, 13);
        const bool everywhere = (s0 & s1 & t0 & t1) == 0x1FFF;
        if (!everywhere && (s0 >= s1 || t0 >= t1)) return fill(kError);
        const u8 c[4] = {in[9], in[11], in[13], in[15]}; // the high bytes of the 16-bit components
        return fill(c);
    }
    const Mode m = ReadMode(mode_bits);
    const u32 planes = m.dual ? 2 : 1, weights = m.w * m.h * planes;
    if (!m.w || m.w > bw || m.h > bh || weights > 64) return fill(kError);
    const Range& wr = kRanges[m.range];
    const u32 weight_bits = SequenceBits(wr, weights);
    if (weight_bits < 24 || weight_bits > 96) return fill(kError);
    const u32 parts = b.Get(11, 2) + 1;
    if (parts == 4 && m.dual) return fill(kError);

    // colour endpoint modes; below the weights (from the top): the rest of the modes, the second plane's component
    u32 below = 128 - weight_bits, start = 17, modes[4], values = 0;
    if (parts == 1) modes[0] = b.Get(13, 4);
    else {
        start = 29;
        const u32 low = b.Get(23, 6);
        if (!(low & 3)) for (u32 k = 0; k < parts; ++k) modes[k] = low >> 2;
        else {
            const u32 extra = 3 * parts - 4;
            below -= extra;
            const u32 all = low >> 2 | b.Get(below, extra) << 4;
            for (u32 k = 0; k < parts; ++k) modes[k] = ((low & 3) - 1 + (all >> k & 1)) << 2 | (all >> (parts + 2 * k) & 3);
        }
    }
    u32 second = 4; // the component with the second plane's weights
    if (m.dual) { below -= 2; second = b.Get(below, 2); }
    for (u32 k = 0; k < parts; ++k) values += (modes[k] / 4 + 1) * 2;
    if (values > 18 || below <= start) return fill(kError);
    u32 cr = 21;
    while (cr-- > 4) if (SequenceBits(kRanges[cr], values) <= below - start) break;
    if (cr < 4 || SequenceBits(kRanges[cr], values) > below - start) return fill(kError); // fewer than 6 levels
    u8 seq[80];
    ReadSequence(b, start, start + SequenceBits(kRanges[cr], values), kRanges[cr], values, seq);
    u8 cv[18 + 8] = {};
    for (u32 k = 0; k < values; ++k) cv[k] = kTables.colour[cr][seq[k]];
    Pair ends[4];
    bool hdr[4] = {};
    for (u32 k = 0, at = 0; k < parts; ++k) { hdr[k] = !ReadEndpoints(modes[k], cv + at, ends[k]); at += (modes[k] / 4 + 1) * 2; }
    if (hdr[0] && parts == 1) return fill(kError);
    i32 from[4][2][4]; // 16-bit
    for (u32 k = 0; k < parts; ++k)
        for (u32 e = 0; e < 2; ++e)
            for (u32 c = 0; c < 4; ++c) from[k][e][c] = hdr[k] ? 0 : ends[k].e[e][c] << 8 | (srgb ? 0x80 : ends[k].e[e][c]);

    // weights: stored from the top bit down
    const Bits128 r{Reverse64(b.hi), Reverse64(b.lo)};
    ReadSequence(r, 0, weight_bits, wr, weights, seq);
    u8 grid[2][64 + 16]; // (a row and a column more than there are are looked at: their weight in the interpolation is 0)
    std::memset(grid[0] + weights / planes, 0, 16);
    if (planes == 1) for (u32 k = 0; k < weights; ++k) grid[0][k] = kTables.weight[m.range][seq[k]];
    else {
        std::memset(grid[1] + weights / planes, 0, 16);
        for (u32 k = 0; k < weights; ++k) grid[k & 1][k >> 1] = kTables.weight[m.range][seq[k]];
    }
    const bool whole = m.w == bw && m.h == bh;
    const u32 ds = (1024 + bw / 2) / (bw - 1), dt = (1024 + bh / 2) / (bh - 1);
    const Partitioner part(parts > 1 ? b.Get(13, 10) : 0, parts, bw * bh < 31);
    // Four components at once: (from * 64 + (to - from) * weight + 32) >> 14 gives the high byte of the 16-bit mean.
    // (vectors of the compiler: SSE2, NEON or plain code)
    typedef i32 Four __attribute__((vector_size(16)));
    Four first[4], slope[4];
    for (u32 k = 0; k < parts; ++k)
        for (u32 c = 0; c < 4; ++c) { first[k][c] = from[k][0][c] * 64 + 32; slope[k][c] = from[k][1][c] - from[k][0][c]; }
    const Four plane = {second == 0 ? -1 : 0, second == 1 ? -1 : 0, second == 2 ? -1 : 0, second == 3 ? -1 : 0};
    struct Step { u16 at; u8 part; } steps[12]; // where each column is in the grid of weights
    if (!whole) for (u32 x = 0; x < w; ++x) { const u32 gs = (ds * x * (m.w - 1) + 32) >> 6; steps[x] = {static_cast<u16>(gs >> 4), static_cast<u8>(gs & 15)}; }
    for (u32 y = 0; y < h; ++y) {
        i32 wt[2][12];
        if (whole) for (u32 p = 0; p < planes; ++p) for (u32 x = 0; x < w; ++x) wt[p][x] = grid[p][y * bw + x];
        else {
            const u32 gt = (dt * y * (m.h - 1) + 32) >> 6, jt = gt >> 4, ft = gt & 15;
            for (u32 x = 0; x < w; ++x) {
                const u32 fs = steps[x].part, w11 = (fs * ft + 8) >> 4, w10 = ft - w11, w01 = fs - w11, w00 = 16 - fs - ft + w11, at = steps[x].at + jt * m.w;
                for (u32 p = 0; p < planes; ++p)
                    wt[p][x] = static_cast<i32>((grid[p][at] * w00 + grid[p][at + 1] * w01 + grid[p][at + m.w] * w10 + grid[p][at + m.w + 1] * w11 + 8) >> 4);
            }
        }
        u8* o = out + y * stride;
        for (u32 x = 0; x < w; ++x, o += 4) {
            const u32 k = parts > 1 ? part.Of(x, y) : 0;
            if (hdr[k]) { std::memcpy(o, kError, 4); continue; }
            const i32 a = wt[0][x];
            Four i = {a, a, a, a};
            if (planes > 1) { const i32 z = wt[1][x]; i = (i & ~plane) | (Four{z, z, z, z} & plane); }
            const Four v = (first[k] + slope[k] * i) >> 14;
            const u32 texel = static_cast<u32>(v[0]) | static_cast<u32>(v[1]) << 8 | static_cast<u32>(v[2]) << 16 | static_cast<u32>(v[3]) << 24;
            std::memcpy(o, &texel, 4);
        }
    }
}

void DecodeAstc(const u8* blocks, u32 width, u32 height, u32 bw, u32 bh, bool srgb, u8* out) {
    const u32 nx = (width + bw - 1) / bw, ny = (height + bh - 1) / bh;
    const auto row = [&](u32 by) {
        for (u32 bx = 0; bx < nx; ++bx)
            DecodeAstcBlock(blocks + (u64{by} * nx + bx) * 16, bw, bh, srgb, out + (u64{by} * bh * width + bx * bw) * 4, u64{width} * 4, width - bx * bw, height - by * bh);
    };
    ForBlockRows(nx, ny, row);
}

} // namespace nexus::gpu
