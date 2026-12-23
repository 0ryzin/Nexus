// SPDX-License-Identifier: GPL-3.0-or-later
// VIC: puts up to eight pictures ("slots") into one, scaled, converted and blended. Original NEXUS code; see host1x.h.
//
// Colours are 10 bits inside, as in the hardware. A colour matrix takes (Y, U, V) or (R, G, B) to (R, G, B) or (Y, U, V):
// (row * colour >> shift) + offset, in units of 1/256. Where the hardware's exact filter is not published (scaling, the
// samples between chroma samples) this uses two taps.
#include <algorithm>
#include <cstring>

#include "common/host_cpu.h"
#include "video/host1x.h"

namespace nexus::video {

namespace {

enum class Kind : u8 { None, Rgb32, Rgb565, L8, Nv, Planar420 };
struct Format { Kind kind = Kind::None; u8 r = 0, g = 0, b = 0, a = 0; bool alpha = false, swap_uv = false; }; // byte of each component
Format FormatOf(u32 f) { // NVB0B6_T_*: names from the most significant byte
    switch (f) {
    case 1: return {Kind::L8};
    case 10: return {Kind::Rgb565};                   // R5G6B5
    case 9: return {Kind::Rgb565, 0, 0, 0, 0, false, true}; // B5G6R5
    case 31: return {Kind::Rgb32, 0, 1, 2, 3, true};  // A8B8G8R8
    case 32: return {Kind::Rgb32, 2, 1, 0, 3, true};  // A8R8G8B8
    case 33: return {Kind::Rgb32, 1, 2, 3, 0, true};  // B8G8R8A8
    case 34: return {Kind::Rgb32, 3, 2, 1, 0, true};  // R8G8B8A8
    case 35: return {Kind::Rgb32, 0, 1, 2, 3, false}; // X8B8G8R8
    case 36: return {Kind::Rgb32, 2, 1, 0, 3, false};
    case 37: return {Kind::Rgb32, 1, 2, 3, 0, false};
    case 38: return {Kind::Rgb32, 3, 2, 1, 0, false};
    case 67: return {Kind::Nv};                       // Y8___U8V8_N420
    case 68: return {Kind::Nv, 0, 0, 0, 0, false, true};
    case 72: return {Kind::Planar420};                // Y8___U8___V8_N420
    default: return {};
    }
}
u32 Bytes(Kind k) { return k == Kind::Rgb32 ? 4 : k == Kind::Rgb565 ? 2 : 1; }

struct Config {
    std::vector<u8> d;
    u64 Bits(size_t at, u32 from, u32 n) const { u64 v; std::memcpy(&v, &d[at], 8); return v >> from & ((u64{1} << n) - 1); }
};
struct Matrix {
    bool on = false;
    i64 c[3][4]{};
    u32 shift = 0;
    Matrix(const Config& s, size_t at) {
        const auto get = [&](size_t w, u32 k) { const u64 v = s.Bits(at + w * 8, k * 20, 20); return static_cast<i64>(v << 44) >> 44; };
        for (u32 col = 0; col < 4; ++col) for (u32 row = 0; row < 3; ++row) c[row][col] = get(col, row);
        shift = static_cast<u32>(s.Bits(at, 60, 4));
        on = s.Bits(at + 8, 63, 1);
    }
    void Apply(i32* x, i32* y, i32* z, u32 n) const;
};

struct Surface { // in host memory
    Format f;
    u32 w = 0, h = 0;
    std::vector<u8> y, u, v;
};
struct SurfaceConfig { Format f; PlaneLayout luma, chroma; u32 w, h; u32 number; };
SurfaceConfig ReadSurfaceConfig(const Config& s, size_t at) {
    SurfaceConfig c{};
    c.number = static_cast<u32>(s.Bits(at, 0, 7));
    c.f = FormatOf(c.number);
    const u32 kind = static_cast<u32>(s.Bits(at, 11, 4)), height = static_cast<u32>(s.Bits(at, 15, 4));
    c.w = static_cast<u32>(s.Bits(at + 4, 0, 14)) + 1;
    c.h = static_cast<u32>(s.Bits(at + 4, 14, 14)) + 1;
    c.luma = {kind != 0, height, (static_cast<u32>(s.Bits(at + 8, 0, 14)) + 1) * Bytes(c.f.kind)};
    c.chroma = {kind != 0, height, (static_cast<u32>(s.Bits(at + 12 - 4, 32, 14)) + 1) * (c.f.kind == Kind::Nv ? 2 : 1)};
    if (kind == 15) c.f.kind = Kind::None; // (tiles of an older decoder)
    return c;
}

struct Pixel { i32 c[3]; i32 a; };
struct Row { // colours and alpha of a row
    std::vector<i32> c[3], a;
    explicit Row(u32 n) : a(n) { for (auto& v : c) v.resize(n); }
};
inline i32 Wide(u32 v) { return static_cast<i32>(v << 2 | v >> 6); } // 8 bits to 10

// Two samples around a place (16 bits of fraction), and the weight of the second, of 256.
struct Taps { u32 a, b; i32 f; };
inline Taps TapsAt(i64 v, u32 size) {
    const i64 i = v >> 16;
    return {static_cast<u32>(std::clamp<i64>(i, 0, size - 1)), static_cast<u32>(std::clamp<i64>(i + 1, 0, size - 1)), static_cast<i32>(v >> 8 & 255)};
}
#define NEXUS_ROW(name) name
#include "video/vic_rows.inc"
#undef NEXUS_ROW
#if defined(__x86_64__) || defined(_M_X64)
#define NEXUS_ROW(name) __attribute__((target("avx2"))) name##Avx2
#include "video/vic_rows.inc"
#undef NEXUS_ROW
#define NEXUS_CALL(name, ...) (HostHasAvx2Fma() ? name##Avx2(__VA_ARGS__) : name(__VA_ARGS__))
#else
#define NEXUS_CALL(name, ...) name(__VA_ARGS__)
#endif

void Matrix::Apply(i32* x, i32* y, i32* z, u32 n) const {
    i32 m[3][4];
    for (int r = 0; r < 3; ++r) for (int k = 0; k < 4; ++k) m[r][k] = static_cast<i32>(c[r][k]);
    NEXUS_CALL(MatrixRow, m, static_cast<int>(shift), x, y, z, n);
}

} // namespace

void Vic::Execute() {
    Config s;
    s.d.resize(0x618);
    if (!io_.Read(Address(0x708), s.d.data(), 0x610)) return Report("VIC: the configuration is in unmapped memory");
    const SurfaceConfig out = ReadSurfaceConfig(s, 0x20);
    if (out.f.kind == Kind::None || out.f.kind == Kind::L8 || out.w > 8192 || out.h > 8192) return Report("VIC: output format " + std::to_string(out.number));
    const u32 left = static_cast<u32>(s.Bits(0x18, 0, 14)), right = static_cast<u32>(s.Bits(0x18, 16, 14)), top = static_cast<u32>(s.Bits(0x18, 32, 14)), bottom = static_cast<u32>(s.Bits(0x18, 48, 14));
    const bool out_flip_x = s.Bits(0x10, 48, 1), out_flip_y = s.Bits(0x10, 49, 1);
    if (s.Bits(0x10, 50, 1)) Report("VIC: a transposed output");
    const u32 fill = static_cast<u32>(s.Bits(0x10, 0, 3));
    const Pixel background{{static_cast<i32>(s.Bits(0x10, 16, 10)), static_cast<i32>(s.Bits(0x10, 26, 10)), static_cast<i32>(s.Bits(0x10, 36, 10))}, static_cast<i32>(s.Bits(0x10, 6, 10))};
    const Matrix out_matrix(s, 0x30);

    struct Slot {
        Surface src;
        i64 sl, st;        // the source rectangle's corner, 16 bits of fraction
        i64 step_x, step_y;
        u32 dl, dt, dr, db;
        Matrix color, gamut;
        bool constant_alpha, plain;
        i32 alpha;
        u32 blend, k1, k2;
        u32 loc_x, loc_y;
    };
    std::vector<Slot> slots;
    for (u32 i = 0; i < 8; ++i) {
        const size_t at = 0x90 + i * 0xB0;
        if (!s.Bits(at, 0, 1)) continue;
        const SurfaceConfig c = ReadSurfaceConfig(s, at + 0x40);
        if (c.f.kind == Kind::None || c.w > 8192 || c.h > 8192) { Report("VIC: input format " + std::to_string(c.number)); continue; }
        if (const u64 f = s.Bits(at, 16, 4); f != 0 && f != 5) Report("VIC: an interlaced picture (format " + std::to_string(f) + "), shown as it is");
        if (s.Bits(at + 0x58, 40, 1)) Report("VIC: a luma key");
        if (s.Bits(at + 0x10, 58, 1)) { Report("VIC: a compressed picture"); continue; }
        Slot t{{}, 0, 0, 0, 0, 0, 0, 0, 0, Matrix(s, at + 0x60), Matrix(s, at + 0x80), false, false, 0, 0, 0, 0, 0, 0};
        t.src.f = c.f;
        t.src.w = c.w;
        t.src.h = c.h;
        t.src.y.resize(size_t{c.w} * Bytes(c.f.kind) * c.h);
        const u32 surface = 0x400 + i * 0x60, cw = (c.w + 1) / 2, ch = (c.h + 1) / 2;
        bool ok = c.luma.pitch >= c.w * Bytes(c.f.kind) && ReadPlane(io_, Address(surface), c.luma, c.w * Bytes(c.f.kind), c.h, t.src.y.data());
        if (ok && c.f.kind == Kind::Nv) {
            std::vector<u8> uv(size_t{cw} * 2 * ch);
            ok = c.chroma.pitch >= cw * 2 && ReadPlane(io_, Address(surface + 4), c.chroma, cw * 2, ch, uv.data());
            t.src.u.resize(size_t{cw} * ch);
            t.src.v.resize(size_t{cw} * ch);
            u8 *u = (c.f.swap_uv ? t.src.v : t.src.u).data(), *v = (c.f.swap_uv ? t.src.u : t.src.v).data();
            for (size_t k = 0; k < size_t{cw} * ch; ++k) { u[k] = uv[2 * k]; v[k] = uv[2 * k + 1]; }
        } else if (ok && c.f.kind == Kind::Planar420) {
            t.src.u.resize(size_t{cw} * ch);
            t.src.v.resize(size_t{cw} * ch);
            ok = c.chroma.pitch >= cw && ReadPlane(io_, Address(surface + 4), c.chroma, cw, ch, t.src.u.data()) && ReadPlane(io_, Address(surface + 8), c.chroma, cw, ch, t.src.v.data());
        }
        if (!ok) { Report("VIC: an input surface in unmapped memory"); continue; }
        const i64 l = static_cast<i64>(s.Bits(at + 0x20, 0, 30)), r = static_cast<i64>(s.Bits(at + 0x20, 32, 30)), u = static_cast<i64>(s.Bits(at + 0x28, 0, 30)), b = static_cast<i64>(s.Bits(at + 0x28, 32, 30));
        t.dl = static_cast<u32>(s.Bits(at + 0x30, 0, 14));
        t.dr = static_cast<u32>(s.Bits(at + 0x30, 16, 14));
        t.dt = static_cast<u32>(s.Bits(at + 0x30, 32, 14));
        t.db = static_cast<u32>(s.Bits(at + 0x30, 48, 14));
        if (r < l || b < u || t.dr < t.dl || t.db < t.dt) continue;
        t.step_x = (r - l + 65536) / (t.dr - t.dl + 1);
        t.step_y = (b - u + 65536) / (t.db - t.dt + 1);
        t.sl = l + t.step_x / 2 - 32768; // from the middle of one sample to the middle of another
        t.st = u + t.step_y / 2 - 32768;
        t.alpha = static_cast<i32>(s.Bits(at + 0x10, 32, 10));
        t.constant_alpha = s.Bits(at + 0x10, 42, 1);
        t.loc_x = static_cast<u32>(s.Bits(at + 0x40, 7, 2));
        t.loc_y = static_cast<u32>(s.Bits(at + 0x40, 9, 2));
        t.k1 = static_cast<u32>(s.Bits(at + 0xA0, 0, 10));
        t.k2 = static_cast<u32>(s.Bits(at + 0xA0, 16, 10));
        t.blend = static_cast<u32>(s.Bits(at + 0xA0, 32, 16));
        u64 raw[2];
        std::memcpy(raw, &s.d[at + 0xA0], 16);
        t.plain = !raw[0] && !raw[1]; // nothing set: the picture replaces what is below it
        if ((raw[0] >> 48 || raw[1]) && !t.plain) Report("VIC: blending with replaced or masked colours");
        slots.push_back(std::move(t));
    }

    // the part of the output that is written
    const u32 x0 = std::min(left, out.w), x1 = std::min(right + 1, out.w), y0 = std::min(top, out.h), y1 = std::min(bottom + 1, out.h);
    if (x0 >= x1 || y0 >= y1) return;
    const u32 bpp = Bytes(out.f.kind), ocw = (out.w + 1) / 2, och = (out.h + 1) / 2;
    const bool chroma = out.f.kind == Kind::Nv || out.f.kind == Kind::Planar420, whole = !x0 && !y0 && x1 == out.w && y1 == out.h;
    std::vector<u8> oy(size_t{out.w} * bpp * out.h), ou, ov, ouv;
    if (chroma) { ou.resize(size_t{ocw} * och); ov.resize(size_t{ocw} * och); }
    if (out.f.kind == Kind::Nv) ouv.resize(size_t{ocw} * 2 * och);
    if (!whole) { // the rest stays
        ReadPlane(io_, Address(0x720), out.luma, out.w * bpp, out.h, oy.data());
        if (out.f.kind == Kind::Nv) {
            ReadPlane(io_, Address(0x724), out.chroma, ocw * 2, och, ouv.data());
            for (size_t k = 0; k < ou.size(); ++k) { ou[k] = ouv[2 * k]; ov[k] = ouv[2 * k + 1]; }
            if (out.f.swap_uv) std::swap(ou, ov);
        } else if (chroma) { ReadPlane(io_, Address(0x724), out.chroma, ocw, och, ou.data()); ReadPlane(io_, Address(0x728), out.chroma, ocw, och, ov.data()); }
    }

    bool copied = false;
    // one picture that keeps its size and its colours, 4:2:0 to 4:2:0: the samples as they are
    if (chroma && slots.size() == 1 && whole && !out_matrix.on && !out_flip_x && !out_flip_y) {
        const Slot& t = slots[0];
        const u32 dx = static_cast<u32>(t.sl >> 16), dy = static_cast<u32>(t.st >> 16);
        if (!t.src.u.empty() && (t.plain || (t.k1 == 1023 && !(t.blend & 7))) && t.step_x == 65536 && t.step_y == 65536 && !((t.sl | t.st) & 0x1FFFF) && !t.dl && !t.dt && t.dr + 1 >= out.w && t.db + 1 >= out.h &&
            dx + out.w <= t.src.w && dy + out.h <= t.src.h && !t.color.on && !t.gamut.on) {
            const u32 scw = (t.src.w + 1) / 2;
            for (u32 y = 0; y < out.h; ++y) std::memcpy(&oy[size_t{y} * out.w], &t.src.y[size_t{y + dy} * t.src.w + dx], out.w);
            for (u32 y = 0; y < och; ++y) { std::memcpy(&ou[size_t{y} * ocw], &t.src.u[size_t{y + dy / 2} * scw + dx / 2], ocw); std::memcpy(&ov[size_t{y} * ocw], &t.src.v[size_t{y + dy / 2} * scw + dx / 2], ocw); }
            copied = true;
        }
    }

    const u32 n = x1 - x0;
    Row row(n), line(n);
    std::vector<i32> mid;
    std::vector<i32> carry_u(chroma ? ocw : 0), carry_v(chroma ? ocw : 0), carry_n(chroma ? ocw : 0);
    for (u32 oyy = y0; oyy < y1 && !copied; ++oyy) {
        const u32 py = out_flip_y ? y1 - 1 - (oyy - y0) : oyy; // the composition's row
        for (int k = 0; k < 3; ++k) std::fill(row.c[k].begin(), row.c[k].end(), background.c[k]);
        std::fill(row.a.begin(), row.a.end(), background.a);
        for (const Slot& t : slots) {
            if (py < t.dt || py > t.db) continue;
            const u32 from = std::max(t.dl, x0), to = std::min(t.dr + 1, x1);
            if (from >= to) continue;
            const Surface& q = t.src;
            const u32 m = to - from, off = from - x0;
            const i64 sy = t.st + t.step_y * (py - t.dt), sx = t.sl + t.step_x * (from - t.dl);
            const Taps ty = TapsAt(sy, q.h);
            i32 *c0 = &line.c[0][off], *c1 = &line.c[1][off], *c2 = &line.c[2][off], *al = &line.a[off];
            if (q.f.kind == Kind::Nv || q.f.kind == Kind::Planar420 || q.f.kind == Kind::L8) {
                NEXUS_CALL(PlaneRow, q.y, q.w, ty, sx, t.step_x, m, mid, c0);
                if (q.f.kind == Kind::L8) { std::copy(c0, c0 + m, c1); std::copy(c0, c0 + m, c2); }
                else {
                    // a chroma sample lies on the first luma sample of its two (0), between them (1), or on the second (2)
                    const auto half = [](i64 v, u32 loc) { return (v - (loc == 1 ? 32768 : loc == 2 ? 65536 : 0)) >> 1; };
                    const u32 cw = (q.w + 1) / 2;
                    const Taps cy = TapsAt(half(sy, t.loc_y), (q.h + 1) / 2);
                    NEXUS_CALL(PlaneRow, q.u, cw, cy, half(sx, t.loc_x), t.step_x / 2, m, mid, c1);
                    NEXUS_CALL(PlaneRow, q.v, cw, cy, half(sx, t.loc_x), t.step_x / 2, m, mid, c2);
                }
                std::fill(al, al + m, t.alpha);
            } else {
                const auto get = [&](u32 gx, u32 gy) {
                    const u8* b = &q.y[(size_t{gy} * q.w + gx) * Bytes(q.f.kind)];
                    if (q.f.kind == Kind::Rgb32) return Pixel{{Wide(b[q.f.r]), Wide(b[q.f.g]), Wide(b[q.f.b])}, q.f.alpha ? Wide(b[q.f.a]) : 1023};
                    const u32 v = static_cast<u32>(b[0] | b[1] << 8), hi = v >> 11, lo = v & 31, g = v >> 5 & 63;
                    const i32 hi10 = static_cast<i32>(hi << 5 | hi), lo10 = static_cast<i32>(lo << 5 | lo), g10 = static_cast<i32>(g << 4 | g >> 2);
                    return q.f.swap_uv ? Pixel{{lo10, g10, hi10}, 1023} : Pixel{{hi10, g10, lo10}, 1023};
                };
                for (u32 x = 0; x < m; ++x) {
                    const Taps tx = TapsAt(sx + t.step_x * x, q.w);
                    Pixel p = get(tx.a, ty.a);
                    if (tx.f | ty.f) {
                        const Pixel b = get(tx.b, ty.a), c = get(tx.a, ty.b), d = get(tx.b, ty.b);
                        const auto mix = [&](i32 e, i32 f, i32 g, i32 h) { return ((e * (256 - tx.f) + f * tx.f) * (256 - ty.f) + (g * (256 - tx.f) + h * tx.f) * ty.f + 32768) >> 16; };
                        for (int k = 0; k < 3; ++k) p.c[k] = mix(p.c[k], b.c[k], c.c[k], d.c[k]);
                        p.a = mix(p.a, b.a, c.a, d.a);
                    }
                    c0[x] = p.c[0]; c1[x] = p.c[1]; c2[x] = p.c[2];
                    al[x] = t.constant_alpha ? t.alpha : p.a * t.alpha / 1023;
                }
            }
            if (t.color.on) t.color.Apply(c0, c1, c2, m);
            if (t.gamut.on) t.gamut.Apply(c0, c1, c2, m);
            i32 *d0 = &row.c[0][off], *d1 = &row.c[1][off], *d2 = &row.c[2][off], *da = &row.a[off];
            if (t.plain) { std::copy(c0, c0 + m, d0); std::copy(c1, c1 + m, d1); std::copy(c2, c2 + m, d2); std::copy(al, al + m, da); continue; }
            const i32 k1 = static_cast<i32>(t.k1), k2 = static_cast<i32>(t.k2);
            static constexpr i32 kOne = 1023;
            for (u32 x = 0; x < m; ++x) {
                const i32 pd = k1 * da[x] / 1023, ps = k1 * al[x] / 1023;
                const i32 sc[8] = {k1, pd, kOne - pd, ps, 0, 0, 0, 0}, dc[8] = {k1, k2, pd, kOne - pd, kOne - ps, 0, kOne, 0};
                const i32 sa[8] = {k1, k2, kOne - pd, 0, 0, 0, 0, 0}, dd[8] = {k2, kOne - ps, 0, kOne, 0, 0, 0, 0};
                const i32 a = sc[t.blend & 7], b = dc[t.blend >> 4 & 7];
                d0[x] = std::min(kOne, (c0[x] * a + d0[x] * b + 511) / 1023);
                d1[x] = std::min(kOne, (c1[x] * a + d1[x] * b + 511) / 1023);
                d2[x] = std::min(kOne, (c2[x] * a + d2[x] * b + 511) / 1023);
                da[x] = std::min(kOne, (al[x] * sa[t.blend >> 8 & 7] + da[x] * dd[t.blend >> 12 & 7] + 511) / 1023);
            }
        }
        if (out_flip_x) { for (auto& v : row.c) std::reverse(v.begin(), v.end()); std::reverse(row.a.begin(), row.a.end()); }
        if (out_matrix.on) out_matrix.Apply(row.c[0].data(), row.c[1].data(), row.c[2].data(), n);
        if (chroma && !((oyy - y0) & 1)) { std::fill(carry_u.begin(), carry_u.end(), 0); std::fill(carry_v.begin(), carry_v.end(), 0); std::fill(carry_n.begin(), carry_n.end(), 0); }
        u8* o = &oy[size_t{oyy} * out.w * bpp];
        const i32 *__restrict r0 = row.c[0].data(), *__restrict r1 = row.c[1].data(), *__restrict r2 = row.c[2].data(), *__restrict ra = row.a.data();
        if (out.f.kind == Kind::Rgb32) {
            u32* __restrict w = reinterpret_cast<u32*>(o + size_t{x0} * 4);
            const int sr = out.f.r * 8, sg = out.f.g * 8, sb = out.f.b * 8, sa = out.f.a * 8;
            const bool opaque = !out.f.alpha || fill < 3; // (0: opaque; 1, 2: the background's)
            const u32 fixed = !out.f.alpha || !fill ? 255 : static_cast<u32>(background.a) >> 2;
            NEXUS_CALL(PackRow, r0, r1, r2, ra, w, n, sr, sg, sb, sa, opaque, fixed);
        } else if (out.f.kind == Kind::Rgb565) {
            for (u32 k = 0; k < n; ++k) {
                const u32 hi = static_cast<u32>(out.f.swap_uv ? r2[k] : r0[k]) >> 5, lo = static_cast<u32>(out.f.swap_uv ? r0[k] : r2[k]) >> 5, v = hi << 11 | static_cast<u32>(r1[k]) >> 4 << 5 | lo;
                o[size_t{x0 + k} * 2] = static_cast<u8>(v);
                o[size_t{x0 + k} * 2 + 1] = static_cast<u8>(v >> 8);
            }
        } else // 4:2:0: the mean of the four
            for (u32 k = 0; k < n; ++k) {
                const u32 x = x0 + k;
                o[x] = static_cast<u8>(r0[k] >> 2);
                carry_u[x / 2] += r1[k];
                carry_v[x / 2] += r2[k];
                ++carry_n[x / 2];
            }
        if (chroma)
            for (u32 x = x0 / 2; x <= (x1 - 1) / 2; ++x) {
                const size_t at = size_t{oyy / 2} * ocw + x;
                ou[at] = static_cast<u8>(std::min(255, (carry_u[x] + carry_n[x] * 2) / (carry_n[x] * 4)));
                ov[at] = static_cast<u8>(std::min(255, (carry_v[x] + carry_n[x] * 2) / (carry_n[x] * 4)));
            }
    }
    bool ok = out.luma.pitch >= out.w * bpp && WritePlane(io_, Address(0x720), out.luma, out.w * bpp, out.h, oy.data());
    if (out.f.kind == Kind::Nv) {
        const std::vector<u8>&u = out.f.swap_uv ? ov : ou, &v = out.f.swap_uv ? ou : ov;
        for (size_t k = 0; k < u.size(); ++k) { ouv[2 * k] = u[k]; ouv[2 * k + 1] = v[k]; }
        ok = ok && out.chroma.pitch >= ocw * 2 && WritePlane(io_, Address(0x724), out.chroma, ocw * 2, och, ouv.data());
    } else if (chroma) ok = ok && out.chroma.pitch >= ocw && WritePlane(io_, Address(0x724), out.chroma, ocw, och, ou.data()) && WritePlane(io_, Address(0x728), out.chroma, ocw, och, ov.data());
    if (!ok) Report("VIC: the output surface is in unmapped memory");
}

} // namespace nexus::video
