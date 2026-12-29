// SPDX-License-Identifier: GPL-3.0-or-later
// See fill_rectangle.h. Original NEXUS code.
//
// With the three vertices at (x, y) in normalised coordinates, a corner's weights b0, b1, b2 are those that make it a
// sum of them; outside the triangle some are negative. What is linear on the screen is an attribute divided by w, so
// the corner's w is 1 / sum(b / w) and its attributes are sum(b / w * a) times that.
#include "gpu/shader/fill_rectangle.h"

#include <cstring>

namespace nexus::gpu::shader {

namespace {

struct Code {
    std::vector<u64> words;
    static constexpr u64 kAlways = u64{7} << 16;
    void Emit(u64 w) {
        if (words.size() % 4 == 0) words.push_back(0x001ffc00fd4007efull); // (scheduling: not read by NEXUS)
        words.push_back(w);
    }
    static u64 Ops(u32 top, u32 rd, u32 ra, u32 rb, u32 rc = 0) { return (u64{top} << 48) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{rc} << 39) | kAlways; }
    void Mov(u32 rd, u32 v) { Emit(0x010000000000f000ull | (u64{v} << 20) | rd | kAlways); }
    void Add(u32 rd, u32 ra, u32 rb) { Emit(Ops(0x5c58, rd, ra, rb)); }
    void Sub(u32 rd, u32 ra, u32 rb) { Emit(Ops(0x5c58, rd, ra, rb) | u64{1} << 45); }
    void Mul(u32 rd, u32 ra, u32 rb) { Emit(Ops(0x5c68, rd, ra, rb)); }
    void Fma(u32 rd, u32 ra, u32 rb, u32 rc) { Emit(Ops(0x59a0, rd, ra, rb, rc)); }                   // ra * rb + rc
    void FmaNeg(u32 rd, u32 ra, u32 rb, u32 rc) { Emit(Ops(0x59a0, rd, ra, rb, rc) | u64{1} << 48); } // rc - ra * rb
    void Rcp(u32 rd, u32 ra) { Emit(Ops(0x5080, rd, ra, 4)); }
    void MinMax(u32 rd, u32 ra, u32 rb, bool max_if_p0) { Emit(Ops(0x5c60, rd, ra, rb) | u64{max_if_p0} << 42); } // P0 chooses the minimum, or the maximum
    void P0Positive(u32 ra) { Emit(Ops(0x5bb4, 7, ra, 255, 7)); }                                    // P0 = ra > 0
    void Load(u32 rd, u32 address, u32 vertex) { Emit(Ops(0xefd8, rd, 255, address, vertex)); }
    void Store(u32 rs, u32 address, u32 vertex) { Emit(Ops(0xeff0, rs, 255, address, vertex)); }
};

} // namespace

std::vector<u8> FillRectangleProgram(const std::array<u32, kVaryingWords>& components, const std::array<u32, kVaryingWords>& flat, bool provoking_last) {
    u32 header[20] = {};
    auto set = [&](u32 bit, u32 width, u32 v) { for (u32 k = 0; k < width; ++k) header[(bit + k) / 32] |= ((v >> k) & 1) << ((bit + k) % 32); };
    set(0, 5, 1); set(5, 5, 3); set(10, 4, 4); // a geometry program
    set(88, 8, 1);                            // run once for each triangle
    set(120, 4, 7); set(128, 12, 4);          // a triangle strip of four vertices
    set(188, 4, 0xF); set(428, 4, 0xF);       // the position, in and out
    for (u32 k = 0; k < 128; ++k) // (the fixed ones are not looked for in the header)
        if (components[k / 32] >> (k % 32) & 1) { set(192 + k, 1, 1); set(432 + k, 1, 1); }

    // r0 the output vertex, r1..r3 the vertices' handles, r4..r15 x, y, z and 1/w of each, r16.. what follows
    constexpr u32 kOut = 0, kVertex = 1, kX = 4, kY = 7, kZ = 10, kQ = 13, kE1x = 16, kE1y = 17, kE2x = 18, kE2y = 19, kDet = 20,
                  kXs = 21, kYs = 23, kDx = 25, kDy = 26, kB = 27, kW = 30, kTmp = 31, kOne = 32, kPos = 36;
    Code c;
    c.Mov(kOut, 0);
    c.Mov(kOne, 0x3F800000);
    for (u32 v = 0; v < 3; ++v) {
        c.Mov(kVertex + v, v);
        c.Emit(Code::Ops(0xefd0, kVertex + v, kVertex + v, 0)); // ISBERD
        c.Load(kTmp, 0x7C, kVertex + v);
        c.Rcp(kQ + v, kTmp);
        for (u32 k = 0; k < 3; ++k) { c.Load(kTmp, 0x70 + 4 * k, kVertex + v); c.Mul((k == 0 ? kX : k == 1 ? kY : kZ) + v, kTmp, kQ + v); }
    }
    c.Sub(kE1x, kX + 1, kX); c.Sub(kE1y, kY + 1, kY);
    c.Sub(kE2x, kX + 2, kX); c.Sub(kE2y, kY + 2, kY);
    c.Mul(kDet, kE1x, kE2y); c.FmaNeg(kDet, kE2x, kE1y, kDet);
    // The rectangle's two x, exchanged for a triangle that turns the other way: the strip then turns as the triangle does.
    c.P0Positive(kDet);
    c.Rcp(kDet, kDet);
    for (u32 side = 0; side < 2; ++side) { c.MinMax(kXs + side, kX, kX + 1, side); c.MinMax(kXs + side, kXs + side, kX + 2, side); }
    for (u32 side = 0; side < 2; ++side) // (PT: the minimum)
        for (u32 v = 1; v < 3; ++v) c.Emit(Code::Ops(0x5c60, kYs + side, v == 1 ? kY : kYs + side, kY + v, 7) | u64{side} << 42);
    for (u32 corner = 0; corner < 4; ++corner) {
        const u32 x = kXs + (corner & 1), y = kYs + (corner >> 1);
        c.Sub(kDx, x, kX); c.Sub(kDy, y, kY);
        c.Mul(kB + 1, kDx, kE2y); c.FmaNeg(kB + 1, kDy, kE2x, kB + 1); c.Mul(kB + 1, kB + 1, kDet);
        c.Mul(kB + 2, kDy, kE1x); c.FmaNeg(kB + 2, kDx, kE1y, kB + 2); c.Mul(kB + 2, kB + 2, kDet);
        c.Sub(kB, kOne, kB + 1); c.Sub(kB, kB, kB + 2);
        c.Mul(kPos + 2, kB, kZ);
        for (u32 v = 1; v < 3; ++v) c.Fma(kPos + 2, kB + v, kZ + v, kPos + 2);
        for (u32 v = 0; v < 3; ++v) c.Mul(kB + v, kB + v, kQ + v);
        c.Add(kW, kB, kB + 1); c.Add(kW, kW, kB + 2); c.Rcp(kW, kW);
        for (u32 v = 0; v < 3; ++v) c.Mul(kB + v, kB + v, kW);
        c.Mul(kPos, x, kW); c.Mul(kPos + 1, y, kW); c.Mul(kPos + 2, kPos + 2, kW);
        for (u32 k = 0; k < 3; ++k) c.Store(kPos + k, 0x70 + 4 * k, kOut);
        c.Store(kW, 0x7C, kOut);
        for (u32 k = 0; k < 4 * kVaryingSlots; ++k) {
            if (!(components[k / 32] >> (k % 32) & 1)) continue;
            const u32 a = 0x80 + 4 * k;
            if (flat[k / 32] >> (k % 32) & 1) c.Load(kPos, a, kVertex + (provoking_last ? 2 : 0));
            else {
                c.Load(kTmp, a, kVertex); c.Mul(kPos, kTmp, kB);
                for (u32 v = 1; v < 3; ++v) { c.Load(kTmp, a, kVertex + v); c.Fma(kPos, kTmp, kB + v, kPos); }
            }
            c.Store(kPos, a, kOut);
        }
        c.Emit(Code::Ops(0xf6e0, kOut, kOut, 0, 1)); // OUT.EMIT
    }
    c.Emit(Code::Ops(0xf6e0, kOut, kOut, 0, 2));     // OUT.CUT
    c.Emit(0xe30000000000000full | Code::kAlways);   // EXIT
    while (c.words.size() % 4) c.Emit(0x50b0000000070f00ull);
    std::vector<u8> out(sizeof header + c.words.size() * 8);
    std::memcpy(out.data(), header, sizeof header);
    std::memcpy(out.data() + sizeof header, c.words.data(), c.words.size() * 8);
    return out;
}

std::vector<u8> PassControlProgram(const std::array<u32, kVaryingWords>& components, u32 vertices, const std::array<u32, 6>& levels) {
    u32 header[20] = {};
    auto set = [&](u32 bit, u32 width, u32 v) { for (u32 k = 0; k < width; ++k) header[(bit + k) / 32] |= ((v >> k) & 1) << ((bit + k) % 32); };
    set(0, 5, 1); set(5, 5, 3); set(10, 4, 2); // a tessellation control program
    set(88, 8, vertices);                      // a thread for each vertex
    set(188, 4, 0xF); set(428, 4, 0xF);        // the position, in and out
    for (u32 k = 0; k < 128; ++k)
        if (components[k / 32] >> (k % 32) & 1) { set(192 + k, 1, 1); set(432 + k, 1, 1); }
    constexpr u32 kVertex = 0, kValue = 1, kOwn = 255; // (a store that names no vertex is to the thread's own)
    Code c;
    c.Emit(Code::Ops(0xf0c8, kVertex, 0, 0x11));     // S2R: the thread's number
    c.Emit(Code::Ops(0xefd0, kVertex, kVertex, 0));  // ISBERD
    const auto pass = [&](u32 address) { c.Load(kValue, address, kVertex); c.Store(kValue, address, kOwn); };
    for (u32 k = 0; k < 4; ++k) pass(0x70 + 4 * k);
    for (u32 k = 0; k < 4 * kVaryingSlots; ++k) if (components[k / 32] >> (k % 32) & 1) pass(0x80 + 4 * k);
    for (u32 k = 0; k < 6; ++k) { c.Mov(kValue, levels[k]); c.Emit(Code::Ops(0xeff0, kValue, 255, 4 * k, kOwn) | u64{1} << 31); } // (of the patch)
    c.Emit(0xe30000000000000full | Code::kAlways);   // EXIT
    while (c.words.size() % 4) c.Emit(0x50b0000000070f00ull);
    std::vector<u8> out(sizeof header + c.words.size() * 8);
    std::memcpy(out.data(), header, sizeof header);
    std::memcpy(out.data() + sizeof header, c.words.data(), c.words.size() * 8);
    return out;
}

} // namespace nexus::gpu::shader
