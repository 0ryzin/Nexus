// SPDX-License-Identifier: GPL-3.0-or-later
// The textures of the texture differential (tools/shader_tex_fuzz.cpp writes programs, the IR
// interpreter runs them against this model, tools/vk_texture_run.cpp runs their SPIR-V against
// real images with these contents). Original NEXUS code.
//
// The model follows the Vulkan specification's rules for what the programs do with these
// textures: nearest filtering with texel-centre coordinates, nearest mipmap selection with whole
// levels, clamp to edge, cube face selection (Vulkan 1.3, "Cube Map Face Selection"), gather
// footprints and depth comparison (LESS_OR_EQUAL: reference <= texel gives 1). Comparing the IR
// interpreter with this model against the device checks NEXUS's SPIR-V for textures: bindings,
// coordinates, layers, levels, component order and destinations.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

#include "common/types.h"
#include "gpu/shader/ir.h"

namespace tex_fixture {

using nexus::u32;
using nexus::i32;
using namespace nexus::gpu::shader;

struct Fixture {
    ir::TexDim dim;
    bool array, depth;
    u32 w, h, d, levels; // d: depth (3D), layers (arrays), 6 (cube)
};
// Handle k is fixture k.
inline constexpr std::array<Fixture, 6> kFixtures = {{
    {ir::TexDim::D2, false, false, 8, 8, 1, 4},   // 0: 2D, four levels
    {ir::TexDim::D2, true, false, 4, 4, 3, 1},    // 1: 2D array, three layers
    {ir::TexDim::D3, false, false, 4, 4, 4, 1},   // 2: 3D
    {ir::TexDim::Cube, false, false, 4, 4, 6, 1}, // 3: cube
    {ir::TexDim::D2, false, true, 4, 4, 1, 1},    // 4: 2D depth (comparisons)
    {ir::TexDim::D1, false, false, 8, 1, 1, 1},   // 5: 1D
}};

inline u32 LevelSize(u32 n, u32 level) { return std::max(1u, n >> level); }

// Texel contents: distinct whole numbers (exact in every format used), or depths k/32.
inline float Texel(u32 handle, u32 level, u32 x, u32 y, u32 z, u32 c) {
    if (kFixtures[handle].depth) return static_cast<float>(y * kFixtures[handle].w + x + 1) / 32.0f;
    return static_cast<float>(handle * 32768 + (((level * 8 + z) * 16 + y) * 16 + x) * 4 + c);
}

inline float F(u32 b) { return std::bit_cast<float>(b); }
inline u32 B(float f) { return std::bit_cast<u32>(f); }
inline u32 Clamp(i32 v, u32 n) { return static_cast<u32>(std::clamp(v, 0, static_cast<i32>(n) - 1)); }

// Cube: face (0..5 = +X, -X, +Y, -Y, +Z, -Z) and s, t in [0, 1] from a direction.
inline void CubeFace(float x, float y, float z, u32& face, float& s, float& t) {
    const float ax = std::fabs(x), ay = std::fabs(y), az = std::fabs(z);
    float sc, tc, ma;
    if (ax >= ay && ax >= az) { face = x >= 0 ? 0 : 1; ma = ax; sc = x >= 0 ? -z : z; tc = -y; }
    else if (ay >= az) { face = y >= 0 ? 2 : 3; ma = ay; sc = x; tc = y >= 0 ? z : -z; }
    else { face = z >= 0 ? 4 : 5; ma = az; sc = z >= 0 ? x : -x; tc = -y; }
    s = 0.5f * (sc / ma + 1.0f);
    t = 0.5f * (tc / ma + 1.0f);
}

// What the texture unit returns for one operation (the IR interpreter's texture callback).
inline std::array<u32, 4> Evaluate(const ir::TexInfo& t, const u32* a) {
    const Fixture& fx = kFixtures[t.handle];
    std::array<u32, 4> r{};
    if (t.kind == ir::TexKind::QuerySize) {
        const u32 lod = a[t.lod_arg];
        r[0] = LevelSize(fx.w, lod);
        r[1] = fx.dim == ir::TexDim::D1 ? 0 : LevelSize(fx.h, lod);
        r[2] = fx.dim == ir::TexDim::D3 ? LevelSize(fx.d, lod) : fx.array ? fx.d : 0;
        r[3] = fx.levels;
        return r;
    }
    i32 off[3] = {0, 0, 0}; // texel offsets: signed 4-bit fields (8-bit for gather)
    if (t.offset_arg >= 0 || t.offset_const) {
        const u32 bits = t.kind == ir::TexKind::Gather ? 8 : 4, v = t.offset_const ? t.offset_value : a[t.offset_arg];
        for (u32 k = 0; k < 3; ++k) off[k] = static_cast<i32>(v << (32 - bits * (k + 1))) >> (32 - bits);
    }
    u32 level = 0; // (gradients: the generator passes zero ones, which select level 0)
    if (t.lod == ir::TexLod::Explicit) level = t.kind == ir::TexKind::Fetch ? a[t.lod_arg] : static_cast<u32>(std::lround(F(a[t.lod_arg])));
    const u32 w = LevelSize(fx.w, level), h = LevelSize(fx.h, level), dd = fx.dim == ir::TexDim::D3 ? LevelSize(fx.d, level) : fx.d;
    const u32 layer = t.array_arg >= 0 ? std::min(a[t.array_arg], fx.d - 1) : 0;
    auto texel = [&](u32 x, u32 y, u32 z, u32 c) { return Texel(t.handle, level, x, y, z, c); };
    if (t.kind == ir::TexKind::Fetch) {
        const u32 x = a[0] + off[0], y = fx.dim == ir::TexDim::D1 ? 0 : a[1] + off[1], z = fx.dim == ir::TexDim::D3 ? a[2] + off[2] : layer;
        for (u32 c = 0; c < 4; ++c) r[c] = B(texel(x, y, z, c));
        return r;
    }
    // coordinates to a face/layer and s, t, r in [0, 1]
    float s = F(a[0]), tt = fx.dim == ir::TexDim::D1 ? 0.5f : F(a[1]), rr = 0.5f;
    u32 z = layer;
    if (fx.dim == ir::TexDim::Cube) CubeFace(F(a[0]), F(a[1]), F(a[2]), z, s, tt);
    if (fx.dim == ir::TexDim::D3) rr = F(a[2]);
    auto cmp = [&](float tex) { return t.shadow ? B(F(a[t.dref_arg]) <= tex ? 1.0f : 0.0f) : B(tex); };
    if (t.kind == ir::TexKind::Gather) { // the 2x2 footprint: (i0, j1), (i1, j1), (i1, j0), (i0, j0)
        const i32 i0 = static_cast<i32>(std::floor(s * static_cast<float>(w) - 0.5f)) + off[0], j0 = static_cast<i32>(std::floor(tt * static_cast<float>(h) - 0.5f)) + off[1];
        const i32 is[4] = {i0, i0 + 1, i0 + 1, i0}, js[4] = {j0 + 1, j0 + 1, j0, j0};
        for (u32 k = 0; k < 4; ++k) r[k] = cmp(texel(Clamp(is[k], w), Clamp(js[k], h), z, t.shadow ? 0 : t.gather_comp));
        return r;
    }
    const u32 x = Clamp(static_cast<i32>(std::floor(s * static_cast<float>(w))) + off[0], w);
    const u32 y = fx.dim == ir::TexDim::D1 ? 0 : Clamp(static_cast<i32>(std::floor(tt * static_cast<float>(h))) + off[1], h);
    if (fx.dim == ir::TexDim::D3) z = Clamp(static_cast<i32>(std::floor(rr * static_cast<float>(dd))) + off[2], dd);
    if (t.shadow) { r[0] = cmp(texel(x, y, z, 0)); return r; }
    for (u32 c = 0; c < 4; ++c) r[c] = B(texel(x, y, z, c));
    return r;
}

} // namespace tex_fixture
