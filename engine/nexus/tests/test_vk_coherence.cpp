// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan renderer: what is kept of guest memory on the graphics card, against a model of it. Pictures and volumes that share
// memory (in part, or in another layout) are written by the processor, by programs as storage images, by clears, by the copy
// engine and by the 2D engine, and sampled as textures, in random order; a plain array of bytes on which the same is done is what
// memory has to hold at the end, and what each program has to have read. Every cache, mirror, hold and copy on the card lies
// in between. Exits 77 (skipped) where there is no Vulkan device. Original NEXUS code.
//   test_vk_coherence [rounds [first seed [steps]]]; NEXUS_COHERENCE_SAY=1: each step is told; NEXUS_COHERENCE_LOOK=1: memory is looked at after each;
//   NEXUS_COHERENCE_OPS=0126: only these kinds of step (0 written, 1 read by the processor, 2 programs, 6 clears, 8 copies, 9 runs)
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/texture.h"
#include "gpu/vk/renderer.h"
#include "memory/address_space.h"
#include "shader_asm.h"
#include "shader_programs.h"
#include "tic_tsc.h"

using namespace nexus;
using namespace nexus::gpu;

namespace {

constexpr u64 kCpu = 0x10000000, kGpu = 0x100000000, kSize = 0x800000;
constexpr u64 kAsBlocks = kGpu + 0x10000000; // all of it again, as memory of a block-linear kind
constexpr u64 kPictures = kGpu + 0x200000, kPictureBytes = 0x300000; // where the pictures lie
constexpr u64 kCode = kGpu + 0x700000, kThings = kGpu + 0x600000, kTicPool = kGpu + 0x710000, kTscPool = kGpu + 0x71F000;

struct Picture { u64 at = 0; u32 bpp = 4, w = 8, h = 8, d = 1; BlockLinear bl; bool part = false; tic_tsc::Words tic; }; // `part`: a level of a texture, as which `tic` names it

struct Rig {
    std::shared_ptr<mem::AddressSpace> mem = std::make_shared<mem::AddressSpace>();
    Gpu gpu;
    Channel ch;
    u64 pb = kGpu, pb_start = kGpu, things = kThings;
    std::vector<u8> model = std::vector<u8>(kSize);
    u64 swap = 0; // pages of the address space that have each other's memory: nothing larger than these is in one piece then
    Rig(Renderer* r, u64 swapped) : swap(swapped) {
        mem->MapNew(kCpu, kSize, mem::PermRW);
        auto as = std::make_shared<AddressSpace>();
        as->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as->Reserve(kSize, 0x20000, 0, true, kGpu);
        if (swap) for (u64 at = 0; at < kSize; at += swap) as->Map(mem, kCpu + (at ^ swap), swap, 0x1000, 0, true, kGpu + at);
        else as->Map(mem, kCpu, kSize, 0x20000, 0, true, kGpu);
        as->Reserve(kSize, 0x20000, 0, true, kAsBlocks);
        if (swap) for (u64 at = 0; at < kSize; at += swap) as->Map(mem, kCpu + (at ^ swap), swap, 0x1000, 0xFE, true, kAsBlocks + at);
        else as->Map(mem, kCpu, kSize, 0x20000, 0xFE, true, kAsBlocks);
        ch.address_space = as;
        ch.classes = {0xB197, 0xB1C0, 0xB0B5, 0x902D, 0xA140};
        gpu.AddChannel(&ch);
        gpu.clock_ns = [] { return u64{1}; };
        gpu.renderer = r;
        Inc(0, 0x000, {0xB197}); Inc(1, 0x000, {0xB1C0}); Inc(3, 0x000, {0x902D}); Inc(4, 0x000, {0xB0B5});
    }
    template <typename F> void Pages(u64 a, size_t n, F&& f) { // f(address in the process, bytes done, bytes)
        for (size_t done = 0; done < n;) { const u64 at = a - kGpu + done; const size_t k = swap ? std::min<size_t>(n - done, swap - (at & (swap - 1))) : n; f(kCpu + (at ^ swap), done, k); done += k; }
    }
    void Put(u64 a, const void* p, size_t n) { Pages(a, n, [&](u64 at, size_t done, size_t k) { mem->Write(at, static_cast<const u8*>(p) + done, k); }); }
    void Get(u64 a, void* p, size_t n) { Pages(a, n, [&](u64 at, size_t done, size_t k) { mem->Read(at, static_cast<u8*>(p) + done, k, Access::Read); }); }
    u8* Model(u64 a) { return &model[a - kGpu]; }
    void Inc(u32 sub, u32 method, std::initializer_list<u32> d) {
        std::vector<u32> w{(1u << 29) | (u32(d.size()) << 16) | (sub << 13) | (method / 4)};
        w.insert(w.end(), d);
        Put(pb, w.data(), w.size() * 4);
        pb += w.size() * 4;
    }
    u64 Thing(const void* p, size_t n) { // descriptions, each in a place of its own until all is submitted
        const u64 a = things;
        Put(a, p, n);
        things += (n + 255) & ~u64{255};
        return a;
    }
    bool Submit(std::string& gap) {
        if (pb == pb_start) return true;
        GpfifoEntry e;
        e.raw = (pb_start & 0xFFFFFFFC) | (((pb_start >> 32) & 0xFF) << 32) | (((pb - pb_start) / 4) << 42);
        std::vector<GpfifoEntry> v{e};
        gap.clear();
        const bool ok = gpu.Submit(ch, v, false, gap) && gpu.Run(gap) && gap.empty();
        if (pb - kGpu > 0x80000) pb = kGpu;
        pb_start = pb;
        if (things - kThings > 0x80000) things = kThings;
        return ok;
    }
};

// Threads of 8 x 8 a group: the texel of texture 3 at the thread's place and an offset (c0[0..2]) goes to image 4 at another (c0[4..6]).
std::vector<u64> CopyProgram() {
    using namespace shader_asm;
    const auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return shader_programs::Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
    const auto s2r = [](u32 rd, u32 sr) { return shader_programs::Top(0xf0c8) | rd | (u64{sr} << 20) | (u64{7} << 16); };
    const auto ldc = [](u32 rd, u32 off) { return shader_programs::Ldc(rd, 0, off); };
    Asm a;
    a.Emit(s2r(0, 0x21)); a.Emit(s2r(1, 0x22)); a.Emit(s2r(2, 0x25)); a.Emit(s2r(3, 0x26)); a.Emit(s2r(6, 0x27));
    a.Emit(R(0x5c18, 0, 2, 0) | (u64{3} << 39)); a.Emit(R(0x5c18, 1, 3, 1) | (u64{3} << 39));
    for (u32 k = 0; k < 3; ++k) { a.Emit(ldc(7, k * 4)); a.Emit(R(0x5c10, 8 + k, k == 2 ? 6 : k, 7)); a.Emit(ldc(7, 16 + k * 4)); a.Emit(R(0x5c10, 12 + k, k == 2 ? 6 : k, 7)); }
    a.Emit((u64{0xdc38} << 48) | (u64{3} << 36) | (u64{0xF} << 31) | (u64{2} << 29) | (u64{0xFF} << 20) | (u64{8} << 8) | 16 | (u64{7} << 16)); // TLD.LZ 3D r16..r19
    a.Emit(SustP(16, 12, 5, HandleImm(4)));
    a.Exit();
    return a.Finish();
}

struct Box { u32 x = 0, y = 0, z = 0; };

} // namespace

int main(int argc, char** argv) {
    vk::Device::keep_more = 0;
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 40;
    const u32 first = argc > 2 ? static_cast<u32>(std::strtoul(argv[2], nullptr, 0)) : 1;
    const int steps = argc > 3 ? std::atoi(argv[3]) : 60;
    const bool look_each = std::getenv("NEXUS_COHERENCE_LOOK") != nullptr;
    const char* const only = std::getenv("NEXUS_COHERENCE_OPS");
    const bool say = std::getenv("NEXUS_COHERENCE_SAY") != nullptr;
    std::string why;
    auto dev = vk::Device::Create({}, why);
    if (!dev) { std::printf("skipped: no Vulkan device (%s)\n", why.c_str()); return 77; }
    int bad_rounds = 0;
    u64 done[12] = {}, moves = 0, drawn = 0;
    const auto program = CopyProgram();
    for (int round = 0; round < rounds; ++round) {
        const u32 seed = first + static_cast<u32>(round);
        std::mt19937 rng(seed);
        const auto below = [&](u32 n) { return static_cast<u32>(rng() % n); };
        vk::VulkanRenderer renderer(*dev);
        const u64 swaps[4] = {0, 0, 0x1000, 0x10000};
        Rig r(&renderer, swaps[below(4)]);
        std::string gap;
        // pictures: some over the same memory
        std::vector<Picture> pics;
        const u32 aliased = below(4);
        for (u32 k = 0; k < 7; ++k) {
            Picture p;
            p.bpp = below(3) ? 4 : 8;
            p.w = 8 * (1 + below(8)); p.h = 8 * (1 + below(6)); p.d = below(3) ? 1 + below(12) : 1;
            u32 bh = below(5);
            while (bh && (8u << (bh - 1)) >= p.h) --bh; // (as textures have them)
            p.bl = BlockLinear{p.w * p.bpp, p.h, p.d, bh, p.d > 1 ? below(5) : 0};
            const u64 slot = kPictures + u64{k} * 0x60000;
            p.at = k && below(4) < aliased ? pics[below(k)].at + (below(2) ? 0 : u64{below(64)} * 0x200) : slot + u64{below(16)} * (below(2) ? 0x200 : 0x1000);
            // (two of exactly the same memory are taken for one picture: what is beside the rows of one is not kept for the other. SurfaceCache::Supersede)
            if (std::any_of(pics.begin(), pics.end(), [&](const Picture& q) { return q.at == p.at && q.bl.used() == p.bl.used(); })) p.at = slot;
            pics.push_back(p);
        }
        // and textures with smaller levels: each level is a picture of its own to who writes it, and one level of the texture to who reads it
        for (u32 k = 0; k < below(3); ++k) {
            const u32 bpp = below(3) ? 4 : 8, levels = 2 + below(3), size = 8u << (levels - 1), w = size * (1 + below(64 / size)), h = size * (1 + below(64 / size)), d = below(3) ? 1 : 1 + below(8);
            u32 bh = below(5), bd = d > 1 ? below(4) : 0;
            while (bh && (8u << (bh - 1)) >= h) --bh;
            while (bd && (1u << (bd - 1)) >= d) --bd;
            const u64 at = kPictures + 0x2A0000 + u64{k} * 0x30000 + below(8) * 0x200;
            auto tic = tic_tsc::BlockLinear(bpp == 4 ? 0x08 : 0x03, 2, at, w, h, 2, bh, levels - 1, d);
            tic.Set(104, 102, bd);
            TextureLayout l;
            if (std::string e; !LayoutTexture(DecodeTic(tic.w), TextureComponents(bpp == 4 ? 0x08 : 0x03), l, e) || l.total_bytes > 0x2F000) continue;
            for (u32 i = 0; i < l.levels; ++i) {
                Picture p;
                p.bpp = bpp;
                p.w = l.level[i].width; p.h = l.level[i].height; p.d = l.level[i].depth;
                p.bl = l.level[i].bl;
                p.at = at + l.level[i].offset;
                p.part = true;
                p.tic = tic;
                p.tic.Set(227, 224, i).Set(231, 228, i);
                pics.push_back(p);
            }
        }
        r.Put(kCode, program.data(), program.size() * 8);
        const auto smp = tic_tsc::Sampler(1, 1, 1);
        r.Put(kTscPool, smp.w, 32);
        for (u32 k = 0; k < pics.size(); ++k) {
            const Picture& p = pics[k];
            auto t = tic_tsc::BlockLinear(p.bpp == 4 ? 0x08 : 0x03, 2, p.at, p.w, p.h, 2, p.bl.block_height_log2, 0, p.d);
            t.Set(104, 102, p.bl.block_depth_log2);
            r.Put(kTicPool + (k + 24) * 32, t.w, 32);
            r.Put(kTicPool + k * 32, p.part ? p.tic.w : t.w, 32);
        }
        r.Inc(1, 0x1608, {u32(kCode >> 32), u32(kCode)});
        r.Inc(1, 0x2608, {2});
        r.Inc(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 63});
        r.Inc(1, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 15});
        { // something in all of it
            std::vector<u32> all(kPictureBytes / 4);
            for (u32& w : all) w = rng();
            r.Put(kPictures, all.data(), kPictureBytes);
            std::memcpy(r.Model(kPictures), all.data(), kPictureBytes);
        }
        std::string what, fault;
        const auto look = [&](const char* when) { // all of memory against the model
            std::vector<u8> now(kPictureBytes);
            r.Get(kPictures, now.data(), now.size());
            if (!std::memcmp(now.data(), r.Model(kPictures), now.size())) return true;
            u64 n = 0, at = 0;
            for (u64 k = 0; k < now.size(); ++k) if (now[k] != r.Model(kPictures)[k]) { if (!n++) at = k; }
            char b[200];
            std::snprintf(b, sizeof b, "%s: %llu bytes differ, the first at +%llx", when, (unsigned long long)n, (unsigned long long)at);
            fault = b;
            for (const u8* q : {static_cast<const u8*>(now.data() + at), static_cast<const u8*>(r.Model(kPictures + at))}) { fault += q == now.data() + at ? " there " : " wanted "; for (u32 k = 0; k < 16; ++k) { std::snprintf(b, sizeof b, "%02x", q[k]); fault += b; } }
            if (say) for (u64 k = at & ~u64{3}, m = 0; k + 4 <= now.size() && m < 12; k += 4) if (std::memcmp(&now[k], r.Model(kPictures + k), 4)) { // where in the pictures the first texels that are there come from
                ++m;
                std::printf("  +%llx", (unsigned long long)k);
                for (u32 i = 0; i < pics.size(); ++i) { const Picture& p = pics[i]; for (u32 z = 0; z < p.d; ++z) for (u32 y = 0; y < p.h; ++y) for (u32 x = 0; x < p.w; ++x) { const u64 o = p.at + p.bl.Offset(x * p.bpp, y, z);
                    if (o == kPictures + k) std::printf(" is %u (%u,%u,%u)", i, x, y, z); if (!std::memcmp(r.Model(o), &now[k], 4)) std::printf(" has %u (%u,%u,%u)", i, x, y, z); } }
                std::printf("\n");
            }
            for (u32 k = 0; k < pics.size(); ++k) if (kPictures + at >= pics[k].at && kPictures + at < pics[k].at + pics[k].bl.used()) fault += ", in picture " + std::to_string(k);
            return false;
        };
        const auto both = [&](const Picture& p, const Box& at, const u8* texels, u32 w, u32 h, u32 d) { // into the model
            for (u32 z = 0; z < d; ++z) for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x)
                std::memcpy(r.Model(p.at + p.bl.Offset((at.x + x) * p.bpp, at.y + y, at.z + z)), texels + (u64{z} * h * w + u64{y} * w + x) * p.bpp, p.bpp);
        };
        const auto of = [&](const Picture& p, const Box& at, u32 w, u32 h, u32 d) {
            std::vector<u8> t(u64{w} * h * d * p.bpp);
            for (u32 z = 0; z < d; ++z) for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x)
                std::memcpy(&t[(u64{z} * h * w + u64{y} * w + x) * p.bpp], r.Model(p.at + p.bl.Offset((at.x + x) * p.bpp, at.y + y, at.z + z)), p.bpp);
            return t;
        };
        const auto apart = [](const Picture& a, const Picture& b) { return a.at + a.bl.used() <= b.at || b.at + b.bl.used() <= a.at; };
        const auto wait = [&] { return r.Submit(gap) && dev->Flush(gap); };
        char line[240];
        for (int step = 0; step < steps && fault.empty(); ++step) {
            const u32 op = below(10);
            const u32 ia = below(static_cast<u32>(pics.size())), ib = below(static_cast<u32>(pics.size()));
            const Picture &a = pics[ia], &b = pics[ib];
            line[0] = 0;
            if (only && !std::strchr(only, "0122226689"[op])) continue;
            if (op == 0) { // the processor writes
                const u64 at = a.at + below(static_cast<u32>(a.bl.used())) / 4 * 4;
                const u32 n = below(3) ? 4 + 4 * below(64) : 4 + 4 * below(8192);
                std::vector<u32> v(n / 4);
                for (u32& w : v) w = rng();
                if (at + n > kPictures + kPictureBytes) continue;
                if (!wait()) { fault = gap; break; }
                r.Put(at, v.data(), n);
                std::memcpy(r.Model(at), v.data(), n);
                std::snprintf(line, sizeof line, "the processor writes %u bytes at +%llx", n, (unsigned long long)(at - kPictures));
            } else if (op == 1) { // and reads
                const u64 at = a.at + below(static_cast<u32>(a.bl.used()));
                const u64 n = std::min<u64>(1 + below(20000), kPictures + kPictureBytes - at);
                std::vector<u8> v(n);
                if (below(2) ? !wait() : !r.Submit(gap)) { fault = gap; break; } // (what is still to be written is waited for by who reads)
                r.Get(at, v.data(), n);
                std::snprintf(line, sizeof line, "the processor reads %llu bytes at +%llx", (unsigned long long)n, (unsigned long long)(at - kPictures));
                if (std::memcmp(v.data(), r.Model(at), n)) look("what the processor read");
            } else if (op <= 5) { // a program: a box of a texture to a box of an image
                if (a.bpp != b.bpp || !apart(a, b)) continue;
                const bool whole = below(3) == 0;
                u32 w = std::min(a.w, b.w), h = std::min(a.h, b.h), d = std::min(a.d, b.d);
                Box from, to;
                if (!whole) {
                    w = 8 * (1 + below(w / 8)); h = 8 * (1 + below(h / 8)); d = 1 + below(d);
                    from = {below(a.w - w + 1), below(a.h - h + 1), below(a.d - d + 1)};
                    to = {below(b.w - w + 1), below(b.h - h + 1), below(b.d - d + 1)};
                }
                const u32 handles[5] = {0, 0, 0, ia, ib + 24};
                const u32 offsets[8] = {from.x, from.y, from.z, 0, to.x, to.y, to.z, 0};
                const u64 cb2 = r.Thing(handles, sizeof handles), cb0 = r.Thing(offsets, sizeof offsets);
                u32 qmd[64] = {};
                const auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 k = lo; k <= hi; ++k) { const u32 bit = (v >> (k - lo)) & 1u; qmd[k / 32] = (qmd[k / 32] & ~(1u << (k % 32))) | (bit << (k % 32)); } };
                set(583, 580, 1); set(579, 576, 7); set(287, 256, 0);
                set(415, 384, w / 8); set(431, 416, h / 8); set(447, 432, d); set(607, 592, 8); set(623, 608, 8); set(639, 624, 1);
                set(640, 640, 1); set(959, 928, u32(cb0)); set(967, 960, u32(cb0 >> 32)); set(991, 975, 0x100);
                set(642, 642, 1); set(959 + 128, 928 + 128, u32(cb2)); set(967 + 128, 960 + 128, u32(cb2 >> 32)); set(991 + 128, 975 + 128, 0x100);
                const u64 q = r.Thing(qmd, sizeof qmd);
                r.Inc(1, 0x02B4, {u32(q >> 8)});
                r.Inc(1, 0x02BC, {3});
                both(b, to, of(a, from, w, h, d).data(), w, h, d);
                std::snprintf(line, sizeof line, "a program: %u (%u,%u,%u) -> %u (%u,%u,%u), %u x %u x %u", ia, from.x, from.y, from.z, ib, to.x, to.y, to.z, w, h, d);
            } else if (op <= 7) { // a clear of a rectangle of a slice
                const u32 z = below(a.d), form = below(3); // all of the volume as a target; one slice by its address, or by its number
                u64 at = a.at;
                if (form == 1 && a.d > 1) at += a.bl.Offset(0, 0, z);
                const bool by_address = form == 1 && a.d > 1;
                const u32 x0 = below(2) ? 0 : below(a.w), y0 = below(2) ? 0 : below(a.h), x1 = below(2) ? a.w : x0 + 1 + below(a.w - x0), y1 = below(2) ? a.h : y0 + 1 + below(a.h - y0);
                const float c[4] = {static_cast<float>(below(2)), static_cast<float>(below(2)), static_cast<float>(below(2)), static_cast<float>(below(2))};
                const auto bits = [](float f) { u32 v; std::memcpy(&v, &f, 4); return v; };
                r.Inc(0, 0x121C, {1});
                r.Inc(0, 0x0800, {u32(at >> 32), u32(at), a.w, a.h, a.bpp == 4 ? 0xD5u : 0xC6u, a.bl.block_height_log2 << 4 | a.bl.block_depth_log2 << 8 | (a.d > 1 && !by_address ? 1u << 16 : 0), by_address ? 1 : a.d, 0,
                                  form == 2 ? z : 0});
                r.Inc(0, 0x0FF4, {a.w << 16, a.h << 16});
                r.Inc(0, 0x0D80, {bits(c[0]), bits(c[1]), bits(c[2]), bits(c[3])});
                r.Inc(0, 0x0E00, {1, x0 | x1 << 16, y0 | y1 << 16});
                r.Inc(0, 0x10F8, {0x100});
                r.Inc(0, 0x19D0, {0x3Cu | (by_address || form == 2 ? 0 : z) << 10});
                std::vector<u8> t(u64{x1 - x0} * (y1 - y0) * a.bpp);
                for (size_t k = 0; k < t.size(); ++k) t[k] = c[k / (a.bpp / 4) % 4] != 0 ? 0xFF : 0;
                both(a, {x0, y0, z}, t.data(), x1 - x0, y1 - y0, 1);
                std::snprintf(line, sizeof line, "a clear of %u, slice %u (%s): %u..%u, %u..%u", ia, z, by_address ? "by its address" : form == 2 ? "by its number" : "of all", x0, x1, y0, y1);
            } else if (op == 8) { // the copy engine
                if (!apart(a, b)) continue;
                const u32 bytes = 1 + below(std::min(a.w * a.bpp, b.w * b.bpp)) , row = below(3) ? std::max(8u, bytes / 8 * 8) : bytes, rows = 1 + below(std::min(a.h, b.h));
                const u32 unit = below(3) ? 8 : 1;
                const auto off = [&](u32 room, u32 step) { return below(2) ? 0 : below(room + 1) / step * step; };
                const Box from{off(a.w * a.bpp - row, unit), below(a.h - rows + 1), below(a.d)}, to{off(b.w * b.bpp - row, unit), below(b.h - rows + 1), below(b.d)};
                r.Inc(4, 0x0400, {u32(a.at >> 32), u32(a.at), u32(b.at >> 32), u32(b.at), a.w * a.bpp, b.w * b.bpp, row, rows});
                r.Inc(4, 0x070C, {b.bl.block_height_log2 << 4 | b.bl.block_depth_log2 << 8 | 1u << 12, b.w * b.bpp, b.h, b.d, to.z, to.y << 16 | to.x});
                r.Inc(4, 0x0728, {a.bl.block_height_log2 << 4 | a.bl.block_depth_log2 << 8 | 1u << 12, a.w * a.bpp, a.h, a.d, from.z, from.y << 16 | from.x});
                const u32 as_rows = below(4); // 1: the source is in rows, 2: the destination, 3: both
                const auto from_at = [&](u32 x, u32 y) { return as_rows & 1 ? u64{y} * (a.w * a.bpp) + x : a.bl.Offset(from.x + x, from.y + y, from.z); };
                const auto to_at = [&](u32 x, u32 y) { return as_rows & 2 ? u64{y} * (b.w * b.bpp) + x : b.bl.Offset(to.x + x, to.y + y, to.z); };
                r.Inc(4, 0x0300, {2u | 1u << 2 | 1u << 9 | (as_rows & 1) << 7 | (as_rows >> 1) << 8});
                std::vector<u8> t(u64{row} * rows);
                for (u32 y = 0; y < rows; ++y) for (u32 x = 0; x < row; ++x) t[u64{y} * row + x] = *r.Model(a.at + from_at(x, y));
                for (u32 y = 0; y < rows; ++y) for (u32 x = 0; x < row; ++x) *r.Model(b.at + to_at(x, y)) = t[u64{y} * row + x];
                std::snprintf(line, sizeof line, "a copy: %u (%u,%u,%u) -> %u (%u,%u,%u), %u bytes x %u, rows %u", ia, from.x, from.y, from.z, ib, to.x, to.y, to.z, row, rows, as_rows);
            } else if (op == 9 && below(2)) { // the 2D engine, as large as it is
                if (a.bpp != b.bpp || a.bl.block_depth_log2 || b.bl.block_depth_log2 || !apart(a, b)) continue;
                const u32 w = 1 + below(std::min(a.w, b.w)), h = 1 + below(std::min(a.h, b.h));
                const Box from{below(a.w - w + 1), below(a.h - h + 1), 0}, to{below(b.w - w + 1), below(b.h - h + 1), 0};
                const u32 format = a.bpp == 4 ? 0xD5 : 0xC6;
                r.Inc(3, 0x200, {format, 0, b.bl.block_height_log2 << 4, 1, 0, 0, b.w, b.h, u32(b.at >> 32), u32(b.at)});
                r.Inc(3, 0x230, {format, 0, a.bl.block_height_log2 << 4, 1});
                r.Inc(3, 0x244, {0, a.w, a.h, u32(a.at >> 32), u32(a.at)});
                r.Inc(3, 0x290, {0}); r.Inc(3, 0x2AC, {3}); r.Inc(3, 0x88C, {1});
                r.Inc(3, 0x8B0, {to.x, to.y, w, h, 0, 1, 0, 1, 1u << 31, from.x, 1u << 31});
                r.Inc(3, 0x8DC, {from.y});
                both(b, to, of(a, from, w, h, 1).data(), w, h, 1);
                std::snprintf(line, sizeof line, "a blit: %u (%u,%u) -> %u (%u,%u), %u x %u", ia, from.x, from.y, ib, to.x, to.y, w, h);
            } else if (op == 9 && below(3) == 0) { // texels that come with the commands
                const bool pitch = below(3) == 0;
                const u32 unit = below(3) ? 4 : 1, row = std::max(unit, (1 + below(std::min(a.w * a.bpp, 128u))) / unit * unit), rows = 1 + below(std::min(a.h, 24u));
                const Box to{below(a.w * a.bpp - row + 1) / unit * unit, below(a.h - rows + 1), below(a.d)};
                std::vector<u32> v((row * rows + 3) / 4);
                for (u32& w : v) w = rng();
                const u32 apart_by = pitch ? row + below(3) * 4 : 0;
                if (pitch && u64{apart_by} * rows + row > a.bl.used()) continue;
                r.Inc(4, 0x000, {0xA140});
                r.Inc(4, 0x0180, {row, rows, u32(a.at >> 32), u32(a.at), apart_by, a.bl.block_height_log2 << 4 | a.bl.block_depth_log2 << 8, a.w * a.bpp, a.h, a.d, to.z, to.x, to.y});
                r.Inc(4, 0x01B0, {pitch ? 1u : 0u});
                for (size_t k = 0; k < v.size(); ++k) r.Inc(4, 0x01B4, {v[k]});
                r.Inc(4, 0x000, {0xB0B5});
                const u8* const bytes = reinterpret_cast<const u8*>(v.data());
                for (u32 y = 0; y < rows; ++y) for (u32 x = 0; x < row; ++x) *r.Model(a.at + (pitch ? u64{y} * apart_by + x : a.bl.Offset(to.x + x, to.y + y, to.z))) = bytes[y * row + x];
                std::snprintf(line, sizeof line, "with the commands: %u (%u,%u,%u), %u bytes x %u%s", ia, to.x, to.y, to.z, row, rows, pitch ? ", in rows" : "");
            } else if (below(4) == 0) { // the copy engine, a run of elements of constants: a buffer that is cleared
                const u32 comp = below(3) == 0 ? 2 : 4, times = comp == 2 ? 2 : 1 + below(2), word = below(2) ? below(0xFFFFFF) * 3 : 0;
                const u32 value = comp == 2 ? (word & 0xFFFF) * 0x10001u : word, n = (4 + below(static_cast<u32>(a.bl.used()) - 4)) / (comp * times) * (comp * times);
                if (!n) continue;
                r.Inc(4, 0x0400, {0, 0, u32(a.at >> 32), u32(a.at), 0, 0, n / (comp * times), 1});
                r.Inc(4, 0x0700, {value, value, 4u | (times > 1 ? 5u : 6u) << 4 | (comp - 1) << 16 | (times - 1) << 24});
                r.Inc(4, 0x0300, {2u | 1u << 2 | 1u << 7 | 1u << 8 | 1u << 10});
                for (u32 k = 0; k < n; k += 4) std::memcpy(r.Model(a.at + k), &value, 4);
                std::snprintf(line, sizeof line, "cleared: %u, %u bytes of %08x", ia, n, value);
            } else { // the copy engine, a run of bytes
                const u64 n = 4 + below(static_cast<u32>(std::min(a.bl.used(), b.bl.used()) - 4)) / 4 * 4;
                if (!apart(a, b)) continue;
                const u32 kinds = n >= 1024 ? below(4) : 0; // 1: the source is memory of a block-linear kind, 2: the destination, 3: both
                const u64 m = kinds == 1 || kinds == 2 ? n / 512 * 512 : n, sa = kinds & 1 ? a.at - kGpu + kAsBlocks : a.at, da = kinds & 2 ? b.at - kGpu + kAsBlocks : b.at;
                r.Inc(4, 0x0400, {u32(sa >> 32), u32(sa), u32(da >> 32), u32(da), 0, 0, u32(m), 1});
                r.Inc(4, 0x0300, {2u | 1u << 2 | 1u << 7 | 1u << 8});
                if (m == n && (kinds == 0 || kinds == 3)) std::memcpy(r.Model(b.at), r.Model(a.at), n);
                else {
                    std::vector<u8> t(m);
                    const auto at = [](u64 k, bool blocks) { return blocks ? (k & ~u64{511}) + GobOffset(k & 63, k >> 6 & 7) : k; };
                    for (u64 k = 0; k < m; ++k) t[k] = *r.Model(a.at + at(k, kinds == 1));
                    for (u64 k = 0; k < m; ++k) *r.Model(b.at + at(k, kinds == 2)) = t[k];
                }
                std::snprintf(line, sizeof line, "a run: %u -> %u, %llu bytes", ia, ib, (unsigned long long)n);
            }
            ++done[op];
            if (say) { std::printf("%4d %s\n", step, line); std::fflush(stdout); }
            what = line;
            if (look_each && fault.empty()) { if (!wait()) fault = "not done: " + gap; else look("looked at"); }
            if (fault.empty() && below(3) == 0 && !r.Submit(gap)) fault = "not done: " + gap;
        }
        moves += renderer.rect_moves();
        drawn += renderer.rect_copies();
        if (fault.empty() && !wait()) fault = "not done: " + gap;
        if (fault.empty()) look("at the end");
        if (!fault.empty()) {
            ++bad_rounds;
            std::printf("FAIL seed %u: %s (last: %s)\n", seed, fault.c_str(), what.c_str());
            for (u32 k = 0; k < pics.size() && say; ++k) std::printf("  picture %u: +%llx, %u x %u x %u of %u bytes, blocks %u, %u; %llu bytes\n", k, (unsigned long long)(pics[k].at - kPictures), pics[k].w, pics[k].h, pics[k].d, pics[k].bpp, pics[k].bl.block_height_log2, pics[k].bl.block_depth_log2, (unsigned long long)pics[k].bl.used());
            if (say) break;
        }
    }
    std::printf("coherence: %d rounds, %d wrong; by the processor %llu, read %llu, programs %llu, clears %llu, copies %llu, runs %llu; on the card %llu and %llu\n", rounds, bad_rounds, (unsigned long long)done[0], (unsigned long long)done[1],
                (unsigned long long)(done[2] + done[3] + done[4] + done[5]), (unsigned long long)(done[6] + done[7]), (unsigned long long)done[8], (unsigned long long)done[9], (unsigned long long)drawn, (unsigned long long)moves);
    return bad_rounds != 0;
}
