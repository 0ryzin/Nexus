// SPDX-License-Identifier: GPL-3.0-or-later
// The Switch 2's engine classes end to end: pushbuffers for the 0xC797 (3D), 0xC7C0 (compute) and 0xC7B5 (copy) classes and
// the 0xC56F channel's own methods, Turing macros, and Ampere programs that the Vulkan renderer draws and launches. The
// test reads guest memory back and compares it with what must be there. Exits 77 (skipped) without a Vulkan device.
// On lavapipe, a software rasteriser: a pass says nothing about GPU hardware, nor about a game.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "ampere_asm.h"
#include "common/work.h"
#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/vk/renderer.h"
#include "shader_programs.h"
#include "tic_tsc.h"

using namespace nexus;
using namespace nexus::gpu;
namespace a = ampere_asm;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

namespace {
constexpr u64 kCpu = 0x10000000, kSize = 0x100000, kGpu = 0x100000000;
constexpr u64 kPrograms = kGpu + 0x80000, kVerts = kGpu + 0xA0000, kCbuf = kGpu + 0xC0000, kTarget = kGpu + 0xD0000;
constexpr u64 kTicPool = kGpu + 0xE0000, kTscPool = kGpu + 0xE1000, kTexture = kGpu + 0xE4000, kQmd = kGpu + 0xF0000, kBuf = kGpu + 0xF8000;
constexpr u32 kW = 64, kH = 32;
u32 Fb(float f) { return std::bit_cast<u32>(f); }

struct Rig {
    std::shared_ptr<GuestMemory> mem = std::make_shared<FlatMemory>(kCpu, kSize);
    Gpu gpu;
    Channel ch;
    u64 pb = kGpu, start = kGpu;
    std::vector<GpfifoEntry> entries;
    explicit Rig(Renderer* r) {
        auto as = std::make_shared<AddressSpace>();
        as->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as->Reserve(kSize, 0x20000, 0, true, kGpu);
        as->Map(mem, kCpu, kSize, 0x20000, 0, true, kGpu);
        ch.address_space = as;
        ch.ampere = true;
        ch.classes = {0xC797, 0xC7C0, 0xC7B5, 0xC56F};
        gpu.AddChannel(&ch);
        gpu.clock_ns = [] { return u64{1}; };
        gpu.renderer = r;
        Inc(0, 0, {0xC797}); Inc(1, 0, {0xC7C0}); Inc(4, 0, {0xC7B5});
    }
    void W(u32 w) { mem->Write(kCpu + (pb - kGpu), &w, 4); pb += 4; }
    void Inc(u32 sub, u32 m, std::initializer_list<u32> d) { W((1u << 29) | (u32(d.size()) << 16) | (sub << 13) | (m / 4)); for (u32 v : d) W(v); }
    void NonInc(u32 sub, u32 m, const std::vector<u32>& d) { W((3u << 29) | (u32(d.size()) << 16) | (sub << 13) | (m / 4)); for (u32 v : d) W(v); }
    void Entry() { // what follows is another entry
        GpfifoEntry e;
        e.raw = (start & 0xFFFFFFFC) | (((start >> 32) & 0xFF) << 32) | (u64{(pb - start) / 4} << 42);
        entries.push_back(e);
        start = pb;
    }
    bool Submit(std::string& gap) {
        if (pb != start) Entry();
        std::vector<GpfifoEntry> v;
        v.swap(entries);
        gap.clear();
        return gpu.Submit(ch, v, false, gap) && gpu.Run(gap) && gap.empty();
    }
    void Put(u64 at, const void* p, size_t n) { mem->Write(kCpu + (at - kGpu), p, n); }
    void Get(u64 at, void* p, size_t n) { mem->Read(kCpu + (at - kGpu), p, n, Access::Read); }
    u32 R32(u64 at) { u32 v = 0; Get(at, &v, 4); return v; }
    void Program(u64 at, const shader_programs::Header* h, a::Asm& code) { // (headers are 128 bytes)
        const std::vector<u64> w = code.Finish();
        std::vector<u8> b(128 + w.size() * 8);
        if (h) std::memcpy(b.data(), h->w, 80);
        std::memcpy(b.data() + 128, w.data(), w.size() * 8);
        Put(h ? at : at - 128, b.data(), b.size());
    }
    void Root(u32 table, u32 byte, const std::vector<u32>& words) { Inc(0, 0x504, {table | byte << 8}); NonInc(0, 0x508, words); }
    // Position from attribute 0, colour from attribute 1; three vertices over the whole target; viewport, scissor, target.
    void Setup(const float colours[3][4]) {
        shader_programs::Header h;
        h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
        h.Set(192, 4, 0xF); h.Set(196, 4, 0xF); h.Set(432, 4, 0xF); h.Set(428, 4, 0xF);
        a::Asm vs;
        vs << a::Ald(0, 0x80, 4) << a::Ald(4, 0x90, 4) << a::Ast(0, 0x70, 4) << a::Ast(4, 0x80, 4) << a::Exit();
        Program(kPrograms, &h, vs);
        Shader(1, 1, kPrograms, 0);
        Shader(5, 5, kPrograms + 0x1000, 4);
        const float pos[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
        float v[3][8];
        for (int i = 0; i < 3; ++i) {
            v[i][0] = pos[i][0]; v[i][1] = pos[i][1]; v[i][2] = 0.5f; v[i][3] = 1.0f;
            for (int c = 0; c < 4; ++c) v[i][4 + c] = colours[i][c];
        }
        Put(kVerts, v, sizeof v);
        const u32 f32x4 = (1u << 21) | (7u << 27);
        Inc(0, 0x1160, {f32x4, (16u << 7) | f32x4});
        Inc(0, 0x1C00, {32u | (1u << 12), u32(kVerts >> 32), u32(kVerts)});
        Inc(0, 0x0600, {0, sizeof v}); // SET_VERTEX_STREAM_SIZE_A, _B
        Inc(0, 0x192C, {1}); Inc(0, 0x193C, {1}); Inc(0, 0x0D7C, {1});
        Inc(0, 0x0A00, {Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(1.0f), Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(0.0f)});
        Inc(0, 0x0FF4, {kW << 16, kH << 16});
        Inc(0, 0x121C, {1});
        Inc(0, 0x0800, {u32(kTarget >> 32), u32(kTarget), kW * 4, kH, 0xD5, 1u << 12});
    }
    void Shader(u32 j, u32 type, u64 at, u32 group) { Inc(0, 0x2000 + j * 64, {1u | type << 4}); Inc(0, 0x2010 + j * 64, {group, u32(at >> 32), u32(at)}); }
    void Draw() { Inc(0, 0x260, {4}); Inc(0, 0x270, {0, 3}); } // SET_DRAW_CONTROL_A: triangles; DRAW_VERTEX_ARRAY_BEGIN_END_A, _B
};
shader_programs::Header PixelHeader() {
    shader_programs::Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    for (u32 c = 0; c < 4; ++c) h.Set(192 + 2 * c, 2, 2);
    h.Set(576, 4, 0xF);
    return h;
}
u64 Descriptor(u64 at, u32 bytes) { return at >> 4 | u64{bytes >> 4} << 45; }
a::I Uldc(u32 rd, u32 slot, u32 offset, bool two) { return a::Raw(0xAB9).F(16, 6, rd).F(38, 16, offset).F(54, 5, slot).F(73, 3, two ? 5 : 4); }
a::S InDescriptor(a::I& i, u32 ur, u32 offset) { i.F(91, 1, 1).F(32, 6, ur).F(38, 16, offset); return {}; }
// FMUL rd = ra * cx[ur][offset]
a::I FmulCx(u32 rd, u32 ra, u32 ur, u32 offset) { a::I i = a::Raw(0x20).F(16, 8, rd).F(24, 8, ra).F(84, 3, 4).F(9, 3, 5); InDescriptor(i, ur, offset); return i; }

// The macro language: instructions of 96 bits, most significant word first (as mme_turing.h reads them).
struct Mme {
    u32 w[3] = {};
    Mme& F(u32 at, u32 n, u32 v) { for (u32 k = 0; k < n; ++k) if (v >> k & 1) w[(at + k) / 32] |= 1u << ((at + k) % 32); return *this; }
    // lane: op, dst, src0, src1
    Mme& Alu(u32 lane, u32 op, u32 dst, u32 s0, u32 s1) { const u32 b = lane ? 46 : 10; return F(b, 5, op).F(b + 5, 5, dst).F(b + 10, 5, s0).F(b + 15, 5, s1); }
    Mme& Imm(u32 lane, u32 v) { return F(lane ? 66 : 30, 16, v); }
    Mme& Out(u32 lane, u32 method, u32 emit) { const u32 b = lane ? 89 : 82; return F(b, 3, method).F(b + 3, 4, emit); }
    static Mme New() { Mme m; m.Alu(0, 0, 24, 24, 24).Alu(1, 0, 24, 24, 24); m.F(5, 5, 24); return m; }
};
} // namespace

int main() {
    std::string why, gap;
    auto dev = vk::Device::Create({}, why);
    if (!dev) { std::printf("skipped: no Vulkan device (%s)\n", why.c_str()); return 77; }
    std::printf("device: %s\n", dev->caps().device_name.c_str());
    vk::VulkanRenderer renderer(*dev);
    renderer.sampler_limit = 4;
    const float colours[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    const auto expected = [&](u32 x, u32 y, float out[3]) {
        const float nx = (x + 0.5f - kW / 2.0f) / (kW / 2.0f), ny = (y + 0.5f - kH / 2.0f) / (kH / 2.0f);
        const float b1 = (nx + 1) / 4, b2 = (ny + 1) / 4, b0 = 1 - b1 - b2;
        for (int k = 0; k < 3; ++k) out[k] = b0 * colours[0][k] + b1 * colours[1][k] + b2 * colours[2][k];
    };
    const auto compare = [&](Rig& r, const float scale[4], const char* what) {
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                float e[3];
                expected(x, y, e);
                const u8* p = &px[(y * kW + x) * 4];
                for (int k = 0; k < 3; ++k) bad += std::fabs(p[k] - e[k] * scale[k] * 255.0f) > 1.01f;
                bad += std::fabs(p[3] - scale[3] * 255.0f) > 0.51f;
            }
        CHECK(!bad, "%s: %d components differ (first pixel %02x%02x%02x%02x)", what, bad, px[0], px[1], px[2], px[3]);
    };

    // 1: a draw with programs by address and buffers by size. The pixel program reads alpha from a root table (constant
    // buffer 24) and scales the colour by words of a buffer whose descriptor is in that table. Once by plain methods, once
    // through a macro that takes the vertex count from its parameters, cut in two entries.
    for (u32 round = 0; round < 3; ++round) {
        Rig r(&renderer);
        r.Setup(colours);
        shader_programs::Header h = PixelHeader();
        a::Asm ps;
        ps << a::Ipa(0, 0x80) << a::Ipa(1, 0x84) << a::Ipa(2, 0x88) << Uldc(4, 24, 0x10, true) << FmulCx(0, 0, 4, 0) << FmulCx(1, 1, 4, 4) << FmulCx(2, 2, 4, 8) << a::Mov(3, a::cb(24, 0x20)) << a::Exit();
        r.Program(kPrograms + 0x1000, &h, ps);
        const float scale[4] = {0.5f, 0.75f, 0.25f * float(round + 1), 0.6f};
        r.Put(kCbuf + 0x100, scale, 12);
        const u64 d = Descriptor(kCbuf + 0x100, 256);
        r.Root(0, 0x10, {u32(d), u32(d >> 32)});
        r.Root(0, 0x20, {Fb(scale[3])});
        if (round < 1) r.Draw();
        else {
            // two instructions: SET_DRAW_CONTROL_A = parameter 0; BEGIN_END_A, _B = 0, parameter 1. Loads are registers 28, 29.
            const Mme code[2] = {Mme::New().Imm(0, 0x260 / 4).Imm(1, 0x1000 | 0x270 / 4).Out(0, 5, 3).Out(1, 6, 1).F(0, 1, 1), Mme::New().Out(0, 0, 3)};
            r.Inc(0, 0x114, {0x40});
            std::vector<u32> w;
            for (const Mme& m : code) w.insert(w.end(), {m.w[2], m.w[1], m.w[0]});
            r.NonInc(0, 0x118, w);
            r.Inc(0, 0x11C, {7});
            r.Inc(0, 0x120, {0x40});
            r.W((5u << 29) | (2u << 16) | ((0x3800 + 8 * 7) / 4)); // one method, then the next: CALL_MME_MACRO(7), CALL_MME_DATA(7)
            r.W(4);
            if (round == 2) r.Entry(); // (the second word in the next entry)
            r.W(3);
        }
        CHECK(r.Submit(gap), "draw %u: %s", round, gap.c_str());
        compare(r, scale, round ? "a draw by a macro" : "a draw");
    }
    // 1b: the same triangle from a mesh program: three of its four threads write a vertex each, the last one the primitive with an
    // attribute of its own, the picture's alpha. With a task program, which hands the alpha on and asks for two mesh groups, of
    // which the second one ends without a word.
    if (!dev->caps().mesh) std::printf("no mesh shaders: scene 1b left out\n");
    else for (const bool task : {false, true}) {
        Rig r(&renderer);
        r.Setup(colours);
        const auto write = [](u32 rs, u32 ra, u32 off, bool attribute, bool word) { return a::Raw(0x927).F(24, 8, ra).F(32, 8, rs).F(40, 24, off).F(75, 1, word).F(76, 2, attribute ? 3 : 0).F(79, 1, 1); };
        const auto read = [](u32 rd, u32 off) { return a::Raw(0x923).F(16, 8, rd).F(24, 8, a::RZ).F(40, 24, off).F(75, 1, 1).F(76, 2, 3).F(78, 1, 1); };
        shader_programs::Header h;
        h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, task ? 3 : 1);
        h.Set(432, 4, 0xF); h.Set(428, 4, 0xF);
        a::Asm ms;
        if (task) ms << read(10, 0) << a::Isetp(4, a::r(10), a::imm(0), 5, false) << a::Exit().If(4) << read(11, 16);
        else ms << a::Mov(11, a::f(0.6f));
        ms << a::Raw(0x919).F(16, 8, 0).F(72, 8, 0) << a::Shf(1, a::r(0), a::imm(2), a::r(a::RZ), 3, false, false); // the thread's number, times 4
        for (u32 k = 0; k < 3; ++k) ms << a::Isetp(k, a::r(0), a::imm(k), 2, false);
        ms << a::Isetp(3, a::r(0), a::imm(3), 1, false);
        ms << a::Mov(2, a::f(-1)) << a::Mov(3, a::f(-1)) << a::Mov(4, a::f(0.5f)) << a::Mov(5, a::f(1)) << a::Mov(2, a::f(3)).If(1) << a::Mov(3, a::f(3)).If(2);
        for (u32 k = 0; k < 4; ++k) ms << a::Mov(6 + k, a::f(0));
        for (u32 k = 0; k < 3; ++k) ms << a::Mov(6 + k, a::f(1)).If(k);
        for (u32 k = 0; k < 8; ++k) ms << write(2 + k, 1, 128 * k, true, true).If(3);
        ms << a::Exit().If(3);
        for (u32 k = 0; k < 3; ++k) ms << a::Mov(12, a::imm(k)) << write(12, a::RZ, 4 + k, false, false);
        ms << a::Mov(12, a::imm(1)) << write(12, a::RZ, 3, false, true) << write(11, a::RZ, 128 * 8, true, true) << a::Exit();
        r.Program(kPrograms + 0x3000, &h, ms);
        shader_programs::Header gh; // only what the primitive has
        gh.Set(0, 5, 1); gh.Set(5, 5, 3); gh.Set(10, 4, 4); gh.Set(24, 1, 1); gh.Set(436, 1, 1);
        a::Asm none;
        none << a::Exit();
        r.Program(kPrograms + 0x4000, &gh, none);
        shader_programs::Header ph = PixelHeader();
        ph.Set(200, 2, 1);
        a::Asm ps;
        ps << a::Ipa(0, 0x80) << a::Ipa(1, 0x84) << a::Ipa(2, 0x88) << a::Ipa(3, 0x90, 2) << a::Exit();
        r.Program(kPrograms + 0x1000, &ph, ps);
        if (task) {
            a::Asm ts;
            ts << a::Mov(0, a::f(0.6f)) << write(0, a::RZ, 16, true, true) << a::Mov(1, a::imm(2)) << write(1, a::RZ, 4, true, true) << a::Exit();
            shader_programs::Header th;
            th.Set(0, 5, 1); th.Set(5, 5, 3); th.Set(10, 4, 1);
            r.Program(kPrograms + 0x5000, &th, ts);
            r.Shader(1, 1, kPrograms + 0x5000, 0);
            r.Shader(3, 3, kPrograms + 0x3000, 2);
        } else r.Shader(1, 1, kPrograms + 0x3000, 0);
        r.Shader(4, 4, kPrograms + 0x4000, 3);
        r.Inc(0, 0x114C, {1, 4u | 3u << 4 | 1u << 13, 4u << 20, 1u | 1u << 12 | 1u << 22}); // SET_MESH_CONTROL, SET_MESH_SHADER_A, _B, SET_MESH_INIT_SHADER
        r.Inc(0, 0x260, {0}); r.Inc(0, 0x270, {0, 1}); // one group
        const bool ok = r.Submit(gap);
        CHECK(ok && renderer.notices.empty(), "a %smesh program: %s%s", task ? "task and a " : "", gap.c_str(), renderer.notices.empty() ? "" : renderer.notices.back().c_str());
        const float scale[4] = {1, 1, 1, 0.6f};
        compare(r, scale, task ? "a task and a mesh program" : "a mesh program");
    }
    // 2: a texture whose handle comes from a root table through a uniform register (TEX.B), and one whose handle is an
    // element of a table in memory (the draws of such programs were left out before)
    for (const bool table : {false, true}) {
        Rig r(&renderer);
        r.Setup(colours);
        std::vector<u32> texels(16 * 8);
        for (u32 k = 0; k < texels.size(); ++k) texels[k] = 0x01010101u * k;
        BlockLinear bl{16 * 4, 8, 1, 0, 0};
        std::vector<u8> block(bl.size());
        for (u32 y = 0; y < 8; ++y) for (u32 x = 0; x < 16; ++x) std::memcpy(&block[bl.Offset(x * 4, y)], &texels[y * 16 + x], 4);
        r.Put(kTexture, block.data(), block.size());
        const auto tic = tic_tsc::BlockLinear(8, 2, kTexture, 16, 8);
        const auto tsc = tic_tsc::Sampler(1, 1, 1);
        r.Put(kTicPool + 3 * 32, tic.w, 32);
        r.Put(kTscPool + 2 * 32, tsc.w, 32);
        r.Inc(0, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 7});
        r.Inc(0, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 7});
        shader_programs::Header h = PixelHeader();
        a::Asm ps; // coordinates: the target's, from the colours: x = green * 2, y = blue * 2 (0..1)
        ps << a::Ipa(0, 0x84) << a::Ipa(1, 0x88) << a::Fmul(0, a::r(0), a::f(2.0f)) << a::Fmul(1, a::r(1), a::f(2.0f));
        if (table) // r6 = [root 0x40 + 32 * root 0x30 + 0x10]
            ps << a::Mov(10, a::cb(24, 0x40)) << a::Mov(11, a::cb(24, 0x44)) << a::Mov(12, a::cb(24, 0x30))
               << a::Raw(0x825).F(16, 8, 8).F(24, 8, 12).F(32, 32, 32).F(64, 8, 10).F(73, 1, 0).F(81, 3, 7).F(87, 4, 15) // IMAD.WIDE.U32 r8 = r12 * 32 + r10
               << a::Raw(0x381).F(16, 8, 2).F(24, 8, 8).F(40, 24, 0x10).F(72, 1, 1).F(73, 3, 4)                         // LDG.E r2 = [r8 + 0x10]
               << a::Raw(0x361).F(16, 8, 4).F(24, 8, 0).F(32, 8, 2).F(61, 3, 1).F(64, 8, 6).F(72, 4, 0xF).F(81, 3, 7);
        else ps << Uldc(6, 24, 0x30, false) << a::Raw(0xF60).F(16, 8, 4).F(24, 8, 0).F(32, 8, 1).F(40, 6, 6).F(61, 3, 1).F(64, 8, 6).F(72, 4, 0xF).F(81, 3, 7); // r4, r5, r6, r7
        ps
           << a::Mov(0, a::r(4)) << a::Mov(1, a::r(5)) << a::Mov(2, a::r(6)) << a::Mov(3, a::r(7)) << a::Exit();
        r.Program(kPrograms + 0x1000, &h, ps);
        const u32 handle = 3u | 2u << 20;
        r.Put(kBuf + 5 * 32 + 0x10, &handle, 4);
        if (table) { // and the state that Ocarina of Time draws its menu with: depths of -w..w, corners at -w, every clip plane on, triangles seen from behind left out
            r.Inc(0, 0x0D7C, {0}); r.Inc(0, 0x193C, {0x181D}); r.Inc(0, 0x1510, {0xFF}); r.Inc(0, 0x1918, {1, 0x901, 0x405});
            r.Inc(0, 0x0A00, {Fb(kW / 2.0f), Fb(-(kH / 2.0f)), Fb(0.5f), Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(0.5f)});
            const float z = -1;
            const float pos[3][2] = {{-1, 1}, {-1, -3}, {3, 1}};
            for (int i = 0; i < 3; ++i) { r.Put(kVerts + i * 32, pos[i], 8); r.Put(kVerts + i * 32 + 8, &z, 4); }
            const float across[2][4] = {{0, 0, 1, 0}, {0, 1, 0, 0}}; // (down is blue, to the right is green)
            for (int i = 0; i < 2; ++i) r.Put(kVerts + (i + 1) * 32 + 16, across[i], 16);
        }
        r.Root(0, 0x30, {table ? 5 : handle});
        r.Root(0, 0x40, {u32(kBuf), u32(kBuf >> 32)});
        if (table) { // by indices, as that game draws everything: it says where they are, not how many bytes there are
            const u16 index[4] = {0xFFFF, 0, 1, 2};
            r.Put(kBuf + 0x800, index, sizeof index);
            r.Inc(0, 0x17C8, {u32((kBuf + 0x800) >> 32), u32(kBuf + 0x800)});
            r.Inc(0, 0x17D8, {1});
            r.Inc(0, 0x260, {4});
            r.Inc(0, 0x268, {1, 3});
        } else r.Draw();
        const bool ok = r.Submit(gap);
        CHECK(ok, "textured draw%s: %s", table ? ", its handle in a table" : "", gap.c_str());
        std::vector<u32> px(kW * kH);
        r.Get(kTarget, px.data(), px.size() * 4);
        int bad = 0;
        for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) bad += px[y * kW + x] != texels[(y * 8 / kH) * 16 + x * 16 / kW];
        CHECK(!bad, "textured draw%s: %d pixels differ (%08x)", table ? ", its handle in a table" : "", bad, px[0]);
    }
    // 2a: a texture for each pixel, its handle out of a table in memory by a number that the pixel works out: nothing says before the program
    // runs which textures it reads (the materials of Ocarina of Time's world). They are there some batches later, and follow what happens
    // to the table, to a header and to the texels.
    if (!dev->caps().texture_pool) std::printf("no pool of textures: scene 2a left out\n");
    else {
        Rig r(&renderer);
        r.Setup(colours);
        std::vector<u32> texels[3];
        const BlockLinear bl{16 * 4, 8, 1, 0, 0};
        const auto put = [&](u32 which, u32 add) {
            texels[which].resize(16 * 8);
            std::vector<u8> block(bl.size());
            for (u32 y = 0; y < 8; ++y) for (u32 x = 0; x < 16; ++x) { const u32 v = texels[which][y * 16 + x] = 0x01010101u * (y * 16 + x) ^ (which + 1) * 0x204060u ^ add; std::memcpy(&block[bl.Offset(x * 4, y)], &v, 4); }
            r.Put(kTexture + which * 0x1000, block.data(), block.size());
        };
        for (u32 k = 0; k < 3; ++k) { put(k, 0); r.Put(kTicPool + (3 + k) * 32, tic_tsc::BlockLinear(8, 2, kTexture + k * 0x1000, 16, 8).w, 32); }
        r.Put(kTscPool + 2 * 32, tic_tsc::Sampler(1, 1, 1).w, 32);
        r.Inc(0, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 7});
        r.Inc(0, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 7});
        shader_programs::Header h = PixelHeader();
        a::Asm ps;
        ps << a::Ipa(0, 0x84) << a::Ipa(1, 0x88) << a::Fmul(0, a::r(0), a::f(2.0f)) << a::Fmul(1, a::r(1), a::f(2.0f))
           << a::Fmul(12, a::r(0), a::f(4.0f)) << a::Raw(0x305).F(16, 8, 12).F(32, 8, 12).F(75, 2, 2).F(78, 2, 3).F(84, 2, 2)       // F2I.TRUNC: which quarter
           << a::Mov(10, a::cb(24, 0x40)) << a::Mov(11, a::cb(24, 0x44))
           << a::Raw(0x825).F(16, 8, 8).F(24, 8, 12).F(32, 32, 32).F(64, 8, 10).F(73, 1, 0).F(81, 3, 7).F(87, 4, 15) // IMAD.WIDE.U32 r8 = r12 * 32 + r10
           << a::Raw(0x381).F(16, 8, 2).F(24, 8, 8).F(40, 24, 0x10).F(72, 1, 1).F(73, 3, 4)                         // LDG.E r2 = [r8 + 0x10]
           << a::Raw(0x361).F(16, 8, 4).F(24, 8, 0).F(32, 8, 2).F(61, 3, 1).F(64, 8, 6).F(72, 4, 0xF).F(81, 3, 7)
           << a::Mov(0, a::r(4)) << a::Mov(1, a::r(5)) << a::Mov(2, a::r(6)) << a::Mov(3, a::r(7)) << a::Exit();
        r.Program(kPrograms + 0x1000, &h, ps);
        int of[4] = {0, 1, 1, -1}; // the texture of each quarter; -1: a handle whose header is empty
        const auto handles = [&] { for (u32 k = 0; k < 4; ++k) { const u32 handle = (of[k] < 0 ? 7u : 3u + static_cast<u32>(of[k])) | 2u << 20; r.Put(kBuf + k * 32 + 0x10, &handle, 4); } };
        handles();
        r.Root(0, 0x40, {u32(kBuf), u32(kBuf >> 32)});
        const auto shown = [&](const char* what) { // how many draws it takes
            std::vector<u32> px(kW * kH);
            for (int turn = 1; turn <= 6; ++turn) {
                r.Draw();
                const bool ok = r.Submit(gap);
                if (turn == 1) CHECK(ok, "a pool of textures, %s: %s", what, gap.c_str());
                r.Get(kTarget, px.data(), px.size() * 4);
                int bad = 0;
                for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) { const int t = of[x * 4 / kW]; bad += px[y * kW + x] != (t < 0 ? 0 : texels[t][(y * 8 / kH) * 16 + x * 16 / kW]); }
                if (!bad) return turn;
                if (turn == 6) CHECK(false, "a pool of textures, %s: %d pixels differ (%08x %08x %08x %08x)", what, bad, px[0], px[17], px[33], px[50]);
            }
            return 0;
        };
        CHECK(shown("at first") <= 3, "a pool of textures: too late");
        const u64 renewed = renderer.texture_pool() ? renderer.texture_pool()->renewed : 0;
        for (int k = 0; k < 3; ++k) CHECK(shown("again") == 1, "a pool of textures: what was there is not");
        CHECK(renderer.texture_pool() && renderer.texture_pool()->size() == 3, "a pool of textures: %zu of them", renderer.texture_pool() ? renderer.texture_pool()->size() : 0);
        std::printf("a pool of textures: looked through %llu times for three draws of what is there\n", (unsigned long long)(renderer.texture_pool()->renewed - renewed));
        put(1, 0x111111);
        CHECK(shown("new texels") <= 2, "a pool of textures: new texels come late");
        of[0] = 2;
        handles();
        CHECK(shown("another handle") <= 3, "a pool of textures: another handle comes late");
        r.Put(kTicPool + 7 * 32, tic_tsc::BlockLinear(8, 2, kTexture, 16, 8).w, 32); // the empty header gets a texture
        of[3] = 0;
        r.Put(kBuf + 3 * 32 + 0x10, std::array<u32, 1>{7u | 2u << 20}.data(), 4);
        CHECK(shown("a header that is filled") <= 3, "a pool of textures: a header that is filled comes late");
        CHECK(renderer.notices.empty(), "a pool of textures: %s", renderer.notices.empty() ? "" : renderer.notices.back().c_str());
    }
    if (const char* n = std::getenv("NEXUS_TEST_BIG")) { // how long the device's compiler works on a program that follows pointers `n` times
        Rig r(&renderer);
        r.Setup(colours);
        shader_programs::Header h = PixelHeader();
        a::Asm ps;
        ps << a::Mov(10, a::cb(24, 0x40)) << a::Mov(11, a::cb(24, 0x44)) << a::Mov(0, a::imm(0));
        for (int k = 0; k < std::atoi(n); ++k)
            ps << a::Raw(0x381).F(16, 8, 4).F(24, 8, 10).F(40, 24, 0x20).F(72, 1, 1).F(73, 3, 6)   // LDG.E.128 r4 = [r10 + 0x20]
               << a::Mov(10, a::r(4)) << a::Mov(11, a::r(5)) << a::Fmul(0, a::r(0), a::r(6));
        ps << a::Mov(1, a::r(0)) << a::Mov(2, a::r(0)) << a::Mov(3, a::r(0)) << a::Exit();
        r.Program(kPrograms + 0x1000, &h, ps);
        r.Put(kBuf + 0x20, &kBuf, 8);
        r.Root(0, 0x40, {u32(kBuf), u32(kBuf >> 32)});
        r.Draw();
        const auto from = std::chrono::steady_clock::now();
        const bool ok = r.Submit(gap);
        std::printf("a program that follows %s pointers: %.0f ms%s\n", n, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(), ok ? "" : gap.c_str());
        return 0;
    }
    // 2b: draws whose programs find a buffer by a pointer that is itself in memory (the materials of Ocarina of Time's world), or by one whose
    // buffer has no known end, with constants written before each: no draw may wait for the one before.
    for (const bool chained : {true, false}) {
        Rig r(&renderer);
        r.Setup(colours);
        shader_programs::Header h = PixelHeader();
        a::Asm ps;
        ps << a::Mov(10, a::cb(24, 0x40)) << a::Mov(11, a::cb(24, 0x44));
        if (chained) ps << a::Raw(0x381).F(16, 8, 10).F(24, 8, 10).F(40, 24, 0x20).F(72, 1, 1).F(73, 3, 5); // LDG.E.64 r10 = [r10 + 0x20]
        ps << a::Raw(0x381).F(16, 8, 4).F(24, 8, 10).F(40, 24, 0x10).F(72, 1, 1).F(73, 3, 4)               // LDG.E r4 = [r10 + 0x10]
           << a::Mov(0, a::r(4)) << a::Mov(1, a::cb(0, 0x10)) << a::Mov(2, a::imm(0)) << a::Mov(3, a::imm(Fb(1.0f))) << a::Exit();
        r.Program(kPrograms + 0x1000, &h, ps);
        const u64 buffer = kBuf + 0x400;
        const float half = 0.5f;
        r.Put(buffer + 0x10, &half, 4);
        r.Put(kBuf + 0x20, &buffer, 8);
        const u64 first = chained ? kBuf : buffer;
        r.Root(0, 0x40, {u32(first), u32(first >> 32)});
        r.Inc(0, 0x2380, {0x100, u32(kCbuf >> 32), u32(kCbuf)}); // the constants of group 4, slot 0
        r.Inc(0, 0x2410 + 4 * 32, {1u | 0u << 4});
        constexpr u32 kDraws = 100;
        for (u32 k = 0; k < kDraws; ++k) {
            r.Inc(0, 0x238C, {0x10, Fb((k + 1) / 200.0f)});
            r.Draw();
        }
        const u64 waits = Work::Now()[Work::CardWaits].times;
        CHECK(r.Submit(gap), "draws through a pointer in memory: %s", gap.c_str());
        const u64 waited = Work::Now()[Work::CardWaits].times - waits;
        const u32 v = r.R32(kTarget + (5 * kW + 5) * 4);
        CHECK((v & 0xFF) >= 127 && (v & 0xFF) <= 128 && (v >> 8 & 0xFF) >= 127 && (v >> 8 & 0xFF) <= 128, "draws through a pointer %s: the last one's colour is %08x", chained ? "in memory" : "without an end", v);
        CHECK(waited < 10, "draws through a pointer %s: %llu waits for %u draws", chained ? "in memory" : "without an end", static_cast<unsigned long long>(waited), kDraws);
    }
    { // 2c: macros read words from memory between draws whose programs use other memory in place (a world's indirect draws): none waits for the
      // draws. What a draw's program has just stored is waited for: the macro's memory gets that, and not what was there.
        Rig r(&renderer);
        r.Setup(colours);
        shader_programs::Header h = PixelHeader();
        const auto program = [&](bool stores) {
            a::Asm ps;
            ps << a::Mov(10, a::cb(24, 0x40)) << a::Mov(11, a::cb(24, 0x44))
               << a::Raw(0x381).F(16, 8, 4).F(24, 8, 10).F(40, 24, 0x10).F(72, 1, 1).F(73, 3, 4); // LDG.E r4 = [r10 + 0x10]
            if (stores) ps << a::Raw(0x386).F(24, 8, 10).F(32, 8, 4).F(40, 24, 0x14).F(72, 1, 1).F(73, 3, 4); // STG.E [r10 + 0x14] = r4
            ps << a::Mov(0, a::r(4)) << a::Mov(1, a::imm(0)) << a::Mov(2, a::imm(0)) << a::Mov(3, a::imm(Fb(1.0f))) << a::Exit();
            r.Program(kPrograms + 0x1000, &h, ps);
        };
        program(false);
        const float half = 0.5f;
        const u32 words[4] = {7, 8, 9, 10};
        r.Put(kBuf + 0x10, &half, 4);
        r.Put(kCbuf + 0x2000, words, 16);
        r.Root(0, 0x40, {u32(kBuf), u32(kBuf >> 32)});
        const auto transfer = [&](u32 method, u64 at, u32 n) { r.Inc(0, 0x550, {u32(at >> 32), u32(at), 0}); r.Inc(0, method, {n}); };
        for (u32 k = 0; k < 50; ++k) { r.Draw(); transfer(0x55C, kCbuf + 0x2000, 4); transfer(0x564, kCbuf + 0x3000 + k * 16, 4); }
        const u64 waits = Work::Now()[Work::CardWaits].times;
        CHECK(r.Submit(gap), "macros that read between draws: %s", gap.c_str());
        const u64 waited = Work::Now()[Work::CardWaits].times - waits;
        CHECK(waited < 10, "macros that read between draws: %llu waits for 50 of them", static_cast<unsigned long long>(waited));
        CHECK(r.R32(kCbuf + 0x3000 + 49 * 16 + 12) == 10, "macros that read between draws: what they read");
        program(true);
        const u32 none = 0;
        r.Put(kBuf + 0x14, &none, 4);
        r.Draw();
        transfer(0x55C, kBuf + 0x14, 1);
        transfer(0x564, kCbuf + 0x4000, 1);
        CHECK(r.Submit(gap) && r.R32(kCbuf + 0x4000) == Fb(0.5f), "a macro reads what a program has just stored: %08x (%s)", r.R32(kCbuf + 0x4000), gap.c_str());
    }
    { // 3: a compute launch from a launch description of version 03_00 sent with methods, which when done schedules another
      // that reads what the first stored; each writes a semaphore.
        Rig r(&renderer);
        // r0 = thread; address = descriptor-free pointer pair at c[0][0]; out[i] = in[i] * 3 + c[0][8]
        a::Asm cs;
        cs << a::Raw(0x919).F(16, 8, 0).F(72, 8, 0x21).F(81, 3, 7) // S2R r0 = tid.x
           << a::Mov(2, a::cb(0, 0)) << a::Mov(3, a::cb(0, 4))
           << a::Raw(0x825).F(16, 8, 4).F(24, 8, 0).F(32, 32, 4).F(64, 8, 2).F(73, 1, 0).F(81, 3, 7).F(87, 4, 15) // IMAD.WIDE.U32 r4 = r0 * 4 + r2
           << a::Raw(0x381).F(16, 8, 6).F(24, 8, 4).F(72, 1, 1).F(73, 3, 4)      // LDG.E r6 = [r4]
           << a::Mov(7, a::imm(3)) << a::Imad(6, a::r(6), a::r(7), a::cb(0, 8))
           << a::Raw(0x386).F(24, 8, 4).F(32, 8, 6).F(40, 24, 0x100).F(72, 1, 1).F(73, 3, 4) // STG.E [r4 + 0x100] = r6
           << a::Exit();
        r.Program(kPrograms + 0x2000, nullptr, cs);
        std::vector<u32> in(64), out(64);
        for (u32 i = 0; i < 64; ++i) in[i] = 100 + i;
        r.Put(kBuf, in.data(), 256);
        u32 q[2][64] = {};
        for (u32 n = 0; n < 2; ++n) {
            const auto set = [&](u32 hi, u32 lo, u64 v) { for (u32 b = lo; b <= hi; ++b) if (v >> (b - lo) & 1) q[n][b / 32] |= 1u << (b % 32); };
            const u64 cb = kCbuf + 0x200 + n * 0x100, data = kBuf + n * 0x100, sem = kBuf + 0x800 + n * 16;
            const u32 words[3] = {u32(data), u32(data >> 32), 7 + n};
            r.Put(cb, words, 12);
            set(583, 580, 3);
            set(1567, 1536, u32(kPrograms + 0x2000)); set(1584, 1568, (kPrograms + 0x2000) >> 32);
            set(415, 384, 1); set(431, 416, 1); set(463, 448, 1);
            set(607, 592, 64); set(623, 608, 1); set(639, 624, 1);
            set(640, 640, 1); set(1055, 1024, u32(cb)); set(1072, 1056, cb >> 32); set(1087, 1075, 0x10);
            q[n][24] = u32(sem); q[n][25] = u32(sem >> 32) | 1u << 23 | 1u << 30; q[n][26] = 0xC0DE + n;
            if (!n) { set(512, 512, 1); set(515, 513, 3); q[0][15] = u32((kQmd + 0x100) >> 8); }
        }
        r.Put(kQmd + 0x100, q[1], 256);
        r.Inc(1, 0x318, {u32(kQmd >> 40), u32(kQmd >> 8)});
        r.W((1u << 29) | (64u << 16) | (1u << 13) | (0x320 / 4));
        for (u32 w : q[0]) r.W(w);
        CHECK(r.Submit(gap), "compute launch: %s", gap.c_str());
        r.Get(kBuf + 0x200, out.data(), 256);
        int bad = 0;
        for (u32 i = 0; i < 64; ++i) bad += out[i] != (in[i] * 3 + 7) * 3 + 8;
        CHECK(!bad, "compute: %d words differ (%u)", bad, out[0]);
        CHECK(r.R32(kBuf + 0x800) == 0xC0DE && r.R32(kBuf + 0x810) == 0xC0DF, "compute: semaphores %x %x", r.R32(kBuf + 0x800), r.R32(kBuf + 0x810));
    }
    { // 3b: REDUX and MATCH: one value of all threads that run together (as many as the device puts in a subgroup)
        Rig r(&renderer);
        a::Asm cs;
        cs << a::Raw(0x919).F(16, 8, 0).F(72, 8, 0x21).F(81, 3, 7) << a::Mov(2, a::cb(0, 0)) << a::Mov(3, a::cb(0, 4))
           << a::Raw(0x825).F(16, 8, 4).F(24, 8, 0).F(32, 32, 32).F(64, 8, 2).F(81, 3, 7).F(87, 4, 15) // r4 = r0 * 32 + r2
           << a::Raw(0x381).F(16, 8, 6).F(24, 8, 4).F(72, 1, 1).F(73, 3, 4);
        const auto store = [&](u32 reg, u32 at) { cs << a::Raw(0x386).F(24, 8, 4).F(32, 8, reg).F(40, 24, at).F(72, 1, 1).F(73, 3, 4); };
        const u32 kinds[6][2] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 1}, {5, 0}}; // and, or, xor, sum, least (signed), most (unsigned)
        for (u32 n = 0; n < 6; ++n) { cs << a::Raw(0x3C4).F(16, 6, 8).F(24, 8, 6).F(73, 1, kinds[n][1]).F(78, 3, kinds[n][0]) << a::Mov(9, a::ur(8)); store(9, 4 + 4 * n); }
        cs << a::Raw(0x3A1).F(16, 8, 9).F(24, 8, 6).F(79, 1, 1).F(81, 3, 7);
        store(9, 28);
        cs << a::Exit();
        r.Program(kPrograms + 0x2000, nullptr, cs);
        std::vector<u32> b(64 * 8), x(64);
        for (u32 i = 0; i < 64; ++i) b[i * 8] = x[i] = i % 4 == 3 ? 0x80000005u : (i % 4) * 0x01234567u + 0x10;
        r.Put(kBuf, b.data(), b.size() * 4);
        const u32 words[2] = {u32(kBuf), u32(kBuf >> 32)};
        r.Put(kCbuf + 0x200, words, 8);
        u32 q[64] = {};
        const auto set = [&](u32 hi, u32 lo, u64 v) { for (u32 k = lo; k <= hi; ++k) if (v >> (k - lo) & 1) q[k / 32] |= 1u << (k % 32); };
        set(583, 580, 3); set(1567, 1536, u32(kPrograms + 0x2000)); set(1584, 1568, (kPrograms + 0x2000) >> 32);
        set(415, 384, 1); set(431, 416, 1); set(463, 448, 1); set(607, 592, 64); set(623, 608, 1); set(639, 624, 1);
        set(640, 640, 1); set(1055, 1024, u32(kCbuf + 0x200)); set(1072, 1056, (kCbuf + 0x200) >> 32); set(1087, 1075, 0x10);
        r.Put(kQmd, q, 256);
        r.Inc(1, 0x2B4, {u32(kQmd >> 8)}); r.Inc(1, 0x2BC, {3});
        CHECK(r.Submit(gap), "reductions: %s", gap.c_str());
        r.Get(kBuf, b.data(), b.size() * 4);
        bool fits = false;
        for (u32 group = 4; group <= 32; group *= 2) {
            int bad = 0;
            for (u32 i = 0; i < 64; ++i) {
                u32 e[7] = {~0u, 0, 0, 0, 0x7FFFFFFF, 0, 0};
                for (u32 k = i / group * group; k < i / group * group + group; ++k) {
                    e[0] &= x[k]; e[1] |= x[k]; e[2] ^= x[k]; e[3] += x[k]; e[4] = u32(std::min(i32(e[4]), i32(x[k]))); e[5] = std::max(e[5], x[k]);
                    if (x[k] == x[i]) e[6] |= 1u << (k % group);
                }
                for (u32 k = 0; k < 7; ++k) bad += b[i * 8 + 1 + k] != e[k];
            }
            fits |= !bad;
        }
        CHECK(fits, "reductions fit no size of a subgroup (%x %x %x %x %x %x %x)", b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    }
    { // 3c: ATOMS.POPC.INC: 64 threads count themselves in shared memory, and each reads the number after a barrier
        Rig r(&renderer);
        a::Asm cs;
        cs << a::Raw(0x919).F(16, 8, 0).F(72, 8, 0x21).F(81, 3, 7) << a::Mov(2, a::cb(0, 0)) << a::Mov(3, a::cb(0, 4))
           << a::Raw(0x825).F(16, 8, 4).F(24, 8, 0).F(32, 32, 4).F(64, 8, 2).F(81, 3, 7).F(87, 4, 15) // r4 = r0 * 4 + r2
           << a::Raw(0x388).F(24, 8, a::RZ).F(32, 8, a::RZ).F(40, 24, 8).F(73, 3, 4) << a::Raw(0xB1D).F(77, 1, 1) // [8] = 0, and all of them have done so
           << a::Raw(0xF8C).F(16, 8, a::RZ).F(24, 8, a::RZ).F(40, 24, 8)                               // [8] += 1
           << a::Raw(0xB1D).F(77, 1, 1)                                                                  // BAR.SYNC
           << a::Raw(0x984).F(16, 8, 9).F(24, 8, a::RZ).F(40, 24, 8).F(73, 3, 4)                        // r9 = [8]
           << a::Raw(0x386).F(24, 8, 4).F(32, 8, 9).F(72, 1, 1).F(73, 3, 4) << a::Exit();
        r.Program(kPrograms + 0x2000, nullptr, cs);
        const std::vector<u32> zeros(64);
        r.Put(kBuf, zeros.data(), 256);
        const u32 words[2] = {u32(kBuf), u32(kBuf >> 32)};
        r.Put(kCbuf + 0x200, words, 8);
        u32 q[64] = {};
        const auto set = [&](u32 hi, u32 lo, u64 v) { for (u32 k = lo; k <= hi; ++k) if (v >> (k - lo) & 1) q[k / 32] |= 1u << (k % 32); };
        set(583, 580, 3); set(1567, 1536, u32(kPrograms + 0x2000)); set(1584, 1568, (kPrograms + 0x2000) >> 32);
        set(415, 384, 1); set(431, 416, 1); set(463, 448, 1); set(607, 592, 64); set(623, 608, 1); set(639, 624, 1); set(561, 544, 256);
        set(640, 640, 1); set(1055, 1024, u32(kCbuf + 0x200)); set(1072, 1056, (kCbuf + 0x200) >> 32); set(1087, 1075, 0x10);
        r.Put(kQmd, q, 256);
        r.Inc(1, 0x2B4, {u32(kQmd >> 8)}); r.Inc(1, 0x2BC, {3});
        CHECK(r.Submit(gap), "threads counted in shared memory: %s", gap.c_str());
        std::vector<u32> b(64);
        r.Get(kBuf, b.data(), 256);
        int bad = 0;
        for (u32 v : b) bad += v < 1 || v > 64;
        CHECK(!bad && b[0] == 64, "threads counted in shared memory: %u of 64 (%d wrong)", b[0], bad);
    }
    { // 4: the copy class: lines into a block-linear surface at an origin of 32-bit coordinates, and the channel's semaphores
        Rig r(&renderer);
        std::vector<u32> src(8 * 4);
        for (u32 k = 0; k < src.size(); ++k) src[k] = 0xA0000000 + k;
        r.Put(kBuf, src.data(), src.size() * 4);
        r.Inc(4, 0x400, {u32(kBuf >> 32), u32(kBuf), u32(kTarget >> 32), u32(kTarget), 32, 0, 32, 4});
        r.Inc(4, 0x70C, {0x1000, 64 * 4, 32, 1, 0}); // destination: GOBs of 8 lines, 256 bytes wide, 32 high
        r.Inc(4, 0x74C, {16 * 4, 5});                // SET_DST_ORIGIN_X, _Y
        r.Inc(4, 0x300, {2u | 1u << 2 | 1u << 7 | 1u << 9}); // LAUNCH_DMA: non-pipelined, flush, source pitch, destination blocks, lines
        r.Inc(0, 0x5C, {u32(kBuf + 0x400), u32((kBuf + 0x400) >> 32), 0x1234, 0x5678, 1u | 1u << 24}); // release 64 bits
        r.Inc(0, 0x5C, {u32(kBuf + 0x400), u32((kBuf + 0x400) >> 32), 0x1234, 0, 0u});                  // acquire: equal
        r.Inc(0, 0x5C, {u32(kBuf + 0x410), u32((kBuf + 0x410) >> 32), 9, 0, 1u});
        CHECK(r.Submit(gap), "copy and channel semaphores: %s", gap.c_str());
        BlockLinear bl{64 * 4, 32, 1, 0, 0};
        int bad = 0;
        for (u32 y = 0; y < 4; ++y) for (u32 x = 0; x < 8; ++x) bad += r.R32(kTarget + bl.Offset((16 + x) * 4, 5 + y)) != src[y * 8 + x];
        CHECK(!bad, "copy: %d words differ", bad);
        CHECK(r.R32(kBuf + 0x400) == 0x1234 && r.R32(kBuf + 0x404) == 0x5678 && r.R32(kBuf + 0x410) == 9, "channel semaphores: %x %x %x", r.R32(kBuf + 0x400), r.R32(kBuf + 0x404), r.R32(kBuf + 0x410));
    }
    { // 4b: the order within a GOB (Linux drm_fourcc.h, sector layout 1), and a program that writes an image with SUST in it
        Rig r(&renderer);
        bool order = true; // the bits of the offset from bit 4 up: y0, y1, x4, y2, x5
        for (u32 y = 0; y < 8; ++y) for (u32 x = 0; x < 64; ++x) order &= GobOffset(x, y) == ((x & 15) | (y & 3) << 4 | (x >> 4 & 1) << 6 | (y >> 2) << 7 | (x >> 5) << 8);
        CHECK(order && GobOffset(16, 0) == 64 && GobOffset(0, 2) == 32, "the order within a GOB");
        bool cells = true;
        for (u32 k = 0; k < 32; ++k) { const GobCell c = CellOf(k, true); cells &= GobOffset(c.x, c.y) == k * 16; }
        CHECK(cells, "its pieces in the order of memory");
        const auto tic = tic_tsc::BlockLinear(8, 4, kTexture, 32, 16, 1, 0); // A8B8G8R8 UINT
        r.Put(kTicPool + 5 * 32, tic.w, 32);
        r.Inc(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 7});
        a::Asm cs; // texel (x, y) = x | y << 8 | 0xAB0000
        cs << a::Raw(0x919).F(16, 8, 0).F(72, 8, 0x21).F(81, 3, 7) << a::Raw(0x919).F(16, 8, 1).F(72, 8, 0x22).F(81, 3, 7)
           << a::Shf(4, a::r(1), a::imm(8), a::r(a::RZ), 3, false, false) << a::Lop3(4, a::r(4), a::r(0), a::imm(0xAB0000), 0xFE) << a::Mov(6, a::cb(0, 0x10))
           << a::Raw(0x99E).F(24, 8, 0).F(32, 8, 4).F(61, 3, 3).F(64, 8, 6).F(73, 3, 4) << a::Exit();
        r.Program(kPrograms + 0x2000, nullptr, cs);
        u32 q[64] = {};
        const auto set = [&](u32 hi, u32 lo, u64 v) { for (u32 k = lo; k <= hi; ++k) if (v >> (k - lo) & 1) q[k / 32] |= 1u << (k % 32); };
        set(583, 580, 3); set(1567, 1536, u32(kPrograms + 0x2000)); set(1584, 1568, (kPrograms + 0x2000) >> 32);
        set(415, 384, 1); set(431, 416, 1); set(463, 448, 1); set(607, 592, 32); set(623, 608, 16); set(639, 624, 1);
        set(640, 640, 1); set(1055, 1024, u32(kCbuf + 0x200)); set(1072, 1056, (kCbuf + 0x200) >> 32); set(1087, 1075, 0x10);
        const u32 handle = 5;
        r.Put(kCbuf + 0x210, &handle, 4);
        r.Put(kQmd, q, 256);
        r.Inc(1, 0x2B4, {u32(kQmd >> 8)}); r.Inc(1, 0x2BC, {3});
        CHECK(r.Submit(gap), "image store: %s", gap.c_str());
        int bad = 0;
        for (u32 y = 0; y < 16; ++y) for (u32 x = 0; x < 32; ++x) {
            const u32 gob = (y / 8) * 2 + x / 16, off = gob * 512 + ((x * 4 & 15) | (y & 3) << 4 | (x * 4 >> 4 & 1) << 6 | (y >> 2 & 1) << 7 | (x * 4 >> 5 & 1) << 8);
            bad += r.R32(kTexture + off) != (x | y << 8 | 0xAB0000u);
        }
        CHECK(!bad, "image store: %d texels differ (%08x)", bad, r.R32(kTexture));
    }
    // 4b: the last pass of a neural network that smooths the picture (it uses the matrix units, which are not there): what was drawn
    // last with the size of its input is put where its output belongs, in the same size and stretched; without such a picture,
    // its input. The launch's semaphore is released all the same.
    // (Round 3: the picture is narrower than its target, whose width is that of whole blocks: Ocarina of Time's of 854x480.)
    for (u32 round = 0; round < 4; ++round) {
        Rig r(&renderer);
        std::vector<std::string> told;
        r.gpu.on_unknown = [&](const std::string& t) { told.push_back(t); };
        const bool drawn = round != 2;
        const u32 w = round == 1 ? 128 : round == 3 ? kW - 6 : kW, h = round == 1 ? 64 : kH;
        const u64 blits = renderer.blits();
        const u64 input = kTarget + 0x8000;
        std::vector<u32> hdr(kW * kH, 0x3C0u | 0x3C0u << 11 | 0x1E0u << 22); // (1, 1, 1)
        r.Put(input, hdr.data(), hdr.size() * 4);
        if (drawn) {
            r.Setup(colours);
            shader_programs::Header ph = PixelHeader();
            a::Asm ps;
            ps << a::Ipa(0, 0x80) << a::Ipa(1, 0x84) << a::Ipa(2, 0x88) << a::Mov(3, a::imm(0)) << a::Exit();
            r.Program(kPrograms + 0x1000, &ph, ps);
            r.Inc(0, 0x0800, {u32(kTarget >> 32), u32(kTarget), kW, kH, 0xE0, 1u << 4}); // block-linear, blocks of two GOBs
            r.Draw();
        }
        a::Asm cs;
        cs << a::Raw(0x83B) << a::Exit();
        r.Program(kPrograms + 0x2000, nullptr, cs);
        const tic_tsc::Words in = tic_tsc::BlockLinear(0x20, 7, input, round == 3 ? w : kW, kH, 1, 1), out = tic_tsc::BlockLinear(0x21, 7, kTexture, w, h, 1, 1);
        r.Put(kTicPool + 5 * 32, in.w, 32);
        r.Put(kTicPool + 6 * 32, out.w, 32);
        r.Inc(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 16});
        const u32 place = round == 1 ? 0x90 : 0xC0, handles[5] = {5, 0, 0, 0, 6};
        r.Put(kCbuf + 0x200 + place, handles, sizeof handles);
        u32 q[64] = {};
        const auto set = [&](u32 hi, u32 lo, u64 v) { for (u32 k = lo; k <= hi; ++k) if (v >> (k - lo) & 1) q[k / 32] |= 1u << (k % 32); };
        set(583, 580, 3); set(1567, 1536, u32(kPrograms + 0x2000)); set(1584, 1568, (kPrograms + 0x2000) >> 32);
        set(415, 384, (w + 31) / 32); set(431, 416, h / 8); set(463, 448, 1); set(607, 592, 32); set(623, 608, 8); set(639, 624, 1);
        set(640, 640, 1); set(1055, 1024, u32(kCbuf + 0x200)); set(1072, 1056, (kCbuf + 0x200) >> 32); set(1087, 1075, 0x10);
        q[24] = u32(kBuf); q[25] = u32(kBuf >> 32) | 1u << 23 | 1u << 30; q[26] = 0xC0DE;
        r.Put(kQmd, q, 256);
        r.Inc(1, 0x2B4, {u32(kQmd >> 8)}); r.Inc(1, 0x2BC, {3});
        CHECK(r.Submit(gap), "a network's stand-in, round %u: %s", round, gap.c_str());
        const BlockLinear bl{w * 4, h, 1, 1, 0};
        int bad = 0;
        const auto small = [](u32 v, u32 mantissa) { const u32 e = v >> mantissa, m = v & ((1u << mantissa) - 1); return e ? std::ldexp(1.0f + float(m) / float(1u << mantissa), int(e) - 15) : std::ldexp(float(m) / float(1u << mantissa), -14); };
        for (u32 y = 1; y + 1 < h; ++y) for (u32 x = 1; x + 1 < w; ++x) {
            const u32 v = r.R32(kTexture + bl.Offset(x * 4, y));
            const float got[3] = {small(v & 0x7FF, 6), small(v >> 11 & 0x7FF, 6), small(v >> 22, 5)};
            float e[3] = {1, 1, 1};
            if (drawn) {
                const float nx = 2 * (x + 0.5f) / (round == 3 ? kW : w) - 1, ny = 2 * (y + 0.5f) / h - 1, b1 = (nx + 1) / 4, b2 = (ny + 1) / 4;
                e[0] = 1 - b1 - b2; e[1] = b1; e[2] = b2;
            }
            for (int k = 0; k < 3; ++k) bad += std::fabs(got[k] - e[k]) > 0.02f;
        }
        CHECK(!bad, "a network's stand-in, round %u: %d components differ (%08x)", round, bad, r.R32(kTexture));
        CHECK(r.R32(kBuf) == 0xC0DE, "a network's stand-in: its semaphore %x", r.R32(kBuf));
        CHECK(round != 3 || renderer.blits() == blits + 1, "a network's stand-in, round %u: on the graphics card", round);
        CHECK(!told.empty() && told.back().find(drawn ? "as it was drawn" : "what goes into it") != std::string::npos, "a network's stand-in is told: %zu, %s", told.size(), told.empty() ? "" : told.back().c_str());
    }
    { // 4b: the same where the last pass has blocks of another size than the picture, and names what goes in only as a texture (Ocarina of Time's
      // update): what goes in is shown, and no film
        Rig r(&renderer);
        std::vector<std::string> told;
        r.gpu.on_unknown = [&](const std::string& t) { told.push_back(t); };
        const u64 input = kTarget + 0x8000;
        std::vector<u32> white(kW * kH, 0x3C0u | 0x3C0u << 11 | 0x1E0u << 22), none(kW * kH * 4); // (1, 1, 1)
        r.Put(input, white.data(), white.size() * 4);
        r.Put(kTexture, none.data(), none.size() * 4);
        r.Put(kTicPool + 5 * 32, tic_tsc::BlockLinear(0x20, 7, input, kW, kH, 1, 1).w, 32);
        r.Put(kTicPool + 6 * 32, tic_tsc::BlockLinear(0x21, 7, kTexture, kW * 2, kH * 2, 1, 1).w, 32);
        r.Put(kTscPool + 2 * 32, tic_tsc::Sampler(1, 1, 1).w, 32);
        r.Inc(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 16});
        r.Inc(1, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 7});
        a::Asm cs;
        cs << a::Mov(0, a::imm(0)) << a::Mov(1, a::imm(0)) << a::Mov(4, a::imm(0)) << a::Mov(6, a::cb(0, 0x10)) << Uldc(6, 0, 0x14, false)
           << a::Raw(0xF60).F(16, 8, 4).F(24, 8, 0).F(32, 8, 1).F(40, 6, 6).F(61, 3, 1).F(64, 8, 7).F(72, 4, 0x1).F(81, 3, 7)
           << a::Raw(0x83B) << a::Raw(0x99E).F(24, 8, 0).F(32, 8, 4).F(61, 3, 3).F(64, 8, 6).F(73, 3, 4) << a::Exit();
        r.Program(kPrograms + 0x2000, nullptr, cs);
        const u32 handles[2] = {6, 5u | 2u << 20};
        r.Put(kCbuf + 0x200 + 0x10, handles, sizeof handles);
        u32 q[64] = {};
        const auto set = [&](u32 hi, u32 lo, u64 v) { for (u32 k = lo; k <= hi; ++k) if (v >> (k - lo) & 1) q[k / 32] |= 1u << (k % 32); };
        set(583, 580, 3); set(1567, 1536, u32(kPrograms + 0x2000)); set(1584, 1568, (kPrograms + 0x2000) >> 32);
        set(415, 384, 3); set(431, 416, 3); set(463, 448, 1); set(607, 592, 32); set(623, 608, 8); set(639, 624, 1);
        set(640, 640, 1); set(1055, 1024, u32(kCbuf + 0x200)); set(1072, 1056, (kCbuf + 0x200) >> 32); set(1087, 1075, 0x10);
        r.Put(kQmd, q, 256);
        r.Inc(1, 0x2B4, {u32(kQmd >> 8)}); r.Inc(1, 0x2BC, {3});
        CHECK(r.Submit(gap), "a network with blocks of its own: %s", gap.c_str());
        std::vector<u32> px(kW * kH * 4);
        r.Get(kTexture, px.data(), px.size() * 4);
        int bad = 0;
        for (const u32 v : px) bad += v != white[0];
        CHECK(!bad, "a network with blocks of its own: %d texels are not what went in (%08x)", bad, px[5]);
        CHECK(!told.empty() && told.back().find("smooths its picture") != std::string::npos, "a network with blocks of its own is told: %s", told.empty() ? "" : told.back().c_str());
    }
    for (const bool large : {false, true}) { // 4b: a film that such a network makes larger: a program writes the picture, the network's last pass (it cannot run) would write
      // one of twice the size: that gets the picture, stretched. The launches' own images say which is which.
        Rig r(&renderer);
        std::vector<std::string> told;
        r.gpu.on_unknown = [&](const std::string& t) { told.push_back(t); };
        const u32 w = large ? 128 : 32, h = large ? 64 : 16; // (large ones are stretched by the graphics card)
        const u64 film = large ? kGpu + 0x40000 : kTexture, big = large ? kGpu + 0x20000 : kTexture + 0x4000;
        r.Put(kTicPool + 5 * 32, tic_tsc::BlockLinear(8, 2, film, w, h, 1, 1).w, 32);
        r.Put(kTicPool + 6 * 32, tic_tsc::BlockLinear(8, 2, big, w * 2, h * 2, 1, 1).w, 32);
        r.Put(kTicPool + 7 * 32, tic_tsc::BlockLinear(9, 2, large ? kGpu + 0x50000 : kTexture + 0x2000, w, h, 1, 1).w, 32); // a picture beside it, of another format, written after it
        r.Inc(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 8});
        const auto launch = [&](u32 step, u32 blue) {
            const bool network = step == 2, beside = step == 1, quads = large && step == 0; // (four texels a thread, as Ocarina of Time's)
            a::Asm cs;
            cs << a::Raw(0x919).F(16, 8, 0).F(72, 8, 0x21).F(81, 3, 7) << a::Raw(0x919).F(16, 8, 1).F(72, 8, 0x22).F(81, 3, 7);
            if (large) // and which block it is
                cs << a::Raw(0x919).F(16, 8, 8).F(72, 8, 0x25).F(81, 3, 7) << a::Raw(0x919).F(16, 8, 9).F(72, 8, 0x26).F(81, 3, 7)
                   << a::Shf(8, a::r(8), a::imm(5), a::r(a::RZ), 3, false, false) << a::Shf(9, a::r(9), a::imm(4), a::r(a::RZ), 3, false, false);
            if (quads) cs << a::Shf(0, a::r(0), a::imm(1), a::r(a::RZ), 3, false, false) << a::Shf(1, a::r(1), a::imm(1), a::r(a::RZ), 3, false, false); // (without the block's place: that is below)
            if (large) cs << a::Lop3(0, a::r(0), a::r(8), a::imm(0), 0xFE) << a::Lop3(1, a::r(1), a::r(9), a::imm(0), 0xFE);
            for (u32 texel = 0; texel < (quads ? 4 : 1); ++texel) {
                cs << a::Lop3(12, a::r(0), a::imm(texel & 1), a::r(a::RZ), 0xFE) << a::Lop3(13, a::r(1), a::imm(texel >> 1), a::r(a::RZ), 0xFE)
                   << a::Shf(4, a::r(13), a::imm(8), a::r(a::RZ), 3, false, false) << a::Lop3(4, a::r(4), a::r(12), a::cb(0, 0x14), 0xFE) << a::Mov(6, a::cb(0, 0x10));
                if (network) cs << a::Raw(0x83B);
                cs << a::Raw(0x99E).F(24, 8, 12).F(32, 8, 4).F(61, 3, 3).F(64, 8, 6).F(73, 3, 4);
            }
            cs << a::Exit();
            const u64 at = kPrograms + 0x2000 + 0x800 * step, qmd = kQmd + 0x100 * step, cb = kCbuf + 0x200 + 0x100 * step;
            r.Program(at, nullptr, cs);
            u32 q[64] = {};
            const auto set = [&](u32 hi, u32 lo, u64 v) { for (u32 k = lo; k <= hi; ++k) if (v >> (k - lo) & 1) q[k / 32] |= 1u << (k % 32); };
            set(583, 580, 3); set(1567, 1536, u32(at)); set(1584, 1568, at >> 32);
            set(415, 384, (network ? 2 : 1) * (large ? 4 : 1)); set(431, 416, (network ? 2 : 1) * (large ? 4 : 1)); set(463, 448, 1); set(607, 592, quads ? 16 : 32); set(623, 608, quads ? 8 : 16); set(639, 624, 1);
            set(640, 640, 1); set(1055, 1024, u32(cb)); set(1072, 1056, cb >> 32); set(1087, 1075, 0x10);
            const u32 handle = network ? 6 : beside ? 7 : 5;
            const u32 words[2] = {handle, blue << 16};
            r.Put(cb + 0x10, words, 8);
            r.Put(qmd, q, 256);
            r.Inc(1, 0x2B4, {u32(qmd >> 8)}); r.Inc(1, 0x2BC, {3});
        };
        for (const u32 step : {0u, 1u, 2u}) launch(step, 0xAB);
        const u64 blits = renderer.blits();
        CHECK(r.Submit(gap), "a film's network: %s", gap.c_str());
        CHECK(!large || renderer.blits() == blits + 1, "a film's network: a large film is stretched on the graphics card");
        const BlockLinear bl{w * 8, h * 2, 1, 1, 0};
        int bad = 0;
        for (u32 y = 1; y < h * 2 - 1; ++y) for (u32 x = 1; x < w * 2 - 1; ++x) {
            const u32 v = r.R32(big + bl.Offset(x * 4, y));
            bad += std::abs(static_cast<int>(v & 0xFF) - static_cast<int>(x / 2)) > 1 || std::abs(static_cast<int>(v >> 8 & 0xFF) - static_cast<int>(y / 2)) > 1 || (v >> 16 & 0xFF) != 0xAB;
        }
        CHECK(!bad, "a film's network: %d texels differ (%08x)", bad, r.R32(big + bl.Offset(40 * 4, 9)));
        bool said = false;
        for (const std::string& t : told) said |= t.find("the film is stretched") != std::string::npos;
        CHECK(said, "a film's network is told (%zu: %s)", told.size(), told.empty() ? "" : told.back().c_str());
        // The film's next pictures, each shown by a draw that samples the large one, with nothing read back in between.
        if (large) {
            r.Setup(colours);
            const auto tsc = tic_tsc::Sampler(1, 1, 1);
            r.Put(kTscPool + 2 * 32, tsc.w, 32);
            r.Inc(0, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 7});
            r.Inc(0, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 7});
            shader_programs::Header ph = PixelHeader();
            a::Asm ps;
            ps << a::Ipa(0, 0x84) << a::Ipa(1, 0x88) << a::Fmul(0, a::r(0), a::f(2.0f)) << a::Fmul(1, a::r(1), a::f(2.0f))
               << Uldc(6, 24, 0x30, false) << a::Raw(0xF60).F(16, 8, 4).F(24, 8, 0).F(32, 8, 1).F(40, 6, 6).F(61, 3, 1).F(64, 8, 6).F(72, 4, 0xF).F(81, 3, 7)
               << a::Mov(0, a::r(4)) << a::Mov(1, a::r(5)) << a::Mov(2, a::r(6)) << a::Mov(3, a::r(7)) << a::Exit();
            r.Program(kPrograms + 0x1000, &ph, ps);
            r.Root(0, 0x30, {6u | 2u << 20});
            // (as in Ocarina of Time: the large picture is shown for a while before there is a film, and the film's place is known to be empty)
            const std::vector<u32> nothing(w * h * 4);
            r.Put(big, nothing.data(), nothing.size() * 4);
            r.Put(film, nothing.data(), nothing.size());
            r.Draw();
            CHECK(r.Submit(gap) && !(r.R32(kTarget) & 0xFFFFFF), "no film yet: %s, %08x", gap.c_str(), r.R32(kTarget));
            for (u32 picture = 1; picture <= 4; ++picture) {
                launch(0, picture * 0x20);
                launch(1, 0x11);
                launch(2, 0);
                r.Draw();
                CHECK(r.Submit(gap), "a film's picture %u: %s", picture, gap.c_str());
                if (picture & 1) continue; // (two pictures without a look at the first)
                const u32 v = r.R32(kTarget + (kH / 2 * kW + kW / 2) * 4);
                CHECK((v >> 16 & 0xFF) == picture * 0x20 && std::abs(static_cast<int>(v & 0xFF) - 64) <= 2, "a film's picture %u is shown as %08x", picture, v);
            }
        }
    }
    { // 5: an entry that ends inside a method's data, a call of another list, then the rest of the data
        Rig r(&renderer);
        r.Entry();
        r.entries.clear();
        const u64 list = r.pb;
        r.W((1u << 29) | (5u << 16) | (0x5C / 4)); // SEM_ADDR_LO .. SEM_EXECUTE: two of its five words here
        r.W(u32(kBuf)); r.W(u32(kBuf >> 32));
        r.Entry();
        r.W(77); r.W(0); r.W(1);                     // (where the first one ended)
        r.Entry();
        r.Inc(0, 0x50, {0x55});                      // SET_REFERENCE: the called list
        r.Entry();
        std::swap(r.entries[1], r.entries[2]);
        CHECK(r.Submit(gap) && list && r.R32(kBuf) == 77 && r.ch.reference == 0x55, "a method cut by a call: %s, %u, %x", gap.c_str(), r.R32(kBuf), r.ch.reference);
    }
    std::printf("vk_ampere: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
