// SPDX-License-Identifier: GPL-3.0-or-later
// A frame like a simple game's, drawn through the 3D engine and the Vulkan renderer, timed: a clear
// of a 1280x720 colour target and its depth target, `draws` small textured triangles (16 textures,
// each draw with its own vertices and constants), one full-screen triangle that samples the first
// target into a second one, and the CPU's read of the picture (as vi does for the window).
// gpu_bench [frames] [draws] [cpu-read 0|1] [program KiB] [new textures a frame, for a game that streams] [launches a frame] [signals a frame]
// (the last: the programs index a constant buffer of 64 KiB, constants are written between the draws, and compute programs store into memory): programs of games have some kilobytes, these fill up with NOPs. With lavapipe the times say what NEXUS and a software
// rasteriser cost on this processor, nothing about a GPU. Original NEXUS code.
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall TlsAlloc(void); // (windows.h has names of its own for ours)
#endif

#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/vk/renderer.h"
#include "memory/address_space.h"
#include "shader_asm.h"
#include "shader_programs.h"
#include "tic_tsc.h"

using namespace nexus;
using namespace nexus::gpu;

namespace {
constexpr u64 kCpu = 0x10000000, kSize = 64ull << 20, kGpu = 0x100000000;
constexpr u64 kPush = kGpu, kPrograms = kGpu + 0x400000, kVerts = kGpu + 0x410000, kCbuf = kGpu + 0x600000, kTic = kGpu + 0x700000, kTsc = kGpu + 0x708000;
constexpr u64 kTextures = kGpu + 0x800000, kColour = kGpu + 0x1000000, kDepth = kGpu + 0x1800000, kScreen = kGpu + 0x2000000;
constexpr u32 kW = 1280, kH = 720, kTex = 256, kBh = 4;
u32 Fb(float f) { return std::bit_cast<u32>(f); }

struct Bench {
    std::shared_ptr<mem::AddressSpace> mem = std::make_shared<mem::AddressSpace>(36);
    Gpu gpu;
    Channel ch;
    std::vector<u32> words;
    u32 program_kib = 0;
    Bench(Renderer* r) {
        mem->MapNew(kCpu, kSize, mem::PermRW);
        auto as = std::make_shared<AddressSpace>();
        as->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as->Reserve(kSize, 0x20000, 0, true, kGpu);
        as->Map(mem, kCpu, kSize, 0x20000, 0, true, kGpu);
        ch.address_space = as;
        ch.classes = {0xB197, 0xB1C0};
        gpu.AddChannel(&ch);
        gpu.clock_ns = [] { return u64{1}; };
        gpu.renderer = r;
        Inc(0, {0xB197});
    }
    void Inc(u32 method, std::initializer_list<u32> d) { words.push_back((1u << 29) | (u32(d.size()) << 16) | (method / 4)); words.insert(words.end(), d); }
    void Put(u64 a, const void* p, size_t n) { mem->Write(kCpu + (a - kGpu), p, n); }
    bool Submit(std::string& gap) {
        Put(kPush, words.data(), words.size() * 4);
        GpfifoEntry e;
        e.raw = (kPush & 0xFFFFFFFC) | (((kPush >> 32) & 0xFF) << 32) | (u64{words.size()} << 42);
        words.clear();
        gap.clear();
        return gpu.Submit(ch, {e}, false, gap) && gpu.Run(gap) && gap.empty();
    }
    void Target(u64 a) { Inc(0x121C, {1}); Inc(0x0800, {u32(a >> 32), u32(a), kW, kH, 0xD5, kBh << 4}); }
    void Handles(u32 i) { words.push_back(1u << 29 | 16u << 16 | 0x238C / 4); words.push_back(0x80); for (u32 k = 0; k < 15; ++k) words.push_back(32 + (i / 4 * 5 + k * 3) % kMany); }
    void Vertices(u64 a, u32 n) { Inc(0x1C04, {u32(a >> 32), u32(a)}); Inc(0x1F00, {u32((a + n - 1) >> 32), u32(a + n - 1)}); }
    void Handle(u32 tic) { Inc(0x238C, {0x0C, tic | (0u << 20)}); } // LOAD_CONSTANT_BUFFER: the handle at c[2][0xC]
    void IncSub(u32 sub, u32 method, std::initializer_list<u32> d) { words.push_back((1u << 29) | (u32(d.size()) << 16) | sub << 13 | (method / 4)); words.insert(words.end(), d); }
    u32 launches = 0;
    static constexpr u64 kQmd = kGpu + 0x620000, kStore = kGpu + 0x640000, kBig = kGpu + 0x660000;
    void SetupLaunches() { // [c0[0]] = 0x0D15, 16 times 4 bytes further on
        using shader_programs::Ldc;
        using shader_programs::Top;
        shader_asm::Asm a;
        a.Emit(Ldc(4, 0, 0)); a.Emit(Ldc(5, 0, 4));
        a.Emit(Top(0x1c00) | 9 | (u64{0xFF} << 8) | (u64{0x0D15} << 20) | (u64{7} << 16));
        for (u32 k = 0; k < 16; ++k) a.Emit(Top(0xeedc) | 9 | (u64{4} << 8) | (u64{4 * k} << 20) | (u64{7} << 16) | (u64{1} << 45));
        a.Exit();
        const auto w = a.Finish();
        Put(kPrograms + 0xE000, w.data(), w.size() * 8);
        for (u32 n = 0; n < launches; ++n) {
            const u64 to[2] = {kStore + n * 0x100, 0x100};
            Put(kQmd + 0x10000 + n * 0x100, to, 16);
            u32 q[64] = {};
            const auto set = [&q](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; q[b / 32] = (q[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            const u64 c = kQmd + 0x10000 + n * 0x100;
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0xE000);
            set(415, 384, 1); set(431, 416, 1); set(447, 432, 1); set(607, 592, 8); set(623, 608, 8); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(c)); set(967, 960, u32(c >> 32)); set(991, 975, 0x100);
            Put(kQmd + n * 0x100, q, sizeof q);
        }
        IncSub(1, 0x000, {0xB1C0});
        IncSub(1, 0x1608, {u32(kPrograms >> 32), u32(kPrograms)});
        Inc(0x2380, {0x10000, u32(kBig >> 32), u32(kBig)}); // 64 KiB at slot 3 of the pixel program
        Inc(0x2410 + 4 * 32, {1u | (3u << 4)});
        Inc(0x2380, {0x100, u32(kCbuf >> 32), u32(kCbuf)});
    }
    u32 sampled = std::getenv("NEXUS_BENCH_SAMPLED") ? static_cast<u32>(std::atoi(std::getenv("NEXUS_BENCH_SAMPLED"))) : 0; // so many of five textures are targets
    static constexpr u32 kMany = 600, kSmallTargets = 120;
    static constexpr u64 kSmall = kGpu + 0x2800000, kTargets = kGpu + 0x3000000;
    void SetupMany() { // as many textures and targets as a big game has
        std::vector<u32> t(64 * 64);
        for (u32 k = 0; k < kMany; ++k) {
            for (u32 x = 0; x < t.size(); ++x) t[x] = 0xFF000000u | (x * (k + 1));
            Put(kSmall + k * 0x4000, t.data(), t.size() * 4);
            const bool target = sampled && k % 5 < sampled; // a target that is drawn to in each frame, as shadows and a scene's buffers are
            Put(kTic + (32 + k) * 32, tic_tsc::BlockLinear(0x08, 2, target ? kTargets + k % kSmallTargets * 0x10000 : kSmall + k * 0x4000, 64, 64, 1, 2).w, 32);
        }
        Inc(0x1574, {u32(kTic >> 32), u32(kTic), 32 + kMany});
    }
    void ManyTargets() {
        Inc(0x0D80, {Fb(0.1f), Fb(0.2f), Fb(0.3f), Fb(1), Fb(1)}); Inc(0x0DA0, {0}); Inc(0x10F8, {0});
        for (u32 k = 0; k < kSmallTargets; ++k) { const u64 a = kTargets + k * 0x10000; Inc(0x121C, {1}); Inc(0x0800, {u32(a >> 32), u32(a), 64, 64, 0xD5, 2 << 4}); Inc(0x19D0, {0x3C}); }
    }
    void Launch(u32 n) { IncSub(1, 0x02B4, {u32((kQmd + n * 0x100) >> 8)}); IncSub(1, 0x02BC, {3}); }
    void Draw() { Inc(0x1618, {4}); Inc(0xD74, {0, 3}); Inc(0x1614, {0}); }
    void Setup() {
        auto vs = shader_programs::Vertex(), ps = shader_programs::PixelWithTexture(launches != 0, launches ? 15 : 0);
        for (auto* p : {&vs, &ps}) {
            std::vector<u64> fill; // after the header: a scheduling word and three instructions
            for (u32 k = 0; k < program_kib * 32; ++k) fill.insert(fill.end(), {0, 0x50b0000000070f00ull, 0x50b0000000070f00ull, 0x50b0000000070f00ull});
            const u8* const b = reinterpret_cast<const u8*>(fill.data());
            p->insert(p->begin() + 0x50, b, b + fill.size() * 8);
        }
        Put(kPrograms, vs.data(), vs.size());
        Put(kPrograms + 0x8000, ps.data(), ps.size());
        Inc(0x1608, {u32(kPrograms >> 32), u32(kPrograms)});
        Inc(0x2000 + 64, {1u | (1u << 4)}); Inc(0x2004 + 64, {0}); Inc(0x2010 + 64, {0});
        Inc(0x2000 + 5 * 64, {1u | (5u << 4)}); Inc(0x2004 + 5 * 64, {0x8000}); Inc(0x2010 + 5 * 64, {4});
        Inc(0x2380, {0x100, u32(kCbuf >> 32), u32(kCbuf)});
        Inc(0x2410 + 4 * 32, {1u | (2u << 4)});
        Inc(0x2608, {2});
        Inc(0x1574, {u32(kTic >> 32), u32(kTic), 31});
        Inc(0x155C, {u32(kTsc >> 32), u32(kTsc), 15});
        const u32 f32x4 = (1u << 21) | (7u << 27);
        Inc(0x1160, {f32x4, (16u << 7) | f32x4});
        Inc(0x1C00, {32u | (1u << 12)});
        Inc(0x037C, {1}); Inc(0x192C, {1}); Inc(0x193C, {1}); Inc(0x0D7C, {1});
        Inc(0x0A00, {Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(1.0f), Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(0.0f)});
        Inc(0x0FF4, {kW << 16, kH << 16});
        Inc(0x1A00, {0x1111});
        Inc(0x0FE0, {u32(kDepth >> 32), u32(kDepth), 0x16, kBh << 4});
        Inc(0x1228, {kW, kH, 1});
        Inc(0x130C, {0x201}); // SET_DEPTH_FUNC: less
        const auto tsc = tic_tsc::Sampler(2, 2, 1);
        Put(kTsc, tsc.w, 32);
        const BlockLinear bl{kTex * 4, kTex, 1, kBh, 0};
        std::vector<u8> t(bl.size());
        for (u32 k = 0; k < 16; ++k) {
            for (u32 y = 0; y < kTex; ++y)
                for (u32 x = 0; x < kTex; ++x) { const u32 v = 0xFF000000u | (x ^ y) * (0x010101u + k * 7919u); std::memcpy(&t[bl.Offset(x * 4, y)], &v, 4); }
            Put(kTextures + k * 0x40000, t.data(), t.size());
            Put(kTic + k * 32, tic_tsc::BlockLinear(0x08, 2, kTextures + k * 0x40000, kTex, kTex, 1, kBh).w, 32);
        }
        Put(kTic + 16 * 32, tic_tsc::BlockLinear(0x08, 2, kColour, kW, kH, 1, kBh).w, 32);
    }
    u32 streams = 0, streamed = 0;
    u32 signals = 0, signalled = 0;
    static constexpr u64 kSignal = kGpu + 0x630000;
    void Signal() { Inc(0x1B00, {u32(kSignal >> 32), u32(kSignal), ++signalled, 1u << 28}); } // SET_REPORT_SEMAPHORE_A..D: a word
    bool Await(std::string& gap) { // as a game waits for its own number
        for (u32 v = 0; gpu.Run(gap); std::this_thread::sleep_for(std::chrono::microseconds(50))) { mem->Read(kCpu + (kSignal - kGpu), &v, 4, Access::Read); if (v == signalled) return true; }
        return false;
    }
    void Frame(u32 frame, u32 draws) {
        for (u32 k = 0; k < streams; ++k) { // a texture is replaced by another one, somewhere else and of another size
            const u32 slot = streamed % 16, size = 64u << streamed * 7 % 3, place = streamed * 13 % 480;
            const BlockLinear bl{size * 4, size, 1, 2, 0};
            std::vector<u32> t(bl.size() / 4, 0xFF000000u | streamed * 2654435761u >> 8);
            Put(kTextures + 0x1C00000 + place * 0x10000 % 0x1800000, t.data(), t.size() * 4);
            Put(kTic + slot * 32, tic_tsc::BlockLinear(0x08, 2, kTextures + 0x1C00000 + place * 0x10000 % 0x1800000 + (streamed / 16 % 4) * 0x200, size, size, 1, 2).w, 32);
            ++streamed;
        }
        if (streams) Inc(0x1330, {0}); // INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI
        std::vector<float> v;
        auto vert = [&](float x, float y, float z, float u, float w) { v.insert(v.end(), {x, y, z, 1, u, w, 0, 0}); };
        for (u32 i = 0; i < draws; ++i) {
            const float x = ((i * 37 + frame) % 97) / 50.0f - 1.0f, y = ((i * 53) % 89) / 46.0f - 1.0f, z = ((i * 11) % 101) / 128.0f;
            vert(x, y, z, 0, 0); vert(x + 0.12f, y, z, 1, 0); vert(x, y + 0.2f, z, 0, 1);
        }
        vert(-1, -1, 0, 0, 0); vert(3, -1, 0, 2, 0); vert(-1, 3, 0, 0, 2);
        Put(kVerts, v.data(), v.size() * 4);
        if (launches) ManyTargets();
        Target(kColour);
        Inc(0x1538, {1}); Inc(0x12CC, {1}); Inc(0x12E8, {1});             // depth target, test and writes on
        Inc(0x0D80, {Fb(0.1f), Fb(0.2f), Fb(0.3f), Fb(1), Fb(1)}); Inc(0x0DA0, {0}); Inc(0x10F8, {0});
        Inc(0x19D0, {0x3F});
        for (u32 i = 0; i < draws; ++i) { Handle(launches ? 32 + (i * 7 + frame % 4) % kMany : i % 16); Vertices(kVerts + i * 96, 96); if (launches) { Inc(0x238C, {0x40, i, frame, i, i}); Handles(i + frame % 4); } Draw(); if (launches && i * launches / draws != (i + 1) * launches / draws) Launch(i * launches / draws); if (signals && i % std::max(draws / signals, 1u) == 0) Signal(); }
        Target(kScreen);
        Inc(0x1538, {0}); Inc(0x12CC, {0}); Inc(0x12E8, {0});
        Handle(16); Vertices(kVerts + u64{draws} * 96, 96); Draw();
        if (signals) Signal(); // (the one that is waited for: behind all of it, or the picture is read too early)
    }
};
} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    if (const char* n = std::getenv("NEXUS_TEST_SLOTS")) for (int k = std::atoi(n); k > 0; --k) TlsAlloc(); // (as in a process with many libraries)
#endif
    const u32 frames = argc > 1 ? std::atoi(argv[1]) : 30, draws = argc > 2 ? std::atoi(argv[2]) : 300;
    const bool read = argc <= 3 || std::atoi(argv[3]);
    if (draws > 4000) { std::printf("at most 4000 draws\n"); return 2; }
    std::string why, gap;
    auto dev = vk::Device::Create({}, why);
    if (!dev) { std::printf("skipped: no Vulkan device (%s)\n", why.c_str()); return 77; }
    vk::VulkanRenderer renderer(*dev);
    Bench b(&renderer);
    b.program_kib = argc > 4 ? std::min(std::atoi(argv[4]), 28) : 0;
    b.streams = argc > 5 ? std::atoi(argv[5]) : 0;
    b.launches = argc > 6 ? std::min(std::atoi(argv[6]), 128) : 0;
    b.signals = argc > 7 ? std::atoi(argv[7]) : 0; // semaphores released between the draws; the GPU's work on its own thread, the last one waited for
    if (b.signals) b.gpu.StartThread([](std::function<void()> f) { f(); }, nullptr);
    b.Setup();
    if (b.launches) { b.SetupLaunches(); b.SetupMany(); }
    std::vector<u8> screen(BlockLinear{kW * 4, kH, 1, kBh, 0}.size());
    using clock = std::chrono::steady_clock;
    clock::time_point t0;
    u64 sum = 0;
    for (u32 f = 0; f < frames + 3; ++f) {
        if (f == 3) t0 = clock::now(); // the first frames make the pipelines and images
        b.Frame(f, draws);
        if (!b.Submit(gap)) { std::printf("FAIL: %s\n", gap.c_str()); return 1; }
        if (b.signals && !b.Await(gap)) { std::printf("FAIL: %s\n", gap.c_str()); return 1; }
        if (read) b.mem->Read(kCpu + (kScreen - kGpu), screen.data(), screen.size(), Access::Read);
        sum = sum * 31 + screen[screen.size() / 2] + screen[12345 * 4];
    }
    const double ms = std::chrono::duration<double, std::milli>(clock::now() - t0).count() / frames;
    if (const char* out = std::getenv("GPU_BENCH_PPM")) { // the last picture, to look at
        const BlockLinear bl{kW * 4, kH, 1, kBh, 0};
        b.mem->Read(kCpu + (kScreen - kGpu), screen.data(), screen.size(), Access::Read);
        if (FILE* p = std::fopen(out, "wb")) {
            std::fprintf(p, "P6\n%u %u\n255\n", kW, kH);
            for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) std::fwrite(&screen[bl.Offset(x * 4, y)], 1, 3, p);
            std::fclose(p);
        }
    }
    if (b.streams)
        std::printf("streaming: %u textures; %zu kept, %.0f MiB of images in %zu allocations, the driver gave %.0f MiB\n", b.streamed, renderer.texture_cache().entries(), double(renderer.texture_cache().bytes()) / 1048576,
                    dev->image_memory().allocations(), double(dev->image_memory().reserved()) / 1048576);
    if (b.signals) { b.gpu.StopThread(); std::printf("%u signals a frame: %.1f batches, %.1f waits for the device a frame\n", b.signals, double(dev->batches()) / (frames + 3), double(dev->waits()) / (frames + 3)); }
    const auto s = renderer.surface_cache().stats();
    std::printf("%s: %u draws a frame, %.2f ms a frame (%.1f fps); per frame: %.1f write-backs, %.1f surface uploads; the device worked %.2f ms a frame; checksum %016llx\n", dev->caps().device_name.c_str(), draws + 1, ms, 1000 / ms,
                double(s.write_backs) / (frames + 3), double(s.uploads) / (frames + 3), double(dev->busy_ns()) / 1e6 / (frames + 3), (unsigned long long)sum);
    return 0;
}
