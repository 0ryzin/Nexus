// SPDX-License-Identifier: GPL-3.0-or-later
// ETC2 and EAC (etc2.h). Original NEXUS code, from the Khronos Data Format Specification 1.3.
#include "gpu/etc2.h"

#include <cstring>

#include "gpu/block_rows.h"

namespace nexus::gpu {

namespace {
constexpr i32 Byte(i32 v) { return std::clamp(v, 0, 255); }
struct Rgb { i32 r, g, b; };
constexpr Rgb Plus(Rgb c, i32 d) { return {Byte(c.r + d), Byte(c.g + d), Byte(c.b + d)}; }
constexpr i32 kLuma[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
constexpr i32 kDistance[8] = {3, 6, 11, 16, 23, 32, 41, 64};
constexpr i32 kAlpha[16][8] = {
    {-3, -6, -9, -15, 2, 5, 8, 14}, {-3, -7, -10, -13, 2, 6, 9, 12}, {-2, -5, -8, -13, 1, 4, 7, 12}, {-2, -4, -6, -13, 1, 3, 5, 12},
    {-3, -6, -8, -12, 2, 5, 7, 11}, {-3, -7, -9, -11, 2, 6, 8, 10}, {-4, -7, -8, -11, 3, 6, 7, 10}, {-3, -5, -8, -11, 2, 4, 7, 10},
    {-2, -6, -8, -10, 1, 5, 7, 9}, {-2, -5, -8, -10, 1, 4, 7, 9}, {-2, -4, -8, -10, 1, 3, 7, 9}, {-2, -5, -7, -10, 1, 4, 6, 9},
    {-3, -4, -7, -10, 2, 3, 6, 9}, {-1, -2, -3, -10, 0, 1, 2, 9}, {-4, -6, -8, -9, 3, 5, 7, 8}, {-3, -5, -7, -9, 2, 4, 6, 8}};

// The 16 texels of a colour block, column by column (texel x * 4 + y), RGBA. `punch`: with one-bit alpha.
void Colour(const u8* b, bool punch, u8 out[16][4]) {
    const bool bit = (b[3] & 2) != 0; // differential colours, or with one-bit alpha: opaque
    const bool opaque = !punch || bit;
    const u32 msb = static_cast<u32>(b[4]) << 8 | b[5], lsb = static_cast<u32>(b[6]) << 8 | b[7];
    const auto put = [&](u32 i, Rgb c, i32 a = 255) { out[i][0] = u8(c.r); out[i][1] = u8(c.g); out[i][2] = u8(c.b); out[i][3] = u8(a); };
    const auto index = [&](u32 i) { return (msb >> i & 1) << 1 | (lsb >> i & 1); };
    Rgb base[2];
    if (!punch && !bit) {
        for (u32 k = 0; k < 2; ++k) { const u32 s = k ? 0 : 4; base[k] = {(b[0] >> s & 15) * 17, (b[1] >> s & 15) * 17, (b[2] >> s & 15) * 17}; }
    } else {
        const auto delta = [](u8 v) { return static_cast<i32>(v & 7) - ((v & 4) ? 8 : 0); };
        const i32 r = b[0] >> 3, g = b[1] >> 3, bl = b[2] >> 3, r2 = r + delta(b[0]), g2 = g + delta(b[1]), b2 = bl + delta(b[2]);
        const auto four = [&](const Rgb (&paint)[4]) {
            for (u32 i = 0; i < 16; ++i) { const u32 k = index(i); if (k == 2 && !opaque) put(i, {0, 0, 0}, 0); else put(i, paint[k]); }
        };
        if (r2 < 0 || r2 > 31) { // T
            const Rgb c1{((b[0] >> 3 & 3) << 2 | (b[0] & 3)) * 17, (b[1] >> 4) * 17, (b[1] & 15) * 17}, c2{(b[2] >> 4) * 17, (b[2] & 15) * 17, (b[3] >> 4) * 17};
            const i32 d = kDistance[(b[3] >> 2 & 3) << 1 | (b[3] & 1)];
            const Rgb paint[4] = {c1, Plus(c2, d), c2, Plus(c2, -d)};
            four(paint);
            return;
        }
        if (g2 < 0 || g2 > 31) { // H
            const i32 r1 = b[0] >> 3 & 15, g1 = (b[0] & 7) << 1 | (b[1] >> 4 & 1), b1 = (b[1] >> 3 & 1) << 3 | (b[1] & 3) << 1 | b[2] >> 7;
            const i32 rr = b[2] >> 3 & 15, gg = (b[2] & 7) << 1 | b[3] >> 7, bb = b[3] >> 3 & 15;
            const i32 d = kDistance[(b[3] & 4) | (b[3] & 1) << 1 | ((r1 << 8 | g1 << 4 | b1) >= (rr << 8 | gg << 4 | bb))];
            const Rgb c1{r1 * 17, g1 * 17, b1 * 17}, c2{rr * 17, gg * 17, bb * 17};
            const Rgb paint[4] = {Plus(c1, d), Plus(c1, -d), Plus(c2, d), Plus(c2, -d)};
            four(paint);
            return;
        }
        if (b2 < 0 || b2 > 31) { // planar
            const auto six = [](i32 v) { return v << 2 | v >> 4; };
            const auto seven = [](i32 v) { return v << 1 | v >> 6; };
            const Rgb o{six(b[0] >> 1 & 63), seven((b[0] & 1) << 6 | (b[1] >> 1 & 63)), six((b[1] & 1) << 5 | (b[2] >> 3 & 3) << 3 | (b[2] & 3) << 1 | b[3] >> 7)};
            const Rgb h{six((b[3] >> 2 & 31) << 1 | (b[3] & 1)), seven(b[4] >> 1), six((b[4] & 1) << 5 | b[5] >> 3)};
            const Rgb v{six((b[5] & 7) << 3 | b[6] >> 5), seven((b[6] & 31) << 2 | b[7] >> 6), six(b[7] & 63)};
            for (i32 x = 0; x < 4; ++x)
                for (i32 y = 0; y < 4; ++y) {
                    const auto at = [&](i32 O, i32 H, i32 V) { return Byte((x * (H - O) + y * (V - O) + 4 * O + 2) >> 2); };
                    put(static_cast<u32>(x * 4 + y), {at(o.r, h.r, v.r), at(o.g, h.g, v.g), at(o.b, h.b, v.b)});
                }
            return;
        }
        const auto five = [](i32 v) { return v << 3 | v >> 2; };
        base[0] = {five(r), five(g), five(bl)};
        base[1] = {five(r2), five(g2), five(b2)};
    }
    const bool flip = (b[3] & 1) != 0;
    const u32 table[2] = {static_cast<u32>(b[3] >> 5), static_cast<u32>(b[3] >> 2 & 7)};
    for (u32 i = 0; i < 16; ++i) {
        const u32 half = flip ? (i & 3) >> 1 : i >> 3, k = index(i);
        const i32* m = kLuma[table[half]];
        if (!opaque && k == 2) { put(i, {0, 0, 0}, 0); continue; }
        const i32 step = k == 0 ? (opaque ? m[0] : 0) : k == 1 ? m[1] : k == 2 ? -m[0] : -m[1];
        put(i, Plus(base[half], step));
    }
}
// The 16 three-bit indices of an EAC block, texel x * 4 + y.
void Steps(const u8* b, i32 out[16]) {
    u64 bits = 0;
    for (u32 k = 2; k < 8; ++k) bits = bits << 8 | b[k];
    for (u32 i = 0; i < 16; ++i) out[i] = kAlpha[b[1] & 15][bits >> (45 - 3 * i) & 7];
}
void Eleven(const u8* b, bool is_signed, u16 out[16]) {
    i32 step[16];
    Steps(b, step);
    const i32 times = (b[1] >> 4) ? (b[1] >> 4) * 8 : 1;
    for (u32 i = 0; i < 16; ++i) {
        if (!is_signed) {
            const i32 v = std::clamp(b[0] * 8 + 4 + step[i] * times, 0, 2047);
            out[i] = static_cast<u16>(v << 5 | v >> 6);
        } else {
            const i32 base = std::max(static_cast<i32>(static_cast<i8>(b[0])), -127);
            const i32 v = std::clamp(base * 8 + step[i] * times, -1023, 1023), a = std::abs(v), wide = a << 5 | a >> 5;
            out[i] = static_cast<u16>(v < 0 ? -wide : wide);
        }
    }
}
} // namespace

void DecodeEtc(const u8* blocks, u32 width, u32 height, EtcKind kind, u8* out) {
    const u32 nx = (width + 3) / 4, ny = (height + 3) / 4, texel = EtcTexelBytes(kind), size = EtcBlockBytes(kind);
    ForBlockRows(nx, ny, [&](u32 by) {
        for (u32 bx = 0; bx < nx; ++bx) {
            const u8* b = blocks + (u64{by} * nx + bx) * size;
            u8 t[16][4] = {};
            switch (kind) {
            case EtcKind::Rgb: Colour(b, false, t); break;
            case EtcKind::RgbA1: Colour(b, true, t); break;
            case EtcKind::Rgba: {
                i32 step[16];
                Colour(b + 8, false, t);
                Steps(b, step);
                for (u32 i = 0; i < 16; ++i) t[i][3] = static_cast<u8>(Byte(b[0] + step[i] * (b[1] >> 4)));
                break;
            }
            default: {
                const bool is_signed = kind == EtcKind::R11Signed || kind == EtcKind::Rg11Signed;
                u16 v[16];
                for (u32 c = 0; c < size / 8; ++c) {
                    Eleven(b + c * 8, is_signed, v);
                    for (u32 i = 0; i < 16; ++i) std::memcpy(&t[i][c * 2], &v[i], 2);
                }
            }
            }
            for (u32 y = 0; y < 4 && by * 4 + y < height; ++y)
                for (u32 x = 0; x < 4 && bx * 4 + x < width; ++x)
                    std::memcpy(out + (u64{by * 4 + y} * width + bx * 4 + x) * texel, t[x * 4 + y], texel);
        }
    });
}

} // namespace nexus::gpu
