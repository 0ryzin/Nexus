// SPDX-License-Identifier: GPL-3.0-or-later
// Texture differential, first half: random programs of texture instructions (TEXS, TLDS, TLD4S,
// TEX, TLD, TLD4, TXQ) on the six fixture textures (tools/tex_fixture.h), with coordinates at
// texel centres and whole levels so that every result is exact. Each program is translated, run
// on the IR interpreter against the fixture model, and written as a TestCompute SPIR-V module
// with the expected registers; tools/vk_texture_run.cpp runs the modules on a Vulkan device
// (lavapipe in CI) with the fixture images bound. Original NEXUS code.
//
//   shader_tex_fuzz <out dir | -> <cases> <seed>
// Files per case: case_N.spv, case_N.bin (initial 265 words, expected 265 words), case_N.tex
// (the handles the program uses, ascending: binding 19 + k is the k-th).
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "gpu/shader/ir_interp.h"
#include "gpu/shader/spirv.h"
#include "gpu/shader/translate.h"
#include "tests/shader_asm.h"
#include "tools/tex_fixture.h"

using namespace nexus::gpu::shader;
using namespace tex_fixture;
using nexus::u64;

namespace {

std::mt19937 rng;
u32 Rand(u32 n) { return static_cast<u32>(rng() % n); }
constexpr u64 PT = u64{7} << 16;
constexpr u32 RZ = 0xFF;

u64 Texs(u32 mode, u32 sel, u32 rd, u32 ra, u32 rb, u32 rd2, u32 h) {
    return (u64{0xd8} << 56) | (u64{mode} << 53) | (u64{sel} << 50) | (u64{h} << 36) | (u64{rd2} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
u64 Tlds(u32 mode, u32 sel, u32 rd, u32 ra, u32 rb, u32 rd2, u32 h) {
    return (u64{0xda} << 56) | (u64{mode} << 53) | (u64{sel} << 50) | (u64{h} << 36) | (u64{rd2} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
u64 Tld4s(u32 comp, bool dc, u32 rd, u32 ra, u32 rb, u32 rd2, u32 h) {
    return (u64{0xdf} << 56) | (u64{comp} << 52) | (u64{dc} << 50) | (u64{h} << 36) | (u64{rd2} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
u32 DimCode(ir::TexDim d) { return d == ir::TexDim::D1 ? 0 : d == ir::TexDim::D2 ? 1 : d == ir::TexDim::D3 ? 2 : 3; }
u64 TexV(u32 lod, bool dc, u32 mask, const Fixture& f, u32 rd, u32 ra, u32 rb, u32 h) {
    return (u64{0xc038} << 48) | (u64{lod} << 55) | (u64{dc} << 50) | (u64{h} << 36) | (u64{mask} << 31) | (u64{DimCode(f.dim)} << 29) | (u64{f.array} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
u64 Tld(bool ll, u32 mask, const Fixture& f, u32 rd, u32 ra, u32 rb, u32 h) {
    return (u64{0xdc38} << 48) | (u64{ll} << 55) | (u64{h} << 36) | (u64{mask} << 31) | (u64{DimCode(f.dim)} << 29) | (u64{f.array} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
u64 Tld4(u32 comp, bool dc, u32 mask, const Fixture& f, u32 rd, u32 ra, u32 rb, u32 h) {
    return (u64{0xc838} << 48) | (u64{comp} << 56) | (u64{dc} << 50) | (u64{h} << 36) | (u64{mask} << 31) | (u64{DimCode(f.dim)} << 29) | (u64{f.array} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
u64 Txq(u32 mask, u32 rd, u32 ra, u32 h) { return (u64{0xdf48} << 48) | (u64{h} << 36) | (u64{mask} << 31) | (u64{1} << 22) | (u64{ra} << 8) | rd | PT; }

// A normalised coordinate at the centre of texel i of n.
float Centre(u32 i, u32 n) { return (static_cast<float>(i) + 0.5f) / static_cast<float>(n); }

struct Gen {
    shader_asm::Asm a;
    u32 dest = 64; // results go to r64 and up, four registers per operation
    // r0..r7 hold the "a" operands, r8..r15 the "b" operands (set before each operation)
    void Set(u32 r, u32 v) { a.Mov32i(r, v); }
    u32 Dest() { const u32 d = dest; dest += 4; return d; }

    // normalised coordinates for handle h at level l; layer / cube face chosen too
    std::vector<u32> Coords(u32 h, u32 l, u32& layer) {
        const Fixture& f = kFixtures[h];
        const u32 w = LevelSize(f.w, l), hh = LevelSize(f.h, l);
        layer = f.array ? Rand(f.d) : 0;
        if (f.dim == ir::TexDim::Cube) { // a direction with major axis +-1 through a texel centre of a face
            const u32 face = Rand(6);
            const float sc = 2.0f * Centre(Rand(w), w) - 1.0f, tc = 2.0f * Centre(Rand(hh), hh) - 1.0f;
            float x = 0, y = 0, z = 0;
            switch (face) {
            case 0: x = 1; z = -sc; y = -tc; break;
            case 1: x = -1; z = sc; y = -tc; break;
            case 2: y = 1; x = sc; z = tc; break;
            case 3: y = -1; x = sc; z = -tc; break;
            case 4: z = 1; x = sc; y = -tc; break;
            default: z = -1; x = -sc; y = -tc; break;
            }
            return {B(x), B(y), B(z)};
        }
        std::vector<u32> c{B(Centre(Rand(w), w))};
        if (f.dim != ir::TexDim::D1) c.push_back(B(Centre(Rand(hh), hh)));
        if (f.dim == ir::TexDim::D3) c.push_back(B(Centre(Rand(LevelSize(f.d, l)), LevelSize(f.d, l))));
        return c;
    }
    std::vector<u32> IntCoords(u32 h, u32 l) {
        const Fixture& f = kFixtures[h];
        std::vector<u32> c{Rand(LevelSize(f.w, l))};
        if (f.dim != ir::TexDim::D1) c.push_back(Rand(LevelSize(f.h, l)));
        if (f.dim == ir::TexDim::D3) c.push_back(Rand(LevelSize(f.d, l)));
        return c;
    }
    // Scalar forms: sources s0..s3 into ra (=r0), ra+1, rb (=r8), rb+1 as the hardware fills them.
    void Scalar(const std::vector<u32>& src) {
        const size_t n = src.size();
        if (n <= 2) { Set(0, src[0]); if (n == 2) Set(8, src[1]); return; }
        Set(0, src[0]); Set(1, src[1]); Set(8, src[2]); if (n == 4) Set(9, src[3]);
    }
    // Vector forms: ra group then rb group.
    void Vector(const std::vector<u32>& a_group, const std::vector<u32>& b_group) {
        for (size_t k = 0; k < a_group.size(); ++k) Set(static_cast<u32>(k), a_group[k]);
        for (size_t k = 0; k < b_group.size(); ++k) Set(8 + static_cast<u32>(k), b_group[k]);
    }

    void One() {
        const u32 h = Rand(6);
        const Fixture& f = kFixtures[h];
        const u32 choice = Rand(9);
        u32 layer;
        if (f.depth) { // comparisons: TEXS 2D DC (lz), TLD4S DC, TEX DC (lz), TLD4 DC
            const std::vector<u32> c = Coords(h, 0, layer);
            const u32 dref = B(static_cast<float>(Rand(18)) / 32.0f + 1.0f / 64.0f);
            switch (Rand(4)) {
            case 0: Scalar({c[0], c[1], dref}); a.Emit(Texs(6, 0, Dest(), 0, 8, RZ, h)); break;
            case 1: Scalar({c[0], c[1], dref}); { const u32 d = Dest(); a.Emit(Tld4s(0, true, d, 0, 8, d + 2, h)); } break;
            case 2: Vector(c, {dref}); a.Emit(TexV(1, true, 1, f, Dest(), 0, 8, h)); break;
            default: Vector(c, {dref}); a.Emit(Tld4(0, true, 0xF, f, Dest(), 0, 8, h)); break;
            }
            return;
        }
        const u32 l = f.levels > 1 ? Rand(f.levels) : 0;
        const u32 mask = 1 + Rand(15);
        switch (choice) {
        case 0: { // TEXS
            const std::vector<u32> c = Coords(h, l, layer);
            u32 mode;
            std::vector<u32> src;
            if (f.dim == ir::TexDim::D1) { mode = 0; src = {c[0]}; }
            else if (f.array) { mode = 8; src = {layer, c[0], c[1]}; }
            else if (f.dim == ir::TexDim::D3) { mode = 11; src = c; }
            else if (f.dim == ir::TexDim::Cube) { mode = l ? 13 : 12; src = c; if (l) src.push_back(B(static_cast<float>(l))); }
            else if (l) { mode = 3; src = {c[0], c[1], B(static_cast<float>(l))}; }
            else { mode = Rand(2) ? 1 : 2; src = c; }
            Scalar(src);
            const bool two = Rand(2);
            const u32 d = Dest();
            a.Emit(Texs(mode, two ? Rand(5) : Rand(8), d, 0, 8, two ? d + 2 : RZ, h));
            return;
        }
        case 1: { // TLDS (fetch)
            if (f.dim == ir::TexDim::Cube) return;
            const std::vector<u32> c = IntCoords(h, l);
            u32 mode;
            std::vector<u32> src;
            if (f.dim == ir::TexDim::D1) { mode = l ? 1 : 0; src = {c[0]}; if (l) src.push_back(l); }
            else if (f.array) { mode = 8; Set(0, Rand(f.d)); Set(8, c[0]); Set(9, c[1]); const u32 d = Dest(); a.Emit(Tlds(mode, Rand(8), d, 0, 8, RZ, h)); return; }
            else if (f.dim == ir::TexDim::D3) { mode = 7; src = c; }
            else if (l) { mode = 5; src = {c[0], c[1], l}; }
            else { mode = 2; src = c; }
            Scalar(src);
            const bool two = Rand(2);
            const u32 d = Dest();
            a.Emit(Tlds(mode, two ? Rand(5) : Rand(8), d, 0, 8, two ? d + 2 : RZ, h));
            return;
        }
        case 2: { // TLD4S (2D gather)
            if (f.dim != ir::TexDim::D2 || f.array) return;
            const std::vector<u32> c = Coords(h, 0, layer);
            Scalar({c[0], c[1]});
            const u32 d = Dest();
            a.Emit(Tld4s(Rand(4), false, d, 0, 8, d + 2, h));
            return;
        }
        case 3: { // TEX: level zero or explicit
            const std::vector<u32> c = Coords(h, l, layer);
            std::vector<u32> ag;
            if (f.array) ag.push_back(layer);
            ag.insert(ag.end(), c.begin(), c.end());
            if (l) Vector(ag, {B(static_cast<float>(l))}); else Vector(ag, {});
            a.Emit(TexV(l ? 3 : 1, false, mask, f, Dest(), 0, 8, h));
            return;
        }
        case 4: { // TLD
            if (f.dim == ir::TexDim::Cube) return;
            const std::vector<u32> c = IntCoords(h, l);
            std::vector<u32> ag;
            if (f.array) ag.push_back(Rand(f.d));
            ag.insert(ag.end(), c.begin(), c.end());
            if (l) Vector(ag, {l}); else Vector(ag, {});
            a.Emit(Tld(l != 0, mask, f, Dest(), 0, 8, h));
            return;
        }
        case 5: { // TLD4 (2D, 2D array, cube)
            if (f.dim != ir::TexDim::D2 && f.dim != ir::TexDim::Cube) return;
            const std::vector<u32> c = Coords(h, 0, layer);
            std::vector<u32> ag;
            if (f.array) ag.push_back(layer);
            ag.insert(ag.end(), c.begin(), c.end());
            if (f.dim == ir::TexDim::Cube) return; // cube gather footprints cross faces at edges: not exact; skipped
            Vector(ag, {});
            a.Emit(Tld4(Rand(4), false, mask, f, Dest(), 0, 8, h));
            return;
        }
        case 7: { // offsets: TEX (level zero or explicit) on 1D/2D/2D array/3D, TLDS 2D, TLD4S 2D, TLD4 2D
            if (f.dim == ir::TexDim::Cube) return;
            auto pack = [&](u32 bits) { // random offsets in range for the texture's dimensions
                u32 v = 0;
                for (u32 k = 0; k < ir::TexCoords(f.dim); ++k) { const i32 o = static_cast<i32>(Rand(8)) - 4; v |= (static_cast<u32>(o) & ((1u << bits) - 1)) << (bits * k); }
                return v;
            };
            const u32 kind = Rand(4);
            if (kind == 0 || f.dim != ir::TexDim::D2 || f.array) {
                const std::vector<u32> c = Coords(h, l, layer);
                std::vector<u32> ag;
                if (f.array) ag.push_back(layer);
                ag.insert(ag.end(), c.begin(), c.end());
                std::vector<u32> bg;
                if (l) bg.push_back(B(static_cast<float>(l)));
                bg.push_back(pack(4));
                Vector(ag, bg);
                if (Rand(2)) { // the same offset, but not a constant to the compiler: exclusive-or with R100, twice
                    const u32 r = 8 + static_cast<u32>(bg.size()) - 1;
                    for (int k = 0; k < 2; ++k) a.Emit(0x5c47000000000000ull | u64{2} << 41 | u64{7} << 48 | u64{100} << 20 | u64{r} << 8 | r | u64{7} << 16);
                }
                a.Emit(TexV(l ? 3 : 1, false, mask, f, Dest(), 0, 8, h) | (u64{1} << 54));
            } else if (kind == 1) { // TLDS 2D LZ AOFFI: fetch a texel 4 away from the edges
                const u32 x = 4 + Rand(f.w - 8 > 0 ? f.w - 8 : 1), y = 4 + Rand(f.h - 8 > 0 ? f.h - 8 : 1);
                Scalar({x, y, pack(4)});
                a.Emit(Tlds(4, Rand(8), Dest(), 0, 8, RZ, h));
            } else if (kind == 2) {
                const std::vector<u32> c = Coords(h, 0, layer);
                Scalar({c[0], c[1], pack(8)});
                const u32 d = Dest();
                a.Emit(Tld4s(Rand(4), false, d, 0, 8, d + 2, h) | (u64{1} << 51));
            } else {
                const std::vector<u32> c = Coords(h, 0, layer);
                Vector(c, {pack(8)});
                a.Emit(Tld4(Rand(4), false, mask, f, Dest(), 0, 8, h) | (u64{1} << 54));
            }
            return;
        }
        case 8: { // TXD with zero gradients (level 0) on 1D, 2D and 2D arrays, sometimes with offsets
            if (f.dim == ir::TexDim::D3 || f.dim == ir::TexDim::Cube) return;
            const std::vector<u32> c = Coords(h, 0, layer);
            const bool aoffi = Rand(2);
            std::vector<u32> ag = c;
            if (f.array || aoffi) {
                u32 off = 0;
                if (aoffi) for (u32 k = 0; k < ir::TexCoords(f.dim); ++k) off |= (static_cast<u32>(static_cast<i32>(Rand(9)) - 4) & 0xF) << (4 * k);
                ag.push_back((off << 16) | layer);
            }
            Vector(ag, std::vector<u32>(2 * ir::TexCoords(f.dim), 0u));
            a.Emit((u64{0xde38} << 48) | (u64{h} << 36) | (u64{aoffi} << 35) | (u64{mask} << 31) | (u64{DimCode(f.dim)} << 29) | (u64{f.array} << 28) | (u64{8} << 20) | (u64{0} << 8) | Dest() | PT);
            return;
        }
        default: { // TXQ: width, height and levels of a sampled 2D texture; plus depth for 3D, layers for arrays
            u32 m = 0x1 | (f.dim != ir::TexDim::D1 ? 0x2 : 0) | 0x8;
            if (f.dim == ir::TexDim::D3 || f.array) m |= 0x4;
            if (f.dim == ir::TexDim::Cube) m = 0xB;
            m &= mask | 0x1;
            // TXQ needs the program to sample the handle too (its kind comes from there)
            const std::vector<u32> c = Coords(h, 0, layer);
            std::vector<u32> ag;
            if (f.array) ag.push_back(layer);
            ag.insert(ag.end(), c.begin(), c.end());
            Vector(ag, {});
            a.Emit(TexV(1, false, 1, f, Dest(), 0, 8, h));
            Set(2, l);
            a.Emit(Txq(m, Dest(), 2, h));
            return;
        }
        }
    }
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: shader_tex_fuzz <dir | -> <cases> <seed>\n"); return 2; }
    const std::string dir = argv[1];
    const int cases = std::atoi(argv[2]);
    rng.seed(static_cast<unsigned>(std::atoi(argv[3])));
    int written = 0, refused = 0;
    for (int c = 0; c < cases; ++c) {
        Gen g;
        const int n = 1 + static_cast<int>(Rand(8));
        for (int k = 0; k < n && g.dest < 240; ++k) g.One();
        g.a.Exit();
        const auto w = g.a.Finish();
        auto read = [&w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        if (!p.Translated()) {
            std::fprintf(stderr, "case %d not translated: %s\n", c, p.unsupported[0].what.c_str());
            ++refused;
            continue;
        }
        ir::ThreadState s;
        for (u32 k = 0; k < 255; ++k) s.r[k] = 0xC0DE0000u + k;
        const ir::ThreadState init = s;
        s.texture = [](const ir::TexInfo& t, const u32* args) { return Evaluate(t, args); };
        if (ir::Run(p, s) != ir::RunResult::Exit) { std::fprintf(stderr, "case %d: did not exit\n", c); return 1; }
        StageInterface iface;
        iface.gather_nudge = std::getenv("NEXUS_VK_GATHER_NUDGE") != nullptr; // the results are to be the same
        const SpirvResult r = EmitSpirv(p, SpirvStage::TestCompute, DenormMode::Preserve, &iface);
        if (!r.error.empty() || !CheckSpirvStructure(r.words).empty()) { std::fprintf(stderr, "case %d: SPIR-V: %s %s\n", c, r.error.c_str(), CheckSpirvStructure(r.words).c_str()); return 1; }
        if (dir != "-") {
            const std::string base = dir + "/case_" + std::to_string(c);
            if (FILE* f = std::fopen((base + ".spv").c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
            std::vector<u32> bin(530, 0);
            for (u32 k = 0; k < 256; ++k) { bin[k] = init.r[k]; bin[265 + k] = s.r[k]; }
            bin[265 + 264] = 1; // result: exit
            if (FILE* f = std::fopen((base + ".bin").c_str(), "wb")) { std::fwrite(bin.data(), 4, bin.size(), f); std::fclose(f); }
            std::vector<u32> handles;
            for (auto& [h, b] : p.textures) handles.push_back(h);
            if (FILE* f = std::fopen((base + ".tex").c_str(), "wb")) { std::fwrite(handles.data(), 4, handles.size(), f); std::fclose(f); }
        }
        ++written;
    }
    std::printf("shader_tex_fuzz: %d programs written, %d refused\n", written, refused);
    return refused ? 1 : 0;
}
