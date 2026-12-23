// SPDX-License-Identifier: GPL-3.0-or-later
// Render targets that stay on the device (gpu/vk/surfaces.h) against the plain way through guest memory:
// the same random work (draws and clears into overlapping targets of several formats, depths and tilings;
// textures over them, over their mip levels and layers and through a second GPU mapping; CPU reads and
// writes; unmapping) runs on process memory that can hold pages and on flat memory that cannot. Every
// CPU read, and all of memory at the end, must be the same.
//   test_vk_residency [--thread] [operations] [seed]
// With --thread the held side's GPU work runs on its own thread (docs/stage2/THREADS.md) while this one goes on:
// writes to pages that no queued work uses are not waited for, and are made by recompiled guest code. Original
// NEXUS code.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/vk/renderer.h"
#include "jit/jit.h"
#include "memory/address_space.h"
#include "shader_programs.h"
#include "tic_tsc.h"

using namespace nexus;
using namespace nexus::gpu;

namespace {
int checks = 0, failures = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

constexpr u64 kCpu = 0x10000000, kSize = 8ull << 20, kGpu = 0x100000000, kAlias = 0x140000000;
constexpr u64 kPrograms = 0x300000, kVerts = 0x310000, kMesh = 0x340000, kMeshIndices = 0x360000, kCbuf = 0x320000, kTic = 0x330000, kTsc = 0x338000, kPush = 0x400000;
constexpr u64 kImagesEnd = 0x200000;
constexpr u32 kMeshVertices = 300;
u32 Fb(float f) { return std::bit_cast<u32>(f); }

struct World {
    std::shared_ptr<GuestMemory> mem;
    Gpu gpu;
    Channel ch;
    std::vector<u32> words;
    u64 push = kPush;
    World(Renderer* r, std::shared_ptr<GuestMemory> m) : mem(std::move(m)) {
        auto as = std::make_shared<AddressSpace>();
        as->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as->Reserve(kSize, 0x20000, 0, true, kGpu);
        as->Map(mem, kCpu, kSize, 0x20000, 0, true, kGpu);
        ch.address_space = as;
        MapAlias();
        ch.classes = {0xB197, 0xB1C0, 0x902D};
        gpu.AddChannel(&ch);
        gpu.clock_ns = [] { return u64{1}; };
        gpu.renderer = r;
        Inc(0, {0xB197});
        Sub(3, 0, {0x902D});
        Setup();
    }
    void MapAlias() {
        ch.address_space->Reserve(kImagesEnd, 0x20000, 0, true, kAlias);
        ch.address_space->Map(mem, kCpu, kImagesEnd, 0x20000, 0, true, kAlias);
    }
    void Inc(u32 method, std::initializer_list<u32> d) { words.push_back((1u << 29) | (u32(d.size()) << 16) | (method / 4)); words.insert(words.end(), d); }
    void Sub(u32 sub, u32 method, std::initializer_list<u32> d) { words.push_back((1u << 29) | (u32(d.size()) << 16) | (sub << 13) | (method / 4)); words.insert(words.end(), d); }
    void Put(u64 a, const void* p, size_t n) { mem->Write(kCpu + a, p, n); }
    bool Submit(std::string& gap) {
        gap.clear();
        if (words.empty()) return true;
        if (push + words.size() * 4 > kSize) push = kPush;
        Put(push, words.data(), words.size() * 4);
        const u64 at = kGpu + push;
        GpfifoEntry e;
        e.raw = (at & 0xFFFFFFFC) | (((at >> 32) & 0xFF) << 32) | (u64{words.size()} << 42);
        push += words.size() * 4;
        words.clear();
        return gpu.Submit(ch, {e}, false, gap) && gpu.Run(gap) && gap.empty();
    }
    void Setup() {
        const auto vs = shader_programs::Vertex(), ps = shader_programs::PixelWithTexture();
        Put(kPrograms, vs.data(), vs.size());
        Put(kPrograms + 0x400, ps.data(), ps.size());
        const u64 prog = kGpu + kPrograms, cb = kGpu + kCbuf, tic = kGpu + kTic, tsc = kGpu + kTsc;
        Inc(0x1608, {u32(prog >> 32), u32(prog)});
        Inc(0x2000 + 64, {1u | (1u << 4)}); Inc(0x2004 + 64, {0}); Inc(0x2010 + 64, {0});
        Inc(0x2000 + 5 * 64, {1u | (5u << 4)}); Inc(0x2004 + 5 * 64, {0x400}); Inc(0x2010 + 5 * 64, {4});
        Inc(0x2380, {0x100, u32(cb >> 32), u32(cb)});
        Inc(0x2410 + 4 * 32, {1u | (2u << 4)});
        Inc(0x2608, {2});
        Inc(0x1574, {u32(tic >> 32), u32(tic), 511});
        Inc(0x155C, {u32(tsc >> 32), u32(tsc), 15});
        const u32 f32x4 = (1u << 21) | (7u << 27);
        Inc(0x1160, {f32x4, (16u << 7) | f32x4});
        Inc(0x1C00, {32u | (1u << 12)});
        Inc(0x037C, {1}); Inc(0x192C, {1}); Inc(0x193C, {1}); Inc(0x0D7C, {1});
        Inc(0x1A00, {0x1111});
        Inc(0x130C, {0x201 + 2}); // SET_DEPTH_FUNC: lequal
        for (u32 k = 0; k < 2; ++k) { const auto s = tic_tsc::Sampler(1 + k, 1 + k, 1 + k); Put(kTsc + k * 32, s.w, 32); } // nearest, linear
    }
};

// Places for images: each is 128 KiB apart, or inside another one (its mip levels and layers).
struct Target { u64 at; u32 w, h, format, bpp, bh; bool depth; };
struct Texture { u64 at; u32 components, w, h, bh, levels, layers; };
} // namespace

int main(int argc, char** argv) {
    bool thread = false;
    if (argc > 1 && !std::strcmp(argv[1], "--thread")) { thread = true; --argc; ++argv; }
    const int ops = argc > 1 ? std::atoi(argv[1]) : 400;
    const unsigned seed = argc > 2 ? std::atoi(argv[2]) : 1;
    std::string why;
    auto dev = vk::Device::Create({}, why);
    if (!dev) { std::printf("skipped: no Vulkan device (%s)\n", why.c_str()); return 77; }
    auto flat_dev = vk::Device::Create({}, why); // (a device belongs to one thread at a time)
    if (!flat_dev) { std::printf("FAIL: a second device: %s\n", why.c_str()); return 1; }
    auto flat_renderer = std::make_unique<vk::VulkanRenderer>(*flat_dev), held_renderer = std::make_unique<vk::VulkanRenderer>(*dev);
    auto process = std::make_shared<mem::AddressSpace>();
    process->MapNew(kCpu, kSize, mem::PermRW);
    process->Alias(kCpu + 0x1000000, kCpu, kImagesEnd, mem::PermRW, 0); // the CPU has a second view too
    World a(flat_renderer.get(), std::make_shared<FlatMemory>(kCpu, kSize)), b(held_renderer.get(), process);

    // guest code for the CPU's stores and loads: str w1, [x2] ; ldr w3, [x4] ; brk
    constexpr u64 kCode = 0x9000000;
    process->MapNew(kCode, 0x1000, mem::PermRWX);
    const u32 code[] = {0xB9000041, 0xB9400083, 0xD4200000};
    process->Write(kCode, code, sizeof code);
    std::unique_ptr<jit::Jit> cpu;
    if (jit::Jit::HostSupported()) cpu = std::make_unique<jit::Jit>(*process);
    auto store = [&](u64 at, u32 value) { // through the recompiler where there is one
        if (!cpu) { process->Write(at, &value, 4); return; }
        cpu->state().pc = kCode;
        cpu->state().x[1] = value;
        cpu->state().x[2] = at;
        cpu->state().x[4] = kCode;
        cpu->Run(3);
    };
    if (thread) b.gpu.StartThread([](std::function<void()> f) { f(); }, nullptr);
    // pages (of the CPU's addresses) that work queued on b since the last wait may use
    std::vector<bool> used(kSize >> 12);
    auto use = [&](u64 at, u64 n) { for (u64 p = at >> 12; p <= (at + n - 1) >> 12; ++p) used[p] = true; };
    u64 not_waited = 0;

    // a 64x64 texture with 7 levels at 0x40000: its levels are targets of their own
    std::vector<Target> targets = {
        {0x00000, 64, 64, 0xD5, 4, 2, false}, {0x20000, 128, 72, 0xD5, 4, 3, false}, {0x20000, 64, 64, 0xCA, 8, 2, false}, // the same place in two formats
        {0x60000, 64, 64, 0x16, 4, 2, true}, {0x80000, 64, 64, 0x0A, 4, 2, true}, {0xA0000, 64, 64, 0x13, 2, 2, true},
        {0xC0000, 64, 64, 0xD6, 4, 2, false}, {0x02000, 64, 64, 0xD5, 4, 2, false}, // (overlaps the first)
    };
    TextureLayout mips;
    {
        const TextureHeader h = DecodeTic(tic_tsc::BlockLinear(0x08, 2, kGpu + 0x40000, 64, 64, 1, 2, 6).w);
        if (!LayoutTexture(h, TextureComponents(h.components), mips, why)) { std::printf("FAIL: %s\n", why.c_str()); return 1; }
        for (u32 i = 0; i < mips.levels; ++i) targets.push_back({0x40000 + mips.level[i].offset, 64u >> i, 64u >> i, 0xD5, 4, mips.level[i].bl.block_height_log2, false});
    }
    std::vector<Texture> textures = {
        {0x00000, 0x08, 64, 64, 2, 1, 1}, {0x00000, 0x08, 64, 48, 2, 1, 1}, {0x02000, 0x08, 64, 64, 2, 1, 1}, {0x20000, 0x08, 128, 72, 3, 1, 1}, {0x20000, 0x03, 64, 64, 2, 1, 1},
        {0x40000, 0x08, 64, 64, 2, 7, 1}, {0x60000, 0x2b, 64, 64, 2, 1, 1}, {0x80000, 0x2f, 64, 64, 2, 1, 1}, {0xA0000, 0x3a, 64, 64, 2, 1, 1}, {0xC0000, 0x08, 64, 64, 2, 1, 1},
        {0x20000, 0x08, 64, 64, 2, 1, 1}, // another layout than the target there
    };
    u32 tics = 0;
    for (const Texture& t : textures)
        for (u64 base : {kGpu, kAlias}) {
            auto tic = tic_tsc::BlockLinear(t.components, t.components == 0x2f || t.components == 0x03 ? 7 : 2, base + t.at, t.w, t.h, 1, t.bh, t.levels - 1);
            if (t.components == 0x2b || t.components == 0x2f || t.components == 0x3a) tic.Set(24, 22, 2).Set(27, 25, 2).Set(30, 28, 2); // the depth everywhere
            a.Put(kTic + tics * 32, tic.w, 32); b.Put(kTic + tics * 32, tic.w, 32);
            ++tics;
        }
    std::mt19937 rng(seed);
    auto pick = [&](u32 n) { return static_cast<u32>(rng() % n); };
    { // the images start with noise (valid depths and floats: small values)
        std::vector<u32> noise(kImagesEnd / 4);
        for (u32& v : noise) v = rng() & 0x3F3F3F3F;
        a.Put(0, noise.data(), kImagesEnd); b.Put(0, noise.data(), kImagesEnd);
    }
    World* both[2] = {&a, &b};
    for (u32 m = 0; m < 3; ++m) { // meshes: small triangles all over
        std::vector<float> v;
        std::vector<u16> idx;
        for (u32 k = 0; k < kMeshVertices + 8; ++k) {
            const float x = pick(200) / 100.0f - 1, y = pick(200) / 100.0f - 1;
            v.insert(v.end(), {x, y, pick(64) / 64.0f, 1, (x + 1) / 2, (y + 1) / 2, 0, 0});
        }
        for (u32 k = 0; k < kMeshVertices; ++k) idx.push_back(static_cast<u16>(pick(kMeshVertices)));
        for (World* o : both) { o->Put(kMesh + m * 0x4000, v.data(), v.size() * 4); o->Put(kMeshIndices + m * 0x2000, idx.data(), idx.size() * 2); }
    }
    std::string ga, gb;
    auto submit = [&](int op) {
        const bool ra = a.Submit(ga), rb = b.Submit(gb);
        CHECK(ra && rb, "operation %d: flat: %s; held: %s", op, ga.c_str(), gb.c_str());
        return ra && rb;
    };
    // for whatever reads or changes what queued work uses
    auto settle = [&](int op) {
        if (!submit(op)) return false;
        bool reached = false;
        if (thread && (!b.gpu.WaitFor(1, ~0u >> 1, reached, gb))) { CHECK(false, "operation %d: held: %s", op, gb.c_str()); return false; } // (never reached: until the thread is idle)
        used.assign(used.size(), false);
        return true;
    };
    auto compare = [&](int op, u64 at, u64 n, u64 view) {
        std::vector<u8> x(n), y(n);
        a.mem->Read(kCpu + at, x.data(), n, Access::Read);
        b.mem->Read(kCpu + view + at, y.data(), n, Access::Read);
        u64 i = 0;
        while (i < n && x[i] == y[i]) ++i;
        CHECK(i == n, "operation %d: memory differs at 0x%llx (flat %02x, held %02x)", op, (unsigned long long)(at + i), x[i % n], y[i % n]);
        return i == n;
    };
    u64 verts = 0;
    for (int op = 0; op < ops && !failures; ++op) {
        const u32 what = pick(100);
        if (what >= 62 && what < 70) { // a copy by the 2D engine between colour targets: whole texels, as large, doubled or halved, or mirrored
            std::vector<const Target*> list;
            for (const Target& t : targets) if (!t.depth && t.bpp == 4 && t.format == 0xD5 && t.w >= 16) list.push_back(&t);
            const Target &from = *list[pick(static_cast<u32>(list.size()))], &to = *list[pick(static_cast<u32>(list.size()))];
            use(from.at, 0x20000); use(to.at, 0x20000);
            const bool alias = pick(8) == 0;
            if (alias) if (!submit(op)) break;
            const u64 src = (alias ? kAlias : kGpu) + from.at, dst = kGpu + to.at;
            constexpr u64 one = u64{1} << 32;
            const u32 way = pick(4); // 0 as large, 1 doubled, 2 halved, 3 mirrored
            const u32 w = 8u << pick(2), h = 8u << pick(2), x = pick(to.w - std::min(w, to.w) + 1), y = pick(to.h - std::min(h, to.h) + 1);
            const u64 du = way == 1 ? one / 2 : way == 2 ? 2 * one : way == 3 ? ~one + 1 : one, dv = way == 3 ? one : du;
            const u64 su = way == 3 ? (w - 1) * one + one / 2 : pick(4) * one + du / 2, sv = pick(4) * one + dv / 2;
            for (World* o : both) {
                o->Sub(3, 0x200, {to.format, 0, to.bh << 4, 1, 0, 0, to.w, to.h, u32(dst >> 32), u32(dst)});
                o->Sub(3, 0x230, {from.format, 0, from.bh << 4, 1});
                o->Sub(3, 0x244, {0, from.w, from.h, u32(src >> 32), u32(src)});
                o->Sub(3, 0x290, {0}); o->Sub(3, 0x2AC, {3}); o->Sub(3, 0x88C, {1});
                o->Sub(3, 0x8B0, {x, y, w, h, u32(du), u32(du >> 32), u32(dv), u32(dv >> 32), u32(su), u32(su >> 32), u32(sv)});
                o->Sub(3, 0x8DC, {u32(sv >> 32)});
            }
            if (alias) if (!submit(op)) break;
        } else if (what < 70) { // a draw or a clear into a colour target, sometimes with a depth target
            std::vector<const Target*> colours, depths;
            for (const Target& t : targets) (t.depth ? depths : colours).push_back(&t);
            const Target& c = *colours[pick(static_cast<u32>(colours.size()))];
            const Target* z = pick(3) == 0 ? depths[pick(static_cast<u32>(depths.size()))] : nullptr;
            const bool alias_target = pick(8) == 0, clear = what < 15;
            const u32 tex = pick(tics), filter = pick(2);
            use(c.at, 0x20000); if (z) use(z->at, 0x20000);
            use(textures[tex / 2].at, 0x20000);
            if (alias_target || (tex & 1)) if (!submit(op)) break; // flat memory only sees another mapping's target after a synchronisation
            const u64 base = alias_target ? kAlias : kGpu;
            const u32 w = z ? std::min(c.w, z->w) : c.w, h = z ? std::min(c.h, z->h) : c.h;
            float v[3][8];
            const float depth = pick(64) / 64.0f, scale = 0.25f * static_cast<float>(1u << pick(5)), off = pick(16) / 16.0f;
            const float xy[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
            const float shrink = pick(2) ? 1.0f : 0.6f;
            for (int k = 0; k < 3; ++k) {
                const float q[8] = {xy[k][0] * shrink, xy[k][1] * shrink, depth, 1, (xy[k][0] + 1) / 2 * scale + off, (xy[k][1] + 1) / 2 * scale, 0, 0};
                std::memcpy(v[k], q, 32);
            }
            const u32 colour = rng(), zc = pick(101);
            for (World* o : both) {
                o->Put(kVerts + verts, v, sizeof v);
                const u64 at = base + c.at, va = kGpu + kVerts + verts;
                o->Inc(0x121C, {1}); o->Inc(0x0800, {u32(at >> 32), u32(at), c.w, c.h, c.format, c.bh << 4});
                if (z) {
                    const u64 za = kGpu + z->at;
                    o->Inc(0x0FE0, {u32(za >> 32), u32(za), z->format, z->bh << 4});
                    o->Inc(0x1228, {z->w, z->h, 1});
                }
                o->Inc(0x1538, {z ? 1u : 0u}); o->Inc(0x12CC, {z ? 1u : 0u}); o->Inc(0x12E8, {z ? 1u : 0u});
                o->Inc(0x0A00, {Fb(w / 2.0f), Fb(h / 2.0f), Fb(1.0f), Fb(w / 2.0f), Fb(h / 2.0f), Fb(0.0f)});
                o->Inc(0x0FF4, {w << 16, h << 16});
                if (clear) {
                    o->Inc(0x0D80, {Fb((colour & 255) / 255.0f), Fb((colour >> 8 & 255) / 255.0f), Fb((colour >> 16 & 255) / 255.0f), Fb(1), Fb(zc / 100.0f)});
                    o->Inc(0x19D0, {z ? 0x3Du : 0x3Cu});
                } else {
                    o->Inc(0x238C, {0x0C, tex | (filter << 20)});
                    o->Inc(0x1C04, {u32(va >> 32), u32(va)});
                    o->Inc(0x1F00, {u32((va + 95) >> 32), u32(va + 95)});
                    o->Inc(0x1618, {4}); o->Inc(0xD74, {0, 3}); o->Inc(0x1614, {0});
                }
            }
            verts = (verts + 96) % 0x9000;
            if (verts == 0) if (!settle(op)) break; // the vertices are used again
            if (alias_target) if (!submit(op)) break;
        } else if (what < 77) { // a mesh of its own (large enough to be kept, gpu/vk/stream_cache.h), sometimes changed first
            const u32 m = pick(3);
            if (pick(4) == 0) {
                bool busy = false;
                for (u64 p = (kMesh + m * 0x4000) >> 12; p < (kMesh + (m + 1) * 0x4000) >> 12; ++p) busy |= used[p];
                if (busy) { if (!settle(op)) break; } else { if (!submit(op)) break; ++not_waited; }
                for (u32 k = 0; k < 1 + pick(3); ++k) {
                    const bool index = pick(2);
                    const u32 at = pick(kMeshVertices), value = index ? pick(kMeshVertices) * 0x10001 : Fb(static_cast<float>(pick(200)) / 100 - 1);
                    const u64 to = index ? kMeshIndices + m * 0x2000 + at / 2 * 4 : kMesh + m * 0x4000 + at * 32;
                    a.Put(to, &value, 4);
                    store(kCpu + to, value);
                }
            }
            use(kMesh + m * 0x4000, 0x4000); use(kMeshIndices + m * 0x2000, 0x2000); use(targets[0].at, 0x20000);
            const u32 count = pick(3) ? kMeshVertices : 3 * (1 + pick(kMeshVertices / 3)), base = pick(4) ? 0 : pick(8), instances = 1 + pick(3), tex = pick(tics) & ~1u;
            for (World* o : both) {
                const u64 at = kGpu + targets[0].at, va = kGpu + kMesh + m * 0x4000, ia = kGpu + kMeshIndices + m * 0x2000;
                o->Inc(0x121C, {1}); o->Inc(0x0800, {u32(at >> 32), u32(at), 64, 64, 0xD5, 2 << 4});
                o->Inc(0x1538, {0}); o->Inc(0x12CC, {0}); o->Inc(0x12E8, {0});
                o->Inc(0x0A00, {Fb(32), Fb(32), Fb(1), Fb(32), Fb(32), Fb(0)});
                o->Inc(0x0FF4, {64 << 16, 64 << 16});
                o->Inc(0x238C, {0x0C, tex});
                o->Inc(0x1C04, {u32(va >> 32), u32(va)});
                o->Inc(0x1F00, {u32((va + 0x3FFF) >> 32), u32(va + 0x3FFF)});
                o->Inc(0x17C8, {u32(ia >> 32), u32(ia), u32((ia + 0x1FFF) >> 32), u32(ia + 0x1FFF), 1});
                o->Inc(0x1434, {base});
                for (u32 k = 0; k < instances; ++k) { o->Inc(0x1618, {4u | (k ? 1u << 26 : 0u)}); o->Inc(0x17DC, {0, count}); o->Inc(0x1614, {0}); }
                o->Inc(0x1434, {0});
            }
        } else if (what < 80) {
            if (!submit(op)) break;
        } else if (what < 88) { // the CPU writes a few bytes
            const u32 value = rng() & 0x3F3F3F3F;
            const u64 at = pick(2) ? textures[pick(static_cast<u32>(textures.size()))].at + pick(0x1000) * u64{4} : pick(kImagesEnd / 4) * u64{4}, view = pick(2) ? 0x1000000 : 0;
            if (used[at >> 12]) { if (!settle(op)) break; } else { if (!submit(op)) break; ++not_waited; }
            a.mem->Write(kCpu + at, &value, 4);
            store(kCpu + view + at, value);
        } else if (what < 98) { // the CPU looks
            if (!settle(op)) break;
            const Target& t = targets[pick(static_cast<u32>(targets.size()))];
            if (!compare(op, t.at + pick(64) * u64{16}, 1 + pick(3000), pick(2) ? 0x1000000 : 0)) break;
        } else { // the second mapping goes and comes back
            if (!settle(op)) break;
            for (World* o : both) {
                const Gpu::Guard guard(o->gpu);
                o->ch.address_space->Unreserve(kAlias, kImagesEnd);
                o->MapAlias();
            }
        }
    }
    if (!failures) settle(ops);
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    { // nothing may pile up in a long run (400,000 operations need as many mappings as 5,000)
        long maps = 0;
        if (std::FILE* f = std::fopen("/proc/self/maps", "r")) { char line[1024]; while (std::fgets(line, sizeof line, f)) ++maps; std::fclose(f); }
        CHECK(maps < 10000, "%ld memory mappings", maps);
    }
#endif
    b.gpu.StopThread();
    if (!failures) compare(ops, 0, kImagesEnd, 0);
    const auto st = held_renderer->surface_cache().stats(), sf = flat_renderer->surface_cache().stats();
    const vk::TextureCache& tc = held_renderer->texture_cache();
    std::printf("held: %llu write-backs (flat %llu), %llu device copies, %llu surfaces and %llu textures unchanged without a look; %llu mesh ranges copied and %llu reused; %llu CPU writes without waiting; seed %u\n", (unsigned long long)st.write_backs, (unsigned long long)sf.write_backs,
                (unsigned long long)st.copies, (unsigned long long)st.watched, (unsigned long long)tc.watched, (unsigned long long)held_renderer->stream_cache().copies,
                (unsigned long long)held_renderer->stream_cache().reuses, (unsigned long long)not_waited, seed);
    std::printf("%llu 2D copies on the device (flat %llu)\n", (unsigned long long)held_renderer->blits(), (unsigned long long)flat_renderer->blits());
    if (ops >= 800) CHECK(held_renderer->blits() > 0 && st.copies > 10 && st.watched > 0 && tc.watched > 0 && held_renderer->stream_cache().reuses > 5 && st.write_backs < sf.write_backs, "the ways under test were taken");
    // the renderer goes first: what it still holds is written back, and memory works on without it
    b.gpu.renderer = a.gpu.renderer = nullptr;
    held_renderer.reset(); flat_renderer.reset();
    compare(ops, 0, kImagesEnd, 0);
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
