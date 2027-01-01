// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan renderer: draws sent through pushbuffers to the 3D engine, compiled by NEXUS's
// shader compiler and drawn by the Vulkan renderer into colour targets in guest GPU memory; the
// test reads the guest memory back and compares the pixels with what the draw must produce.
// Exits 77 (skipped) where there is no Vulkan device. In CI this runs on lavapipe, a software
// rasteriser: a pass there says nothing about GPU hardware.
#include <fstream>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <thread>
#include <vector>

#include "gpu/gpu.h"
#include "gpu/shader/ir_interp.h"
#include "memory/address_space.h"
#include "gpu/block_linear.h"
#include "gpu/vk/disk_cache.h"
#include "gpu/vk/formats.h"
#include "gpu/vk/renderer.h"
#include "gpu/vk/textures.h"
#include "gpu/texture.h"
#include "shader_programs.h"
#include "tic_tsc.h"

using namespace nexus;
using namespace nexus::gpu;

static int checks, failures;
// (with memory in single pages, NEXUS_TEST_SWAPPED, only what comes out is looked at, not the way there)
static bool Excused(const char* what) {
    static const bool swapped = std::getenv("NEXUS_TEST_SWAPPED") != nullptr;
    if (swapped) for (const char* s : {"on the device", "the device\"", "waits", "read in place", "sparse %s"}) if (std::strstr(what, s)) return true;
    return false;
}
#define CHECK(c, ...) do { ++checks; if (!(c) && !Excused(#__VA_ARGS__)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

namespace {

constexpr u64 kCpu = 0x10000000, kSize = 0x100000;
constexpr u64 kGpu = 0x100000000;
constexpr u64 kRegion = kGpu + 0x80000; // programs
constexpr u64 kVerts = kGpu + 0xA0000;
constexpr u64 kCbuf = kGpu + 0xC0000;
constexpr u64 kTarget = kGpu + 0xD0000;
constexpr u64 kIndices = kGpu + 0xB0000;
constexpr u64 kTicPool = kGpu + 0xE0000, kTscPool = kGpu + 0xE1000, kTexture = kGpu + 0xE4000;
constexpr u32 kW = 64, kH = 32;

u32 Fb(float f) { return std::bit_cast<u32>(f); }

// NEXUS_TEST_TRACKED=1: process memory that can be watched and held (GuestMemory::Watch, Hold), so that
// render targets stay on the device; otherwise plain memory, where every synchronisation writes them back.
std::shared_ptr<GuestMemory> NewMemory(u64 base, u64 size) {
    static const bool tracked = std::getenv("NEXUS_TEST_TRACKED") != nullptr;
    if (!tracked) return std::make_shared<FlatMemory>(base, size);
    auto m = std::make_shared<mem::AddressSpace>();
    if (std::getenv("NEXUS_TEST_BLOCKS")) for (u64 at = 0; at < size; at += 0x1000) m->MapNew(base + at, 0x1000, mem::PermRW); // each page an allocation of its own
    else m->MapNew(base, size, mem::PermRW);
    return m;
}
// With --cache: the shaders and pipelines of a run before this one (gpu/vk/disk_cache.h).
std::shared_ptr<shader::ShaderCache> g_shaders;
bool g_prebuilt = false;

struct Rig {
    std::shared_ptr<GuestMemory> mem = NewMemory(kCpu, kSize);
    Gpu gpu;
    Channel ch;
    u64 pb = kGpu, pb_start = kGpu;
    Rig(Renderer* r) {
        auto as = std::make_shared<AddressSpace>();
        as->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as->Reserve(kSize, 0x20000, 0, true, kGpu);
        if (Swapped()) for (u64 at = 0; at < kSize; at += 0x1000) as->Map(mem, kCpu + (at ^ 0x1000), 0x1000, 0x1000, 0, true, kGpu + at);
        else as->Map(mem, kCpu, kSize, 0x20000, 0, true, kGpu);
        ch.address_space = as;
        ch.classes = {0xB197, 0xB1C0};
        gpu.AddChannel(&ch);
        gpu.clock_ns = [] { return u64{1}; };
        gpu.renderer = r;
        gpu.shader_cache = g_shaders;
        Inc(0x000, {0xB197});
    }
    // NEXUS_TEST_SWAPPED=1: each two pages of the address space have each other's memory, so that nothing larger is in one piece.
    static bool Swapped() { static const bool on = std::getenv("NEXUS_TEST_SWAPPED") != nullptr; return on; }
    template <typename F> static void Pages(u64 a, size_t n, F&& f) { // f(address in the process, bytes done, bytes)
        if (!Swapped()) { f(kCpu + (a - kGpu), size_t{0}, n); return; }
        for (size_t done = 0; done < n;) { const u64 at = a - kGpu + done; const size_t k = std::min<size_t>(n - done, 0x1000 - (at & 0xFFF)); f(kCpu + (at ^ 0x1000), done, k); done += k; }
    }
    void W(u32 w) { Put(pb, &w, 4); pb += 4; }
    void Inc(u32 method, std::initializer_list<u32> d) { W((1u << 29) | (u32(d.size()) << 16) | (method / 4)); for (u32 v : d) W(v); }
    void IncSub(u32 sub, u32 method, std::initializer_list<u32> d) { W((1u << 29) | (u32(d.size()) << 16) | (sub << 13) | (method / 4)); for (u32 v : d) W(v); }
    void NonInc(u32 method, std::initializer_list<u32> d) { W((3u << 29) | (u32(d.size()) << 16) | (method / 4)); for (u32 v : d) W(v); }
    bool Submit(std::string& gap) {
        const u32 n = static_cast<u32>((pb - pb_start) / 4);
        GpfifoEntry e;
        e.raw = (pb_start & 0xFFFFFFFC) | (((pb_start >> 32) & 0xFF) << 32) | (u64{n} << 42);
        pb_start = pb;
        std::vector<GpfifoEntry> v{e};
        gap.clear();
        return gpu.Submit(ch, v, false, gap) && gpu.Run(gap) && gap.empty();
    }
    void Put(u64 a, const void* p, size_t n) { Pages(a, n, [&](u64 at, size_t done, size_t k) { mem->Write(at, static_cast<const u8*>(p) + done, k); }); }
    void Get(u64 a, void* p, size_t n) { Pages(a, n, [&](u64 at, size_t done, size_t k) { mem->Read(at, static_cast<u8*>(p) + done, k, Access::Read); }); }

    // A vertex and a pixel program, the vertex stream (three vertices: position, colour), the
    // constant buffer the pixel program reads alpha from, viewport 0 over the whole target.
    void Setup(const float colours[3][4], float alpha, float z = 0.5f) {
        const auto vs = shader_programs::Vertex(), ps = shader_programs::Pixel();
        Put(kRegion, vs.data(), vs.size());
        Put(kRegion + 0x400, ps.data(), ps.size());
        Inc(0x1608, {u32(kRegion >> 32), u32(kRegion)});
        Inc(0x2000 + 1 * 64, {1u | (1u << 4)}); Inc(0x2004 + 1 * 64, {0x0}); Inc(0x2010 + 1 * 64, {0});
        Inc(0x2000 + 5 * 64, {1u | (5u << 4)}); Inc(0x2004 + 5 * 64, {0x400}); Inc(0x2010 + 5 * 64, {4});
        const float cb[4] = {0, 0, alpha, 0};
        Put(kCbuf, cb, sizeof cb);
        Inc(0x2380, {0x100, u32(kCbuf >> 32), u32(kCbuf)});
        Inc(0x2410 + 4 * 32, {1u | (3u << 4)});
        // a triangle that covers the whole target: (-1,-1), (3,-1), (-1,3)
        const float pos[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
        float v[3][8];
        for (int i = 0; i < 3; ++i) {
            v[i][0] = pos[i][0]; v[i][1] = pos[i][1]; v[i][2] = z; v[i][3] = 1.0f;
            for (int c = 0; c < 4; ++c) v[i][4 + c] = colours[i][c];
        }
        Put(kVerts, v, sizeof v);
        const u32 f32x4 = (1u << 21) | (7u << 27);
        Inc(0x1160, {0u | (0u << 7) | f32x4, 0u | (16u << 7) | f32x4});                       // attributes 0, 1: stream 0
        Inc(0x1C00, {32u | (1u << 12), u32(kVerts >> 32), u32(kVerts)});                      // stream 0: stride 32, enabled
        Inc(0x1F00, {u32((kVerts + sizeof v - 1) >> 32), u32(kVerts + sizeof v - 1)});         // limit
        Inc(0x037C, {1});                                                                    // raster enable
        Inc(0x192C, {1});                                                                    // viewport transform on
        Inc(0x193C, {1});                                                                    // SET_VIEWPORT_CLIP_CONTROL: depth range limited to 0..1
        Inc(0x0D7C, {1});                                                                    // SET_VIEWPORT_Z_CLIP: clip depth 0..w
        Inc(0x0A00, {Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(1.0f), Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(0.0f)});
        Inc(0x0FF4, {kW << 16, kH << 16});                                                    // surface clip
        Inc(0x1A00, {0x1111});                                                               // CT_WRITE(0): RGBA
    }
    void Target(u32 format, bool pitch, u32 width_reg, u32 block_height_log2 = 0) {
        Inc(0x121C, {1});                                                                    // CT_SELECT: one target, target 0
        Inc(0x0800, {u32(kTarget >> 32), u32(kTarget), width_reg, kH, format, pitch ? (1u << 12) : (block_height_log2 << 4)});
    }
    void Draw() { Inc(0x1618, {4}); Inc(0xD74, {0}); Inc(0xD78, {3}); Inc(0x1614, {0}); }
    // a block-linear depth target the size of the colour targets (one-GOB-high blocks)
    void Depth(u32 format, u64 address) {
        Inc(0x0FE0, {u32(address >> 32), u32(address), format, 0});    // SET_ZT_A/B/FORMAT/BLOCK_SIZE
        Inc(0x1228, {kW, kH, 1});                                       // SET_ZT_SIZE_A/B/C
        Inc(0x1538, {1});                                               // SET_ZT_SELECT
    }
    void ClearValues(float r_, float g, float b, float a, float z, u32 s) {
        Inc(0x0D80, {Fb(r_), Fb(g), Fb(b), Fb(a), Fb(z)});              // SET_COLOR_CLEAR_VALUE(0..3), SET_Z_CLEAR_VALUE
        Inc(0x0DA0, {s});                                               // SET_STENCIL_CLEAR_VALUE
    }
};

// The interpolated colour at pixel (x, y): w is 1, so it is linear in window coordinates.
void Expected(const float c[3][4], u32 x, u32 y, float out[3]) {
    const float nx = (x + 0.5f - kW / 2.0f) / (kW / 2.0f), ny = (y + 0.5f - kH / 2.0f) / (kH / 2.0f);
    const float b1 = (nx + 1) / 4, b2 = (ny + 1) / 4, b0 = 1 - b1 - b2;
    for (int k = 0; k < 3; ++k) out[k] = b0 * c[0][k] + b1 * c[1][k] + b2 * c[2][k];
}

u32 Pattern(u32 i) { return 0x9E3779B9u * (i + 1); }

} // namespace

int main(int argc, char** argv) {
    vk::Device::keep_more = 0; // (whether memory goes when it should is looked at)
    if (std::getenv("NEXUS_TEST_PIECES")) vk::TextureSet::most_at_once = 1; // every texture of an operation but the last is sent ahead of it
    if (argc > 1 && !std::strcmp(argv[1], "--twice")) { // a run that writes the cache, and one that begins with it
        std::string none;
        if (!vk::Device::Create({}, none)) { std::printf("skipped: no Vulkan device (%s)\n", none.c_str()); return 77; }
        const std::string dir = (std::filesystem::temp_directory_path() / ("nexus-renderer-cache-" + std::to_string(std::random_device{}()))).string();
        int failed = 0;
        std::string command = "\"" + std::string(argv[0]) + "\" --cache \"" + dir + "\"";
#ifdef _WIN32
        command = "\"" + command + "\""; // (cmd takes the first and the last quotation mark away)
#endif
        for (int k = 0; k < 2; ++k) failed |= std::system(command.c_str());
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        return failed != 0;
    }
    std::string why;
    auto dev = vk::Device::Create({}, why);
    if (!dev) { std::printf("skipped: no Vulkan device (%s)\n", why.c_str()); return 77; }
    std::printf("device: %s (%s)%s\n", dev->caps().device_name.c_str(), dev->caps().driver_name.c_str(),
                dev->caps().cpu ? " - a software rasteriser, not GPU hardware" : "");
    {
        VkFormatProperties fp{};
        dev->fn().vkGetPhysicalDeviceFormatProperties(dev->physical(), VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        std::printf("D24_UNORM_S8_UINT depth attachments: %s\n", (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? "yes" : "no (24-bit depth kept as float)");
    }
    vk::VulkanRenderer renderer(*dev);    renderer.sampler_limit = 4; // (made anew again and again)
    vk::DiskCache disk(*dev);
    if (argc > 2 && !std::strcmp(argv[1], "--cache")) {
        std::printf("%s\n", disk.Load(argv[2], "test").c_str());
        g_shaders = disk.shaders();
        const auto before = disk.pipelines()->All();
        renderer.pipeline_cache().list = disk.pipelines();
        u32 last = 0, total = 0;
        const size_t n = renderer.pipeline_cache().Prebuild(before, *disk.shaders(), [&](u32 d, u32 t) { last = d; total = t; return true; });
        g_prebuilt = n > 0;
        CHECK(n + 2 >= before.size() && last == total && renderer.pipelines() == n && renderer.pipeline_cache().made_in_draws() == 0, "%zu of %zu pipelines made before", n, before.size());
    }
    const float colours[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    std::string gap;

    { // 1: pitch-layout A8B8G8R8 target: every pixel interpolated, alpha from the constant buffer
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xD5, true, kW * 4);
        std::vector<u8> before(kW * kH * 4, 0x5A);
        r.Put(kTarget, before.data(), before.size());
        r.Draw();
        CHECK(r.Submit(gap), "pitch draw: %s", gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                float e[3];
                Expected(colours, x, y, e);
                const u8* p = &px[(y * kW + x) * 4];
                for (int k = 0; k < 3; ++k) if (std::fabs(p[k] - e[k] * 255.0f) > 1.01f) ++bad;
                if (p[3] != 64) ++bad;
            }
        CHECK(bad == 0, "pitch target: %d components differ", bad);
        CHECK(renderer.draws() == 1 && (g_prebuilt || renderer.pipelines() == 1), "one draw, one pipeline");
        // the same draw again: the pipeline is reused
        r.Draw();
        CHECK(r.Submit(gap) && (g_prebuilt || renderer.pipelines() == 1) && renderer.draws() == 2, "pipeline reused: %s", gap.c_str());
    }
    if (dev->caps().sample_rate_shading) { // 1b: one input read at the pixel's centre and at a covered place, either one first
        for (u32 first = 0; first < 2; ++first) {
            shader_programs::Header h;
            h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
            for (u32 c = 0; c < 4; ++c) h.Set(192 + 2 * c, 2, 2);
            h.Set(576, 4, 0xF);
            shader_asm::Asm a;
            const u64 centroid = u64{1} << 52;
            a.Emit(shader_programs::Ipa(0, 0x80, 0) | (first ? centroid : 0));
            a.Emit(shader_programs::Ipa(1, 0x84, 0));
            a.Emit(shader_programs::Ipa(2, 0x80, 0) | (first ? 0 : centroid));
            a.Emit(shader_programs::Ldc(3, 3, 8));
            a.Exit();
            const auto ps = shader_programs::Bytes(h, a);
            Rig r(&renderer);
            r.Setup(colours, 0.25f);
            r.Put(kRegion + 0x400, ps.data(), ps.size());
            r.Target(0xD5, true, kW * 4);
            r.Draw();
            CHECK(r.Submit(gap), "centre and centroid of one input: %s", gap.c_str());
            std::vector<u8> px(kW * kH * 4);
            r.Get(kTarget, px.data(), px.size());
            int bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    float e[3];
                    Expected(colours, x, y, e);
                    const u8* p = &px[(y * kW + x) * 4];
                    bad += std::fabs(p[0] - e[0] * 255.0f) > 1.01f || std::fabs(p[1] - e[1] * 255.0f) > 1.01f || std::abs(p[2] - p[0]) > 1;
                }
            CHECK(bad == 0, "centre and centroid: %d pixels differ", bad);
        }
    }
    { // 2: block-linear target (two-GOB blocks) with a scissor rectangle: pixels outside keep their bytes
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xD5, false, kW, 1);
        BlockLinear bl{kW * 4, kH, 1, 1, 0};
        std::vector<u32> before(bl.size() / 4);
        for (u32 i = 0; i < before.size(); ++i) before[i] = Pattern(i);
        r.Put(kTarget, before.data(), bl.size());
        r.Inc(0x0E00, {1, (40u << 16) | 8u, (20u << 16) | 4u}); // SET_SCISSOR_ENABLE(0), x 8..40, y 4..20
        r.Draw();
        CHECK(r.Submit(gap), "block-linear draw: %s", gap.c_str());
        std::vector<u8> mem(bl.size());
        r.Get(kTarget, mem.data(), mem.size());
        int bad_in = 0, bad_out = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const u64 o = bl.Offset(x * 4, y);
                const u8* p = &mem[o];
                if (x >= 8 && x < 40 && y >= 4 && y < 20) {
                    float e[3];
                    Expected(colours, x, y, e);
                    for (int k = 0; k < 3; ++k) if (std::fabs(p[k] - e[k] * 255.0f) > 1.01f) ++bad_in;
                    if (p[3] != 64) ++bad_in;
                } else if (std::memcmp(p, reinterpret_cast<const u8*>(before.data()) + o, 4) != 0) {
                    ++bad_out;
                }
            }
        CHECK(bad_in == 0, "block-linear target, inside the scissor: %d components differ", bad_in);
        CHECK(bad_out == 0, "block-linear target, outside the scissor: %d pixels changed", bad_out);
        // 3: alpha not written (CT_WRITE): alpha keeps the old bytes, colour is written
        r.Put(kTarget, before.data(), bl.size());
        r.Inc(0x0E00, {0});
        r.Inc(0x1A00, {0x0111});
        r.Draw();
        CHECK(r.Submit(gap), "masked draw: %s", gap.c_str());
        r.Get(kTarget, mem.data(), mem.size());
        int bad_alpha = 0, bad_rgb = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const u64 o = bl.Offset(x * 4, y);
                float e[3];
                Expected(colours, x, y, e);
                for (int k = 0; k < 3; ++k) if (std::fabs(mem[o + k] - e[k] * 255.0f) > 1.01f) ++bad_rgb;
                if (mem[o + 3] != reinterpret_cast<const u8*>(before.data())[o + 3]) ++bad_alpha;
            }
        CHECK(bad_rgb == 0 && bad_alpha == 0, "write mask: %d colour, %d alpha differences", bad_rgb, bad_alpha);
        // 4: state the renderer does not carry out is left out, and told (line stipple)
        std::string told;
        r.gpu.on_unknown = [&](const std::string& m) { told += m; };
        r.Inc(0x166C, {1});
        r.Draw();
        CHECK(r.Submit(gap) && told.find("line stipple is left out") != std::string::npos, "unsupported state told: %s%s", gap.c_str(), told.c_str());
    }
    { // 5: RF32_GF32_BF32_AF32 pitch target: exact float interpolation
        Rig r(&renderer);
        r.Setup(colours, 0.75f);
        r.Target(0xC0, true, kW * 16);
        std::vector<float> px(kW * kH * 4, -7.0f);
        r.Put(kTarget, px.data(), px.size() * 4);
        r.Draw();
        CHECK(r.Submit(gap), "float draw: %s", gap.c_str());
        r.Get(kTarget, px.data(), px.size() * 4);
        int bad = 0;
        float worst = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                float e[3];
                Expected(colours, x, y, e);
                const float* p = &px[(y * kW + x) * 4];
                for (int k = 0; k < 3; ++k) { worst = std::max(worst, std::fabs(p[k] - e[k])); if (std::fabs(p[k] - e[k]) > 1e-4f) ++bad; }
                if (p[3] != 0.75f) ++bad;
            }
        CHECK(bad == 0, "float target: %d components differ (worst %g)", bad, worst);
    }
    { // 6: a colour format NEXUS does not map: a gap naming it
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xFF, true, kW * 4); // no format has this number
        r.Draw();
        CHECK(!r.Submit(gap) && gap.find("0xFF") != std::string::npos, "unmapped format refused: %s", gap.c_str());
    }
    { // 6b: X8R8G8B8: the unused bits stay, and blending reads the target's alpha as 1 (source * 0.25 + target * destination alpha)
        Rig r(&renderer);
        const float same[3][4] = {{0.4f, 0.8f, 0, 0}, {0.4f, 0.8f, 0, 0}, {0.4f, 0.8f, 0, 0}};
        r.Setup(same, 0.25f);
        r.Target(0xE6, true, kW * 4);
        const std::vector<u32> before(kW * kH, 0x37202020u);
        r.Put(kTarget, before.data(), before.size() * 4);
        r.Inc(0x1360, {1});
        r.Inc(0x133C, {0});
        r.Inc(0x1340, {1, 5, 7}); // add, SRC_ALPHA, DST_ALPHA (as in the class header)
        r.Draw();
        CHECK(r.Submit(gap), "X8R8G8B8: %s", gap.c_str());
        std::vector<u32> px(kW * kH);
        r.Get(kTarget, px.data(), px.size() * 4);
        int bad = 0;
        for (u32 v : px) bad += v >> 24 != 0x37 || std::abs(int(v >> 16 & 255) - (32 + 26)) > 1 || std::abs(int(v >> 8 & 255) - (32 + 51)) > 1 || (v & 255) != 0x20;
        CHECK(bad == 0, "X8R8G8B8: %d pixels differ (%08x)", bad, px[0]);
    }
    { // 7: indexed draws (16-bit with a base vertex and a first index; 8-bit strip with primitive restart; instance 1)
        Rig r(&renderer);
        const float same[3][4] = {{0.2f, 0.4f, 0.6f, 0}, {0.2f, 0.4f, 0.6f, 0}, {0.2f, 0.4f, 0.6f, 0}};
        r.Setup(same, 0.25f);
        r.Target(0xD5, true, kW * 4);
        // six vertices: two unused, then the corners of the whole viewport
        const float corner[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
        float v[6][8] = {};
        for (int i = 0; i < 6; ++i) {
            v[i][0] = i < 2 ? 0.0f : corner[i - 2][0]; v[i][1] = i < 2 ? 0.0f : corner[i - 2][1];
            v[i][2] = 0.5f; v[i][3] = 1.0f; v[i][4] = 0.2f; v[i][5] = 0.4f; v[i][6] = 0.6f;
        }
        r.Put(kVerts, v, sizeof v);
        r.Inc(0x1F00, {u32((kVerts + sizeof v - 1) >> 32), u32(kVerts + sizeof v - 1)});
        auto check = [&](const char* what) {
            std::vector<u8> px(kW * kH * 4);
            r.Get(kTarget, px.data(), px.size());
            int bad = 0;
            for (u32 i = 0; i < kW * kH; ++i)
                if (std::abs(px[i * 4] - 51) > 1 || std::abs(px[i * 4 + 1] - 102) > 1 || std::abs(px[i * 4 + 2] - 153) > 1 || px[i * 4 + 3] != 64) ++bad;
            CHECK(bad == 0, "%s: %d pixels differ", what, bad);
        };
        auto clear = [&] { std::vector<u8> z(kW * kH * 4, 0); r.Put(kTarget, z.data(), z.size()); };
        const u16 idx16[7] = {0x7777, 0, 1, 2, 2, 1, 3};
        r.Put(kIndices, idx16, sizeof idx16);
        r.Inc(0x1434, {2});                                                                     // base vertex 2
        r.Inc(0x17C8, {u32(kIndices >> 32), u32(kIndices), u32((kIndices + 13) >> 32), u32(kIndices + 13), 1, 1}); // 16-bit, first index 1
        clear();
        r.Inc(0x1618, {4}); r.Inc(0x17E0, {6}); r.Inc(0x1614, {0});
        CHECK(r.Submit(gap), "16-bit indexed draw: %s", gap.c_str());
        check("16-bit indices with a base vertex");
        // 8-bit packed form, triangle strip 0 1 2 | 1 2 3 with restart (0xFF), the second instance
        const u8 idx8[7] = {0, 1, 2, 0xFF, 1, 2, 3};
        r.Put(kIndices, idx8, sizeof idx8);
        r.Inc(0x1644, {1, 0xFF});                                                               // primitive restart, index 0xFF
        clear();
        r.Inc(0x17EC, {(5u << 28) | (7u << 16) | 0});                                          // DRAW_INDEX_BUFFER8 ... INSTANCE_FIRST
        r.Inc(0x17F8, {(5u << 28) | (7u << 16) | 0});                                          // ... INSTANCE_SUBSEQUENT (instance 1)
        CHECK(r.Submit(gap), "8-bit indexed strips with restart: %s", gap.c_str());
        check("8-bit indices with primitive restart");
        // inline indices (2x16): the same two triangles 0 1 2, 2 1 3 with base vertex 2
        r.Inc(0x1644, {0});
        clear();
        r.Inc(0x1618, {4}); r.NonInc(0x15F0, {(1u << 16) | 0, (2u << 16) | 2, (3u << 16) | 1}); r.Inc(0x1614, {0});
        CHECK(r.Submit(gap), "inline-index draw: %s", gap.c_str());
        check("inline 16-bit indices with a base vertex");
        r.Inc(0x1644, {1, 0xFF});
        // restart with a list topology: 0 1 | 0 1 2 | 3 and 2 1 3: the incomplete triangles are not drawn
        const u8 idx_list[10] = {0, 1, 0xFF, 0, 1, 2, 0xFF, 2, 1, 3};
        r.Put(kIndices, idx_list, sizeof idx_list);
        r.Inc(0x17C8, {u32(kIndices >> 32), u32(kIndices), u32((kIndices + 9) >> 32), u32(kIndices + 9), 0, 0}); // 8-bit, first index 0
        clear();
        r.Inc(0x17EC, {(4u << 28) | (10u << 16) | 0});
        CHECK(r.Submit(gap), "restart with a list: %s", gap.c_str());
        check("8-bit indices with restart in a triangle list");
        // a strip cut at another index than all ones, which is an index of its own
        const u8 idx_other[7] = {0, 1, 2, 9, 1, 2, 3};
        r.Put(kIndices, idx_other, sizeof idx_other);
        r.Inc(0x1648, {9});
        clear();
        r.Inc(0x17EC, {(5u << 28) | (7u << 16) | 0});
        CHECK(r.Submit(gap), "restart at index 9: %s", gap.c_str());
        check("a strip cut at index 9");
        // a restart index that 8-bit indices cannot hold cuts nothing; inline indices are cut as well
        r.Inc(0x1648, {0x109});
        r.Put(kIndices, idx_other, 3);
        clear();
        r.Inc(0x17EC, {(5u << 28) | (3u << 16) | 0});
        CHECK(r.Submit(gap), "a restart index of nine bits: %s", gap.c_str());
        r.Inc(0x1648, {0xFFFF});
        clear();
        r.Inc(0x1618, {5}); r.NonInc(0x15F0, {(1u << 16) | 0, (0xFFFFu << 16) | 2, (2u << 16) | 1, 3}); r.Inc(0x1614, {0});
        CHECK(r.Submit(gap), "inline indices with restart: %s", gap.c_str());
        check("inline indices with restart");
    }
    { // 7b: instancing. Attribute 1 (the colour) from stream 1, per instance (SET_VERTEX_STREAM_INSTANCE),
      // elements (1,0,0) (0,1,0) (0,0,1); each instance covers the whole target, so the last one shows.
      // (a) divisor 1, instances 0 and 1: green; (b) divisor 2, instances 0..2: element 2/2 = 1, green,
      // and instances 0..1: element 0, red; (c) base instance 2 (SET_GLOBAL_BASE_INSTANCE_INDEX), one
      // instance: blue. (d) attribute 1 with SOURCE inactive: the constant (0, 0, 0, 1), black.
        const u64 kInst = kVerts + 0x200;
        const float inst[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
        const u32 f32x4 = (1u << 21) | (7u << 27);
        auto rgb_all = [&](Rig& r, u8 rr, u8 gg, u8 bb) {
            std::vector<u8> px(kW * kH * 4);
            r.Get(kTarget, px.data(), px.size());
            int bad = 0;
            for (u32 i = 0; i < kW * kH; ++i)
                if (px[i * 4] != rr || px[i * 4 + 1] != gg || px[i * 4 + 2] != bb) ++bad;
            return bad;
        };
        auto instanced = [&](Rig& r, u32 n) {
            for (u32 k = 0; k < n; ++k) { r.Inc(0x1618, {5u | (k ? 1u << 26 : 0u)}); r.Inc(0xD74, {0}); r.Inc(0xD78, {4}); r.Inc(0x1614, {0}); }
        };
        auto rig = [&](Rig& r, u32 divisor) {
            r.Setup(colours, 1.0f);
            r.Target(0xD5, true, kW * 4);
            r.Put(kInst, inst, sizeof inst);
            r.Inc(0x1160 + 4 * 1, {1u | (0u << 7) | f32x4});                              // attribute 1: stream 1, offset 0
            r.Inc(0x1C00 + 16 * 1, {16u | (1u << 12), u32(kInst >> 32), u32(kInst), divisor}); // stream 1: stride 16, divisor
            r.Inc(0x1F00 + 8 * 1, {u32((kInst + sizeof inst - 1) >> 32), u32(kInst + sizeof inst - 1)});
            r.Inc(0x1880 + 4 * 1, {1});                                                       // per instance
        };
        { Rig r(&renderer); rig(r, 1); instanced(r, 2); CHECK(r.Submit(gap), "instancing (a): %s", gap.c_str()); CHECK(rgb_all(r, 0, 255, 0) == 0, "instancing (a): divisor 1, instance 1 green"); }
        { Rig r(&renderer); rig(r, 2); instanced(r, 3); CHECK(r.Submit(gap), "instancing (b): %s", gap.c_str()); CHECK(rgb_all(r, 0, 255, 0) == 0, "instancing (b): divisor 2, instance 2 reads element 1");
          instanced(r, 2); CHECK(r.Submit(gap), "instancing (b2): %s", gap.c_str()); CHECK(rgb_all(r, 255, 0, 0) == 0, "instancing (b2): divisor 2, instance 1 reads element 0"); }
        { // instances join one draw unless something changes between them; the last one still shows
            Rig r(&renderer);
            rig(r, 1);
            const u64 d0 = renderer.draws();
            instanced(r, 3);
            CHECK(r.Submit(gap) && renderer.draws() == d0 + 1, "three instances in one draw (%llu) %s", (unsigned long long)(renderer.draws() - d0), gap.c_str());
            CHECK(rgb_all(r, 0, 0, 255) == 0, "three instances: the last one, blue");
            for (u32 k = 0; k < 3; ++k) {
                r.Inc(0x0D6C, {0}); // SET_... a state written again with its value: nothing changes
                if (k == 2) r.Inc(0x1A00, {0x1001}); // the third without green and blue (SET_CT_WRITE)
                r.Inc(0x1618, {5u | (k ? 1u << 26 : 0u)}); r.Inc(0xD74, {0}); r.Inc(0xD78, {4}); r.Inc(0x1614, {0});
            }
            CHECK(r.Submit(gap) && renderer.draws() == d0 + 3, "a change of state ends the run (%llu) %s", (unsigned long long)(renderer.draws() - d0), gap.c_str());
            CHECK(rgb_all(r, 0, 255, 0) == 0, "the third instance writes red only over the second's green");
            r.Inc(0x1A00, {0x1111});
            r.Inc(0x1618, {4u}); r.Inc(0xD74, {0}); r.Inc(0xD78, {3}); r.Inc(0x1614, {0});
            r.IncSub(2, 0, {0xB1C0});            // another engine, and a write of the instance data through it
            r.IncSub(2, 0x0180, {4, 1});         // LINE_LENGTH_IN, LINE_COUNT
            r.IncSub(2, 0x0188, {u32(kInst >> 32), u32(kInst)});
            r.IncSub(2, 0x01B0, {0x11});         // LAUNCH_DMA: pitch
            r.IncSub(2, 0x01B4, {Fb(0.0f)});     // LOAD_INLINE_DATA: element 0's red
            CHECK(r.Submit(gap), "a draw, then another engine: %s", gap.c_str());
            CHECK(rgb_all(r, 255, 0, 0) == 0, "the held draw came before the other engine's write");
        }
        { // a stream that is switched off gives zeros
            Rig r(&renderer);
            rig(r, 1);
            r.Inc(0x1C00 + 16 * 1, {16u});
            instanced(r, 1);
            CHECK(r.Submit(gap) && rgb_all(r, 0, 0, 0) == 0, "an attribute of a stream that is off %s", gap.c_str());
        }
        { // an index far outside the vertices: the others are drawn
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Target(0xD5, true, kW * 4);
            const u32 wild[6] = {0, 1, 2, 0, 1, 0x7FFFFFF0};
            r.Put(kIndices, wild, sizeof wild);
            r.Inc(0x17C8, {u32(kIndices >> 32), u32(kIndices), u32((kIndices + 23) >> 32), u32(kIndices + 23), 2, 0});
            r.Inc(0x17EC, {(4u << 28) | 6u << 16});
            CHECK(r.Submit(gap), "a wild index: %s", gap.c_str());
        }
        { // four bytes under each of their names, and with red and blue turned round (SWAP_R_AND_B)
            const struct { u32 widths, swap, value; int red, green, blue; } forms[] = {
                {0x0A, 0, 0xFF302010, 0x10, 0x20, 0x30}, {0x2F, 0, 0xFF302010, 0x10, 0x20, 0x30}, {0x33, 0, 0xFF302010, 0x10, 0x20, 0x30},
                {0x32, 0, 0x00002010, 0x10, 0x20, 0}, {0x0A, 1, 0xFF302010, 0x30, 0x20, 0x10}, {0x30, 1, 0xFFF00000, 255, 0, 0}, {0x30, 0, 0xFFF00000, 0, 0, 255}};
            for (const auto& f : forms) {
                Rig r(&renderer);
                rig(r, 1);
                r.Put(kInst, &f.value, 4);
                r.Inc(0x1160 + 4 * 1, {1u | f.widths << 21 | 2u << 27 | f.swap << 31});
                instanced(r, 1);
                CHECK(r.Submit(gap) && rgb_all(r, u8(f.red), u8(f.green), u8(f.blue)) == 0, "vertex format 0x%X%s %s", f.widths, f.swap ? " swapped" : "", gap.c_str());
            }
        }
        { // every format, read by the device and widened by NEXUS as for a device that cannot: the same picture
            std::string why;
            vk::DeviceOptions without;
            without.vertex_formats = false;
            auto plain = vk::Device::Create(without, why);
            CHECK(plain && !plain->caps().vertex_formats, "a device without vertex formats: %s", why.c_str());
            vk::VulkanRenderer other(*plain);
            u32 seed = 5, compared = 0;
            for (const u32 widths : {0x01u, 0x02u, 0x04u, 0x12u, 0x03u, 0x05u, 0x0Fu, 0x1Bu, 0x0Au, 0x13u, 0x18u, 0x1Du, 0x30u, 0x31u, 0x0Au | 1u << 10, 0x30u | 1u << 10})
                for (const u32 type : {1u, 2u, 3u, 4u, 5u, 6u, 7u}) {
                    const u32 a = 1u | (widths & 0x3F) << 21 | type << 27 | (widths >> 10) << 31;
                    const VkFormat format = vk::VertexAttributeFormat(a);
                    VkFormatProperties fp{};
                    if (format == VK_FORMAT_UNDEFINED) continue;
                    dev->fn().vkGetPhysicalDeviceFormatProperties(dev->physical(), format, &fp);
                    if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) continue;
                    ++compared;
                    for (int round = 0; round < 3; ++round) {
                        u32 bytes[4];
                        for (u32& b : bytes) { seed = seed * 1664525 + 1013904223; b = seed ^ seed >> 13; }
                        // floats that show: 16 and 32 bits between 1/4 and 1
                        if (type == 7) for (u32& b : bytes) b = (widths & 0x3F) <= 0x04 && widths != 3 ? 0x3E800000 | (b & 0xFFFFFF) : widths == 0x12 ? 0x3E800000 | (b & 0xFFFFFF) : 0x34003400u | (b & 0x07FF07FF);
                        std::vector<u8> shown[2];
                        for (int k = 0; k < 2; ++k) {
                            Rig r(k ? static_cast<Renderer*>(&other) : &renderer);
                            rig(r, 1);
                            r.Put(kInst, bytes, 16);
                            r.Inc(0x1160 + 4 * 1, {a});
                            instanced(r, 1);
                            CHECK(r.Submit(gap), "vertex format 0x%X type %u: %s", widths, type, gap.c_str());
                            shown[k].resize(kW * kH * 4);
                            r.Get(kTarget, shown[k].data(), shown[k].size());
                        }
                        CHECK(shown[0] == shown[1], "vertex format 0x%X type %u, %08x %08x: %02x %02x %02x, widened %02x %02x %02x", widths, type, bytes[0], bytes[1],
                              shown[0][0], shown[0][1], shown[0][2], shown[1][0], shown[1][1], shown[1][2]);
                    }
                }
            CHECK(compared > 50, "%u vertex formats compared", compared);
        }
        { Rig r(&renderer); rig(r, 1); r.Inc(0x1438, {2}); instanced(r, 1); CHECK(r.Submit(gap), "instancing (c): %s", gap.c_str()); CHECK(rgb_all(r, 0, 0, 255) == 0, "instancing (c): base instance 2, blue"); }
        { Rig r(&renderer); r.Setup(colours, 1.0f); r.Target(0xD5, true, kW * 4); r.Inc(0x1160 + 4 * 1, {0x40u | f32x4}); r.Draw();
          CHECK(r.Submit(gap), "constant attribute: %s", gap.c_str()); CHECK(rgb_all(r, 0, 0, 0) == 0, "constant attribute: (0, 0, 0, 1)"); }
    }
    { // 8: indices past SET_INDEX_BUFFER_C/D
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xD5, true, kW * 4);
        r.Inc(0x17C8, {u32(kIndices >> 32), u32(kIndices), u32((kIndices + 5) >> 32), u32(kIndices + 5), 0, 0});
        r.Inc(0x17EC, {(4u << 28) | (16u << 16) | 0});
        CHECK(r.Submit(gap), "indices past the limit are not read: %s", gap.c_str());
    }
    // ---- clears, blending and depth ----
    constexpr u64 kDepth = kGpu + 0xF0000;
    auto read_px = [&](Rig& r) { std::vector<u8> px(kW * kH * 4); r.Get(kTarget, px.data(), px.size()); return px; };
    { // 13b2: the copy engine and pictures that are newer on the graphics card: rows into a part of one, a part of one into rows, from one to
      // another; and a depth target to another one through the 2D engine. On the device, and again through guest memory; the same results.
        constexpr u64 kOther = kGpu + 0x40000, kRows = kGpu + 0x60000;
        enum Kind { Into, From, Across, Fresh, Zeta };
        struct T { const char* name; Kind kind; u32 sx, sy, dx, dy, w, h; };
        const T tests[] = {{"rows into a part", Into, 0, 0, 8, 4, 24, 12}, {"rows over all of it", Into, 0, 0, 0, 0, kW, kH}, {"a part into rows", From, 4, 2, 0, 0, 32, 16}, {"all into rows", From, 0, 0, 0, 0, kW, kH},
                           {"from one to another", Across, 4, 2, 16, 8, 20, 10}, {"to one in memory", Fresh, 4, 2, 16, 8, 20, 10}, {"a depth target", Zeta, 0, 0, 0, 0, kW, kH}};
        for (const T& t : tests) {
            std::vector<u8> got[2];
            for (const bool device : {true, false}) {
                Rig r(&renderer);
                r.Setup(colours, 0.25f);
                const std::vector<u8> fill(0x4000, 0x55);
                for (const u64 at : {kTarget, kOther, kDepth}) r.Put(at, fill.data(), fill.size());
                std::vector<u32> rows(kW * kH);
                for (u32 i = 0; i < rows.size(); ++i) rows[i] = Pattern(i);
                r.Put(kRows, rows.data(), rows.size() * 4);
                const auto target = [&](u64 at) { r.Inc(0x121C, {1}); r.Inc(0x0800, {u32(at >> 32), u32(at), kW, kH, 0xD5, 1u << 4}); };
                const auto look = [&] { // (through memory: nothing is newer on the card)
                    CHECK(r.Submit(gap), "copies of pictures (%s): %s", t.name, gap.c_str());
                    std::vector<u8> v(0x4000);
                    for (const u64 at : {kTarget, kOther, kDepth, kDepth + 0x4000}) r.Get(at, v.data(), v.size());
                };
                const u64 before = renderer.rect_copies() + renderer.blits();
                if (t.kind == Zeta) {
                    r.Target(0xD5, true, kW * 4);
                    r.Inc(0x12CC, {1}); r.Inc(0x12E8, {1}); r.Inc(0x130C, {0x207});           // depth test, writes, always
                    r.Depth(0x0A, kDepth + 0x4000);
                    r.Draw();                                                                 // (so that there is a target to copy to)
                    r.Depth(0x0A, kDepth);
                    r.Inc(0x0A08, {Fb(0.25f)});
                    r.Draw();
                    if (!device) look();
                    r.ch.classes.insert(0x902D);
                    r.IncSub(3, 0x000, {0x902D});
                    const u64 to = kDepth + 0x4000;
                    r.IncSub(3, 0x200, {0xE5, 0, 0, 1, 0, kW * 4, kW, kH, u32(to >> 32), u32(to)});
                    r.IncSub(3, 0x230, {0xE5, 0, 0, 1});
                    r.IncSub(3, 0x244, {kW * 4, kW, kH, u32(kDepth >> 32), u32(kDepth)});
                    r.IncSub(3, 0x290, {0});
                    r.IncSub(3, 0x2AC, {3});
                    r.IncSub(3, 0x88C, {1});
                    r.IncSub(3, 0x8B0, {0, 0, kW, kH, 0, 1, 0, 1, 1u << 31, 0, 1u << 31});
                    r.IncSub(3, 0x8DC, {0});
                } else {
                    target(kOther); if (t.kind == Across) r.Draw();
                    target(kTarget); r.Draw();
                    if (!device) look();
                    r.ch.classes.insert(0xB0B5);
                    r.IncSub(4, 0x000, {0xB0B5});
                    const auto side = [&](u32 regs, u32 x, u32 y) { r.IncSub(4, regs, {1u << 4 | 1u << 12, kW, kH, 1, 0, y << 16 | x}); };
                    if (t.kind != Into) side(0x0728, t.sx * 4, t.sy);
                    if (t.kind != From) side(0x070C, t.dx * 4, t.dy);
                    r.IncSub(4, 0x0728, {1u << 4 | 1u << 12, kW * 4, kH, 1, 0});
                    r.IncSub(4, 0x070C, {1u << 4 | 1u << 12, kW * 4, kH, 1, 0});
                    const u64 from = t.kind == Into ? kRows : kTarget, to = t.kind == Into ? kTarget : t.kind == From ? kRows : kOther;
                    r.IncSub(4, 0x0400, {u32(from >> 32), u32(from), u32(to >> 32), u32(to), kW * 4, kW * 4, t.w * 4, t.h});
                    r.IncSub(4, 0x0300, {2u | 1u << 2 | 1u << 9 | (t.kind == Into) << 7 | (t.kind == From) << 8});
                }
                CHECK(r.Submit(gap), "copies of pictures (%s): %s", t.name, gap.c_str());
                if (!(t.kind == From && std::getenv("NEXUS_TEST_BLOCKS"))) // (the rows can lie in two of the parts of memory then)
                CHECK((renderer.rect_copies() + renderer.blits() != before) == (device && !(t.kind == Into && t.w == kW) && (t.kind != From || (dev->caps().direct_images && dev->caps().host_import)) && !Rig::Swapped()), "copies of pictures (%s): %s the device", t.name, device ? "on" : "not on");
                if (t.kind == Into && t.w != kW) { target(kTarget); r.Inc(0x0FF4, {4u << 16, 4u << 16}); r.Draw(); } // (what is drawn afterwards is over it)
                if (r.pb != r.pb_start) CHECK(r.Submit(gap), "copies of pictures (%s): %s", t.name, gap.c_str());
                for (const u64 at : {kTarget, kOther, kRows, kDepth, kDepth + 0x4000}) { std::vector<u8> v(0x4000); r.Get(at, v.data(), v.size()); got[device].insert(got[device].end(), v.begin(), v.end()); }
            }
            int bad = 0;
            for (size_t i = 0; i < got[0].size(); ++i) bad += got[0][i] != got[1][i];
            CHECK(!bad, "copies of pictures (%s): %d bytes differ between the device and guest memory", t.name, bad);
        }
    }
    { // 13b: copies of the 2D engine whose source was just drawn: on the device, and again from guest memory; same results
        struct T { const char* name; u32 df, dbpp, dw, dh; u64 dudx, dvdy, sx, sy; u32 mode; bool device; };
        constexpr u64 one = u64{1} << 32, half = one / 2;
        const T tests[] = {{"1:1", 0xD5, 4, kW, kH, one, one, half, half, 1, true},
                           {"part, 1:1", 0xD5, 4, 24, 10, one, one, 5 * one + half, 3 * one + half, 1, true},
                           {"halved, bilinear", 0xD5, 4, kW / 2, kH / 2, 2 * one, 2 * one, one, one, 0x11, true},
                           {"doubled, point", 0xD5, 4, kW, kH, half, half, half / 2, half / 2, 1, true},
                           {"mirrored", 0xD5, 4, kW, kH, u64(-i64(one)), one, (kW - 1) * one + half, half, 1, true},
                           {"to half floats", 0xCA, 8, kW, kH, one, one, half, half, 1, true},
                           {"between texels", 0xD5, 4, 20, 10, one, one, 3 * one + half / 2, one + half, 0x11, false},
                           {"past the edge", 0xD5, 4, kW, kH, one, one, 8 * one + half, half, 1, false}};
        for (const T& t : tests) {
            std::vector<u8> got[2];
            for (const bool device : {true, false}) {
                Rig r(&renderer);
                r.Setup(colours, 0.25f);
                r.Target(0xD5, true, kW * 4);
                const std::vector<u8> fill(kW * kH * 4, 0x55);
                r.Put(kTarget, fill.data(), fill.size());
                r.Draw();
                const u64 dst = kGpu + 0xE8000;
                std::vector<u8> old(u64{t.dw} * t.dh * t.dbpp + t.dw * t.dbpp, 0x77);
                r.Put(dst, old.data(), old.size());
                if (!device) { CHECK(r.Submit(gap), "2D copy source: %s", gap.c_str()); read_px(r); }
                r.ch.classes.insert(0x902D);
                r.IncSub(3, 0x000, {0x902D});
                r.IncSub(3, 0x200, {t.df, 1, 0, 1, 0, t.dw * t.dbpp, t.dw, t.dh, u32(dst >> 32), u32(dst)});
                r.IncSub(3, 0x230, {0xD5, 1, 0, 1});
                r.IncSub(3, 0x244, {kW * 4, kW, kH, u32(kTarget >> 32), u32(kTarget)});
                r.IncSub(3, 0x290, {0});
                r.IncSub(3, 0x2AC, {3});
                r.IncSub(3, 0x88C, {t.mode});
                r.IncSub(3, 0x8B0, {0, 0, t.dw, t.dh, u32(t.dudx), u32(t.dudx >> 32), u32(t.dvdy), u32(t.dvdy >> 32), u32(t.sx), u32(t.sx >> 32), u32(t.sy)});
                const u64 before = renderer.blits();
                r.IncSub(3, 0x8DC, {u32(t.sy >> 32)});
                CHECK(r.Submit(gap), "2D copy (%s): %s", t.name, gap.c_str());
                CHECK((renderer.blits() != before) == (device && t.device), "2D copy (%s): %s the device", t.name, device && t.device ? "on" : "not on");
                got[device].resize(old.size());
                r.Get(dst, got[device].data(), old.size());
            }
            int bad = 0;
            for (size_t i = 0; i < got[0].size(); ++i) bad += t.dbpp == 4 ? std::abs(int(got[0][i]) - int(got[1][i])) > (t.mode & 0x10 ? 1 : 0) : 0;
            if (t.dbpp == 8)
                for (size_t i = 0; i + 1 < got[0].size(); i += 2) { u16 x, y; std::memcpy(&x, &got[0][i], 2); std::memcpy(&y, &got[1][i], 2); bad += std::abs(int(x) - int(y)) > 1; }
            CHECK(bad == 0, "2D copy (%s): %d values differ between the device and guest memory", t.name, bad);
            CHECK(got[1][0] != 0x77 && got[1].back() == 0x77, "2D copy (%s): written, and nothing after it", t.name);
        }
    }
    { // 14: a colour clear through CLEAR_SURFACE, limited to the clear rectangle; then a blended draw
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xD5, true, kW * 4);
        std::vector<u8> before(kW * kH * 4, 0x11);
        r.Put(kTarget, before.data(), before.size());
        r.ClearValues(0.0f, 0.2f, 1.0f, 0.5f, 0, 0);
        r.Inc(0x0D6C, {(50u << 16) | 10u, (30u << 16) | 2u});           // SET_CLEAR_RECT: x 10..50, y 2..30
        r.Inc(0x10F8, {0x10});                                          // SET_CLEAR_SURFACE_CONTROL: use the clear rectangle
        r.Inc(0x19D0, {0x3C});                                          // CLEAR_SURFACE: R, G, B, A of target position 0
        CHECK(r.Submit(gap), "colour clear: %s", gap.c_str());
        auto px = read_px(r);
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const u8* p = &px[(y * kW + x) * 4];
                const bool in = x >= 10 && x < 50 && y >= 2 && y < 30;
                const u8 want[4] = {0, 51, 255, 128};
                for (int c = 0; c < 4; ++c)
                    if (in ? std::abs(p[c] - want[c]) > 1 : p[c] != 0x11) ++bad;
            }
        CHECK(bad == 0, "colour clear: %d components differ", bad);
        CHECK(renderer.clears() >= 1, "clear counted");
        // blending src * SRC_ALPHA + dst * (1 - SRC_ALPHA), alpha the same way (no separate alpha)
        r.Inc(0x1360, {1});
        r.Inc(0x133C, {0, 0x8006, 0x4302, 0x4303});
        r.Draw();
        CHECK(r.Submit(gap), "blended draw: %s", gap.c_str());
        px = read_px(r);
        bad = 0;
        for (u32 y = 2; y < 30; ++y)
            for (u32 x = 10; x < 50; ++x) {
                float e[3];
                Expected(colours, x, y, e);
                const float dst[4] = {0, 0.2f, 1.0f, 128 / 255.0f};
                const u8* p = &px[(y * kW + x) * 4];
                for (int c = 0; c < 3; ++c) if (std::fabs(p[c] - 255.0f * (e[c] * 0.25f + dst[c] * 0.75f)) > 1.6f) ++bad;
                if (std::fabs(p[3] - 255.0f * (0.25f * 0.25f + dst[3] * 0.75f)) > 1.6f) ++bad;
            }
        CHECK(bad == 0, "blending: %d components differ", bad);
    }
    { // 15b: depth-only draws (shadow passes): no colour target (CT_SELECT count 0), first with the
      // pixel program, then without it (SET_PIPELINE_SHADER(5) disabled). ZF32, cleared to 1, a
      // triangle at z 0.5 then one at z 0.25 with LESS: the depth holds 0.25 everywhere. Then a
      // colour target with no pixel program: refused (what it would write is undefined).
        Rig r(&renderer);
        r.Setup(colours, 0.25f, 0.5f);
        r.Inc(0x121C, {0});                                             // CT_SELECT: no colour targets
        r.Depth(0x0A, kDepth);
        r.Inc(0x0FF4, {kW << 16, kH << 16});
        const BlockLinear zl{kW * 4, kH, 1, 0, 0};
        r.ClearValues(0, 0, 0, 0, 1.0f, 0);
        r.Inc(0x10F8, {0});
        r.Inc(0x19D0, {0x01});                                          // depth only
        r.Inc(0x12CC, {1});
        r.Inc(0x12E8, {1});
        r.Inc(0x130C, {0x201});                                         // less
        r.Draw();
        CHECK(r.Submit(gap), "depth-only draw with a pixel program: %s", gap.c_str());
        auto all_depth = [&](float want) {
            std::vector<u8> zmem(zl.size());
            r.Get(kDepth, zmem.data(), zmem.size());
            int bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    float d;
                    std::memcpy(&d, &zmem[zl.Offset(x * 4, y)], 4);
                    if (std::fabs(d - want) > 1e-6f) ++bad;
                }
            return bad;
        };
        CHECK(all_depth(0.5f) == 0, "depth-only draw with a pixel program: depth 0.5 everywhere");
        r.Inc(0x2000 + 5 * 64, {5u << 4});                              // pixel program off
        float v[3][8];
        r.Get(kVerts, v, sizeof v);
        for (auto& vv : v) vv[2] = 0.25f;
        r.Put(kVerts, v, sizeof v);
        r.Draw();
        CHECK(r.Submit(gap), "depth-only draw without a pixel program: %s", gap.c_str());
        CHECK(all_depth(0.25f) == 0, "depth-only draw without a pixel program: depth 0.25 everywhere");
        Rig r2(&renderer);
        r2.Setup(colours, 0.25f);
        r2.Target(0xD5, true, kW * 4);
        r2.Inc(0x2000 + 5 * 64, {5u << 4});
        r2.Draw();
        std::vector<u32> old(kW * kH, 0xA1B2C3D4), now(kW * kH);
        r2.Put(kTarget, old.data(), old.size() * 4);
        r2.Draw();
        CHECK(r2.Submit(gap), "colour target without a pixel program: %s", gap.c_str());
        r2.Get(kTarget, now.data(), now.size() * 4);
        CHECK(now == old, "a draw without a pixel program leaves the colour target alone");
    }
    { // 15c: depth clip range and clamping, with deko3d's SET_VIEWPORT_CLIP_CONTROL values (0x181D
      // without depth clamp, 0x101A with it). Depth-only ZF32 target cleared to 1, LESS_EQUAL.
      // (a) -1..1 (SET_VIEWPORT_Z_CLIP 0), viewport z scale 0.5 offset 0.5: vertex z -0.5 -> depth 0.25.
      // (b) 0..1, z 1.5 with 0x101A (XY clip, clamp): drawn, depth clamped to 1.0 (cleared to 0.75 first).
      // (c) the same with 0x181D (XYZ clip): clipped, the 0.75 stays.
        const BlockLinear zl{kW * 4, kH, 1, 0, 0};
        auto depth_rig = [&](Rig& r, float z) {
            r.Setup(colours, 1.0f, z);
            r.Inc(0x121C, {0});
            r.Depth(0x0A, kDepth);
            r.Inc(0x12CC, {1});
            r.Inc(0x12E8, {1});
            r.Inc(0x130C, {0x203});                                     // less or equal
        };
        auto clear_to = [&](Rig& r, float z) {
            r.ClearValues(0, 0, 0, 0, z, 0);
            r.Inc(0x10F8, {0});
            r.Inc(0x19D0, {0x01});
        };
        auto all_depth = [&](Rig& r, float want) {
            std::vector<u8> zmem(zl.size());
            r.Get(kDepth, zmem.data(), zmem.size());
            int bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    float d;
                    std::memcpy(&d, &zmem[zl.Offset(x * 4, y)], 4);
                    if (std::fabs(d - want) > 1e-6f) ++bad;
                }
            return bad;
        };
        {
            Rig r(&renderer);
            depth_rig(r, -0.5f);
            r.Inc(0x0D7C, {0});
            r.Inc(0x193C, {0x181D});
            r.Inc(0x0A08, {Fb(0.5f)});
            r.Inc(0x0A14, {Fb(0.5f)});
            clear_to(r, 1.0f);
            r.Draw();
            const bool ok = r.Submit(gap);
            { CHECK(ok, "-1..1 depth: %s", gap.c_str()); CHECK(all_depth(r, 0.25f) == 0, "-1..1 depth: z -0.5 at depth 0.25"); }
        }
        for (const u32 control : {0x101Au, 0x181Du}) {
            Rig r(&renderer);
            depth_rig(r, 1.5f);
            r.Inc(0x193C, {control});
            clear_to(r, 0.75f);
            r.Inc(0x130C, {0x207});                                     // always
            r.Draw();
            CHECK(r.Submit(gap), "depth clamp %x: %s", control, gap.c_str());
            CHECK(all_depth(r, control == 0x101A ? 1.0f : 0.75f) == 0, "depth beyond the far plane with %x: %s", control, control == 0x101A ? "clamped to 1" : "clipped");
        }
    }
    { // 15d: depth clamped at one plane only (XY clip, one of the clamps): beyond the other nothing is drawn
        const BlockLinear zl{kW * 4, kH, 1, 0, 0};
        for (int w_range = 0; w_range < 2; ++w_range)
            for (const auto [control, z, want] : {std::tuple(0x100Au, 1.5f, -1.0f), {0x100Au, -1.5f, 0.0f}, {0x1012u, 1.5f, 1.0f}, {0x1012u, -1.5f, -1.0f}, {0x100Au, 0.5f, 0.5f}}) {
                if (w_range && !dev->caps().depth_clip_control) continue;
                Rig r(&renderer);
                r.Setup(colours, 1.0f, z);
                r.Inc(0x121C, {0});
                r.Depth(0x0A, kDepth);
                r.Inc(0x12CC, {1});
                r.Inc(0x12E8, {1});
                r.Inc(0x193C, {control});
                if (w_range) { r.Inc(0x0D7C, {0}); r.Inc(0x0A08, {Fb(0.5f)}); r.Inc(0x0A14, {Fb(0.5f)}); }
                r.ClearValues(0, 0, 0, 0, 0.75f, 0);
                r.Inc(0x10F8, {0});
                r.Inc(0x19D0, {0x01});
                r.Inc(0x130C, {0x207});
                r.Draw();
                CHECK(r.Submit(gap), "one-sided depth clamp %x: %s", control, gap.c_str());
                float d = 0;
                r.Get(kDepth + zl.Offset(5 * 4, 5), &d, 4);
                const float expect = want < 0 ? 0.75f : w_range && z == 0.5f ? 0.75f : want;
                CHECK(std::fabs(d - expect) < 1e-6f, "one-sided depth clamp %x, z %g%s: %g, not %g", control, z, w_range ? " in -w..w" : "", d, expect);
            }
    }
    for (const u32 zfmt : {0x16u, 0x0Au, 0x19u}) { // 15: S8Z24, ZF32 and ZF32_X24S8 depth targets: clear, a passing and a failing draw
        Rig r(&renderer);
        r.Setup(colours, 0.25f, 0.5f);
        r.Target(0xD5, true, kW * 4);
        r.Depth(zfmt, kDepth);
        const u32 zb = zfmt == 0x19 ? 8 : 4;
        const BlockLinear zl{kW * zb, kH, 1, 0, 0};
        std::vector<u8> zmem(zl.size(), 0xCD);
        r.Put(kDepth, zmem.data(), zmem.size());
        r.ClearValues(0, 0, 0, 0, 0.625f, 0x5A);
        r.Inc(0x10F8, {0});
        r.Inc(0x19D0, {0x3F});                                          // colour, depth and stencil
        CHECK(r.Submit(gap), "depth clear (format %x): %s", zfmt, gap.c_str());
        r.Get(kDepth, zmem.data(), zmem.size());
        auto depth_at = [&](u32 x, u32 y) {
            u32 w;
            std::memcpy(&w, &zmem[zl.Offset(x * zb, y)], 4);
            return zfmt != 0x16 ? std::bit_cast<float>(w) : (w & 0xFFFFFF) / 16777215.0f;
        };
        auto stencil_at = [&](u32 x, u32 y) { u32 w; std::memcpy(&w, &zmem[zl.Offset(x * zb, y) + (zfmt == 0x19 ? 4 : 0)], 4); return zfmt == 0x19 ? w ^ 0xCDCDCD00 : w >> 24; }; // (bits 31:8 are kept)
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                if (std::fabs(depth_at(x, y) - 0.625f) > 1e-6f) ++bad;
                if (zfmt != 0x0A && stencil_at(x, y) != 0x5A) ++bad;
            }
        CHECK(bad == 0, "depth clear (format %x): %d values differ", zfmt, bad);
        r.Inc(0x12CC, {1});                                             // SET_DEPTH_TEST
        r.Inc(0x12E8, {1});                                             // SET_DEPTH_WRITE
        r.Inc(0x130C, {0x201});                                         // SET_DEPTH_FUNC: less
        r.Draw();                                                       // z 0.5 < 0.625: drawn, depth 0.5 written
        CHECK(r.Submit(gap), "depth-tested draw: %s", gap.c_str());
        auto px = read_px(r);
        r.Get(kDepth, zmem.data(), zmem.size());
        bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                float e[3];
                Expected(colours, x, y, e);
                for (int c = 0; c < 3; ++c) if (std::fabs(px[(y * kW + x) * 4 + c] - e[c] * 255.0f) > 1.01f) ++bad;
                if (std::fabs(depth_at(x, y) - 0.5f) > 1.0f / 16777215.0f + 1e-7f) ++bad;
                if (zfmt != 0x0A && stencil_at(x, y) != 0x5A) ++bad;
            }
        CHECK(bad == 0, "passing depth test (format %x): %d values differ", zfmt, bad);
        // a second triangle further away (z 0.75) in another colour: it fails the test everywhere
        const float other[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
        r.Setup(other, 0.25f, 0.75f);
        r.Draw();
        CHECK(r.Submit(gap), "failing depth test: %s", gap.c_str());
        CHECK(read_px(r) == px, "failing depth test (format %x): pixels unchanged", zfmt);
    }

    for (const u32 zfmt : {0x19u, 0x16u, 0x17u}) { // 16 (S8Z24 and ZF32_X24S8; S8, where the depth test finds no depth): stencil: a stencil-only clear inside a rectangle, then a draw that passes only where the stencil equals 0x5A
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xD5, true, kW * 4);
        r.Depth(zfmt, kDepth);
        const u32 zb = zfmt == 0x19 ? 8 : zfmt == 0x17 ? 1 : 4;
        std::vector<u8> px0(kW * kH * 4, 0x33);
        r.Put(kTarget, px0.data(), px0.size());
        r.ClearValues(0, 0, 0, 0, 1.0f, 0);
        r.Inc(0x10F8, {0});
        r.Inc(0x19D0, {0x3});                                           // depth 1.0 and stencil 0 everywhere
        r.ClearValues(0, 0, 0, 0, 1.0f, 0x5A);
        r.Inc(0x0D6C, {(50u << 16) | 10u, (30u << 16) | 2u});
        r.Inc(0x10F8, {0x10});
        r.Inc(0x19D0, {0x2});                                           // stencil 0x5A inside the rectangle
        r.Inc(0x1380, {1, 0x1E00, 0x1E00, 0x1E02, 0x202, 0x5A, 0xFF, 0xFF}); // test on: keep, keep, increment (clamped); EQUAL 0x5A
        if (zfmt == 0x17) { r.Inc(0x12CC, {1}); r.Inc(0x130C, {0x200}); }   // a depth test that never passes
        r.Draw();
        CHECK(r.Submit(gap), "stencil draw: %s", gap.c_str());
        const BlockLinear zl{kW * zb, kH, 1, 0, 0};
        std::vector<u8> zmem(zl.size());
        r.Get(kDepth, zmem.data(), zmem.size());
        auto px = read_px(r);
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const bool in = x >= 10 && x < 50 && y >= 2 && y < 30;
                u32 w;
                std::memcpy(&w, &zmem[zl.Offset(x * zb, y) & ~u64{3}], 4);
                if (zfmt == 0x19) bad += zmem[zl.Offset(x * 8, y) + 4] != (in ? 0x5B : 0) || std::bit_cast<float>(w) != 1.0f;
                else if (zfmt == 0x17) bad += zmem[zl.Offset(x, y)] != (in ? 0x5B : 0);
                else if ((w >> 24) != (in ? 0x5Bu : 0u) || (w & 0xFFFFFF) != 0xFFFFFF) ++bad;
                const u8* p = &px[(y * kW + x) * 4];
                if (in) {
                    float e[3];
                    Expected(colours, x, y, e);
                    for (int c = 0; c < 3; ++c) if (std::fabs(p[c] - e[c] * 255.0f) > 1.01f) ++bad;
                } else if (p[0] != 0x33 || p[3] != 0x33) {
                    ++bad;
                }
            }
        CHECK(bad == 0, "stencil test: %d values differ", bad);
        // two-sided: front ALWAYS / REPLACE with 0x11, back (SET_BACK_STENCIL_*) ALWAYS / REPLACE with 0x22. The
        // triangle winds clockwise in framebuffer coordinates: front-facing under SET_FRONT_FACE CW, back under CCW
        auto stencil_at = [&](u32 x, u32 y) { u32 w = 0; if (zb == 1) { r.Get(kDepth + zl.Offset(x, y), &w, 1); return w; } r.Get(kDepth + zl.Offset(x * zb, y) + (zb - 4), &w, 4); return zb == 8 ? w & 0xFF : w >> 24; };
        r.Inc(0x1380, {1, 0x1E00, 0x1E00, 0x1E01, 0x207, 0x11, 0xFF, 0xFF});
        r.Inc(0x0F54, {0x22, 0xFF, 0xFF});
        r.Inc(0x1594, {1, 0x1E00, 0x1E00, 0x1E01, 0x207});
        r.Inc(0x191C, {0x900});
        r.Draw();
        CHECK(r.Submit(gap) && stencil_at(5, 5) == 0x11 && stencil_at(60, 30) == 0x11, "two-sided stencil, front face (CW): %s (%x)", gap.c_str(), stencil_at(5, 5));
        r.Inc(0x191C, {0x901});
        r.Draw();
        CHECK(r.Submit(gap) && stencil_at(5, 5) == 0x22 && stencil_at(60, 30) == 0x22, "two-sided stencil, back face (CCW): %s (%x)", gap.c_str(), stencil_at(5, 5));
    }

    { // 17: facing (front face, culling, SET_WINDOW_ORIGIN FLIP_Y, the front-face input). The rule NEXUS applies
      // (docs/stage2/RENDERER.md, "Front face"): winding in framebuffer coordinates (+Y down) after the viewport
      // transform, SET_FRONT_FACE CCW = Vulkan's counter-clockwise, FLIP_Y reverses it. These checks show that
      // NEXUS applies that rule; they cannot confirm the rule itself (lavapipe is not the hardware).
      // The full-screen triangle (-1,-1), (3,-1), (-1,3) lands at (0,0), (2W,0), (0,2H): clockwise on screen.
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        auto drawn = [&](u32 front, u32 cull_face, u32 origin, bool flip_viewport) {
            std::vector<u8> zero(kW * kH * 4, 0);
            r.Put(kTarget, zero.data(), zero.size());
            r.Inc(0x191C, {front});
            r.Inc(0x1918, {cull_face ? 1u : 0u});
            r.Inc(0x1920, {cull_face});
            r.Inc(0x13AC, {origin});
            const float sy = flip_viewport ? -(kH / 2.0f) : kH / 2.0f;
            r.Inc(0x0A00, {Fb(kW / 2.0f), Fb(sy), Fb(1.0f), Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(0.0f)});
            r.Draw();
            if (!r.Submit(gap)) return -1;
            std::vector<u8> px(kW * kH * 4);
            r.Get(kTarget, px.data(), px.size());
            int n = 0;
            for (u32 i = 0; i < kW * kH; ++i) n += px[i * 4 + 3] != 0;
            return n;
        };
        const int all = static_cast<int>(kW * kH);
        CHECK(drawn(0x900, 0x405, 0, false) == all, "facing: CW front, cull back: the clockwise triangle drawn");
        CHECK(drawn(0x901, 0x405, 0, false) == 0, "facing: CCW front, cull back: the clockwise triangle culled");
        CHECK(drawn(0x901, 0x404, 0, false) == all, "facing: CCW front, cull front: drawn");
        CHECK(drawn(0x901, 0x408, 0, false) == 0, "facing: cull front and back: nothing drawn");
        CHECK(drawn(0x901, 0x405, 0, true) == all, "facing: a negative viewport Y scale reverses the winding (drawn)");
        CHECK(drawn(0x901, 0x405, 0x10, false) == all, "facing: SET_WINDOW_ORIGIN FLIP_Y reverses the winding (drawn)");
        CHECK(drawn(0x900, 0x405, 0x10, false) == 0, "facing: FLIP_Y with CW front: culled");
        CHECK(drawn(0x900, 0x405, 1, false) == 0 && drawn(0x901, 0x405, 1, false) == all, "facing: the lower-left origin turns the picture over, and the winding with it: %s", gap.c_str());
    }
    { // 17c: SET_WINDOW_ORIGIN LOWER_LEFT: viewports, scissors and clear areas count rows from the bottom of the surface clip
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        std::vector<u8> px(kW * kH * 4);
        auto rows = [&] { // which rows have something in them: the first and the last, -1 for none
            r.Get(kTarget, px.data(), px.size());
            int first = -1, last = -1;
            for (int y = 0; y < int(kH); ++y) for (u32 x = 0; x < kW; ++x) if (px[(u32(y) * kW + x) * 4 + 3]) { if (first < 0) first = y; last = y; }
            return std::pair(first, last);
        };
        auto wipe = [&] { std::fill(px.begin(), px.end(), u8{0}); r.Put(kTarget, px.data(), px.size()); };
        r.Inc(0x13AC, {1});
        r.Inc(0x0E00, {1, kW << 16, 10u << 16 | 2});                     // SET_SCISSOR 0: rows 2 to 9 from the bottom
        wipe(); r.Draw();
        CHECK(r.Submit(gap), "lower-left origin: %s", gap.c_str());
        auto got = rows();
        CHECK(got == std::pair(int(kH) - 10, int(kH) - 3), "lower-left scissor: rows %d to %d", got.first, got.second);
        r.Inc(0x0E00, {0});
        // a viewport over the bottom 8 rows: 8 high, its centre at 4 (the triangle is the lower left half of it, and beyond)
        r.Inc(0x0A00, {Fb(kW / 2.0f), Fb(4.0f), Fb(1.0f), Fb(kW / 2.0f), Fb(4.0f), Fb(0.0f)});
        wipe(); r.Draw();
        CHECK(r.Submit(gap), "lower-left viewport: %s", gap.c_str());
        got = rows();
        CHECK(got == std::pair(int(kH) - 8, int(kH) - 1), "lower-left viewport: rows %d to %d", got.first, got.second);
        r.Inc(0x0D6C, {kW << 16, 5u << 16 | 1});                         // SET_CLEAR_RECT: rows 1 to 4 from the bottom
        r.ClearValues(1, 1, 1, 1, 1.0f, 0);
        r.Inc(0x10F8, {0x10});
        wipe(); r.Inc(0x19D0, {0x3C});
        CHECK(r.Submit(gap), "lower-left clear: %s", gap.c_str());
        got = rows();
        CHECK(got == std::pair(int(kH) - 5, int(kH) - 2), "lower-left clear: rows %d to %d", got.first, got.second);
    }
    { // 17d: the viewport transform off (SET_VIEWPORT_SCALE_OFFSET 0): the positions are pixels
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        const float pos[3][2] = {{8, 4}, {24, 4}, {8, 20}};
        for (int i = 0; i < 3; ++i) r.Put(kVerts + 32 * u64(i), pos[i], 8);
        r.Inc(0x192C, {0});
        r.Inc(0x0A00, {Fb(1.0f), Fb(1.0f), Fb(1.0f), Fb(1.0f), Fb(1.0f), Fb(0.0f)}); // (not used)
        r.Draw();
        CHECK(r.Submit(gap), "no viewport transform: %s", gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int n = 0, outside = 0;
        for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) if (px[(y * kW + x) * 4 + 3]) { ++n; outside += x < 8 || y < 4 || x + y >= 28; }
        CHECK(n >= 120 && n <= 136 && !outside, "no viewport transform: %d pixels, %d outside the triangle", n, outside);
    }
    { // 17e: several targets: one that is off (format 0), the second output's own, all with output 0 (SET_CT_MRT_ENABLE
      // off), a clear by position in a reordered list; and no target at all
        const u64 second = kTarget + 0x4000, third = kTarget + 0x8000;
        auto set = [&](Rig& r, u32 n, u64 at, u32 format) { r.Inc(0x0800 + 64 * n, {u32(at >> 32), u32(at), kW * 4, kH, format, 1u << 12}); };
        auto pixel = [&](Rig& r, u64 at) { u32 v = 0; r.Get(at + (kW * 5 + 7) * 4, &v, 4); return v; };
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        const auto ps = shader_programs::PixelTwoColours();
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        std::vector<u8> zero(0xC000, 0);
        r.Put(kTarget, zero.data(), zero.size());
        set(r, 0, kTarget, 0); set(r, 1, second, 0xD5); set(r, 2, third, 0xD5);
        r.Inc(0x121C, {2u | 0u << 4 | 1u << 7});                         // CT_SELECT: targets 0 and 1
        r.Draw();
        CHECK(r.Submit(gap), "a target that is off: %s", gap.c_str());
        const u32 two = pixel(r, second);
        CHECK(pixel(r, kTarget) == 0 && two != 0, "a target that is off: %08x, %08x", pixel(r, kTarget), two);
        set(r, 0, kTarget, 0xD5);
        r.Draw();
        CHECK(r.Submit(gap), "two targets: %s", gap.c_str());
        const u32 one = pixel(r, kTarget);
        CHECK(one != two && pixel(r, second) == two, "two targets, two colours: %08x, %08x", one, pixel(r, second));
        r.Inc(0x0FAC, {0});
        r.Inc(0x121C, {3u | 0u << 4 | 1u << 7 | 2u << 10});
        r.Draw();
        CHECK(r.Submit(gap), "output 0 to every target: %s", gap.c_str());
        CHECK(pixel(r, kTarget) == one && pixel(r, second) == one && pixel(r, third) == one, "output 0 to every target: %08x %08x %08x", pixel(r, kTarget), pixel(r, second), pixel(r, third));
        r.Inc(0x0FAC, {1});
        r.Inc(0x121C, {2u | 2u << 4 | 0u << 7});                         // position 1 is target 0
        r.ClearValues(0, 0, 0, 0, 1.0f, 0);
        r.Inc(0x10F8, {0});
        r.Inc(0x19D0, {0x3C | 1u << 6});
        CHECK(r.Submit(gap), "a clear by position: %s", gap.c_str());
        CHECK(pixel(r, kTarget) == 0 && pixel(r, third) == one, "a clear by position: %08x %08x", pixel(r, kTarget), pixel(r, third));
        r.Inc(0x121C, {0});                                              // nothing to draw to: the draw runs, its samples are counted
        const u64 report = kGpu + 0xC8000;
        r.Inc(0x1530, {1});                                              // CLEAR_REPORT_VALUE ZPASS_PIXEL_CNT
        r.Draw();
        r.Inc(0x1B00, {u32(report >> 32), u32(report), 0, 2u | 2u << 23});
        CHECK(r.Submit(gap), "no targets: %s", gap.c_str());
        u64 samples = 0;
        r.Get(report, &samples, 8);
        CHECK(samples == kW * kH, "no targets: %llu samples counted", static_cast<unsigned long long>(samples));
    }
    { // 17f: SET_PRIMITIVE_TOPOLOGY_CONTROL: the topology comes from SET_PRIMITIVE_TOPOLOGY, whatever BEGIN says
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        auto pixels = [&](u32 topology) {
            std::vector<u8> px(kW * kH * 4, 0);
            r.Put(kTarget, px.data(), px.size());
            r.Inc(0x1948, {1});
            r.Inc(0x1970, {topology});
            r.Inc(0x1618, {0}); r.Inc(0xD74, {0}); r.Inc(0xD78, {3}); r.Inc(0x1614, {0}); // three points
            if (!r.Submit(gap)) return -1;
            r.Get(kTarget, px.data(), px.size());
            int n = 0;
            for (u32 i = 0; i < kW * kH; ++i) n += px[i * 4 + 3] != 0;
            return n;
        };
        const int all = int(kW * kH), list = pixels(4), legacy = pixels(0x1003), begin = pixels(0), points = pixels(1);
        CHECK(list == all && legacy == all && begin <= 1 && points == begin, "a topology of its own: %d %d %d %d %s", list, legacy, begin, points, gap.c_str());
        CHECK(pixels(0x77) == -1 && gap.find("SET_PRIMITIVE_TOPOLOGY 0x77") != std::string::npos, "an unknown one is refused: %s", gap.c_str());
    }
    { // 17g: DRAW_TEXTURE: a texture's rectangle without programs of the guest's, twice as large, blended, in either origin
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        u32 texels[4][16] = {};                                          // 4 x 4, pitch 64
        for (u32 y = 0; y < 4; ++y) for (u32 x = 0; x < 4; ++x) texels[y][x] = 0xFF000000 | (x * 60) | (y * 60) << 8;
        r.Put(kTexture, texels, sizeof texels);
        const auto header = tic_tsc::Pitch(0x08, 2, kTexture, 4, 4, 64);
        const auto nearest = tic_tsc::Sampler(1, 1, 1);
        r.Put(kTicPool + 2 * 32, header.w, 32);
        r.Put(kTscPool + 1 * 32, nearest.w, 32);
        r.Inc(0x1574, {u32(kTicPool >> 32), u32(kTicPool), 7});
        r.Inc(0x155C, {u32(kTscPool >> 32), u32(kTscPool), 7});
        std::vector<u32> px(kW * kH);
        auto rectangle = [&](int x, int y, int w, int h, int u, int v, int texels_for_a_pixel_shift) {
            const u32 step = texels_for_a_pixel_shift ? 0x80000000u : 0u, whole = texels_for_a_pixel_shift ? 0 : 1;
            std::fill(px.begin(), px.end(), 0u);
            r.Put(kTarget, px.data(), px.size() * 4);
            r.Inc(0x1080, {u32(x * 4096), u32(y * 4096), u32(w * 4096), u32(h * 4096), step, whole, step, whole, 1, 2, u32(u * 4096), u32(v * 4096)});
            const bool ok = r.Submit(gap);
            r.Get(kTarget, px.data(), px.size() * 4);
            return ok;
        };
        auto wrong = [&](int x0, int y0, int w, int h, int u, int v, int shift, u32 alpha_and) {
            int bad = 0;
            for (int y = 0; y < int(kH); ++y) for (int x = 0; x < int(kW); ++x) {
                const bool in = x >= x0 && x < x0 + w && y >= y0 && y < y0 + h;
                const u32 tx = u32(u + ((x - x0) >> shift)), ty = u32(v + ((y - y0) >> shift));
                bad += px[u32(y) * kW + u32(x)] != (in ? (0xFF000000 | (tx * 60) | (ty * 60) << 8) & alpha_and : 0u);
            }
            return bad;
        };
        CHECK(rectangle(10, 6, 8, 8, 0, 0, 1), "DRAW_TEXTURE: %s", gap.c_str());
        CHECK(wrong(10, 6, 8, 8, 0, 0, 1, ~0u) == 0, "DRAW_TEXTURE, twice as large: %d wrong pixels (%08x)", wrong(10, 6, 8, 8, 0, 0, 1, ~0u), px[6 * kW + 10]);
        CHECK(rectangle(3, 20, 2, 3, 1, 1, 0) && wrong(3, 20, 2, 3, 1, 1, 0, ~0u) == 0, "DRAW_TEXTURE, a part of the texture: %s", gap.c_str());
        r.Inc(0x1A00, {0x1001});                                         // SET_CT_WRITE: red and alpha
        CHECK(rectangle(3, 20, 4, 4, 0, 0, 0) && wrong(3, 20, 4, 4, 0, 0, 0, 0xFF0000FF) == 0, "DRAW_TEXTURE with a write mask: %s", gap.c_str());
        r.Inc(0x1A00, {0x1111});
        r.Inc(0x13AC, {1});
        CHECK(rectangle(3, 20, 4, 4, 0, 0, 0) && wrong(3, int(kH) - 20, 4, 4, 0, 0, 0, ~0u) == 0, "DRAW_TEXTURE, lower-left origin: %s", gap.c_str());
        r.Draw();                                                        // the guest's own state is as it was
        CHECK(r.Submit(gap), "a draw after DRAW_TEXTURE: %s", gap.c_str());
        r.Get(kTarget, px.data(), px.size() * 4);
        CHECK(px[0] != 0 && px[kW * kH - 1] != 0, "a draw after DRAW_TEXTURE: %08x %08x", px[0], px[kW * kH - 1]);
    }
    { // 17a: an unknown SET_FRONT_FACE value with culling on: refused (a stopped channel stays stopped, hence its own rig)
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        r.Inc(0x191C, {0x902});
        r.Inc(0x1918, {1});
        r.Inc(0x1920, {0x405});
        r.Draw();
        CHECK(!r.Submit(gap) && gap.find("SET_FRONT_FACE") != std::string::npos, "facing: an unknown front face refused: %s", gap.c_str());
    }
    { // 17b: the front-face input (a[0x3FC]: all ones when front-facing, zero otherwise) into an R32_UINT target
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        const auto ps = shader_programs::PixelFrontFace();
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        r.Target(0xE4, true, kW * 4);
        auto value = [&](u32 front, bool flip_viewport) {
            r.Inc(0x191C, {front});
            const float sy = flip_viewport ? -(kH / 2.0f) : kH / 2.0f;
            r.Inc(0x0A00, {Fb(kW / 2.0f), Fb(sy), Fb(1.0f), Fb(kW / 2.0f), Fb(kH / 2.0f), Fb(0.0f)});
            const u32 fill = 0x12345678;
            for (u32 i = 0; i < kW * kH; ++i) r.Put(kTarget + i * 4, &fill, 4);
            r.Draw();
            if (!r.Submit(gap)) return 0x0BADu;
            u32 a = 0, b = 0;
            r.Get(kTarget, &a, 4);
            r.Get(kTarget + (u64{kH - 1} * kW + kW - 1) * 4, &b, 4);
            return a == b ? a : 0x0BAD0u;
        };
        CHECK(value(0x900, false) == 0xFFFFFFFFu, "front-face input: front (CW triangle, CW front): %s %x", gap.c_str(), value(0x900, false));
        CHECK(value(0x901, false) == 0u, "front-face input: back (CCW front)");
        CHECK(value(0x901, true) == 0xFFFFFFFFu, "front-face input: front again with the viewport flipped");
    }

    { // 17b2: draw state. The vertex id, the base vertex of a draw without indices, the provoking vertex, depth bias,
      // polygon mode, depth bounds, window clip rectangles, clip planes, the second blend source, read-only depth and
      // conservative rasterisation.
        const auto& caps = dev->caps();
        struct V { float x, y; float c[4]; };
        auto put = [&](Rig& r, const std::vector<V>& vs, float z = 0.5f) {
            std::vector<float> v;
            for (const V& p : vs) v.insert(v.end(), {p.x / (kW / 2.0f) - 1.0f, p.y / (kH / 2.0f) - 1.0f, z, 1.0f, p.c[0], p.c[1], p.c[2], p.c[3]});
            r.Put(kVerts, v.data(), v.size() * 4);
            r.Inc(0x1F00, {u32((kVerts + v.size() * 4 - 1) >> 32), u32(kVerts + v.size() * 4 - 1)});
        };
        auto go = [&](Rig& r, u32 topo, u32 first, u32 count) { r.Inc(0x1618, {topo}); r.Inc(0xD74, {first}); r.Inc(0xD78, {count}); r.Inc(0x1614, {0}); };
        auto wipe = [&](Rig& r) { std::vector<u8> zero(kW * kH * 4, 0); r.Put(kTarget, zero.data(), zero.size()); };
        std::vector<u32> px(kW * kH);
        auto fetch = [&](Rig& r) { r.Get(kTarget, px.data(), px.size() * 4); };
        auto count = [&] { int n = 0; for (u32 v : px) n += v != 0; return n; };
        { // vertex ids: four points, each writes id + 1 (the target's clear value is 0: the id itself is compared)
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            const auto vs = shader_programs::VertexId(), ps = shader_programs::PixelFlat();
            r.Put(kRegion, vs.data(), vs.size());
            r.Put(kRegion + 0x400, ps.data(), ps.size());
            r.Target(0xE4, true, kW * 4);
            r.Inc(0x1518, {Fb(1.0f)});
            std::vector<V> pts;
            for (u32 i = 0; i < 6; ++i) pts.push_back({8.0f * (i + 1) + 0.5f, 4.5f, {}});
            put(r, pts);
            auto ids = [&](const char* what, std::vector<std::pair<u32, u32>> want) { // the point's number, and its id
                std::vector<u32> fill(kW * kH, 0xEEEEEEEE);
                r.Put(kTarget, fill.data(), fill.size() * 4);
                return [&, what, want] {
                    CHECK(r.Submit(gap), "%s: %s", what, gap.c_str());
                    fetch(r);
                    int drawn = 0;
                    for (u32 v : px) drawn += v != 0xEEEEEEEE;
                    bool ok = drawn == static_cast<int>(want.size());
                    for (auto [p, id] : want) ok &= px[4 * kW + 8 * (p + 1)] == id;
                    CHECK(ok, "%s: %d points, ids %x %x %x %x %x %x", what, drawn, px[4 * kW + 8], px[4 * kW + 16], px[4 * kW + 24], px[4 * kW + 32], px[4 * kW + 40], px[4 * kW + 48]);
                };
            };
            { auto done = ids("vertex ids of an array from 0", {{1, 0}, {2, 1}, {3, 2}}); go(r, 0, 1, 3); done(); }
            r.Inc(0x164C, {0x1000}); // SET_DA_OUTPUT VERTEX_ID_USES_ARRAY_START
            { auto done = ids("vertex ids of an array from its start", {{1, 1}, {2, 2}, {3, 3}}); go(r, 0, 1, 3); done(); }
            r.Inc(0x1434, {2}); // the base vertex is added without indices too
            { auto done = ids("an array with a base vertex", {{3, 1}, {4, 2}}); go(r, 0, 1, 2); done(); }
            const u32 idx[3] = {2, 0, 1};
            r.Put(kIndices, idx, sizeof idx);
            r.Inc(0x17C8, {u32(kIndices >> 32), u32(kIndices), u32((kIndices + 11) >> 32), u32(kIndices + 11), 2, 0});
            auto indexed = [&] { r.Inc(0x1618, {0}); r.Inc(0x17E0, {3}); r.Inc(0x1614, {0}); };
            { auto done = ids("vertex ids are the indices", {{4, 2}, {2, 0}, {3, 1}}); indexed(); done(); }
            r.Inc(0x1118, {2}); // SET_VERTEX_ID_BASE, as deko3d's indexed draws with a vertex offset
            { auto done = ids("vertex ids with their base", {{4, 4}, {2, 2}, {3, 3}}); indexed(); done(); }
        }
        { // the provoking vertex: flat colours of triangles, quads, quad strips and polygons, last and first
            for (bool last : {true, false}) {
                if (last && !caps.provoking_vertex_last) continue;
                Rig r(&renderer);
                r.Setup(colours, 1.0f);
                const auto ps = shader_programs::PixelFlat();
                r.Put(kRegion + 0x400, ps.data(), ps.size());
                r.Target(0xD5, true, kW * 4);
                r.Inc(0x1684, {last});
                const float g = 1.0f / 255;
                std::vector<V> q; // colour = the vertex's number + 1 in red
                const float at[8][2] = {{8, 4}, {24, 4}, {24, 20}, {8, 20}, {32, 4}, {48, 4}, {48, 20}, {32, 20}};
                for (u32 i = 0; i < 8; ++i) q.push_back({at[i][0], at[i][1], {(i + 1) * g, 0, 0, 1}});
                put(r, q);
                auto reds = [&](u32 topo, u32 n, bool holes = false) { // the red values in the two rectangles; 0xFFFF where one has several
                    wipe(r);
                    go(r, topo, 0, n);
                    if (!r.Submit(gap)) return std::pair<u32, u32>{0xBAD, 0xBAD};
                    fetch(r);
                    u32 v[2] = {};
                    for (u32 side = 0; side < 2; ++side)
                        for (u32 y = 4; y < 20; ++y) for (u32 x = 8 + 24 * side; x < 24 + 24 * side; ++x) {
                            const u32 c = px[y * kW + x] & 0xFF;
                            if (holes && !c) continue;
                            v[side] = !v[side] || v[side] == c ? c : 0xFFFF;
                        }
                    return std::pair<u32, u32>{v[0], v[1]};
                };
                const char* const which = last ? "last" : "first";
                auto same = [&](const char* what, std::pair<u32, u32> got, u32 a, u32 b) { CHECK(got.first == a && got.second == b, "flat colours of %s, %s vertex: %u %u: %s", what, which, got.first, got.second, gap.c_str()); };
                same("quads", reds(7, 8), last ? 4 : 1, last ? 8 : 5);
                same("a polygon", reds(9, 4), 1, 0);
                same("a triangle", reds(4, 3, true), last ? 3 : 1, 0);
                std::swap(q[2], q[3]); // as a strip: 8,4 24,4 8,20 24,20
                put(r, q);
                same("a quad strip", reds(8, 4), last ? 3 : 1, 0); // (its last vertex is the one swapped in: number 3)
            }
        }
        { // depth bias on a ZF32 target: z 0.5 and 2^10 steps of 2^-24
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Inc(0x121C, {0});
            const u64 kDepth = kGpu + 0xF0000;
            r.Depth(0x0A, kDepth);
            r.ClearValues(0, 0, 0, 0, 1.0f, 0);
            r.Inc(0x12CC, {1}); r.Inc(0x12E8, {1}); r.Inc(0x130C, {0x207}); // depth test, writes, always
            r.Inc(0x15BC, {Fb(2048.0f)}); // SET_DEPTH_BIAS: 1024 steps
            float d = 0;
            auto depth = [&] { r.Inc(0x19D0, {1}); r.Draw(); if (!r.Submit(gap)) return -1.0f; r.Get(kDepth, &d, 4); return d; };
            CHECK(depth() == 0.5f, "a depth bias that is off: %.9g %s", d, gap.c_str());
            r.Inc(0x0DC8, {1}); // SET_POLY_OFFSET_FILL
            CHECK(depth() == 0.5f + 1024.0f / 16777216.0f, "a depth bias of 1024 steps: %.9g %s", d, gap.c_str());
            if (caps.depth_bias_clamp) {
                r.Inc(0x187C, {Fb(1.0f / 32768.0f)});
                CHECK(depth() == 0.5f + 1.0f / 32768.0f, "a depth bias with its clamp: %.9g %s", d, gap.c_str());
                r.Inc(0x187C, {0});
            }
            r.Inc(0x0DC8, {0}); r.Inc(0x0DC4, {1}); // for lines only: not this triangle
            CHECK(depth() == 0.5f, "a depth bias for polygons drawn as lines: %.9g %s", d, gap.c_str());
            // read-only depth (SET_ZT_READ_ONLY ENABLE_Z): the clear value stays
            r.Inc(0x07F8, {1});
            CHECK(depth() == 1.0f, "a read-only depth target: %.9g %s", d, gap.c_str());
            r.Inc(0x07F8, {0});
            if (caps.depth_bounds) { // the depth bounds test, against what is stored: 0.5
                CHECK(depth() == 0.5f, "depth 0.5 before the bounds test");
                auto bounds = [&](float lo, float hi) { // draws z 0.5 over a target cleared to 0.75
                    r.ClearValues(0, 0, 0, 0, 0.75f, 0);
                    r.Inc(0x0F9C, {Fb(lo), Fb(hi)});
                    r.Inc(0x19BC, {1});
                    const float z = depth();
                    r.Inc(0x19BC, {0});
                    return z;
                };
                CHECK(bounds(0.7f, 0.8f) == 0.5f, "the stored depth is inside the bounds: %.9g %s", d, gap.c_str());
                CHECK(bounds(0.8f, 1.0f) == 0.75f, "the stored depth is outside the bounds: %.9g %s", d, gap.c_str());
            } else std::printf("depth bounds: not on this device\n");
        }
        { // polygon mode, window rectangles, conservative rasterisation
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Target(0xD5, true, kW * 4);
            r.Inc(0x13B0, {Fb(1.0f)});
            const float w[4] = {1, 1, 1, 1};
            auto white = [&](float x, float y) { return V{x, y, {w[0], w[1], w[2], w[3]}}; };
            put(r, {white(4.5f, 4.5f), white(44.5f, 4.5f), white(4.5f, 24.5f)});
            auto pixels = [&](u32 topo, u32 n) { wipe(r); go(r, topo, 0, n); if (!r.Submit(gap)) return -1; fetch(r); return count(); };
            const int filled = pixels(4, 3);
            CHECK(filled > 300, "a filled triangle: %d", filled);
            if (caps.fill_mode_non_solid) {
                r.Inc(0x0DAC, {0x1B01, 0x1B01});
                const int lines = pixels(4, 3);
                CHECK(lines > 60 && lines < 120 && px[4 * kW + 20] && !px[10 * kW + 10], "a triangle drawn as lines: %d pixels %s", lines, gap.c_str());
                r.Inc(0x0DAC, {0x1B00, 0x1B00});
                r.Inc(0x1518, {Fb(1.0f)});
                const int points = pixels(4, 3);
                CHECK(points == 3, "a triangle drawn as points: %d pixels %s", points, gap.c_str());
                // the two sides filled in different ways: one winding as lines, the other filled
                r.Inc(0x0DAC, {0x1B01, 0x1B02});
                const int side = pixels(4, 3);
                put(r, {white(4.5f, 4.5f), white(4.5f, 24.5f), white(44.5f, 4.5f)});
                const int other = pixels(4, 3);
                CHECK(std::min(side, other) == lines && std::max(side, other) == filled, "front as lines, back filled: %d and %d pixels %s", side, other, gap.c_str());
                r.Inc(0x0DAC, {0x1B02, 0x1B02});
            }
            r.Draw(); // (the state is back)
            if (caps.max_discard_rectangles >= 2) {
                r.Inc(0x0D00, {8u | 16u << 16, 4u | 12u << 16, 20u | 24u << 16, 6u | 8u << 16}); // two rectangles: 8..16 x 4..12, 20..24 x 6..8
                r.Inc(0x194C, {1, 0});
                put(r, {white(-64.0f, 0), white(192.0f, 0), white(-64.0f, 192.0f)}); // (covers it all)
                CHECK(pixels(4, 3) == 8 * 8 + 4 * 2 && px[4 * kW + 8] && !px[4 * kW + 7] && px[7 * kW + 23], "inside two window rectangles: %d pixels %s", count(), gap.c_str());
                r.Inc(0x1950, {1});
                CHECK(pixels(4, 3) == static_cast<int>(kW * kH) - 72 && !px[4 * kW + 8], "outside of them: %d pixels %s", count(), gap.c_str());
                r.Inc(0x1950, {2});
                CHECK(pixels(4, 3) == 0, "SET_WINDOW_CLIP_TYPE CLIPALL: %d pixels %s", count(), gap.c_str());
                r.Inc(0x194C, {0});
            } else std::printf("window rectangles: not on this device\n");
            put(r, {white(10.1f, 10.1f), white(10.4f, 10.1f), white(10.1f, 10.4f)}); // inside pixel (10, 10), away from its centre
            CHECK(pixels(4, 3) == 0, "a triangle without a pixel centre draws nothing");
            r.Inc(0x1148, {1});
            const int conservative = pixels(4, 3);
            if (caps.conservative_raster) CHECK(conservative >= 1 && px[10 * kW + 10], "conservatively, its pixel: %d %s", conservative, gap.c_str());
            else CHECK(conservative == 0, "without the extension: as an ordinary triangle (%d) %s", conservative, gap.c_str());
        }
        { // clip distances clip only when their plane is on (SET_USER_CLIP_ENABLE): distance 1 is attribute 1's w
            Rig r(&renderer);
            const float side[3][4] = {{1, 1, 1, -1}, {1, 1, 1, 3}, {1, 1, 1, -1}}; // positive in the right half
            r.Setup(side, 1.0f);
            const auto vs = shader_programs::VertexClip();
            r.Put(kRegion, vs.data(), vs.size());
            r.Target(0xD5, true, kW * 4);
            auto pixels = [&] { wipe(r); r.Draw(); if (!r.Submit(gap)) return -1; fetch(r); return count(); };
            CHECK(pixels() == static_cast<int>(kW * kH), "no clip plane is on: %d pixels %s", count(), gap.c_str());
            r.Inc(0x1510, {1});
            CHECK(pixels() == static_cast<int>(kW * kH), "another clip plane is on: %d pixels %s", count(), gap.c_str());
            r.Inc(0x1510, {2});
            CHECK(pixels() == static_cast<int>(kW / 2 * kH) && !px[31] && px[32], "clip plane 1 is on: %d pixels %s", count(), gap.c_str());
        }
        { // a negative viewport X scale mirrors, and the viewport's coordinate swizzle turns
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Target(0xD5, true, kW * 4);
            std::vector<V> t = {{8, 4, {1, 1, 1, 1}}, {24, 4, {1, 1, 1, 1}}, {8, 12, {1, 1, 1, 1}}}; // the right angle at (8, 4)
            put(r, t);
            auto at = [&](u32 x, u32 y) { return px[y * kW + x] != 0; };
            wipe(r); r.Draw();
            CHECK(r.Submit(gap), "a small triangle: %s", gap.c_str());
            fetch(r);
            const int plain = count();
            CHECK(plain > 40 && at(9, 5) && !at(54, 5), "a small triangle: %d pixels", plain);
            r.Inc(0x0A00, {Fb(-32.0f)});
            wipe(r); r.Draw();
            CHECK(r.Submit(gap), "a negative viewport X scale: %s", gap.c_str());
            fetch(r);
            CHECK(std::abs(count() - plain) <= 8 && !at(9, 5) && at(54, 5), "a negative viewport X scale: %d pixels", count());
            r.Inc(0x0A00, {Fb(32.0f)});
            r.Inc(0x0A18, {0x6402}); // x and y change places: (8, 4) is at (-0.75, -0.75), and so stays
            wipe(r); r.Draw();
            CHECK(r.Submit(gap), "a viewport coordinate swizzle: %s", gap.c_str());
            fetch(r); // the corners are (-0.75, -0.25) and (-0.25, -0.75) then: 8, 12 and 24, 4 again, but turned over
            CHECK(std::abs(count() - plain) <= 8 && at(9, 5), "x and y in each other's place: %d pixels", count());
            r.Inc(0x0A18, {0x6430}); // y negated
            wipe(r); r.Draw();
            CHECK(r.Submit(gap), "a negated y: %s", gap.c_str());
            fetch(r);
            CHECK(std::abs(count() - plain) <= 8 && at(9, 26) && !at(9, 5), "a negated y: %d pixels", count());
        }
        { // SET_PS_SATURATE: what a program writes to a float target is clamped
            const float big[3][4] = {{4, -4, 0.5f, 1}, {4, -4, 0.5f, 1}, {4, -4, 0.5f, 1}};
            Rig r(&renderer);
            r.Setup(big, 1.0f);
            r.Target(0xC0, true, kW * 16);
            auto first = [&](u32 saturate) {
                r.Inc(0x13A8, {saturate});
                r.Draw();
                std::array<float, 4> c{};
                if (r.Submit(gap)) r.Get(kTarget, c.data(), 16);
                return c;
            };
            const auto off = first(0), on = first(1), both = first(3);
            CHECK(off[0] == 4 && off[1] == -4 && on[0] == 1 && on[1] == 0 && on[2] == 0.5f && both[0] == 1 && both[1] == -1, "colour saturation: %g %g, %g %g, %g %g %s", off[0], off[1], on[0], on[1], both[0], both[1], gap.c_str());
        }
        if (caps.dual_source_blend) { // colour = src * src1 + dst * (1 - src1)
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            const auto ps = shader_programs::PixelTwoColours();
            r.Put(kRegion + 0x400, ps.data(), ps.size());
            r.Target(0xD5, true, kW * 4);
            std::vector<u32> fill(kW * kH, 0xFFFFFFFF);
            r.Put(kTarget, fill.data(), fill.size() * 4);
            r.Inc(0x1360, {1});
            r.Inc(0x133C, {0, 0x8006, 0xC900, 0xC901}); // add, SRC1COLOR, INVSRC1COLOR (alpha likewise)
            r.Draw();
            CHECK(r.Submit(gap), "dual-source blending: %s", gap.c_str());
            fetch(r);
            const u32 red = px[0] & 0xFF, green = px[0] >> 8 & 0xFF, blue = px[0] >> 16 & 0xFF; // 0.5 * 1, 0.5 * 0.5 + 0.5, 1
            CHECK(std::abs(int(red) - 128) <= 1 && std::abs(int(green) - 191) <= 1 && blue == 255 && px[kW * kH - 1] == px[0], "dual-source blending: %08x", px[0]);
            // Direct3D 9's BOTHSRCALPHA: the source's factor decides both (as = 1: the source)
            r.Inc(0x133C, {0, 1, 0xC, 1});
            r.Draw();
            CHECK(r.Submit(gap), "BOTHSRCALPHA: %s", gap.c_str());
            fetch(r);
            CHECK((px[0] & 0xFFFFFF) == 0x808080 || (px[0] & 0xFFFFFF) == 0x7F7F7F, "BOTHSRCALPHA: %08x", px[0]);
            // A program with one colour only: the second is black, not whatever was there
            r.Setup(colours, 1.0f);
            r.Put(kTarget, fill.data(), fill.size() * 4);
            r.Inc(0x133C, {0, 0x8006, 0xC900, 0xC901});
            r.Draw();
            CHECK(r.Submit(gap), "dual-source blending without a second colour: %s", gap.c_str());
            fetch(r);
            CHECK((px[0] & 0xFFFFFF) == 0xFFFFFF, "dual-source blending without a second colour: %08x", px[0]);
        } else std::printf("dual-source blending: not on this device\n");
    }

    { // 17c: primitive types. Points (SET_POINT_SIZE 1 and 3), a line strip against a line loop (the closing
      // edge), quads, a quad strip and a polygon (each a rectangle: the exact pixel count), a wide line,
      // and refusals (flat inputs with quads, a separate aliased line width, smooth points).
        const auto& caps = dev->caps();
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        auto nx = [](float px) { return px / (kW / 2.0f) - 1.0f; };
        auto ny = [](float py) { return py / (kH / 2.0f) - 1.0f; };
        std::vector<u8> px(kW * kH * 4);
        auto prim = [&](Rig& rig, u32 topo, const std::vector<std::array<float, 2>>& pts) {
            std::vector<u8> zero(kW * kH * 4, 0);
            rig.Put(kTarget, zero.data(), zero.size());
            std::vector<float> v;
            for (auto [x, y] : pts) v.insert(v.end(), {nx(x), ny(y), 0.5f, 1.0f, 1, 1, 1, 1});
            const u64 bytes = v.size() * 4;
            rig.Put(kVerts, v.data(), bytes);
            rig.Inc(0x1F00, {u32((kVerts + bytes - 1) >> 32), u32(kVerts + bytes - 1)});
            rig.Inc(0x1618, {topo}); rig.Inc(0xD74, {0}); rig.Inc(0xD78, {u32(pts.size())}); rig.Inc(0x1614, {0});
            if (!rig.Submit(gap)) return -1;
            rig.Get(kTarget, px.data(), px.size());
            int n = 0;
            for (u32 i = 0; i < kW * kH; ++i) n += px[i * 4 + 3] != 0;
            return n;
        };
        auto at = [&](u32 x, u32 y) { return px[(y * kW + x) * 4 + 3] != 0; };
        r.Inc(0x1518, {Fb(1.0f)});
        CHECK(prim(r, 0, {{10.5f, 5.5f}, {20.5f, 10.5f}, {40.5f, 20.5f}}) == 3 && at(10, 5) && at(20, 10) && at(40, 20), "points of size 1: %s", gap.c_str());
        if (caps.large_points) {
            r.Inc(0x1518, {Fb(3.0f)});
            CHECK(prim(r, 0, {{10.5f, 5.5f}, {40.5f, 20.5f}}) == 18 && at(9, 4) && at(11, 6) && !at(12, 5), "points of size 3 (SET_POINT_SIZE): %s", gap.c_str());
            r.Inc(0x1518, {Fb(1.0f)});
        }
        r.Inc(0x13B0, {Fb(1.0f)});
        const std::vector<std::array<float, 2>> tri = {{10.5f, 5.5f}, {50.5f, 5.5f}, {50.5f, 25.5f}};
        CHECK(prim(r, 3, tri) > 0 && at(30, 5) && at(50, 15) && !at(30, 15), "a line strip: two edges, no closing edge (%s)", gap.c_str());
        CHECK(prim(r, 2, tri) > 0 && at(30, 5) && at(50, 15) && at(30, 15), "a line loop: the closing edge drawn too (%s)", gap.c_str());
        // rectangles 16x8 at (8..24, 4..12) and (32..48, 16..24); outlines as the guest gives them
        const float L = 8, R2 = 24, T = 4, B = 12;
        CHECK(prim(r, 7, {{L, T}, {R2, T}, {R2, B}, {L, B}, {32, 16}, {48, 16}, {48, 24}, {32, 24}}) == 256, "quads: two rectangles, 256 pixels (%s)", gap.c_str());
        CHECK(prim(r, 8, {{L, T}, {L, B}, {16, T}, {16, B}, {R2, T}, {R2, B}}) == 128 && at(8, 4) && at(23, 11) && !at(24, 4), "a quad strip: 128 pixels (%s)", gap.c_str());
        CHECK(prim(r, 9, {{L, T}, {R2, T}, {R2, B}, {L, B}}) == 128, "a polygon: 128 pixels (%s)", gap.c_str());
        CHECK(prim(r, 7, {{L, T}, {R2, T}, {R2, B}}) == 0, "quads: an incomplete quad draws nothing (%s)", gap.c_str());
        if (caps.wide_lines) {
            r.Inc(0x13B0, {Fb(3.0f)});
            const int n = prim(r, 1, {{10.5f, 15.5f}, {50.5f, 15.5f}});
            CHECK(n >= 3 * 39 && n <= 3 * 41 && at(30, 14) && at(30, 16) && !at(30, 13), "a line of width 3 (%d pixels): %s", n, gap.c_str());
            r.Inc(0x13B0, {Fb(1.0f)});
        }
        // a smooth line (SET_ANTI_ALIASED_LINE, Vulkan's smooth rectangular lines): drawn along its
        // length, nothing far from it; the edge coverage is the driver's (not compared)
        r.Inc(0x1570, {1});
        std::printf("smooth lines: %s\n", caps.smooth_lines ? "device support, tested" : "no device support, hard ones tested");
        {
            const int n = prim(r, 1, {{10.5f, 15.5f}, {50.5f, 15.5f}});
            if (caps.smooth_lines) CHECK(n >= 39 && at(20, 15) && at(40, 15) && !at(30, 12) && !at(30, 18), "a smooth line (%d pixels): %s", n, gap.c_str());
            else CHECK(n >= 39 && at(20, 15) && at(40, 15), "a smooth line without device support is a hard one (%d pixels): %s", n, gap.c_str());
        }
        r.Inc(0x1570, {0});
        {
            Rig q(&renderer);
            q.Setup(colours, 1.0f);
            q.Target(0xD5, true, kW * 4);
            auto ps = shader_programs::Pixel();
            ps[24] = static_cast<u8>((ps[24] & ~3u) | 1u); // input slot 0, component 0: CONSTANT (header bits 192..193)
            q.Put(kRegion + 0x400, ps.data(), ps.size());
            CHECK(prim(q, 7, {{L, T}, {R2, T}, {R2, B}, {L, B}}) == 128, "quads with a flat input: %s", gap.c_str());
            Rig q2(&renderer);
            q2.Setup(colours, 1.0f);
            q2.Target(0xD5, true, kW * 4);
            q2.Inc(0x13B0, {Fb(20.0f)});
            q2.Inc(0x13B4, {Fb(1.0f)});
            q2.Inc(0x020C, {1});
            CHECK(prim(q2, 1, {{10.5f, 15.5f}, {50.5f, 15.5f}}) / 2 == 20, "a separate width for lines that are not smooth: %s", gap.c_str());
            Rig q3(&renderer);
            q3.Setup(colours, 1.0f);
            q3.Target(0xD5, true, kW * 4);
            q3.Inc(0x1518, {Fb(1.0f)});
            q3.Inc(0x1658, {1});
            std::string told;
            q3.gpu.on_unknown = [&](const std::string& s) { told += s; };
            CHECK(prim(q3, 0, {{10.5f, 5.5f}}) == 1 && told.find("smooth points") != std::string::npos, "a smooth point: %s %s", gap.c_str(), told.c_str());
        }
        { // a device without what NEXUS can do nearly without: the draw is made, and each thing told once
            std::string why;
            vk::DeviceOptions o;
            o.bare = true;
            auto bare = vk::Device::Create(o, why);
            CHECK(bare && !bare->caps().wide_lines && !bare->caps().smooth_lines, "a bare device: %s", why.c_str());
            vk::VulkanRenderer other(*bare);
            Rig q(&other);
            std::vector<std::string> told;
            q.gpu.on_unknown = [&](const std::string& s) { told.push_back(s); };
            q.Setup(colours, 1.0f);
            q.Target(0xD5, true, kW * 4);
            q.Inc(0x13B0, {Fb(5.0f)}); // SET_LINE_WIDTH_FLOAT
            q.Inc(0x1570, {1});        // smooth
            q.Inc(0x1148, {1});        // conservative
            CHECK(prim(q, 1, {{10.5f, 15.5f}, {50.5f, 15.5f}}) == 40, "a line one pixel wide: %s", gap.c_str());
            CHECK(told.size() == 3, "told: %zu things", told.size());
            CHECK(prim(q, 1, {{10.5f, 15.5f}, {50.5f, 15.5f}}) == 40 && told.size() == 3, "and not again (%zu)", told.size());
        }
    }

    { // 18: the alpha test (compiled into the pixel program): alpha 0.25 against GREATER 0.2 (drawn),
      // GREATER 0.3 (killed) and the D3D LESS 0.3 (drawn)
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xD5, true, kW * 4);
        auto run = [&](u32 func, float ref) {
            std::vector<u8> px0(kW * kH * 4, 0x33);
            r.Put(kTarget, px0.data(), px0.size());
            r.Inc(0x12EC, {1});
            r.Inc(0x1310, {Fb(ref), func});
            r.Draw();
            const bool ok = r.Submit(gap);
            const auto px = read_px(r);
            int drawn = 0;
            for (u32 i = 0; i < kW * kH; ++i) drawn += px[i * 4 + 3] == 64;
            return ok ? drawn : -1;
        };
        CHECK(run(0x204, 0.2f) == int(kW * kH), "alpha 0.25 > 0.2: every pixel drawn (%s)", gap.c_str());
        CHECK(run(0x204, 0.3f) == 0, "alpha 0.25 > 0.3: every pixel killed");
        CHECK(run(2, 0.3f) == int(kW * kH), "alpha 0.25 < 0.3 (D3D numbering): every pixel drawn");
    }

    { // 18b: one colour for every pixel (SET_CONSTANT_COLOR_RENDERING), whatever the program computes
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Target(0xD5, true, kW * 4);
        r.Inc(0x0F40, {1, Fb(1.0f), Fb(0.0f), Fb(0.2f), Fb(0.6f)});
        r.Draw();
        CHECK(r.Submit(gap), "constant colour: %s", gap.c_str());
        const auto px = read_px(r);
        int bad = 0;
        const u8 want[4] = {255, 0, 51, 153};
        for (u32 i = 0; i < kW * kH; ++i) bad += std::memcmp(&px[i * 4], want, 4) != 0;
        CHECK(bad == 0, "constant colour: %d pixels differ (%u %u %u %u)", bad, px[0], px[1], px[2], px[3]);
    }

    { // 19: a logic operation (XOR) on an A8B8G8R8 target: the pixel's bits XOR the old bytes
        Rig r(&renderer);
        const float red[3][4] = {{1, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 0, 0}};
        r.Setup(red, 0.25f);
        r.Target(0xD5, true, kW * 4);
        std::vector<u8> px0(kW * kH * 4, 0x0F);
        r.Put(kTarget, px0.data(), px0.size());
        r.Inc(0x19C4, {1, 0x1506});                                     // SET_LOGIC_OP: XOR
        r.Draw();
        CHECK(r.Submit(gap), "logic operation: %s", gap.c_str());
        const auto px = read_px(r);
        int bad = 0;
        const u8 want[4] = {0xFF ^ 0x0F, 0x00 ^ 0x0F, 0x00 ^ 0x0F, 64 ^ 0x0F};
        for (u32 i = 0; i < kW * kH; ++i) bad += std::memcmp(&px[i * 4], want, 4) != 0;
        CHECK(bad == 0, "logic operation XOR: %d pixels differ", bad);
    }

    { // 20: global memory: the pixel program reads its colour through a base pointer in constant buffer 3
      // (c[3][0x10]) and counts its pixels with an atomic add at base + 16; the count comes back to guest memory
        using namespace shader_programs;
        Header h;
        h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
        h.Set(576, 4, 0xF);
        shader_asm::Asm a;
        auto ldg = [](u32 rd, u32 ra, u32 off) { return Top(0xeed0) | rd | (u64{ra} << 8) | (u64{off} << 20) | (u64{1} << 45) | (u64{4} << 48) | (u64{7} << 16); };
        a.Emit(Ldc(4, 3, 0x10));
        a.Emit(Ldc(5, 3, 0x14));
        for (u32 c = 0; c < 4; ++c) a.Emit(ldg(c, 4, 4 * c));
        a.Mov32i(7, 1);
        a.Emit(Top(0xed00) | 6 | (u64{4} << 8) | (u64{7} << 20) | (u64{16} << 28) | (u64{1} << 48) | (u64{0} << 49) | (u64{0} << 52) | (u64{7} << 16)); // ATOM.E.ADD r6 = [r4 + 16], r7
        a.Exit();
        const auto ps = Bytes(h, a);
        constexpr u64 kGlobal = kGpu + 0xF8000;
        Rig r(&renderer);
        r.Setup(colours, 0.25f);
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        r.Target(0xD5, true, kW * 4);
        const float colour[4] = {0.5f, 0.25f, 1.0f, 0.75f};
        const u32 zero = 0;
        r.Put(kGlobal, colour, sizeof colour);
        r.Put(kGlobal + 16, &zero, 4);
        const u64 ptr = kGlobal;
        r.Put(kCbuf + 0x10, &ptr, 8);
        r.Draw();
        CHECK(r.Submit(gap), "global memory draw: %s", gap.c_str());
        const auto px = read_px(r);
        int bad = 0;
        const u8 want[4] = {128, 64, 255, 191};
        for (u32 i = 0; i < kW * kH; ++i)
            for (int c = 0; c < 4; ++c) bad += std::abs(px[i * 4 + c] - want[c]) > 1;
        u32 count = 0;
        r.Get(kGlobal + 16, &count, 4);
        CHECK(bad == 0, "colour read through the base pointer: %d components differ", bad);
        CHECK(count == kW * kH, "atomic add per pixel written back: %u of %u", count, kW * kH);
    }

    { // 25: the surface cache (gpu/vk/surfaces.h). A pitch RGBA8 target, all in one submission: a red clear;
      // an inline-to-memory write of one pixel into the (dirty) target, which must first write the clear
      // back; a green clear of a scissored rectangle, which must see the changed guest bytes and upload
      // them. Then, between submissions, a CPU write of one pixel and a blue scissored clear, which must
      // keep it. The image is created once and reused; the address space's surfaces go with it.
        const vk::SurfaceCache::Stats st0 = renderer.surface_cache().stats();
        vk::SurfaceCache::Stats st2;
        {
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Target(0xD5, true, kW * 4);
            auto clear = [&](float R, float G, float B, int x0 = -1, int x1 = 0) {
                r.ClearValues(R, G, B, 1, 0, 0);
                if (x0 >= 0) {
                    r.Inc(0x0E00, {1});
                    r.Inc(0x0E04, {u32(x0) | (u32(x1) << 16)});
                    r.Inc(0x0E08, {0u | (8u << 16)});
                }
                r.Inc(0x10F8, {x0 >= 0 ? 0x100u : 0u});
                r.Inc(0x19D0, {0x3C}); // CLEAR_SURFACE: R, G, B, A of target 0
            };
            auto px = [&](u32 x, u32 y) { u32 v = 0; r.Get(kTarget + (u64{y} * kW + x) * 4, &v, 4); return v; };
            clear(1, 0, 0);
            r.Inc(0x0180, {4, 1, u32(kTarget >> 32), u32(kTarget), kW * 4}); // inline to memory: 4 bytes at pixel (0, 0)
            r.Inc(0x01B0, {1});
            r.Inc(0x01B4, {0x11223344});
            clear(0, 1, 0, 8, 16);
            CHECK(r.Submit(gap), "surface cache: clears and an inline write in one submission: %s", gap.c_str());
            const vk::SurfaceCache::Stats st1 = renderer.surface_cache().stats();
            CHECK(px(0, 0) == 0x11223344 && px(10, 2) == 0xFF00FF00 && px(30, 20) == 0xFF0000FF && px(10, 20) == 0xFF0000FF,
                  "surface cache: the inline write kept between two clears (%08x %08x %08x)", px(0, 0), px(10, 2), px(30, 20));
            CHECK(st1.created == st0.created + 1 && st1.write_backs >= st0.write_backs + (std::getenv("NEXUS_TEST_TRACKED") ? 1 : 2) && st1.uploads >= st0.uploads + 2,
                  "surface cache: one image, written back before the inline write and (plain memory) at the end, uploaded again after it (created %llu, write-backs %llu, uploads %llu)",
                  (unsigned long long)(st1.created - st0.created), (unsigned long long)(st1.write_backs - st0.write_backs), (unsigned long long)(st1.uploads - st0.uploads));
            const u32 cpu = 0xAABBCCDD;
            r.Put(kTarget + 4, &cpu, 4);
            clear(0, 0, 1, 32, 40);
            CHECK(r.Submit(gap), "surface cache: a second submission: %s", gap.c_str());
            st2 = renderer.surface_cache().stats();
            CHECK(px(1, 0) == 0xAABBCCDD && px(34, 2) == 0xFFFF0000 && px(10, 2) == 0xFF00FF00 && px(0, 0) == 0x11223344,
                  "surface cache: a CPU write between submissions kept (%08x %08x %08x)", px(1, 0), px(34, 2), px(10, 2));
            CHECK(st2.created == st1.created && st2.reused > st1.reused, "surface cache: the image reused");
        }
        CHECK(renderer.surface_cache().stats().surfaces < st2.surfaces, "surface cache: an address space's surfaces dropped with it");
    }

    if (dev->caps().transform_feedback) {
      // 25c: transform feedback. Buffer 0 (stride 32): the position's x, y, z, a hole of one word (a second capture
      // of x), output 0's r and b; buffer 1 (stride 8): output 0's g and r again. Two draws one after the other,
      // the second with room for one more triangle only in buffer 0's first 200 bytes; the rasteriser off for the
      // second. Then DRAW_AUTO draws what was captured (as vertices of its own layout), and the counters.
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        constexpr u64 kF0 = kGpu + 0xC8000, kF1 = kGpu + 0xC9004, kRep = kGpu + 0xCA000;
        std::vector<u8> fill(0x400, 0xEE);
        r.Put(kF0, fill.data(), fill.size());
        r.Put(kF1, fill.data(), fill.size());
        r.Inc(0x0380, {1, u32(kF0 >> 32), u32(kF0), 200, 0});
        r.Inc(0x03A0, {1, u32(kF1 >> 32), u32(kF1), 0x200, 0});
        r.Inc(0x0700, {0, 6, 32}); r.Inc(0x0710, {0, 2, 8});
        r.Inc(0x2800, {0x1Cu | 0x1Du << 8 | 0x1Eu << 16 | 0x1Cu << 24, 0x20u | 0x22u << 8});
        r.Inc(0x2880, {0x21u | 0x20u << 8});
        r.Inc(0x0744, {1});
        r.Inc(0x1530, {0x10}); r.Inc(0x1530, {0x11});
        r.Draw();
        r.Inc(0x037C, {0});
        r.Draw();
        r.Draw();
        r.Inc(0x1B00, {u32(kRep >> 32), u32(kRep), 0, 2u | 11u << 23});
        r.Inc(0x1B00, {u32((kRep + 16) >> 32), u32(kRep + 16), 0, 2u | 13u << 23});
        r.Inc(0x1B00, {u32((kRep + 32) >> 32), u32(kRep + 32), 0, 2u | 26u << 23});
        CHECK(r.Submit(gap), "transform feedback: %s", gap.c_str());
        float f0[50], f1[12];
        r.Get(kF0, f0, sizeof f0); r.Get(kF1, f1, sizeof f1);
        const float pos[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
        int bad = 0;
        for (int v = 0; v < 6; ++v) {
            const float *o = f0 + 8 * v, *cl = colours[v % 3];
            bad += o[0] != pos[v % 3][0] || o[1] != pos[v % 3][1] || o[2] != 0.5f || o[3] != o[0] || o[4] != cl[0] || o[5] != cl[2];
            u32 hole;
            std::memcpy(&hole, o + 6, 4);
            bad += hole != 0xEEEEEEEE;
            bad += f1[2 * v] != cl[1] || f1[2 * v + 1] != cl[0];
        }
        CHECK(bad == 0, "transform feedback: %d of 18 checks on 6 vertices", bad);
        u64 rep[6];
        r.Get(kRep, rep, sizeof rep);
        CHECK(rep[0] == 2 && rep[2] == 3 && rep[4] == 192, "transform feedback counters: written %llu, needed %llu, bytes %llu", (unsigned long long)rep[0], (unsigned long long)rep[2],
              (unsigned long long)rep[4]);
        // DRAW_AUTO: three vertices from 96 bytes at a stride of 32
        r.Inc(0x0744, {0});
        r.Inc(0x037C, {1});
        std::vector<u8> black(kW * kH * 4);
        r.Put(kTarget, black.data(), black.size());
        r.Inc(0x1318, {32}); r.Inc(0x13A4, {0});
        r.Inc(0x1618, {4}); r.Inc(0x123C, {96}); r.Inc(0x1614, {0});
        CHECK(r.Submit(gap), "DRAW_AUTO: %s", gap.c_str());
        u32 px = 0;
        r.Get(kTarget, &px, 4);
        CHECK(px != 0, "DRAW_AUTO drew nothing");
    }

    { // 25b: rendering that depends on a report still to be written: clears in rows of 4, each under one
      // SET_RENDER_ENABLE mode. The reports are the samples counter (0: nothing drawn) and payloads.
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        r.ClearValues(1, 1, 1, 1, 0, 0);
        constexpr u64 kRep = kGpu + 0xC8000;
        std::vector<u8> black(kW * 64 * 4), noise(64, 0x77);
        r.Put(kTarget, black.data(), black.size());
        r.Put(kRep, noise.data(), noise.size());
        auto report = [&](u64 at, u32 payload, u32 what) { r.Inc(0x1B00, {u32(at >> 32), u32(at), payload, 2u | what << 23}); };
        auto enable = [&](u64 at, u32 mode) { r.Inc(0x1550, {u32(at >> 32), u32(at), mode}); };
        u32 row = 0;
        auto clear = [&] { r.Inc(0x10F8, {0x10}); r.Inc(0x0D6C, {u32{kW} << 16, (row + 4) << 16 | row}); r.Inc(0x19D0, {0x3C}); row += 4; };
        r.Inc(0x1530, {1});
        report(kRep, 0, 2);
        enable(kRep, 2); clear();                                       // a count of 0: skipped
        report(kRep, 5, 0); clear();                                   // 5: done
        report(kRep + 16, 5, 0); enable(kRep, 3); clear();             // equal: done
        enable(kRep, 4); clear();                                       // not equal: skipped
        enable(kRep, 0); clear();                                       // never: skipped
        r.Inc(0x1944, {1}); clear();                                    // the override: done
        CHECK(r.Submit(gap), "conditional rendering: %s", gap.c_str());
        std::vector<u32> px(kW * 24);
        r.Get(kTarget, px.data(), px.size() * 4);
        const bool want[6] = {false, true, true, false, false, true};
        for (u32 k = 0; k < 6; ++k) CHECK((px[(k * 4 + 1) * kW + 3] != 0) == want[k], "conditional rendering, case %u: %08X", k, px[(k * 4 + 1) * kW + 3]);
    }

    { // 25c: the same pair of counts every picture: drawn the first time, and what was there before is used from then on; nobody waits
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        r.ClearValues(1, 1, 1, 1, 0, 0);
        constexpr u64 kRep = kGpu + 0xC9000;
        r.Put(kTarget, std::vector<u8>(kW * 64 * 4).data(), kW * 64 * 4);
        r.Put(kRep, std::vector<u8>(64, 0x77).data(), 64);
        auto report = [&](u64 at) { r.Inc(0x1B00, {u32(at >> 32), u32(at), 0, 2u | 2u << 23}); };
        r.Inc(0x1530, {1});
        u64 waited[3];
        for (u32 k = 0; k < 3; ++k) { // seen in the first and the third picture: what the second and third do is the first's and the second's
            const u64 before = renderer.waits().report;
            r.Inc(0x1550, {0, 0, 1});
            r.Inc(0x0D6C, {u32{kW} << 16, 4 << 16}); r.Inc(0x19D0, {0x3C}); // (something to wait for)
            report(kRep);
            if (k != 1) r.Draw();
            report(kRep + 16);
            r.Inc(0x1550, {u32(kRep >> 32), u32(kRep), 4});
            r.Inc(0x10F8, {0x10}); r.Inc(0x0D6C, {u32{kW} << 16, (20 + k * 4 + 4) << 16 | (20 + k * 4)}); r.Inc(0x19D0, {0x3C});
            r.Inc(0x1550, {0, 0, 1});
            CHECK(r.Submit(gap), "counts of the picture before: %s", gap.c_str());
            waited[k] = renderer.waits().report - before;
            u32 px = 0; // (reading it, the next picture comes when this one's counts are there)
            r.Get(kTarget + (u64{21 + k * 4} * kW + 3) * 4, &px, 4);
            CHECK((px == ~0u) == (k < 2), "counts of the picture before, picture %u: %08x", k, px);
        }
        CHECK(!waited[0] && !waited[1] && !waited[2], "counts of the picture before: %llu %llu %llu waits", (unsigned long long)waited[0], (unsigned long long)waited[1], (unsigned long long)waited[2]);
    }

    { // 26: batching (gpu/vk/device.h): work is recorded and submitted at synchronisation points. (a) a red clear
      // and then, in the same submission, a compute launch that loads the target's first pixel through global
      // memory and stores it elsewhere: the clear must be written back first. (b) a compute launch storing
      // 0x0D15 and then an inline-to-memory write of 0x12345678 to the same word: the launch must run before
      // the engine writes. (c) ten clears in one submission are one batch.
        using shader_programs::Top;
        auto i32 = [](u32 rd, u32 ra, u32 imm) { return Top(0x1c00) | rd | (u64{ra} << 8) | (u64{imm} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra, u32 off) { return Top(top) | r | (u64{ra} << 8) | (u64{off & 0xFFFFFF} << 20) | (u64{7} << 16) | (u64{1} << 45); };
        constexpr u64 kQmd = kGpu + 0xF9000, kOut = kGpu + 0xC8000;
        auto launch = [&](Rig& r, const std::vector<u64>& words, u64 p0, u64 p1) {
            r.Put(kRegion + 0x800, words.data(), words.size() * 8);
            const u64 ptrs[2] = {p0, p1};
            r.Put(kCbuf + 0x300, ptrs, 16);
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
            set(415, 384, 1); set(431, 416, 1); set(447, 432, 1);
            set(607, 592, 1); set(623, 608, 1); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(kCbuf + 0x300)); set(967, 960, u32((kCbuf + 0x300) >> 32)); set(991, 975, 0x100);
            r.Put(kQmd, qmd, sizeof qmd);
            r.IncSub(1, 0x000, {0xB1C0});
            r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
            r.IncSub(1, 0x02BC, {3});
        };
        shader_asm::Asm la; // [c0[8]] = [c0[0]]
        la.Emit(shader_programs::Ldc(4, 0, 0)); la.Emit(shader_programs::Ldc(5, 0, 4));
        la.Emit(shader_programs::Ldc(6, 0, 8)); la.Emit(shader_programs::Ldc(7, 0, 12));
        la.Emit(mem(0xeed4, 9, 4, 0)); la.Emit(mem(0xeedc, 9, 6, 0));
        la.Exit();
        shader_asm::Asm sa; // [c0[0]] = 0x0D15
        sa.Emit(shader_programs::Ldc(4, 0, 0)); sa.Emit(shader_programs::Ldc(5, 0, 4));
        sa.Emit(i32(9, 0xFF, 0x0D15)); sa.Emit(mem(0xeedc, 9, 4, 0));
        sa.Exit();
        const auto load_prog = la.Finish(), store_prog = sa.Finish();
        for (const bool constants : {false, true}) { // vertices, and constants, that a launch just before the draw writes: read where they are, without waiting for it
            Rig r(&renderer);
            r.Setup(colours, 0.25f);
            r.Target(0xD5, true, kW * 4);
            shader_asm::Asm pa; // [c0[0]] = [c0[0x10]], both with their sizes behind them
            for (u32 k = 0; k < 2; ++k) { pa.Emit(shader_programs::Ldc(4 + k, 0, 0x10 + 4 * k)); pa.Emit(shader_programs::Ldc(6 + k, 0, 4 * k)); }
            pa.Emit(mem(0xeed4, 9, 4, 0)); pa.Emit(mem(0xeedc, 9, 6, 0));
            pa.Exit();
            const auto words = pa.Finish();
            const u64 to = constants ? kCbuf + 8 : kVerts + 32 + 16 + 4; // the pixel program's alpha; the second vertex's green
            const float v = constants ? 0.75f : 0.5f;
            r.Put(kOut, &v, 4);
            r.Put(kRegion + 0x800, words.data(), words.size() * 8);
            const u32 c[8] = {u32(to), u32(to >> 32), 4, 0, u32(kOut), u32(kOut >> 32), 4, 0};
            r.Put(kCbuf + 0x300, c, sizeof c);
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 x) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (x >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
            set(415, 384, 1); set(431, 416, 1); set(447, 432, 1); set(607, 592, 1); set(623, 608, 1); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(kCbuf + 0x300)); set(967, 960, u32((kCbuf + 0x300) >> 32)); set(991, 975, 0x100);
            r.Put(kQmd, qmd, sizeof qmd);
            r.IncSub(1, 0x000, {0xB1C0});
            r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
            r.IncSub(1, 0x02BC, {3});
            r.Draw(); // (on a busy machine the launch may have ended by then: neither is needed)
            const u64 spared = renderer.spared, waited = renderer.waits().read;
            const bool ok = r.Submit(gap);
            u32 px = 0;
            r.Get(kTarget + (kH - 1) * kW * 4 + (kW - 1) * 4, &px, 4);
            float changed[3][4], e[3]; // (green: the second vertex has another)
            std::memcpy(changed, colours, sizeof changed);
            changed[1][1] = 0.5f;
            Expected(changed, kW - 1, kH - 1, e);
            const float want = constants ? 0.75f : e[1];
            const float got = float(constants ? px >> 24 : px >> 8 & 0xFF) / 255;
            CHECK(ok && std::fabs(got - want) < 0.03f, "%s that a launch wrote: %s, %g instead of %g", constants ? "constants" : "vertices", gap.c_str(), got, want);
            if (dev->caps().host_import && (constants || dev->caps().vertex_formats)) CHECK((renderer.spared == spared + 1 || renderer.spared == spared) && renderer.waits().read == waited, "%s that a launch wrote: %llu read in place, %llu waits", constants ? "constants" : "vertices",
                                                                                   (unsigned long long)(renderer.spared - spared), (unsigned long long)(renderer.waits().read - waited));
        }
        { // a program that chooses its constants with a register can reach 64 KiB of them; the buffer is bound with that size and only
          // its first page is there. What is there is read, and only the rest is zeros (Unreal's colour table is made this way).
            constexpr u64 kLast = kGpu + kSize - 0x1000;
            shader_asm::Asm ia; // [c0[0]] = c0[r8 + 0x10], r8 = c0[8]
            ia.Emit(shader_programs::Ldc(4, 0, 0)); ia.Emit(shader_programs::Ldc(5, 0, 4));
            ia.Emit(shader_programs::Ldc(8, 0, 8));
            ia.Emit((shader_programs::Ldc(9, 0, 0x10) & ~(u64{0xFF} << 8)) | (u64{8} << 8));
            ia.Emit(mem(0xeedc, 9, 4, 0));
            ia.Exit();
            const auto words = ia.Finish();
            Rig r(&renderer);
            r.Put(kRegion + 0x800, words.data(), words.size() * 8);
            const u32 c[6] = {u32(kOut), u32(kOut >> 32), 4, 0, 0x1111, 0x2222};
            r.Put(kLast, c, sizeof c);
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
            set(415, 384, 1); set(431, 416, 1); set(447, 432, 1);
            set(607, 592, 1); set(623, 608, 1); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(kLast)); set(967, 960, u32(kLast >> 32)); set(991, 975, 0x10000);
            r.Put(kQmd, qmd, sizeof qmd);
            r.IncSub(1, 0x000, {0xB1C0});
            r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
            r.IncSub(1, 0x02BC, {3});
            u32 got = 0;
            const bool ok = r.Submit(gap);
            r.Get(kOut, &got, 4);
            CHECK(ok && got == 0x2222, "constants of which only the first page is there (%s; %x)", gap.c_str(), got);
        }
        {
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Target(0xD5, true, kW * 4);
            r.ClearValues(1, 0, 0, 1, 0, 0);
            r.Inc(0x19D0, {0x3C});
            const u32 junk = 0xDEADBEEF;
            r.Put(kOut, &junk, 4);
            launch(r, load_prog, kTarget, kOut);
            u32 got = 0;
            CHECK(r.Submit(gap) && (r.Get(kOut, &got, 4), got == 0xFF0000FFu), "batching: a compute launch reads a cleared target through global memory (%s; %08x)", gap.c_str(), got);
        }
        { // one of an array of buffers, by an index: the ones in the array are known, not "anywhere" (Ocarina of Time's culling; with
          // that, all of the game's memory was made ready for the card)
            shader_asm::Asm ta; // [t[c0[0]]] = 0x0D15, t at c0[0x20]
            ta.Emit(shader_programs::Ldc(8, 0, 0)); ta.Emit(Top(0x3848) | 8 | (u64{8} << 8) | (u64{4} << 20) | (u64{7} << 16));
            for (u32 k = 0; k < 2; ++k) ta.Emit((shader_programs::Ldc(4 + k, 0, 0x20 + 4 * k) & ~(u64{0xFF} << 8)) | (u64{8} << 8));
            ta.Emit(i32(9, 0xFF, 0x0D15)); ta.Emit(mem(0xeedc, 9, 4, 4));
            ta.Exit();
            const auto words = ta.Finish();
            Rig r(&renderer);
            const u32 table[8] = {u32(kOut), u32(kOut >> 32), 64, 0, u32(kOut + 0x100), u32((kOut + 0x100) >> 32), 64, 0}, zero = 0;
            r.Put(kCbuf + 0x320, table, sizeof table);
            for (u64 at : {kOut + 4, kOut + 0x104}) r.Put(at, &zero, 4);
            const size_t told = renderer.notices.size();
            launch(r, words, 1, 0);
            u32 got[2] = {};
            const bool ok = r.Submit(gap);
            r.Get(kOut + 4, &got[0], 4);
            r.Get(kOut + 0x104, &got[1], 4);
            CHECK(ok && got[0] == 0 && got[1] == 0x0D15, "one of an array of buffers (%s; %08x %08x)", gap.c_str(), got[0], got[1]);
            CHECK(renderer.notices.size() == told, "an array of buffers is understood: %s", renderer.notices.size() > told ? renderer.notices.back().c_str() : "");
        }
        {
            Rig r(&renderer);
            const u32 zero = 0;
            r.Put(kOut, &zero, 4);
            launch(r, store_prog, kOut, 0);
            r.Inc(0x0180, {4, 1, u32(kOut >> 32), u32(kOut), 4});
            r.Inc(0x01B0, {1});
            r.Inc(0x01B4, {0x12345678});
            u32 got = 0;
            CHECK(r.Submit(gap) && (r.Get(kOut, &got, 4), got == 0x12345678u), "batching: an engine write after a recorded launch lands last (%s; %08x)", gap.c_str(), got);
        }
        {
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Target(0xD5, true, kW * 4);
            CHECK(r.Submit(gap), "batching: setup");
            const u64 b0 = renderer.batches();
            for (int k = 0; k < 10; ++k) { r.ClearValues(k / 10.0f, 0, 0, 1, 0, 0); r.Inc(0x19D0, {0x3C}); }
            CHECK(r.Submit(gap) && renderer.batches() - b0 <= 2, "batching: ten clears in one submission, %llu batches", (unsigned long long)(renderer.batches() - b0));
        }
    }

    // Surface benchmark (NEXUS_BENCH only; printed, not checked): a 1280x720 block-linear RGBA8
    // target (blocks of 16 GOBs), full-screen triangles: 50 draws in one submission, and 20
    // submissions of one draw each. Measures what a draw costs with the render target round trip.
    if (std::getenv("NEXUS_BENCH")) {
        constexpr u64 kGpu3 = 0x300000000ull, kCpu3 = 0x20000000ull;
        constexpr u32 W = 1280, H = 720;
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        auto big = std::make_shared<FlatMemory>(kCpu3, 4u << 20);
        AddressSpace& as = *r.ch.address_space;
        as.Reserve(4u << 20, 0x20000, 0, true, kGpu3);
        as.Map(big, kCpu3, 4u << 20, 0x20000, 0, true, kGpu3);
        r.Inc(0x121C, {1});
        r.Inc(0x0800, {u32(kGpu3 >> 32), u32(kGpu3), W, H, 0xD5, 4u << 4});
        r.Inc(0x0A00, {Fb(W / 2.0f), Fb(H / 2.0f), Fb(1.0f), Fb(W / 2.0f), Fb(H / 2.0f), Fb(0.0f)});
        r.Inc(0x0FF4, {W << 16, H << 16});
        CHECK(r.Submit(gap), "bench setup: %s", gap.c_str());
        auto now = [] { return std::chrono::steady_clock::now(); };
        auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        const u64 d0 = renderer.draws();
        auto t0 = now();
        for (int k = 0; k < 50; ++k) r.Draw();
        CHECK(r.Submit(gap), "bench: 50 draws: %s", gap.c_str());
        auto t1 = now();
        for (int k = 0; k < 20; ++k) { r.Draw(); CHECK(r.Submit(gap), "bench: one draw: %s", gap.c_str()); }
        auto t2 = now();
        u32 px = 0;
        big->Read(kCpu3, &px, 4, Access::Read);
        std::printf("bench: 1280x720 block-linear RGBA8: %.2f ms per draw (50 in one submission), %.2f ms per submission of one draw (%llu draws; first pixel %08x)\n",
                    ms(t0, t1) / 50, ms(t1, t2) / 20, (unsigned long long)(renderer.draws() - d0), px);
    }

    { // 21a2: draws whose counts a program of the graphics card has just written, as the last parameters of a macro: not read here
        // (Maxwell3D::TakeFromCard), and the same picture as with the counts in the commands
        using shader_programs::Ldc;
        using shader_programs::Top;
        auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra) { return Top(top) | r | (u64{ra} << 8) | (u64{7} << 16) | (u64{1} << 45); };
        shader_asm::Asm a; // word n of c0[0x10] = word n of c0[0]; n = tid.x
        a.Emit(Top(0xf0c8) | 0 | (u64{0x21} << 20) | (u64{7} << 16));
        a.Emit(R(0x5c18, 2, 0, 0xFF) | (u64{2} << 39));
        a.Emit(Ldc(4, 0, 0)); a.Emit(Ldc(5, 0, 4)); a.Emit(Ldc(6, 0, 0x10)); a.Emit(Ldc(7, 0, 0x14));
        a.Emit(R(0x5c10, 4, 4, 2)); a.Emit(R(0x5c10, 6, 6, 2));
        a.Emit(mem(0xeed4, 9, 4));
        a.Emit(mem(0xeedc, 9, 6));
        a.Exit();
        const auto words = a.Finish();
        // a vertex program: position from attribute 0, output vertex id + 16 instance id + 256 c0[0x10] + 4096 c0[0x14]
        shader_programs::Header h;
        h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
        h.Set(192, 4, 0xF); h.Set(432, 4, 0xF); h.Set(428, 4, 0xF);
        h.Set(336 + 14, 1, 1); h.Set(336 + 15, 1, 1);
        shader_asm::Asm v;
        v.Emit(shader_programs::Ald(0, 0x80, 4));
        v.Emit(shader_programs::Ald(4, 0x2FC, 1));
        v.Emit(shader_programs::Ald(8, 0x2F8, 1));
        v.Emit(Ldc(9, 0, 0x10)); v.Emit(Ldc(10, 0, 0x14));
        v.Emit(R(0x5c18, 4, 8, 4) | (u64{4} << 39)); v.Emit(R(0x5c18, 4, 9, 4) | (u64{8} << 39)); v.Emit(R(0x5c18, 4, 10, 4) | (u64{12} << 39));
        for (u32 c = 1; c < 4; ++c) v.Mov32i(4 + c, 0);
        v.Emit(shader_programs::Ast(0, 0x70, 4));
        v.Emit(shader_programs::Ast(4, 0x80, 4));
        v.Exit();
        const auto vs = shader_programs::Bytes(h, v), ps = shader_programs::PixelFlat();
        constexpr u64 kFrom = kGpu + 0x20000, kCounts = kGpu + 0x30000, kQmd = kGpu + 0xF9000, kDrawCb = kGpu + 0xC4000;
        auto mi = [](u32 op, u32 mode, u32 rd, u32 ra, u32 imm, bool exit = false) { return op | (mode << 4) | (exit ? 0x80 : 0) | (rd << 8) | (ra << 11) | ((imm & 0x3FFFF) << 14); };
        const u32 step = 1u << 12;
        for (const u32 kind : {0u, 1u, 2u, 3u}) {
            const bool indexed = kind & 1, from_base = kind & 2;
            // the macro: topology, count, instances, first, (base vertex,) base instance
            std::vector<u32> m;
            for (u32 r = 2; r <= (indexed ? 6u : 5u); ++r) m.push_back(mi(1, 0, r, 0, 0));
            const u32 bv = 5, bi = indexed ? 6 : 5;
            if (indexed) { m.push_back(mi(1, 2, 0, 0, 0x1434 / 4)); m.push_back(mi(1, 4, 0, bv, 0)); }
            if (from_base) { m.push_back(mi(1, 2, 0, 0, 0x1118 / 4)); m.push_back(mi(1, 4, 0, indexed ? bv : 4, 0)); }
            m.push_back(mi(1, 2, 0, 0, 0x1438 / 4)); m.push_back(mi(1, 4, 0, bi, 0));
            m.push_back(mi(1, 2, 0, 0, 0x238C / 4 | step)); m.push_back(mi(1, 4, 0, 0, 0x10));
            m.push_back(mi(1, 4, 0, indexed ? bv : from_base ? 4 : 0, 0)); m.push_back(mi(1, 4, 0, bi, 0));
            m.push_back(mi(1, 2, 0, 0, (indexed ? 0x17DC : 0xD74) / 4)); m.push_back(mi(1, 4, 0, 4, 0));
            const u32 top = u32(m.size());
            m.push_back(mi(1, 2, 0, 0, 0x1618 / 4)); m.push_back(mi(1, 4, 0, 1, 0));
            m.push_back(mi(1, 2, 0, 0, (indexed ? 0x17E0 : 0xD78) / 4)); m.push_back(mi(1, 4, 0, 2, 0));
            m.push_back(mi(1, 2, 0, 0, 0x1614 / 4)); m.push_back(mi(1, 4, 0, 0, 0));
            m.push_back(mi(1, 1, 7, 0, 1));
            m.push_back(3u | (1u << 4) | (1u << 8) | (7u << 14) | (1u << 22) | (26u << 27)); // r1 = 1 << 26: the next instance (of points)
            m.push_back(mi(1, 1, 3, 3, u32(-1)));
            m.push_back(7u | (1u << 4) | (3u << 11) | ((u32(int(top) - int(m.size())) & 0x3FFFF) << 14)); // branz r3
            m.push_back(0x11);                                                                             // (its delay slot)
            m.push_back(mi(1, 2, 0, 0, 0x1438 / 4, true)); m.push_back(mi(1, 4, 0, 0, 0));
            std::array<std::vector<u32>, 2> seen;
            for (const bool card : {false, true}) {
                Rig r(&renderer);
                r.Setup(colours, 1.0f);
                r.Put(kRegion, vs.data(), vs.size());
                r.Put(kRegion + 0x400, ps.data(), ps.size());
                r.Put(kRegion + 0x800, words.data(), words.size() * 8);
                r.Target(0xE4, true, kW * 4);
                r.Inc(0x1518, {Fb(1.0f)});
                std::vector<float> at; // stream 0: a vertex's x; stream 1: an instance's y (added by the attribute's place: x from 0, y from 1)
                for (u32 i = 0; i < 12; ++i) for (float c : {(8.0f * i + 4.5f) / (kW / 2.0f) - 1.0f, (4.0f * (i % 8) + 2.5f) / (kH / 2.0f) - 1.0f, 0.5f, 1.0f, 0.f, 0.f, 0.f, 0.f}) at.push_back(c);
                r.Put(kVerts, at.data(), at.size() * 4);
                r.Inc(0x1F00, {u32((kVerts + at.size() * 4 - 1) >> 32), u32(kVerts + at.size() * 4 - 1)});
                const bool by_instance = !indexed; // (the array's points are placed by their instance)
                if (by_instance) { r.Inc(0x1880, {1}); r.Inc(0x1C0C, {1}); }
                const u32 idx[8] = {7, 7, 7, 2, 0, 1, 7, 7};
                const u64 at_idx = Rig::Swapped() ? kGpu + 0x50FF0 : kIndices; // (then in two pieces of memory)
                r.Put(at_idx, idx, sizeof idx);
                r.Inc(0x17C8, {u32(at_idx >> 32), u32(at_idx), u32((at_idx + 31) >> 32), u32(at_idx + 31), 2, 0});
                r.Inc(0x2380, {0x100, u32(kDrawCb >> 32), u32(kDrawCb)});
                r.Inc(0x2410 + 0 * 32, {1u | (0u << 4)});
                r.Inc(0x114, {0});
                for (u32 w : m) r.Inc(0x118, {w});
                r.Inc(0x11C, {3});
                r.Inc(0x120, {0});
                std::vector<u32> fill(kW * kH, 0xEEEEEEEE);
                r.Put(kTarget, fill.data(), fill.size() * 4);
                std::vector<u32> counts = indexed ? std::vector<u32>{3, 2, 3, 1, 1} : std::vector<u32>{2, 3, 1, 2};
                const u64 waits = renderer.waits().read, taken = renderer.counts_on_card;
                if (!card) {
                    r.W((5u << 29) | (u32(1 + counts.size()) << 16) | ((0x3800 + 3 * 8) / 4));
                    r.W(0);
                    for (u32 w : counts) r.W(w);
                } else {
                    r.Put(kFrom, counts.data(), counts.size() * 4);
                    r.IncSub(1, 0x000, {0xB1C0});
                    r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
                    const u32 c[9] = {u32(kFrom), u32(kFrom >> 32), 0x1000, 0, u32(kCounts), u32(kCounts >> 32), 0x10000, 0, 0};
                    r.Put(kQmd + 0x100, c, sizeof c);
                    u32 qmd[64] = {};
                    auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
                    set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
                    set(415, 384, 1); set(431, 416, 1); set(447, 432, 1); set(607, 592, 64); set(623, 608, 1); set(639, 624, 1);
                    set(640, 640, 1); set(959, 928, u32(kQmd + 0x100)); set(967, 960, u32((kQmd + 0x100) >> 32)); set(991, 975, 0x100);
                    r.Put(kQmd, qmd, sizeof qmd);
                    r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
                    r.IncSub(1, 0x02BC, {3});
                    // the macro's first parameter in the commands, the rest from where the program puts them
                    r.W((5u << 29) | (u32(1 + counts.size()) << 16) | ((0x3800 + 3 * 8) / 4));
                    r.W(0);
                    std::vector<GpfifoEntry> v;
                    auto part = [&](u64 address, u64 n) { GpfifoEntry e; e.raw = (address & 0xFFFFFFFC) | (((address >> 32) & 0xFF) << 32) | (n << 42); v.push_back(e); };
                    part(r.pb_start, (r.pb - r.pb_start) / 4);
                    part(kCounts, counts.size());
                    r.pb_start = r.pb;
                    gap.clear();
                    CHECK(r.gpu.Submit(r.ch, v, false, gap) && r.gpu.Run(gap) && gap.empty(), "counts on the card: %s", gap.c_str());
                }
                if (!card) CHECK(r.Submit(gap), "counts in the commands: %s", gap.c_str());
                const u64 waited = renderer.waits().read - waits;
                if (card && dev->caps().indirect && dev->caps().host_import && dev->caps().direct_images) {
                    CHECK(renderer.counts_on_card == taken + 1, "counts on the card: read here (%s)", renderer.why_counts);
                    CHECK(!waited, "counts on the card: %llu waits", (unsigned long long)waited);
                }
                seen[card].resize(kW * kH);
                r.Get(kTarget, seen[card].data(), kW * kH * 4);
            }
            int drawn = 0, bad = 0;
            for (u32 k = 0; k < kW * kH; ++k) { drawn += seen[0][k] != 0xEEEEEEEE; bad += seen[0][k] != seen[1][k]; }
            CHECK(drawn == 3, "counts in the commands%s: %d points", indexed ? ", indexed" : "", drawn);
            CHECK(!bad, "counts on the card%s: %d other points", indexed ? ", indexed" : "", bad);
            if (std::getenv("NEXUS_TEST_SHOW")) for (u32 c = 0; c < 2; ++c) for (u32 k = 0; k < kW * kH; ++k) if (seen[c][k] != 0xEEEEEEEE) std::printf("%u: %u,%u = %x\n", c, k % kW, k / kW, seen[c][k]);
        }
    }

    { // 21a3: a launch whose grid a program of the graphics card has just written: three words that come with the commands from where it put
        // them, into the launch's description (32, 16 and 16 bits). Not read here (InlineToMemory::Take, Compute::Launch), and as many groups.
        using shader_programs::Ldc;
        using shader_programs::Top;
        auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra) { return Top(top) | r | (u64{ra} << 8) | (u64{7} << 16) | (u64{1} << 45); };
        auto s2r = [](u32 rd, u32 sr) { return Top(0xf0c8) | rd | (u64{sr} << 20) | (u64{7} << 16); };
        shader_asm::Asm a, b; // (a) word n of c0[0x10] = word n of c0[0], n = tid.x; (b) word x + 8 y + 64 z of c0[0x10] = 7, for its group (x, y, z)
        a.Emit(s2r(0, 0x21)); a.Emit(R(0x5c18, 2, 0, 0xFF) | (u64{2} << 39));
        a.Emit(Ldc(4, 0, 0)); a.Emit(Ldc(5, 0, 4)); a.Emit(Ldc(6, 0, 0x10)); a.Emit(Ldc(7, 0, 0x14));
        a.Emit(R(0x5c10, 4, 4, 2)); a.Emit(R(0x5c10, 6, 6, 2)); a.Emit(mem(0xeed4, 9, 4)); a.Emit(mem(0xeedc, 9, 6)); a.Exit();
        b.Emit(s2r(0, 0x25)); b.Emit(s2r(1, 0x26)); b.Emit(s2r(2, 0x27));
        b.Emit(R(0x5c18, 0, 1, 0) | (u64{3} << 39)); b.Emit(R(0x5c18, 0, 2, 0) | (u64{6} << 39)); b.Emit(R(0x5c18, 3, 0, 0xFF) | (u64{2} << 39));
        b.Emit(Ldc(6, 0, 0x10)); b.Emit(Ldc(7, 0, 0x14)); b.Emit(R(0x5c10, 6, 6, 3)); b.Mov32i(9, 7); b.Emit(mem(0xeedc, 9, 6)); b.Exit();
        const auto wa = a.Finish(), wb = b.Finish();
        constexpr u64 kFrom = kGpu + 0x20000, kCounts = kGpu + 0x30000, kOut = kGpu + 0x48000, kQmd = kGpu + 0xF9000;
        for (const int two : {0, 1, 6, 7, 8}) // the 16-bit ones as four bytes each, or as two; or the first two numbers in one piece (7: and the third by itself), or all three
            for (const bool twice : {false, true}) { // another launch after it with a grid from the commands: the old one is forgotten
                Rig r(&renderer);
                r.Put(kRegion, wa.data(), wa.size() * 8);
                r.Put(kRegion + 0x800, wb.data(), wb.size() * 8);
                const u32 grid[3] = {5, two == 8 ? 3u | 2u << 16 : 3u, 2};
                r.Put(kFrom, grid, sizeof grid);
                r.Put(kOut, std::vector<u8>(0x1000, 0).data(), 0x1000);
                const auto describe = [&](u64 at, u32 program, u32 x, u32 y, u32 z, u32 threads, u64 to, bool sized = true) {
                    const u32 c[9] = {u32(kFrom), u32(kFrom >> 32), sized ? 0x1000u : 0, 0, u32(to), u32(to >> 32), sized ? 0x10000u : 0, 0, 0};
                    r.Put(at + 0x100, c, sizeof c);
                    std::vector<u32> qmd(64);
                    auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 k = lo; k <= hi; ++k) { const u32 bit = (v >> (k - lo)) & 1u; qmd[k / 32] = (qmd[k / 32] & ~(1u << (k % 32))) | (bit << (k % 32)); } };
                    set(583, 580, 1); set(579, 576, 7); set(287, 256, program); set(415, 384, x); set(431, 416, y); set(447, 432, z);
                    set(607, 592, threads); set(623, 608, 1); set(639, 624, 1);
                    set(640, 640, 1); set(959, 928, u32(at + 0x100)); set(967, 960, u32((at + 0x100) >> 32)); set(991, 975, 0x100);
                    return qmd;
                };
                const auto first = describe(kQmd, 0, 1, 1, 1, 3, kCounts), second = describe(kQmd + 0x200, 0x800, 99, 98, two == 6 ? 2 : 97, 1, kOut);
                r.Put(kQmd, first.data(), 256);
                r.Put(kQmd + 0x200, second.data(), 256);
                const u64 waits = renderer.waits().read, taken = renderer.counts_on_card;
                r.IncSub(1, 0x000, {0xB1C0});
                r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
                r.IncSub(1, 0x02B4, {u32(kQmd >> 8)}); r.IncSub(1, 0x02BC, {3});
                std::vector<GpfifoEntry> v;
                auto part = [&](u64 address, u64 n) { GpfifoEntry e; e.raw = (address & 0xFFFFFFFC) | (((address >> 32) & 0xFF) << 32) | (n << 42); v.push_back(e); };
                for (u32 k = 0; k < (two == 7 ? 2u : two > 1 ? 1u : 3u); ++k) {
                    const u64 to = kQmd + 0x200 + (k == 0 ? 48 : k == 1 && two != 7 ? 52 : 54);
                    const bool third = two == 7 && k;
                    r.IncSub(1, 0x0180, {third ? 2u : two == 7 ? 6u : two > 1 ? u32(two) : two && k ? 2u : 4u, 1, u32(to >> 32), u32(to)});
                    r.IncSub(1, 0x01B0, {1});
                    r.W((3u << 29) | ((two > 1 && !third ? 2u : 1u) << 16) | (1u << 13) | (0x1B4 / 4)); // (its one word, or two, is the next list)
                    part(r.pb_start, (r.pb - r.pb_start) / 4);
                    part(third ? kCounts + 8 : kCounts + 4 * k, two > 1 && !third ? 2 : 1);
                    r.pb_start = r.pb;
                }
                r.IncSub(1, 0x02B4, {u32((kQmd + 0x200) >> 8)}); r.IncSub(1, 0x02BC, {3});
                if (twice) { // the same description, with a grid of the commands' own
                    r.IncSub(1, 0x0180, {8, 1, u32((kQmd + 0x230) >> 32), u32(kQmd + 0x230)});
                    r.IncSub(1, 0x01B0, {1});
                    r.IncSub(1, 0x01B4, {8}); r.IncSub(1, 0x01B4, {1u | 1u << 16});
                    r.IncSub(1, 0x02B4, {u32((kQmd + 0x200) >> 8)}); r.IncSub(1, 0x02BC, {3});
                }
                part(r.pb_start, (r.pb - r.pb_start) / 4);
                r.pb_start = r.pb;
                gap.clear();
                CHECK(r.gpu.Submit(r.ch, v, false, gap) && r.gpu.Run(gap) && gap.empty(), "a grid on the card: %s", gap.c_str());
                const u64 waited = renderer.waits().read - waits;
                if (dev->caps().indirect && dev->caps().host_import && dev->caps().direct_images && !Rig::Swapped()) {
                    CHECK(renderer.counts_on_card == taken + 1, "a grid on the card (%d, %d): read here", two, twice);
                    CHECK(twice || !waited, "a grid on the card (%d, %d): %llu waits", two, twice, (unsigned long long)waited);
                }
                std::vector<u32> out(0x400);
                r.Get(kOut, out.data(), out.size() * 4);
                int bad = 0;
                for (u32 k = 0; k < out.size(); ++k) bad += (out[k] == 7) != ((k % 8 < 5 && k / 8 % 8 < 3 && k / 64 < 2) || (twice && k < 8));
                CHECK(!bad, "a grid on the card%s%s: %d groups differ", two ? ", in halves" : "", twice ? ", and another" : "", bad);
                if (dev->caps().indirect && dev->caps().host_import && dev->caps().direct_images && !Rig::Swapped() && !twice) {
                    // a signal, and a wait for it by the card's own next work, while a program's writes are on their way; and constants that come
                    // with the commands over memory that the program reads: nobody waits for that
                    const u64 reports = renderer.waits().report, writes = renderer.waits().write, reads = renderer.waits().read;
                    const u64 sem = kGpu + 0x60000;
                    constexpr u64 kApart = 0x180000000, kApartCpu = 0x30000000; // (memory of its own: a pointer without a size reaches all of its mapping)
                    auto apart = NewMemory(kApartCpu, 0x20000);
                    r.ch.address_space->Reserve(0x20000, 0x20000, 0, true, kApart);
                    r.ch.address_space->Map(apart, kApartCpu, 0x20000, 0x20000, 0, true, kApart);
                    const auto busy = describe(kQmd + 0x400, 0x800, 512, 64, 16, 1, kApart, false); // (some milliseconds, in place)

                    r.Put(kQmd + 0x400, busy.data(), 256);
                    r.IncSub(1, 0x02B4, {u32((kQmd + 0x400) >> 8)}); r.IncSub(1, 0x02BC, {3});
                    r.Inc(0x1B00, {u32(sem >> 32), u32(sem), 5, 1u << 28}); // release
                    r.Inc(0x1B00, {u32(sem >> 32), u32(sem), 5, 1u << 28 | 1u << 16 | 1u}); // and acquire, >=
                    const u32 point = r.gpu.syncpoints.Allocate(), first_value = r.gpu.syncpoints.Value(point);
                    r.IncSub(0, 0x02C8, {point});
                    r.W((1u << 29) | (2u << 16) | (0x70 / 4)); r.W(first_value + 1); r.W(point << 8); // and a wait for a syncpoint of its own
                    r.Inc(0x2380, {0x1000, u32(kFrom >> 32), u32(kFrom)});
                    r.Inc(0x238C, {0});
                    r.W((1u << 29) | (3u << 16) | (0x2390 / 4)); for (u32 w : {9u, 8u, 7u}) r.W(w);
                    r.IncSub(1, 0x02B4, {u32(kQmd >> 8)}); r.IncSub(1, 0x02BC, {3});
                    CHECK(r.Submit(gap), "a signal waited for by the card: %s", gap.c_str());
                    CHECK(renderer.waits().report == reports && renderer.waits().write == writes && renderer.waits().read == reads, "a signal waited for by the card, and constants: %llu, %llu, %llu waits",
                          (unsigned long long)(renderer.waits().report - reports), (unsigned long long)(renderer.waits().write - writes), (unsigned long long)(renderer.waits().read - reads));
                    u32 now[3] = {}, signal = 0;
                    r.Get(kCounts, now, 12);
                    r.Get(sem, &signal, 4);
                    CHECK(now[0] == 9 && now[1] == 8 && now[2] == 7 && signal == 5, "constants in their turn: %u %u %u, the signal %u", now[0], now[1], now[2], signal);
                }
            }
    }

    { // 21b: buffers that programs reach by pointers with sizes: large ones are kept in the graphics card's memory (VulkanRenderer::
      // ChooseBuffers), small ones and unknown ones are used in place. Random launches over parts of three buffers, writes by the
      // processor and by the copy engine between them, everything compared with what a plain model says.
        using shader_programs::Ldc;
        using shader_programs::Top;
        auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra) { return Top(top) | r | (u64{ra} << 8) | (u64{7} << 16) | (u64{1} << 45); };
        shader_asm::Asm a; // word n of c0[0x10] = word n of c0[0] + c0[0x20]; n = tid.x + 64 ctaid.x
        a.Emit(Top(0xf0c8) | 0 | (u64{0x21} << 20) | (u64{7} << 16));
        a.Emit(Top(0xf0c8) | 1 | (u64{0x25} << 20) | (u64{7} << 16));
        a.Emit(R(0x5c18, 0, 1, 0) | (u64{6} << 39));    // ISCADD r0 = (r1 << 6) + r0
        a.Emit(R(0x5c18, 2, 0, 0xFF) | (u64{2} << 39)); // r2 = r0 << 2
        a.Emit(Ldc(4, 0, 0)); a.Emit(Ldc(5, 0, 4)); a.Emit(Ldc(6, 0, 0x10)); a.Emit(Ldc(7, 0, 0x14)); a.Emit(Ldc(8, 0, 0x20));
        a.Emit(R(0x5c10, 4, 4, 2)); a.Emit(R(0x5c10, 6, 6, 2));
        a.Emit(mem(0xeed4, 9, 4));
        a.Emit(R(0x5c10, 9, 9, 8));
        a.Emit(mem(0xeedc, 9, 6));
        a.Exit();
        const auto words = a.Finish();
        constexpr u64 kSpace = kGpu + 0x20000, kQmds = kGpu + 0xF0000;
        constexpr u32 kWords = 0x18000; // 384 KiB: three buffers of 128
        for (const u32 seed : {2u, 7u, 11u}) {
        std::mt19937 rnd(seed);
        const u64 mirrored = renderer.surface_cache().mirrored;
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Put(kRegion + 0x800, words.data(), words.size() * 8);
        std::vector<u32> model(kWords);
        for (u32& w : model) w = rnd();
        r.Put(kSpace, model.data(), model.size() * 4);
        r.IncSub(1, 0x000, {0xB1C0});
        r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
        r.IncSub(4, 0x000, {0xB0B5});
        const u64 copies = renderer.byte_copies();
        bool good = true;
        for (u32 round = 0; round < 60 && good; ++round) {
            const u32 n = 1 + rnd() % 6;
            for (u32 k = 0; k < n; ++k) {
                if (rnd() % 4 == 0) { // inline to memory
                    const u32 at = rnd() % kWords, v = rnd();
                    const u64 to = kSpace + u64{at} * 4;
                    r.Inc(0x0180, {4, 1, u32(to >> 32), u32(to), 4});
                    r.Inc(0x01B0, {1});
                    r.Inc(0x01B4, {v});
                    model[at] = v;
                    continue;
                }
                if (rnd() % 3 == 0) { // the copy engine
                    const u32 most = rnd() % 2 ? 64 : 0x9000, count = 1 + rnd() % most, from = rnd() % (kWords - count), to = rnd() % (kWords - count);
                    if (from < to + count && to < from + count) continue;
                    const u64 x = kSpace + u64{from} * 4, y = kSpace + u64{to} * 4;
                    r.IncSub(4, 0x0400, {u32(x >> 32), u32(x), u32(y >> 32), u32(y)});
                    if (count % 16 == 0) { r.IncSub(4, 0x0410, {64, 64, 64, count / 16}); r.IncSub(4, 0x0300, {0x382}); }
                    else { r.IncSub(4, 0x0418, {count * 4}); r.IncSub(4, 0x0300, {0x182}); }
                    std::copy_n(model.begin() + from, count, model.begin() + to);
                    continue;
                }
                static constexpr u32 kGroups[5] = {4, 16, 64, 256, 512}; // 1 KiB .. 128 KiB
                const u32 groups = kGroups[rnd() % 5], count = groups * 64, from = rnd() % 3 * 0x8000 + rnd() % (0x8000 / count) * count, slot = round % 2 * 8 + k;
                u32 to = rnd() % 3 * 0x8000 + rnd() % (0x8000 / count) * count;
                if (from == to) to = (to + 0x8000) % kWords; // (else: which thread is first?)
                const bool sizes = rnd() % 5 != 0;
                const u32 add = rnd(), c[9] = {u32(kSpace + from * 4), u32((kSpace + from * 4) >> 32), sizes ? count * 4 : 0, 0, u32(kSpace + to * 4), u32((kSpace + to * 4) >> 32), sizes ? count * 4 : 0, 0, add};
                const u64 q = kQmds + slot * 0x200;
                r.Put(q + 0x100, c, sizeof c);
                u32 qmd[64] = {};
                auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
                set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
                set(415, 384, groups); set(431, 416, 1); set(447, 432, 1); set(607, 592, 64); set(623, 608, 1); set(639, 624, 1);
                set(640, 640, 1); set(959, 928, u32(q + 0x100)); set(967, 960, u32((q + 0x100) >> 32)); set(991, 975, 0x100);
                r.Put(q, qmd, sizeof qmd);
                r.IncSub(1, 0x02B4, {u32(q >> 8)});
                r.IncSub(1, 0x02BC, {3});
                for (u32 i = 0; i < count; ++i) model[to + i] = model[from + i] + add;
            }
            CHECK(r.Submit(gap), "buffers, round %u: %s", round, gap.c_str());
            for (u32 k = 0; k < 4; ++k) { // the processor looks at some places, and writes at some
                const u32 at = rnd() % (kWords - 64);
                u32 got[64];
                r.Get(kSpace + u64{at} * 4, got, sizeof got);
                good &= std::memcmp(got, &model[at], sizeof got) == 0;
                if (k & 1) { for (u32 i = 0; i < 16; ++i) model[at + i] = rnd(); r.Put(kSpace + u64{at} * 4, &model[at], 64); }
            }
            CHECK(good, "buffers, round %u: something else is in memory", round);
        }
        std::vector<u32> all(kWords);
        r.Get(kSpace, all.data(), all.size() * 4);
        CHECK(all == model, "buffers: something else is in memory at the end");
        if (dev->caps().host_import && dev->caps().direct_images) CHECK(renderer.surface_cache().mirrored > mirrored + 20, "buffers in the card's memory: %llu", (unsigned long long)(renderer.surface_cache().mirrored - mirrored));
        if (dev->caps().host_import && dev->caps().direct_images) CHECK(renderer.byte_copies() > copies, "copies on the card: %llu", (unsigned long long)(renderer.byte_copies() - copies));
        // vertices that a program put into such a buffer: drawn from there, without waiting
        std::vector<u8> v(96);
        r.Get(kVerts, v.data(), v.size());
        r.Put(kSpace, v.data(), v.size());
        const u32 c[9] = {u32(kSpace), u32(kSpace >> 32), 0x10000, 0, u32(kSpace + 0x20000), u32(kSpace >> 32), 0x10000, 0, 0};
        r.Put(kQmds + 0x100, c, sizeof c);
        u32 grid[1];
        r.Get(kQmds + 48, grid, 4); // (the grid's x is at bit 384)
        grid[0] = 256;
        r.Put(kQmds + 48, grid, 4);
        r.Target(0xD5, true, kW * 4);
        r.IncSub(1, 0x02B4, {u32(kQmds >> 8)});
        r.IncSub(1, 0x02BC, {3});
        const u64 from = kSpace + 0x20000;
        r.Inc(0x1C04, {u32(from >> 32), u32(from)});
        r.Inc(0x1F00, {u32((from + 95) >> 32), u32(from + 95)});
        r.Draw();
        const u64 waits = renderer.waits().read;
        CHECK(r.Submit(gap), "vertices from a buffer: %s", gap.c_str());
        const u64 waited = renderer.waits().read - waits;
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                float e[3];
                Expected(colours, x, y, e);
                for (int k = 0; k < 3; ++k) bad += std::fabs(float(px[(y * kW + x) * 4 + static_cast<u32>(k)]) / 255 - e[k]) > 0.03f;
            }
        CHECK(bad == 0, "vertices from a buffer in the card's memory: %d components differ", bad);
        if (dev->caps().host_import && dev->caps().vertex_formats) CHECK(waited == 0, "vertices from a buffer: %llu waits", (unsigned long long)waited);
        }
    }
    { // 21: a compute launch (MAXWELL_COMPUTE_B, QMD 01_07): 64 threads load in[i] through a base pointer in
        const u64 dispatches0 = renderer.dispatches();
      // constant buffer 0, store it to shared memory, wait at BAR.SYNC, and write their neighbour's word
      // (shared[i + 1]; the last thread reads past the 256 declared bytes: 0) to out[i] = base + 256 + 4i
        using shader_programs::Top;
        auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto i32 = [](u32 rd, u32 ra, u32 imm) { return Top(0x1c00) | rd | (u64{ra} << 8) | (u64{imm} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra) { return Top(top) | r | (u64{ra} << 8) | (u64{7} << 16); };
        shader_asm::Asm a;
        a.Emit(Top(0xf0c8) | 0 | (u64{0x21} << 20) | (u64{7} << 16));         // S2R r0 = tid.x
        a.Emit(R(0x5c18, 2, 0, 0xFF) | (u64{2} << 39));                       // ISCADD r2 = (r0 << 2) + RZ
        a.Emit(shader_programs::Ldc(6, 0, 0));
        a.Emit(shader_programs::Ldc(7, 0, 4));
        a.Emit(R(0x5c10, 6, 6, 2));                                             // IADD r6 = r6 + r2
        a.Emit(mem(0xeed4, 3, 6) | (u64{1} << 45));                            // LDG.E.32 r3 = [r6]
        a.Emit(mem(0xef5c, 3, 2));                                              // STS.32 [r2] = r3
        a.Emit(0xf0a81b8000070000ull);                                          // BAR.SYNC 0
        a.Emit(i32(8, 2, 4));                                                   // IADD32I r8 = r2 + 4
        a.Emit(mem(0xef4c, 9, 8));                                              // LDS.32 r9 = [r8]
        a.Emit(i32(6, 6, 256));                                                 // IADD32I r6 = r6 + 256
        a.Emit(mem(0xeedc, 9, 6) | (u64{1} << 45));                            // STG.E.32 [r6] = r9
        a.Exit();
        const auto words = a.Finish();
        constexpr u64 kQmd = kGpu + 0xF9000, kBuf = kGpu + 0xFA000, kSem = kGpu + 0xFB000;
        Rig r(&renderer);
        r.Put(kRegion + 0x800, words.data(), words.size() * 8);
        std::vector<u32> in(64), out(64, 0xDEADBEEF);
        for (u32 i = 0; i < 64; ++i) in[i] = 0x1000 + i * 7;
        r.Put(kBuf, in.data(), 256);
        r.Put(kBuf + 256, out.data(), 256);
        const u64 ptr = kBuf;
        r.Put(kCbuf + 0x300, &ptr, 8);
        u32 qmd[64] = {};
        auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
        set(583, 580, 1); set(579, 576, 7);                                    // QMD 01_07
        set(287, 256, 0x800);                                                   // PROGRAM_OFFSET
        set(415, 384, 1); set(431, 416, 1); set(447, 432, 1);                  // grid 1 x 1 x 1
        set(607, 592, 64); set(623, 608, 1); set(639, 624, 1);                 // 64 x 1 x 1 threads
        set(561, 544, 256);                                                     // SHARED_MEMORY_SIZE
        set(640, 640, 1); set(959, 928, u32(kCbuf + 0x300)); set(967, 960, u32((kCbuf + 0x300) >> 32)); set(991, 975, 0x100); // constant buffer 0
        set(202, 202, 1); set(767, 736, u32(kSem)); set(775, 768, u32(kSem >> 32)); set(831, 800, 0xC0FFEE); set(799, 799, 1); // release 0: one word
        r.Put(kQmd, qmd, sizeof qmd);
        const u32 zero = 0;
        r.Put(kSem, &zero, 4);
        r.IncSub(1, 0x000, {0xB1C0});
        r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
        r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
        r.IncSub(1, 0x02BC, {3});                                               // SEND_SIGNALING_PCAS_B: launch
        CHECK(r.Submit(gap), "compute launch: %s", gap.c_str());
        r.Get(kBuf + 256, out.data(), 256);
        int bad = 0;
        for (u32 i = 0; i < 64; ++i) bad += out[i] != (i < 63 ? in[i + 1] : 0u);
        u32 sem = 0;
        r.Get(kSem, &sem, 4);
        CHECK(bad == 0, "compute: neighbour words through shared memory and a barrier (%d differ; out[0] %x)", bad, out[0]);
        CHECK(sem == 0xC0FFEE && renderer.dispatches() == dispatches0 + 1, "compute: QMD semaphore release (%x)", sem);
    }

    // A table of colours as Unreal Engine makes it: 32 slices of a 3D target of 10-bit colours, the slice chosen by the vertex
    // program (the instance) and read again by the pixel program.
    const auto draw_table = [&](Rig& r, u64 kVolume, u32 depth_log2, bool routed = false) { // routed: a geometry program names the slice, as on the first Switch
        using namespace shader_programs;
        constexpr u32 kSide = 32;
        const float colours[3][4] = {};
        Header vh;
        vh.Set(0, 5, 1); vh.Set(5, 5, 3); vh.Set(10, 4, 1);
        vh.Set(192, 4, 0xF); vh.Set(196, 4, 0xF); vh.Set(336 + 14, 1, 1); vh.Set(424 + 1, 1, 1); vh.Set(428, 4, 0xF); vh.Set(432, 4, 0xF); vh.Set(436, 4, 1);
        shader_asm::Asm va;
        va.Emit(Ald(0, 0x80, 4));
        va.Emit(Ald(8, 0x90, 4));
        va.Emit(Ald(5, 0x2F8, 1));
        va.Emit(Ast(0, 0x70, 4));
        va.Emit(Ast(8, 0x80, 4));
        va.Emit(Ast(5, routed ? 0x90 : 0x64, 1));
        va.Exit();
        Header gh;
        gh.Set(0, 5, 1); gh.Set(5, 5, 3); gh.Set(10, 4, 4); gh.Set(24, 1, 1); gh.Set(120, 4, 7); gh.Set(128, 12, 3); gh.Set(196, 4, 1); gh.Set(424 + 1, 1, 1);
        shader_asm::Asm ga;
        ga.Mov32i(0, 0); ga.Mov32i(1, 0);
        ga.Emit(AldV(3, 0x90, 1, 1));
        ga.Emit(Ast(3, 0x64, 1));
        ga.Exit();
        Header ph;
        ph.Set(0, 5, 2); ph.Set(5, 5, 3); ph.Set(10, 4, 5); ph.Set(184 + 1, 1, 1); ph.Set(192, 8, 0xAA); ph.Set(576, 4, 0xF);
        shader_asm::Asm pa;
        pa.Emit(Ipa(0, 0x80, 0)); pa.Emit(Ipa(1, 0x84, 0));
        pa.Emit(Ipa(4, 0x64, 0));
        pa.Emit(0x5cb8000000000000ull | kPT | (4ull << 20) | (2ull << 10) | (2ull << 8) | 2); // I2F
        pa.Emit(0x1e00000000000000ull | kPT | (u64{0x3D042108u} << 20) | (2ull << 8) | 2);  // / 31
        pa.Mov32i(3, 0x3F800000u);
        pa.Exit();
        const auto vs = Bytes(vh, va), ps = Bytes(ph, pa);
        const float c[3][4] = {{0, 0, 0, 1}, {2, 0, 0, 1}, {0, 2, 0, 1}};
        r.Setup(c, 1.0f);
        const float v[4][8] = {{-1, -1, 0, 1, 0, 0, 0, 1}, {-1, 1, 0, 1, 0, 1, 0, 1}, {1, -1, 0, 1, 1, 0, 0, 1}, {1, 1, 0, 1, 1, 1, 0, 1}};
        r.Put(kVerts, v, sizeof v);
        r.Inc(0x1F00, {u32((kVerts + sizeof v - 1) >> 32), u32(kVerts + sizeof v - 1)});
        r.Put(kRegion, vs.data(), vs.size());
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        if (routed) { const auto gs = Bytes(gh, ga); r.Put(kRegion + 0x800, gs.data(), gs.size()); r.Inc(0x2000 + 4 * 64, {1u | (4u << 4)}); r.Inc(0x2004 + 4 * 64, {0x800}); }
        r.Inc(0x121C, {1});
        r.Inc(0x0800, {u32(kVolume >> 32), u32(kVolume), kSide, kSide, 0xD1, (depth_log2 << 8) | (1u << 16), kSide, 0, 0});
        r.Inc(0x0A00, {Fb(kSide / 2.0f), Fb(kSide / 2.0f), Fb(0.0f), Fb(kSide / 2.0f), Fb(kSide / 2.0f), Fb(0.0f)});
        r.Inc(0x0FF4, {kSide << 16, kSide << 16});
        r.Inc(0x15CC, {1u << 16});
        for (u32 k = 0; k < kSide; ++k) { r.Inc(0x1618, {5u | (k ? 1u << 26 : 0u)}); r.Inc(0xD74, {0}); r.Inc(0xD78, {4}); r.Inc(0x1614, {0}); }
    };
    if (dev->caps().vertex_layer) for (const bool routed : {false, true}) for (const bool distrust : {false, true}) for (u32 depth_log2 = 0; depth_log2 < 6; ++depth_log2) { // (the second time worked out by the interpreter)
        constexpr u32 kSide = 32;
        renderer.distrust_tables = distrust;
        struct Back { bool& b; ~Back() { b = false; } } back{renderer.distrust_tables};
        constexpr u64 kVolume = kGpu + 0x40000;
        Rig r(&renderer);
        draw_table(r, kVolume, depth_log2, routed);
            CHECK(r.Submit(gap), "a table of colours: %s", gap.c_str());
        if (distrust) {
            std::string said;
            for (const std::string& l : renderer.scene().Finish()) said += l + "\n";
            CHECK(said.find("texels differ, as they should") != std::string::npos, "a table worked out on the processor: %s", said.c_str());
        }
        if (!depth_log2 && !distrust && !routed) { // the report tells what was drawn: black first, white last
            std::string told;
            for (const std::string& l : renderer.scene().Finish()) told += l + "\n";
            CHECK(told.find("as it should be") != std::string::npos && told.find("on the processor") == std::string::npos, "a table that the card makes rightly is left as it is: %s", told.c_str());
            CHECK(told.find("volume drawn at") != std::string::npos && told.find("32 x 32 x 32") != std::string::npos && told.find("stage 5") != std::string::npos, "what is told of a table: %s", told.c_str());
            if (std::getenv("NEXUS_TEST_SHOW")) std::printf("%s", told.c_str());
        }
            const BlockLinear bl{kSide * 4, kSide, kSide, 0, depth_log2};
            std::vector<u8> mem(bl.size());
            r.Get(kVolume, mem.data(), mem.size());
            int bad = 0;
            u32 first = 0;
            for (u32 z = 0; z < kSide; ++z)
                for (u32 y = 0; y < kSide; ++y)
                    for (u32 x = 0; x < kSide; ++x) {
                        u32 p;
                        std::memcpy(&p, &mem[bl.Offset(x * 4, y, z)], 4);
                        const auto near = [](u32 a, float b) { return std::fabs(a / 1023.0f - b) < 0.002f; };
                        if (!(near(p & 1023, (x + 0.5f) / kSide) && near(p >> 10 & 1023, (y + 0.5f) / kSide) && near(p >> 20 & 1023, z / 31.0f))) { if (!bad++) first = p; }
                    }
            CHECK(bad == 0, "a table of colours (blocks %u deep, %s): %d texels differ, the first 0x%08X", 1u << depth_log2, routed ? "through a geometry program" : "straight", bad, first);
        }
    { // 22b: depth textures (docs/stage2/RENDERER.md, "Depth textures"). (a) 8x8 threads fetch (TLDS.LZ) texel
      // (x, y) of a block-linear depth texture in each of S8Z24, Z24S8, Z16 and ZF32 and store the depth as
      // a float; (b) TEXS 2D shadow (level zero) at the centre of a texture of depth 0x800000 / 0xFFFFFF with
      // LEQUAL and one reference per thread; (c) refusals: a header selecting the stencil, a comparing
      // sample with DEPTH_COMPARE off, and a float depth outside 0..1.
        using shader_programs::Top;
        auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto s2r = [](u32 rd, u32 sr) { return Top(0xf0c8) | rd | (u64{sr} << 20) | (u64{7} << 16); };
        auto i32 = [](u32 rd, u32 ra, u32 imm) { return Top(0x1c00) | rd | (u64{ra} << 8) | (u64{imm} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra, u32 off) { return Top(top) | r | (u64{ra} << 8) | (u64{off & 0xFFFFFF} << 20) | (u64{7} << 16) | (u64{1} << 45); };
        shader_asm::Asm fa;
        fa.Emit(s2r(0, 0x21)); fa.Emit(s2r(1, 0x22));
        fa.Emit((0xdaull << 56) | (2ull << 53) | (4ull << 50) | (3ull << 36) | (6ull << 28) | (1ull << 20) | (0ull << 8) | 4 | (7ull << 16)); // TLDS.LZ 2D: r4..r7
        fa.Emit(R(0x5c18, 8, 1, 0) | (u64{3} << 39));   // r8 = y * 8 + x
        fa.Emit(R(0x5c18, 8, 8, 0xFF) | (u64{2} << 39)); // r8 *= 4
        fa.Emit(shader_programs::Ldc(10, 0, 0)); fa.Emit(shader_programs::Ldc(11, 0, 4));
        fa.Emit(R(0x5c10, 10, 10, 8));
        fa.Emit(mem(0xeedc, 4, 10, 0));                  // STG.E [r10] = depth
        fa.Exit();
        shader_asm::Asm sa;
        sa.Emit(s2r(3, 0x21));
        sa.Emit(R(0x5c18, 8, 3, 0xFF) | (u64{2} << 39)); // r8 = tid * 4
        sa.Emit(shader_programs::Ldc(12, 0, 0)); sa.Emit(shader_programs::Ldc(13, 0, 4));
        sa.Emit(R(0x5c10, 12, 12, 8));
        sa.Emit(mem(0xeed4, 2, 12, 0));                  // r2 = reference (in[tid])
        sa.Mov32i(0, std::bit_cast<u32>(0.5f)); sa.Mov32i(1, std::bit_cast<u32>(0.5f));
        sa.Emit((0xd8ull << 56) | (6ull << 53) | (0ull << 50) | (3ull << 36) | (0xFFull << 28) | (2ull << 20) | (0ull << 8) | 4 | (7ull << 16)); // TEXS.LZ 2D shadow: r4
        sa.Emit(mem(0xeedc, 4, 12, 256));                // out[tid] = result
        sa.Exit();
        const auto fetch_prog = fa.Finish(), shadow_prog = sa.Finish();
        constexpr u64 kQmd = kGpu + 0xF9000, kOut = kGpu + 0xC8000;
        auto launch = [&](Rig& r, const std::vector<u64>& words, const tic_tsc::Words& tic, const tic_tsc::Words& tsc, u32 bx, u32 by, u64 to = kGpu + 0xC8000, bool wait = true) {
            const u64 slot = wait ? 0 : 1, kCb = kCbuf + slot * 0x400, kDesc = kQmd + slot * 0x200; // (one that does not wait: in places of its own)
            r.Put(kRegion + 0x800 + slot * 0x800, words.data(), words.size() * 8);
            const u64 ptr = to;
            r.Put(kCb + 0x300, &ptr, 8);
            const u32 handle_word = 5u | (7u << 20);
            r.Put(kCb + 0x200 + 3 * 4, &handle_word, 4);
            r.Put(kTicPool + 5 * 32, tic.w, 32);
            r.Put(kTscPool + 7 * 32, tsc.w, 32);
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800 + static_cast<u32>(slot) * 0x800);
            set(415, 384, 1); set(431, 416, 1); set(447, 432, 1);
            set(607, 592, bx); set(623, 608, by); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(kCb + 0x300)); set(967, 960, u32((kCb + 0x300) >> 32)); set(991, 975, 0x100);
            set(642, 642, 1); set(959 + 128, 928 + 128, u32(kCb + 0x200)); set(967 + 128, 960 + 128, u32((kCb + 0x200) >> 32)); set(991 + 128, 975 + 128, 0x100);
            r.Put(kDesc, qmd, sizeof qmd);
            r.IncSub(1, 0x000, {0xB1C0});
            r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            r.IncSub(1, 0x2608, {2});
            r.IncSub(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 15});
            r.IncSub(1, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 15});
            r.IncSub(1, 0x02B4, {u32(kDesc >> 8)});
            r.IncSub(1, 0x02BC, {3});
            return !wait || r.Submit(gap);
        };
        for (const bool pass : {false, true}) for (u32 deep = 0; deep < 6; ++deep) { // a table of 32 x 32 x 32 colours looked up between its texels (TEXS.LZ 3D): what it says is where it is
            shader_asm::Asm ta;
            ta.Emit(s2r(0, 0x21)); ta.Emit(s2r(1, 0x22));
            ta.Emit(R(0x5c18, 8, 1, 0) | (u64{3} << 39));    // r8 = (y * 8 + x) * 16
            ta.Emit(R(0x5c18, 8, 8, 0xFF) | (u64{4} << 39));
            for (u32 k = 0; k < 2; ++k) {
                ta.Emit(Top(0x5cb8) | k | (u64{k} << 20) | (2ull << 10) | (2ull << 8) | (u64{7} << 16));  // I2F
                ta.Emit(0x1e00000000000000ull | (u64{7} << 16) | (u64{std::bit_cast<u32>(0.125f)} << 20) | (u64{k} << 8) | k); // FMUL32I / 8
            }
            ta.Emit(0x1e00000000000000ull | (u64{7} << 16) | (u64{std::bit_cast<u32>(0.75f)} << 20) | (0ull << 8) | 2); // z = x * 0.75
            ta.Emit((0xd8ull << 56) | (1ull << 59) | (11ull << 53) | (4ull << 50) | (3ull << 36) | (6ull << 28) | (2ull << 20) | (0ull << 8) | 4 | (7ull << 16));
            ta.Emit(shader_programs::Ldc(10, 0, 0)); ta.Emit(shader_programs::Ldc(11, 0, 4));
            ta.Emit(R(0x5c10, 10, 10, 8));
            for (u32 k = 0; k < 4; ++k) ta.Emit(mem(0xeedc, 4 + k, 10, 4 * k));
            ta.Exit();
            constexpr u64 kTable = kGpu + 0x40000;
            Rig r(&renderer);
            const BlockLinear bl{32 * 4, 32, 32, 0, deep};
            std::vector<u8> t(bl.size());
            for (u32 z = 0; z < 32; ++z)
                for (u32 y = 0; y < 32; ++y)
                    for (u32 x = 0; x < 32; ++x) {
                        const auto n = [](u32 c) { return static_cast<u32>(std::lround(c / 31.0 * 1023)); };
                        const u32 v = n(x) | n(y) << 10 | n(z) << 20 | 3u << 30;
                        std::memcpy(&t[bl.Offset(x * 4, y, z)], &v, 4);
                    }
            const bool drawn = pass && dev->caps().vertex_layer; // (drawn by the device and still only there)
            if (drawn) draw_table(r, kTable, deep);
            else r.Put(kTable, t.data(), t.size());
            tic_tsc::Words h = tic_tsc::BlockLinear(0x09, 2, kTable, 32, 32, 2, 0, 0, 32);
            h.Set(104, 102, deep);
            CHECK(launch(r, ta.Finish(), h, tic_tsc::Sampler(2, 2, 1), 8, 8), "a table looked up: %s", gap.c_str());
            float o[64][4];
            r.Get(kOut, o, sizeof o);
            int wrong = 0;
            for (u32 y = 0; y < 8; ++y)
                for (u32 x = 0; x < 8; ++x) {
                    const auto at = [](float c) { return std::clamp((c * 32 - 0.5f) / 31, 0.0f, 1.0f); };
                    const float want[4] = {drawn ? std::clamp(x / 8.0f, 0.5f / 32, 31.5f / 32) : at(x / 8.0f), drawn ? std::clamp(y / 8.0f, 0.5f / 32, 31.5f / 32) : at(y / 8.0f), at(x / 8.0f * 0.75f), 1};
                    for (int c = 0; c < 4; ++c) wrong += std::fabs(o[y * 8 + x][c] - want[c]) > 0.004f;
                }
            CHECK(!wrong, "a table looked up (blocks %u deep): %d components differ; texel (5, 3): %g %g %g %g", 1u << deep, wrong, o[29][0], o[29][1], o[29][2], o[29][3]);
        }
        for (const bool wide : {false, true}) { // (wide: as on devices whose subgroups have more than 32 threads)
            // lanes: 16 threads each write their lane, its five masks, the ballot of the odd threads, the packed thread
          // id, and SHFL across the quad, up by 1, down by 3, and by an index in the bound's part of the group; the
          // results are checked against the lanes the device reports
            shader_asm::Asm la;
            la.Emit(s2r(0, 0x21));                            // x
            la.Emit(s2r(2, 0x00));
            for (u32 k = 0; k < 5; ++k) la.Emit(s2r(3 + k, 0x38 + k));
            la.Emit(Top(0x0400) | 16 | (u64{0} << 8) | (u64{1} << 20) | (u64{7} << 16)); // r16 = x & 1
            la.Emit(Top(0x5b6a) | (u64{7} << 0) | (u64{0} << 3) | (u64{16} << 8) | (u64{255} << 20) | (u64{7} << 39) | (u64{7} << 16)); // ISETP.NE p0 = r16 != 0
            la.Emit(Top(0x50d8) | 8 | (u64{7} << 45) | (u64{0} << 39) | (u64{7} << 16)); // VOTE.ALL r8 = the mask of p0
            la.Emit(s2r(9, 0x20));
            const auto shfl = [](u32 rd, u32 mode, u32 lane, u32 bound) { return Top(0xef17) | rd | (u64{7} << 16) | (u64{3} << 28) | (u64{mode} << 30) | (u64{lane} << 20) | (u64{bound} << 34); };
            la.Emit(shfl(10, 3, 3, 0x1c03));
            la.Emit(shfl(11, 1, 1, 0x001f));
            la.Emit(shfl(12, 2, 3, 0x001f));
            la.Emit(shfl(13, 0, 1, 0x1c03));
            la.Emit(R(0x5c18, 14, 0, 0xFF) | (u64{6} << 39)); // r14 = x * 64
            la.Emit(shader_programs::Ldc(24, 0, 0)); la.Emit(shader_programs::Ldc(25, 0, 4));
            la.Emit(R(0x5c10, 24, 24, 14));
            for (u32 k = 0; k < 12; ++k) la.Emit(mem(0xeedc, 2 + k, 24, 4 * k));
            for (u32 k = 0; k < 4; ++k) { // votes: all, any and equal over the odd threads, all over everyone; not zero: yes
                la.Emit(Top(0x50d8) | 255 | u64{1} << 45 | u64{k < 3 ? 0u : 7u} << 39 | u64{k < 3 ? k : 0u} << 48 | u64{7} << 16);
                la.Emit(Top(0x5ca0) | 17 | 3 << 8 | u64{255} << 20 | u64{1} << 39 | u64{7} << 16);
                la.Emit(mem(0xeedc, 17, 24, 48 + 4 * k));
            }
            la.Exit();
            Rig r(&renderer);
            shader::CacheConfig config;
            config.wide_lanes = wide;
            r.gpu.shader_cache = std::make_shared<shader::ShaderCache>(config);
            const auto words = la.Finish();
            const bool ok = launch(r, words, tic_tsc::BlockLinear(0x08, 2, kTexture, 1, 1), tic_tsc::Sampler(1, 1, 1), 16, 1);
            u32 out[16][16] = {};
            r.Get(kOut, out, sizeof out);
            if (!(dev->caps().lane_stages & VK_SHADER_STAGE_COMPUTE_BIT)) CHECK(!ok, "lanes refused without subgroups");
            else {
                CHECK(ok, "lanes: %s", gap.c_str());
                // the threads that run together: those with consecutive ballots of the same lanes; x of each lane is
                // found through the group's size (its threads are consecutive here)
                u32 size = 0;
                for (u32 x = 0; x < 16; ++x) size = std::max(size, out[x][0] + 1);
                int bad[4] = {};
                for (u32 x = 0; x < 16; ++x) {
                    const u32 l = out[x][0], base = x - l, bit = 1u << l;
                    bad[0] += out[x][1] != bit || out[x][2] != bit - 1 || out[x][3] != (bit | (bit - 1)) || out[x][4] != ~(bit | (bit - 1)) || out[x][5] != ~(bit - 1);
                    u32 odd = 0;
                    for (u32 k = 0; k < size; ++k) odd |= ((base + k) & 1) << k;
                    bad[1] += out[x][6] != odd;
                    bad[2] += out[x][7] != x;
                    bad[3] += out[x][8] != base + (l ^ 3) || out[x][9] != (l ? x - 1 : x) || (l + 3 < size && out[x][10] != x + 3) || out[x][11] != base + ((l & ~3u) | 1);
                }
                CHECK(size == 8 || size == 4 || size == 16, "lanes: groups of %u", size);
                CHECK(bad[0] == 0, "lane masks: %d threads differ", bad[0]);
                CHECK(bad[1] == 0, "ballot: %d threads differ (%x)", bad[1], out[0][6]);
                int votes = 0;
                for (u32 x = 0; x < 16; ++x) votes += out[x][12] || !out[x][13] || out[x][14] || !out[x][15];
                CHECK(votes == 0, "votes: %d threads differ (%x %x %x %x)", votes, out[0][12], out[0][13], out[0][14], out[0][15]);
                CHECK(bad[2] == 0, "packed thread id: %d differ", bad[2]);
                CHECK(bad[3] == 0, "SHFL: %d threads differ (%u %u %u %u)", bad[3], out[1][8], out[1][9], out[1][10], out[1][11]);
            }
        }
        // a depth texture header: depth from R (from G for Z24S8), then 0, 0, 1
        auto depth_tic = [&](u32 comps, u32 type, u32 w, u32 h, u32 depth_src) {
            auto t = tic_tsc::BlockLinear(comps, type, kTexture, w, h, 1, 0);
            if (comps == 0x29) t.Set(9, 7, 4); // (the stencil, in the first component, has integers: the depth is what is read)
            t.Set(21, 19, depth_src).Set(24, 22, 0).Set(27, 25, 0).Set(30, 28, 7);
            return t;
        };
        const auto nearest = tic_tsc::Sampler(1, 1, 1);
        struct F { u32 comps, bytes, src; const char* name; };
        shader_asm::Asm ca; // word n from c0[8] to c0[0]
        ca.Emit(s2r(0, 0x21)); ca.Emit(R(0x5c18, 2, 0, 0xFF) | (u64{2} << 39));
        ca.Emit(shader_programs::Ldc(4, 0, 8)); ca.Emit(shader_programs::Ldc(5, 0, 12)); ca.Emit(shader_programs::Ldc(6, 0, 0)); ca.Emit(shader_programs::Ldc(7, 0, 4));
        ca.Emit(R(0x5c10, 4, 4, 2)); ca.Emit(R(0x5c10, 6, 6, 2)); ca.Emit(mem(0xeed4, 9, 4, 0)); ca.Emit(mem(0xeedc, 9, 6, 0)); ca.Exit();
        const auto copy_prog = ca.Finish();
        // (as it is in memory, and as a program of the graphics card has just made it: then the card makes the floats as well)
        for (const bool made : {false, true}) for (const F fm : {F{0x2b, 4, 2, "S8Z24"}, F{0x29, 4, 3, "Z24S8"}, F{0x3a, 2, 2, "Z16"}, F{0x2f, 4, 2, "ZF32"}, F{0x30, 8, 2, "ZF32_X24S8"}}) {
            const BlockLinear tl{8 * fm.bytes, 8, 1, 0, 0};
            std::vector<u8> tex(tl.size());
            std::vector<float> want(64);
            for (u32 y = 0; y < 8; ++y)
                for (u32 x = 0; x < 8; ++x) {
                    const u32 i = y * 8 + x;
                    u32 w = 0;
                    if (fm.comps == 0x2b) { const u32 d = i * 262143u; w = d | (0xA5u << 24); want[i] = d / 16777215.0f; }       // stencil 0xA5 above
                    else if (fm.comps == 0x29) { const u32 d = i * 262143u; w = (d << 8) | 0x5Au; want[i] = d / 16777215.0f; } // stencil 0x5A below
                    else if (fm.comps == 0x3a) { const u32 d = i * 1000u; w = d; want[i] = d / 65535.0f; }
                    else { const float d = i / 63.0f; std::memcpy(&w, &d, 4); want[i] = d; }
                    std::memcpy(&tex[tl.Offset(x * fm.bytes, y)], &w, std::min(fm.bytes, 4u));
                }
            Rig r(&renderer);
            const u64 tiled = renderer.tiler().moved;
            if (made) {
                const u64 from = kGpu + 0x40000;
                r.Put(from, tex.data(), tex.size());
                r.Put(kCbuf + 0x708, &from, 8);
                CHECK(launch(r, copy_prog, depth_tic(0x2f, 7, 8, 8, 2), nearest, static_cast<u32>(tex.size() / 4), 1, kGpu + 0x48000, false), "a depth texture made by a program: %s", gap.c_str());
                r.IncSub(4, 0x000, {0xB0B5}); // (and brought there by the card)
                r.IncSub(4, 0x0400, {u32((kGpu + 0x48000) >> 32), u32(kGpu + 0x48000), u32(kTexture >> 32), u32(kTexture), 0, 0, u32(tex.size()), 1});
                r.IncSub(4, 0x0300, {0x182});
            } else r.Put(kTexture, tex.data(), tex.size());
            std::vector<float> out(64, -1.0f);
            r.Put(kOut, out.data(), 256);
            const bool ok = launch(r, fetch_prog, depth_tic(fm.comps, fm.comps == 0x2f || fm.comps == 0x30 ? 7 : 2, 8, 8, fm.src), nearest, 8, 8);
            r.Get(kOut, out.data(), 256);
            int bad = 0;
            for (u32 i = 0; i < 64; ++i) bad += out[i] != want[i];
            if (made && dev->caps().direct_images && dev->caps().host_import && dev->caps().depth_range_unrestricted && gpu::vk::Tiler::On() && !Rig::Swapped()) CHECK(renderer.tiler().moved > tiled, "depth texture %s: made by the processor", fm.name);
            CHECK(ok && bad == 0, "depth texture %s fetched: %s (%d differ; texel 9: %g, want %g)", fm.name, gap.c_str(), bad, out[9], want[9]);
        }
        { // (b) shadow sampling, LEQUAL: reference <= texel (0.50000003) passes
            const BlockLinear tl{4 * 4, 4, 1, 0, 0};
            std::vector<u8> tex(tl.size());
            for (u32 y = 0; y < 4; ++y)
                for (u32 x = 0; x < 4; ++x) { const u32 w = 0x800000u | (0xFFu << 24); std::memcpy(&tex[tl.Offset(x * 4, y)], &w, 4); }
            Rig r(&renderer);
            r.Put(kTexture, tex.data(), tex.size());
            const float refs[8] = {0.25f, 0.75f, 0.0f, 1.0f, 0.4999f, 0.5001f, -1.0f, 2.0f};
            r.Put(kOut, refs, sizeof refs);
            auto cmp = nearest;
            cmp.Set(9, 9, 1).Set(12, 10, 3); // DEPTH_COMPARE, LEQUAL
            const bool ok = launch(r, shadow_prog, depth_tic(0x2b, 2, 4, 4, 2), cmp, 8, 1);
            float res[8] = {};
            r.Get(kOut + 256, res, sizeof res);
            const float want[8] = {1, 0, 1, 0, 1, 0, 1, 0};
            int bad = 0;
            for (int i = 0; i < 8; ++i) bad += res[i] != want[i];
            CHECK(ok && bad == 0, "depth compare LEQUAL: %s (%d differ: %g %g %g %g %g %g %g %g)", gap.c_str(), bad, res[0], res[1], res[2], res[3], res[4], res[5], res[6], res[7]);
        }
        { // (b1) one handle with a comparison and without: the same picture and sampler, two textures to the program
            shader_asm::Asm pa;
            pa.Emit(s2r(3, 0x21));
            pa.Emit(R(0x5c18, 8, 3, 0xFF) | (u64{2} << 39));
            pa.Emit(shader_programs::Ldc(12, 0, 0)); pa.Emit(shader_programs::Ldc(13, 0, 4));
            pa.Emit(R(0x5c10, 12, 12, 8));
            pa.Emit(mem(0xeed4, 2, 12, 0));
            pa.Mov32i(0, std::bit_cast<u32>(0.5f)); pa.Mov32i(1, std::bit_cast<u32>(0.5f));
            pa.Emit((0xd8ull << 56) | (6ull << 53) | (0ull << 50) | (3ull << 36) | (0xFFull << 28) | (2ull << 20) | (0ull << 8) | 4 | (7ull << 16)); // TEXS.LZ 2D shadow: r4
            pa.Emit((0xd8ull << 56) | (1ull << 53) | (0ull << 50) | (3ull << 36) | (0xFFull << 28) | (1ull << 20) | (0ull << 8) | 6 | (7ull << 16)); // TEXS.LZ 2D: r6
            pa.Emit(mem(0xeedc, 4, 12, 256));
            pa.Emit(mem(0xeedc, 6, 12, 512));
            pa.Exit();
            const BlockLinear tl{4 * 4, 4, 1, 0, 0};
            std::vector<u8> tex(tl.size());
            const u32 texel = 0x400000u | (0xFFu << 24);
            for (u32 y = 0; y < 4; ++y) for (u32 x = 0; x < 4; ++x) std::memcpy(&tex[tl.Offset(x * 4, y)], &texel, 4);
            Rig r(&renderer);
            r.Put(kTexture, tex.data(), tex.size());
            const float refs[8] = {0.1f, 0.2f, 0.24f, 0.26f, 0.5f, 0.0f, 1.0f, 0.75f};
            r.Put(kOut, refs, sizeof refs);
            auto cmp = nearest;
            cmp.Set(9, 9, 1).Set(12, 10, 3);
            const bool ok = launch(r, pa.Finish(), depth_tic(0x2b, 2, 4, 4, 2), cmp, 8, 1);
            float res[8] = {}, plain[8] = {};
            r.Get(kOut + 256, res, sizeof res);
            r.Get(kOut + 512, plain, sizeof plain);
            int bad = 0;
            for (int i = 0; i < 8; ++i) bad += res[i] != (refs[i] < 0.25f ? 1.0f : 0.0f) || std::fabs(plain[i] - 0x400000 / 16777215.0f) > 1e-6f;
            CHECK(ok && bad == 0, "one handle compared and not: %s (%d differ: %g %g, %g %g)", gap.c_str(), bad, res[0], res[3], plain[0], plain[3]);
        }
        { // (b2) comparisons that the device cannot make: of a colour texture (white, as games put it where no shadow map
          // is; then a grey), and with a sampler whose DEPTH_COMPARE is off (the value itself)
            const float refs[8] = {0.25f, 0.75f, 0.0f, 1.0f, 0.4999f, 0.5001f, -1.0f, 2.0f};
            auto cmp = nearest;
            cmp.Set(9, 9, 1).Set(12, 10, 3);
            const auto look = [&](const char* what, u32 texel, const tic_tsc::Words& tic, const tic_tsc::Words& tsc, auto want) {
                const BlockLinear tl{4 * 4, 4, 1, 0, 0};
                std::vector<u8> tex(tl.size());
                for (u32 y = 0; y < 4; ++y) for (u32 x = 0; x < 4; ++x) std::memcpy(&tex[tl.Offset(x * 4, y)], &texel, 4);
                Rig r(&renderer);
                r.Put(kTexture, tex.data(), tex.size());
                r.Put(kOut, refs, sizeof refs);
                const bool ok = launch(r, shadow_prog, tic, tsc, 8, 1);
                float res[8] = {};
                r.Get(kOut + 256, res, sizeof res);
                int bad = 0;
                for (int i = 0; i < 8; ++i) bad += std::fabs(res[i] - want(refs[i])) > 1e-6f;
                CHECK(ok && bad == 0, "%s: %s (%d differ: %g %g %g %g %g %g %g %g)", what, gap.c_str(), bad, res[0], res[1], res[2], res[3], res[4], res[5], res[6], res[7]);
            };
            const auto colour = tic_tsc::BlockLinear(0x08, 2, kTexture, 4, 4, 1, 0);
            look("a comparing sample of white", 0xFFFFFFFFu, colour, cmp, [](float ref) { return ref <= 1.0f ? 1.0f : 0.0f; });
            look("a comparing sample of grey", 0xFF808080u, colour, cmp, [](float ref) { return ref <= 128 / 255.0f ? 1.0f : 0.0f; });
            look("a comparing sample with DEPTH_COMPARE off", 0x400000u, depth_tic(0x2b, 2, 4, 4, 2), nearest, [](float) { return 0x400000 / 16777215.0f; });
        }
        { // (c) what is done without
            Rig r1(&renderer);
            std::string told;
            r1.gpu.on_unknown = [&](const std::string& m) { told += m; };
            CHECK(launch(r1, fetch_prog, depth_tic(0x2b, 2, 8, 8, 3), nearest, 8, 8) && told.find("stencil") != std::string::npos, "the stencil read as a float: zeros, and told %s%s", gap.c_str(), told.c_str());
            Rig r3(&renderer);
            const float two = 2.0f;
            r3.Put(kTexture, &two, 4);
            const bool taken = launch(r3, fetch_prog, depth_tic(0x2f, 7, 8, 8, 2), nearest, 8, 8);
            float first = 0;
            r3.Get(kOut, &first, 4);
            if (dev->caps().depth_range_unrestricted) CHECK(taken && first == 2.0f, "depth texture: a float depth of 2: %g %s", first, gap.c_str());
            else CHECK(taken && first == 1.0f, "depth texture: a float depth of 2 limited to 1: %g %s", first, gap.c_str());
        }
    }

    { // 23: device limits for compute launches (gpu/vk/limits.h). The device's own limits are used:
      // shared memory of exactly maxComputeSharedMemorySize runs (in-range stores, loads and atomics;
      // out-of-range ones read 0 and are skipped), one word more is refused; a block of more than
      // maxComputeWorkGroupInvocations threads, and one with no threads, are refused; a grid two
      // blocks wider than maxComputeWorkGroupCount runs as several dispatches with the blocks' indices
        const vk::DeviceLimits& lim = dev->caps().limits;
        std::printf("limits: block %u x %u x %u (%u threads), grid %u x %u x %u, shared %u bytes\n", lim.workgroup_size[0], lim.workgroup_size[1],
                    lim.workgroup_size[2], lim.workgroup_invocations, lim.workgroup_count[0], lim.workgroup_count[1], lim.workgroup_count[2], lim.shared_bytes);
        using shader_programs::Top;
        auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto i32 = [](u32 rd, u32 ra, u32 imm) { return Top(0x1c00) | rd | (u64{ra} << 8) | (u64{imm} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra, u32 off) { return Top(top) | r | (u64{ra} << 8) | (u64{off & 0xFFFFFF} << 20) | (u64{7} << 16); };
        auto atoms = [](u32 rd, u32 ra, u32 rb, u32 words) { return Top(0xec00) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{words} << 30) | (u64{7} << 16); };
        constexpr u64 kQmd = kGpu + 0xF9000, kBuf = kGpu + 0xFA000;
        auto launch = [&](Rig& r, const std::vector<u64>& words, const u32 block[3], const u32 grid[3], u32 shared) {
            r.Put(kRegion + 0x800, words.data(), words.size() * 8);
            const u64 ptr = kBuf;
            r.Put(kCbuf + 0x300, &ptr, 8);
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
            set(415, 384, grid[0]); set(431, 416, grid[1]); set(447, 432, grid[2]);
            set(607, 592, block[0]); set(623, 608, block[1]); set(639, 624, block[2]);
            set(561, 544, shared);
            set(640, 640, 1); set(959, 928, u32(kCbuf + 0x300)); set(967, 960, u32((kCbuf + 0x300) >> 32)); set(991, 975, 0x100);
            r.Put(kQmd, qmd, sizeof qmd);
            r.IncSub(1, 0x000, {0xB1C0});
            r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
            r.IncSub(1, 0x02BC, {3});
        };
        // (a) shared memory of exactly the device's limit L, 64 threads
        const u32 L = lim.shared_bytes & ~3u;
        shader_asm::Asm a;
        a.Emit(Top(0xf0c8) | 0 | (u64{0x21} << 20) | (u64{7} << 16));          // S2R r0 = tid.x
        a.Emit(R(0x5c18, 2, 0, 0xFF) | (u64{2} << 39));                        // r2 = tid * 4
        a.Emit(i32(3, 0, 0x100));                                                // r3 = tid + 0x100
        a.Emit(i32(8, 0xFF, 1));
        a.Emit(i32(15, 0xFF, 0x77));
        a.Emit(mem(0xef5c, 3, 2, 0));                                            // STS [r2] = r3
        a.Emit(mem(0xef5c, 15, 0xFF, L));                                        // STS [L] = 0x77: out of range, skipped
        a.Emit(mem(0xef5c, 15, 0xFF, L - 4));                                    // STS [L - 4] = 0x77: the last word
        a.Emit(mem(0xef5c, 0xFF, 0xFF, L - 8));                                  // STS [L - 8] = 0
        a.Emit(0xf0a81b8000070000ull);                                           // BAR.SYNC 0
        a.Emit(atoms(14, 0xFF, 8, L / 4));                                       // ATOMS.ADD r14 = [L] + 1: skipped, 0
        a.Emit(atoms(16, 0xFF, 8, (L - 8) / 4));                                 // ATOMS.ADD [L - 8] + 1
        a.Emit(0xf0a81b8000070000ull);
        a.Emit(mem(0xef4c, 9, 2, 0));                                            // LDS r9 = [r2]
        a.Emit(mem(0xef4c, 11, 0xFF, L));                                        // LDS r11 = [L]: 0
        a.Emit(mem(0xef4c, 17, 0xFF, L - 4));                                    // LDS r17 = [L - 4]: 0x77
        a.Emit(mem(0xef4c, 18, 0xFF, L - 8));                                    // LDS r18 = [L - 8]: 64
        a.Emit(R(0x5c18, 19, 0, 2) | (u64{4} << 39));                          // r19 = tid * 20
        a.Emit(shader_programs::Ldc(6, 0, 0));
        a.Emit(shader_programs::Ldc(7, 0, 4));
        a.Emit(R(0x5c10, 6, 6, 19));
        a.Emit(mem(0xeedc, 9, 6, 0) | (u64{1} << 45));                         // STG.E [r6 + 0..16]
        a.Emit(mem(0xeedc, 11, 6, 4) | (u64{1} << 45));
        a.Emit(mem(0xeedc, 17, 6, 8) | (u64{1} << 45));
        a.Emit(mem(0xeedc, 14, 6, 12) | (u64{1} << 45));
        a.Emit(mem(0xeedc, 18, 6, 16) | (u64{1} << 45));
        a.Exit();
        const auto shared_prog = a.Finish();
        {
            Rig r(&renderer);
            const u32 block[3] = {64, 1, 1}, grid[3] = {1, 1, 1};
            std::vector<u32> out(64 * 5, 0xDEADBEEF);
            r.Put(kBuf, out.data(), out.size() * 4);
            launch(r, shared_prog, block, grid, L);
            CHECK(r.Submit(gap), "compute: shared memory of exactly the device's %u bytes: %s", L, gap.c_str());
            r.Get(kBuf, out.data(), out.size() * 4);
            int bad = 0;
            for (u32 i = 0; i < 64; ++i) {
                const u32 want[5] = {i + 0x100, 0, 0x77, 0, 64};
                for (u32 k = 0; k < 5; ++k) bad += out[i * 5 + k] != want[k];
            }
            CHECK(bad == 0, "compute: shared memory at the device's limit, out-of-range accesses skipped (%d words differ; thread 0: %x %x %x %x %x)",
                  bad, out[0], out[1], out[2], out[3], out[4]);
        }
        {
            Rig r(&renderer);
            const u32 block[3] = {64, 1, 1}, grid[3] = {1, 1, 1};
            launch(r, shared_prog, block, grid, L + 4);
            CHECK(!r.Submit(gap) && gap.find("maxComputeSharedMemorySize") != std::string::npos, "compute: shared memory over the device's limit refused: %s", gap.c_str());
        }
        // (b) block shapes: one thread more than the device allows; no threads
        shader_asm::Asm e;
        e.Exit();
        const auto empty_prog = e.Finish();
        {
            Rig r(&renderer);
            const u32 x = std::min(lim.workgroup_size[0], lim.workgroup_invocations);
            const u32 block[3] = {x, lim.workgroup_invocations / x + 1, 1}, grid[3] = {1, 1, 1};
            launch(r, empty_prog, block, grid, 0);
            const bool refused = !r.Submit(gap);
            CHECK(refused && (gap.find("maxComputeWorkGroupInvocations") != std::string::npos || gap.find("maxComputeWorkGroupSize") != std::string::npos),
                  "compute: a block of %u x %u threads refused: %s", block[0], block[1], gap.c_str());
        }
        {
            Rig r(&renderer);
            const u32 block[3] = {8, 0, 1}, grid[3] = {1, 1, 1};
            launch(r, empty_prog, block, grid, 0);
            CHECK(!r.Submit(gap) && gap.find("no threads") != std::string::npos, "compute: a block with no threads refused: %s", gap.c_str());
        }
        // (c) a grid two blocks wider than the device's maximum: every block adds its ctaid.x and 1
        if (lim.workgroup_count[0] < (1u << 20)) {
            shader_asm::Asm g;
            g.Emit(Top(0xf0c8) | 7 | (u64{0x25} << 20) | (u64{7} << 16));      // S2R r7 = ctaid.x
            g.Emit(i32(8, 0xFF, 1));
            g.Emit(shader_programs::Ldc(4, 0, 0));
            g.Emit(shader_programs::Ldc(5, 0, 4));
            g.Emit(Top(0xed00) | 6 | (u64{4} << 8) | (u64{7} << 20) | (u64{0} << 28) | (u64{1} << 48) | (u64{7} << 16)); // ATOM.E.ADD [r4], r7
            g.Emit(Top(0xed00) | 6 | (u64{4} << 8) | (u64{8} << 20) | (u64{4} << 28) | (u64{1} << 48) | (u64{7} << 16)); // ATOM.E.ADD [r4 + 4], 1
            g.Exit();
            const auto grid_prog = g.Finish();
            Rig r(&renderer);
            const u32 n = lim.workgroup_count[0] + 2;
            const u32 block[3] = {1, 1, 1}, grid[3] = {n, 1, 1};
            const u32 zero[2] = {0, 0};
            r.Put(kBuf, zero, 8);
            const u64 before = renderer.dispatches();
            launch(r, grid_prog, block, grid, 0);
            CHECK(r.Submit(gap), "compute: a grid of %u blocks: %s", n, gap.c_str());
            u32 got[2] = {};
            r.Get(kBuf, got, 8);
            const u32 sum = static_cast<u32>(u64{n} * (n - 1) / 2);
            CHECK(got[0] == sum && got[1] == n && renderer.dispatches() == before + 1,
                  "compute: a grid wider than maxComputeWorkGroupCount split with the block indices kept (sum %u of %u, %u of %u blocks)", got[0], sum, got[1], n);
        } else {
            std::printf("note: the device allows %u blocks; the grid split is covered by test_vk_limits only\n", lim.workgroup_count[0]);
        }
    }

    // 24: global memory beyond the old 64 MiB window. GPU mapping A (80 MiB at kGpu2) is backed by the
    // real memory manager with two blocks (48 MiB + 32 MiB, so two host runs); mapping B (1 MiB of
    // other memory) follows it directly; after B nothing is mapped. The base pointer (c0[0]) is A's
    // start. Program 1: load at 70 MiB, store it at 72 MiB, atomic add 5 at 75 MiB (old value to
    // A+12), store into B (A+80 MiB+16, across the mapping boundary), and read and write the hole
    // (the read goes to A+4: 0). Program 2: a store through a pointer loaded from memory
    // which the compiler cannot trace (A+16). Run on the in-place path (VK_EXT_external_memory_host) and
    // on the copy path (a second device without it).
    auto global_beyond_64mib = [&](vk::VulkanRenderer& rend, bool in_place) {
        constexpr u64 kGpu2 = 0x200000000ull, kCpuA = 0x8000000ull, kCpuB = 0x1000000ull, MiB = 1ull << 20;
        using shader_programs::Top;
        auto i32 = [](u32 rd, u32 ra, u32 imm) { return Top(0x1c00) | rd | (u64{ra} << 8) | (u64{imm} << 20) | (u64{7} << 16); };
        auto mem = [](u32 top, u32 r, u32 ra, u32 off) { return Top(top) | r | (u64{ra} << 8) | (u64{off & 0xFFFFFF} << 20) | (u64{7} << 16) | (u64{1} << 45); };
        shader_asm::Asm a1;
        a1.Emit(shader_programs::Ldc(4, 0, 0));
        a1.Emit(shader_programs::Ldc(5, 0, 4));
        a1.Emit(shader_programs::Ldc(7, 0, 4));                                   // r6:r7 = base + offsets
        a1.Emit(i32(6, 4, 70 * MiB)); a1.Emit(mem(0xeed4, 9, 6, 0));             // r9 = [A + 70 MiB]
        a1.Emit(i32(6, 4, 72 * MiB)); a1.Emit(mem(0xeedc, 9, 6, 0));             // [A + 72 MiB] = r9
        a1.Emit(i32(6, 4, 75 * MiB)); a1.Emit(i32(8, 0xFF, 5));
        a1.Emit(Top(0xed00) | 10 | (u64{6} << 8) | (u64{8} << 20) | (u64{1} << 48) | (u64{7} << 16)); // r10 = ATOM.ADD [A + 75 MiB], 5
        a1.Emit(i32(6, 4, 80 * MiB)); a1.Emit(mem(0xeedc, 9, 6, 16));            // [B + 16] = r9
        a1.Emit(i32(6, 4, 81 * MiB)); a1.Emit(mem(0xeed4, 11, 6, 64));           // r11 = [hole]
        a1.Emit(i32(15, 0xFF, 0x1234)); a1.Emit(mem(0xeedc, 15, 6, 64));         // [hole] = 0x1234: dropped
        a1.Emit(mem(0xeedc, 11, 4, 4));                                           // [A + 4] = r11
        a1.Emit(mem(0xeedc, 10, 4, 12));                                          // [A + 12] = r10
        a1.Emit(i32(6, 4, 48 * MiB)); a1.Emit(mem(0xeed4, 16, 6, 0));            // r16 = [A + 48 MiB]: the first byte of the second run
        a1.Emit(mem(0xeedc, 16, 4, 24));                                          // [A + 24] = r16
        a1.Exit();
        shader_asm::Asm a2;
        a2.Emit(shader_programs::Ldc(4, 0, 0));
        a2.Emit(shader_programs::Ldc(5, 0, 4));
        a2.Emit(mem(0xeed5, 12, 4, 16));                                          // r12:r13 = [A + 16] (a pointer)
        a2.Emit(i32(9, 0xFF, 0x5EED)); a2.Emit(mem(0xeedc, 9, 12, 0));           // [r12] = 0x5EED
        a2.Exit();
        const auto p1 = a1.Finish(), p2 = a2.Finish();

        Rig r(&rend);
        auto cpu = std::make_shared<mem::AddressSpace>();
        mem::BlockPtr blk1, blk2;
        CHECK(cpu->MapNew(kCpuA, 48 * MiB, mem::PermRW, 0, &blk1) == mem::Result::Ok && cpu->MapNew(kCpuA + 48 * MiB, 32 * MiB, mem::PermRW, 0, &blk2) == mem::Result::Ok,
              "global > 64 MiB: guest memory");
        auto other = std::make_shared<FlatMemory>(kCpuB, MiB);
        AddressSpace& as = *r.ch.address_space;
        CHECK(as.Reserve(82 * MiB, 0x20000, 0, true, kGpu2) == kGpu2 && as.Map(cpu, kCpuA, 80 * MiB, 0x20000, 0, true, kGpu2) == kGpu2 &&
              as.Map(other, kCpuB, MiB, 0x20000, 0, true, kGpu2 + 80 * MiB) == kGpu2 + 80 * MiB, "global > 64 MiB: GPU mappings");
        auto A = [&](u64 off, u32 v) { cpu->Write(kCpuA + off, &v, 4); };
        auto Ar = [&](u64 off) { u32 v = 0; cpu->Read(kCpuA + off, &v, 4); return v; };
        auto Br = [&](u64 off) { u32 v = 0; other->Read(kCpuB + off, &v, 4, Access::Read); return v; };
        auto launch = [&](const std::vector<u64>& words) {
            constexpr u64 kQmd = kGpu + 0xF9000;
            r.Put(kRegion + 0x800, words.data(), words.size() * 8);
            const u64 ptr = kGpu2;
            r.Put(kCbuf + 0x300, &ptr, 8);
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
            set(415, 384, 1); set(431, 416, 1); set(447, 432, 1);
            set(607, 592, 1); set(623, 608, 1); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(kCbuf + 0x300)); set(967, 960, u32((kCbuf + 0x300) >> 32)); set(991, 975, 0x100);
            r.Put(kQmd, qmd, sizeof qmd);
            r.IncSub(1, 0x000, {0xB1C0});
            r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
            r.IncSub(1, 0x02BC, {3});
            return r.Submit(gap);
        };
        const char* path = in_place ? "in place" : "copies";
        if (std::getenv("NEXUS_BENCH")) { // the same one-thread launch, repeated: time per launch (printed, not checked)
            launch(p1);
            constexpr int kRuns = 20;
            const auto t0 = std::chrono::steady_clock::now();
            for (int k = 0; k < kRuns; ++k) launch(p1);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / kRuns;
            std::printf("bench: global memory, 80 MiB + 1 MiB mapped, one-thread launch (%s): %.2f ms per launch\n", path, ms);
        }
        A(70 * MiB, 0xCAFE0001); A(75 * MiB, 100); A(4, 0xDEAD); A(12, 0xDEAD); A(48 * MiB, 0x48484848);
        const u64 target = kGpu2 + 77 * MiB;
        cpu->Write(kCpuA + 16, &target, 8);
        CHECK(launch(p1), "global > 64 MiB (%s): program 1: %s", path, gap.c_str());
        CHECK(Ar(72 * MiB) == 0xCAFE0001 && Ar(75 * MiB) == 105 && Ar(12) == 100,
              "global > 64 MiB (%s): load at 70 MiB, store at 72 MiB, atomic at 75 MiB (%x %u %u)", path, Ar(72 * MiB), Ar(75 * MiB), Ar(12));
        CHECK(Ar(4) == 0, "global > 64 MiB (%s): a read of unmapped GPU memory gives 0 (%x)", path, Ar(4));
        CHECK(Ar(24) == 0x48484848, "global (%s): a load at the first byte of a range (%x)", path, Ar(24));
        { // a page of registers mapped beside the memory (the Switch 2's syncpoints): not in the table, and no reason to refuse the work
            struct Page final : GuestMemory {
                MemFault Read(u64, void* out, u64 n, Access) override { std::memset(out, 0, n); return MemFault::None; }
                MemFault Write(u64, const void*, u64) override { return MemFault::None; }
                bool Registers() const override { return true; }
            };
            constexpr u64 kPage = kGpu2 + 96 * MiB;
            CHECK(as.Reserve(0x20000, 0x20000, 0, true, kPage) == kPage && as.Map(std::make_shared<Page>(), 0, 0x20000, 0x20000, 0, true, kPage) == kPage, "a page of registers mapped");
            A(12, 0xDEAD);
            CHECK(launch(p1) && Ar(12) == 105, "global (%s): beside a page of registers: %s (%u)", path, gap.c_str(), Ar(12));
        }
        if (in_place) {
            CHECK(Br(16) == 0xCAFE0001, "global (in place): a store across the end of one mapping into the next (%x)", Br(16));
            CHECK(launch(p2) && Ar(77 * MiB) == 0x5EED, "global (in place): a store through a pointer loaded from memory (%s; %x)", gap.c_str(), Ar(77 * MiB));
            // guest writes between operations are seen without copies or a new table
            const u64 rebuilds = rend.guest_view().stats().rebuilds;
            A(70 * MiB, 0xBEEF0002);
            CHECK(launch(p1) && Ar(72 * MiB) == 0xBEEF0002 && rend.guest_view().stats().rebuilds == rebuilds,
                  "global (in place): a guest write seen in place, the table kept (%x, %llu rebuilds)", Ar(72 * MiB), (unsigned long long)(rend.guest_view().stats().rebuilds - rebuilds));
            const auto st = rend.guest_view().stats();
            CHECK(st.ranges >= 3 && st.imported_bytes >= 81 * MiB, "global (in place): ranges %llu, %llu bytes imported", (unsigned long long)st.ranges, (unsigned long long)st.imported_bytes);
            // the second block unmapped: its pages are a hole, and its import goes with the next table
            std::weak_ptr<mem::MemoryBlock> w2 = blk2;
            blk2.reset();
            CHECK(cpu->Unmap(kCpuA + 48 * MiB, 32 * MiB) == mem::Result::Ok, "global (in place): unmap");
            CHECK(!w2.expired(), "global (in place): the imported block is kept until the table changes");
            A(12, 0xDEAD);
            CHECK(launch(p1) && Ar(12) == 0 && rend.guest_view().stats().rebuilds == rebuilds + 1,
                  "global (in place): after an unmap the atomic at 75 MiB hits a hole (%x)", Ar(12));
            CHECK(w2.expired(), "global (in place): the unmapped block's memory released after the new table");
        } else {
            CHECK(!launch(p2) && gap.find("global memory") != std::string::npos, "global (copies): an untraced pointer refused: %s", gap.c_str());
        }
    };
    if (dev->caps().host_import) global_beyond_64mib(renderer, true);
    else std::printf("note: this device cannot import host memory; the in-place path is not tested here\n");
    {
        std::string why2;
        vk::DeviceOptions o;
        o.host_import = false;
        auto dev2 = vk::Device::Create(o, why2);
        CHECK(dev2 && !dev2->caps().host_import, "a device without host import: %s", why2.c_str());
        if (dev2) {
            vk::VulkanRenderer copies(*dev2);
            global_beyond_64mib(copies, false);
        }
    }

    { // 22: textures in a compute launch: 8x8 threads per block, 8x4 blocks; each thread fetches (TLDS.LZ 2D)
      // the texel at its (x, y) of a 64x32 block-linear A8B8G8R8 texture and stores the four floats
      // to out[y * 64 + x] through a base pointer in constant buffer 0; the handle comes through
      // constant buffer 2 (SET_BINDLESS_TEXTURE) on the compute engine
        using shader_programs::Top;
        auto R = [](u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto s2r = [](u32 rd, u32 sr) { return Top(0xf0c8) | rd | (u64{sr} << 20) | (u64{7} << 16); };
        shader_asm::Asm a;
        a.Emit(s2r(0, 0x21)); a.Emit(s2r(1, 0x22)); a.Emit(s2r(2, 0x25)); a.Emit(s2r(3, 0x26));
        a.Emit(R(0x5c18, 0, 2, 0) | (u64{3} << 39));                         // ISCADD r0 = (ctaid.x << 3) + tid.x
        a.Emit(R(0x5c18, 1, 3, 1) | (u64{3} << 39));                         // ISCADD r1 = (ctaid.y << 3) + tid.y
        a.Emit((0xdaull << 56) | (2ull << 53) | (4ull << 50) | (3ull << 36) | (6ull << 28) | (1ull << 20) | (0ull << 8) | 4 | (7ull << 16)); // TLDS.LZ 2D rgba: r4, r5, r6, r7
        a.Emit(R(0x5c18, 8, 1, 0) | (u64{6} << 39));                         // ISCADD r8 = (y << 6) + x
        a.Emit(R(0x5c18, 8, 8, 0xFF) | (u64{4} << 39));                      // r8 = r8 * 16
        a.Emit(shader_programs::Ldc(10, 0, 0));
        a.Emit(shader_programs::Ldc(11, 0, 4));
        a.Emit(R(0x5c10, 10, 10, 8));                                          // IADD r10 = r10 + r8
        a.Emit(Top(0xeede) | 4 | (u64{10} << 8) | (u64{1} << 45) | (u64{7} << 16)); // STG.E.128 [r10] = r4..r7
        a.Exit();
        const auto words = a.Finish();
        constexpr u64 kQmd = kGpu + 0xF9000, kOut = kGpu + 0xC8000, kSem = kGpu + 0xFB000;
        auto texel0 = [](u32 x, u32 y) { return std::array<u8, 4>{u8(x * 4), u8(y * 8), 100, 255}; };
        auto tic = tic_tsc::BlockLinear(0x08, 2, kTexture, kW, kH, 1, 2);
        const BlockLinear tl{kW * 4, kH, 1, 2, 0};
        std::vector<u8> tex(tl.size());
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) std::memcpy(&tex[tl.Offset(x * 4, y)], texel0(x, y).data(), 4);
        auto launch = [&](Rig& r, const tic_tsc::Words& t, u64 to = 0, u32 size = 0) { // `to`: stores there, and no CPU write of images; `size`: of the buffer there
            r.Put(kRegion + 0x800, words.data(), words.size() * 8);
            std::vector<u8> out(kW * kH * 16, 0xEE);
            if (!to) { r.Put(kTexture, tex.data(), tex.size()); r.Put(kOut, out.data(), out.size()); }
            const u64 ptr = to ? to : kOut;
            r.Put(kCbuf + 0x300, &ptr, 8);
            r.Put(kCbuf + 0x308, &size, 4);
            const u32 handle_word = 5u | (7u << 20);
            r.Put(kCbuf + 0x200 + 3 * 4, &handle_word, 4);
            r.Put(kTicPool + 5 * 32, t.w, 32);
            const auto smp = tic_tsc::Sampler(1, 1, 1);
            r.Put(kTscPool + 7 * 32, smp.w, 32);
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x800);
            set(415, 384, kW / 8); set(431, 416, kH / 8); set(447, 432, 1);
            set(607, 592, 8); set(623, 608, 8); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(kCbuf + 0x300)); set(967, 960, u32((kCbuf + 0x300) >> 32)); set(991, 975, 0x100); // cbuf 0
            set(642, 642, 1); set(959 + 128, 928 + 128, u32(kCbuf + 0x200)); set(967 + 128, 960 + 128, u32((kCbuf + 0x200) >> 32)); set(991 + 128, 975 + 128, 0x100); // cbuf 2
            r.Put(kQmd, qmd, sizeof qmd);
            r.IncSub(1, 0x000, {0xB1C0});
            r.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            r.IncSub(1, 0x2608, {2});                                              // SET_BINDLESS_TEXTURE: slot 2
            r.IncSub(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 15});
            r.IncSub(1, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 15});
            r.IncSub(1, 0x02B4, {u32(kQmd >> 8)});
            r.IncSub(1, 0x02BC, {3});
        };
        (void)kSem;
        Rig r(&renderer);
        launch(r, tic);
        CHECK(r.Submit(gap), "compute texture launch: %s", gap.c_str());
        std::vector<float> out(kW * kH * 4);
        r.Get(kOut, out.data(), out.size() * 4);
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const auto t = texel0(x, y);
                for (int c = 0; c < 4; ++c) bad += std::fabs(out[(y * kW + x) * 4 + c] - t[c] / 255.0f) > 1e-6f;
            }
        CHECK(bad == 0, "compute texture fetch: %d components differ", bad);
        // 22b: a program's stores in place are seen by a texture over them that is cached already
        {
            constexpr u64 kSecond = kOut + 0x10000;
            const auto over = tic_tsc::Pitch(0x08, 2, kOut, kW, kH, kW * 4); // the first rows of the output, as RGBA8
            auto row0 = [&](Rig& q) { std::vector<float> o(4); q.Get(kSecond + 16, o.data(), 16); return o; }; // texel (1, 0): out[0].y
            Rig q(&renderer);
            launch(q, tic);
            q.Put(kOut, std::vector<u8>(0x8000, 0x33).data(), 0x8000); // (before the launch runs)
            CHECK(q.Submit(gap), "in-place stores under a texture (a): %s", gap.c_str());
            for (int turn = 0; turn < 2; ++turn) {
                launch(q, over, kSecond);
                CHECK(q.Submit(gap), "in-place stores under a texture (b): %s", gap.c_str());
                float y = 0;
                u8 want[4];
                q.Get(kOut + 4, &y, 4);
                std::memcpy(want, &y, 4);
                const auto got = row0(q);
                CHECK(std::fabs(got[0] - want[0] / 255.0f) < 1e-6f && std::fabs(got[3] - want[3] / 255.0f) < 1e-6f, "in-place stores under a texture, turn %d: %f %f, memory %02x %02x", turn, got[0], got[3], want[0], want[3]);
                // another source texture: the program stores other bytes under the cached one
                std::vector<u8> moved(tex.size(), u8(40 + turn));
                q.Put(kTexture, moved.data(), moved.size());
                launch(q, tic, kOut);
                CHECK(q.Submit(gap), "in-place stores under a texture (c): %s", gap.c_str());
            }
            launch(q, over, kSecond);
            CHECK(q.Submit(gap), "in-place stores under a texture (d): %s", gap.c_str());
            float y = 0;
            q.Get(kOut + 4, &y, 4);
            u8 want[4];
            std::memcpy(want, &y, 4);
            const auto got = row0(q);
            CHECK(std::fabs(y - 41 / 255.0f) < 1e-6f && std::fabs(got[0] - want[0] / 255.0f) < 1e-6f && std::fabs(got[1] - want[1] / 255.0f) < 1e-6f, "in-place stores under a texture, last: %f, sampled %f %f, memory %02x %02x", y, got[0], got[1], want[0], want[1]);
        }
        // 22b1: a target's picture goes to guest memory, and comes back from it after a program wrote there, on the device
        // (gpu/vk/tiler.h): block-linear with blocks of 1, 2 and 4 GOBs, and pitch. The bytes are the ones of the host's own code.
        for (u32 way = 0; way < 4; ++way) {
            constexpr u64 kPicture = kOut + 0x8000; // after what the program writes at kOut
            const bool pitch = way == 3;
            const u32 bh = pitch ? 0 : way;
            const BlockLinear bl{kW * 4, kH, 1, bh, 0};
            auto place = [&](u32 x, u32 y) { return pitch ? u64{y} * kW * 4 + x * 4 : bl.Offset(x * 4, y); };
            const u64 moved = renderer.tiler().moved;
            Rig q(&renderer);
            q.Setup(colours, 1.0f);
            q.Inc(0x121C, {1});
            q.Inc(0x0800, {u32(kPicture >> 32), u32(kPicture), pitch ? kW * 4 : kW, kH, 0xD5, pitch ? 1u << 12 : bh << 4});
            auto clear = [&](float R, float G, float B, bool part) {
                q.ClearValues(R, G, B, 1, 0, 0);
                if (part) { q.Inc(0x0E00, {1}); q.Inc(0x0E04, {8u | (40u << 16)}); q.Inc(0x0E08, {3u | (21u << 16)}); }
                q.Inc(0x10F8, {part ? 0x100u : 0u});
                q.Inc(0x19D0, {0x3C});
            };
            auto inside = [](u32 x, u32 y) { return x >= 8 && x < 40 && y >= 3 && y < 21; };
            launch(q, tic); // (its images and constants)
            CHECK(q.Submit(gap), "pictures in place (a): %s", gap.c_str());
            clear(1, 0, 0, false);
            clear(0, 1, 0, true);
            launch(q, tic, kOut, 0x10000); // the program reaches it too: the target's picture is written there first
            CHECK(q.Submit(gap), "pictures in place (b): %s", gap.c_str());
            std::vector<u8> got(bl.size());
            q.Get(kPicture, got.data(), got.size());
            int wrong = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) { u32 v; std::memcpy(&v, &got[place(x, y)], 4); wrong += v != (inside(x, y) ? 0xFF00FF00u : 0xFF0000FFu); }
            CHECK(!wrong, "pictures in place: to guest memory, way %u: %d pixels differ", way, wrong);
            launch(q, tic, kPicture, 0x8000); // the program's floats over the target
            clear(0, 0, 1, true);
            CHECK(q.Submit(gap), "pictures in place (c): %s", gap.c_str());
            std::vector<u8> floats(bl.size()), now(bl.size());
            q.Get(kOut, floats.data(), floats.size()); // the same program's output
            q.Get(kPicture, now.data(), now.size());
            wrong = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    u32 v, was;
                    std::memcpy(&v, &now[place(x, y)], 4);
                    std::memcpy(&was, &floats[place(x, y)], 4);
                    wrong += v != (inside(x, y) ? 0xFFFF0000u : was);
                }
            CHECK(!wrong, "pictures in place: from guest memory, way %u: %d pixels differ", way, wrong);
            launch(q, tic, kPicture, 0x8000); // and sampled where the program wrote
            CHECK(q.Submit(gap), "pictures in place (d): %s", gap.c_str());
            launch(q, pitch ? tic_tsc::Pitch(0x08, 2, kPicture, kW, kH, kW * 4) : tic_tsc::BlockLinear(0x08, 2, kPicture, kW, kH, 1, bh), kOut, 0x8000);
            CHECK(q.Submit(gap), "pictures in place (e): %s", gap.c_str());
            q.Get(kOut, out.data(), out.size() * 4);
            wrong = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x)
                    for (u32 c = 0; c < 4; ++c) wrong += std::fabs(out[(y * kW + x) * 4 + c] - floats[place(x, y) + c] / 255.0f) > 1e-6f;
            CHECK(!wrong, "pictures in place: sampled, way %u: %d components differ", way, wrong);
            if (dev->caps().host_import && vk::Tiler::On()) CHECK(renderer.tiler().moved >= moved + (std::getenv("NEXUS_TEST_BLOCKS") ? 1 : 3), "pictures in place: on the device (%llu)", (unsigned long long)(renderer.tiler().moved - moved));
        }
        { // two targets, one of them where no memory is: the other one gets its picture
            Rig q(&renderer);
            q.Setup(colours, 1.0f);
            q.ch.address_space->Reserve(0x100000, 0x20000, 0, true, 0x180000000, true);
            q.Target(0xD5, false, kW);
            q.Inc(0x0840, {1u, 0x80000000u, kW, kH, 0xD5, 0});
            q.Inc(0x121C, {2u | 1u << 7});
            const u32 before = 0x12345678;
            q.Put(kTarget, &before, 4);
            q.Draw();
            std::string gap;
            CHECK(q.Submit(gap), "a target without memory: %s", gap.c_str());
            u32 v = 0;
            q.Get(kTarget, &v, 4);
            CHECK(v != before && v >> 24 == 0xFF, "a target without memory: the other one holds %08x", v);
        }
        // A volume at the very end of its mapping, of which each slice is a target by itself (with the address of its first block):
        // all of them are drawn, in one image, in whatever order.
        for (const bool backwards : {false, true}) for (const u32 bh : {0u, 1u}) {
            constexpr u32 kSlices = 16;
            Rig q(&renderer);
            q.Setup(colours, 1.0f);
            const BlockLinear bl{kW * 4, kH, kSlices, bh, 4};
            const u64 base = kGpu + kSize - bl.size();
            std::vector<u8> noise(bl.size()), now(bl.size());
            for (size_t k = 0; k < noise.size(); ++k) noise[k] = u8(k * 31 + k / 253);
            q.Put(base, noise.data(), noise.size());
            const u64 images = renderer.surface_cache().stats().created;
            for (u32 k = 0; k < kSlices; ++k) {
                const u32 z = backwards ? kSlices - 1 - k : k;
                const u64 at = base + bl.depth_offset(z);
                q.Inc(0x121C, {1});
                q.Inc(0x0800, {u32(at >> 32), u32(at), kW, kH, 0xD5, bh << 4 | 4 << 8, 1, 0, 0});
                q.ClearValues(float(z) / 255.0f, 0, 0, 1.0f, 1.0f, 0);
                q.Inc(0x0E00, {1}); q.Inc(0x0E04, {8u | (40u << 16)}); q.Inc(0x0E08, {3u | (21u << 16)});
                q.Inc(0x10F8, {0x100u});
                q.Inc(0x19D0, {0x3C});
            }
            std::string gap;
            CHECK(q.Submit(gap), "slices of a volume: %s", gap.c_str());
            q.Get(base, now.data(), now.size());
            int wrong = 0;
            for (u32 z = 0; z < kSlices; ++z)
                for (u32 y = 0; y < kH; ++y)
                    for (u32 x = 0; x < kW; ++x) {
                        u32 v, was;
                        std::memcpy(&v, &now[bl.Offset(x * 4, y, z)], 4);
                        std::memcpy(&was, &noise[bl.Offset(x * 4, y, z)], 4);
                        wrong += v != (x >= 8 && x < 40 && y >= 3 && y < 21 ? 0xFF000000u | z : was);
                    }
            CHECK(!wrong, "slices of a volume: %d texels differ (%s, blocks %u)", wrong, backwards ? "backwards" : "forwards", bh);
            if (!backwards) CHECK(renderer.surface_cache().stats().created - images <= 1, "slices of a volume: %llu images", static_cast<unsigned long long>(renderer.surface_cache().stats().created - images));
        }
        // ... and depth targets, with their stencil: what a program wrote comes to the image, a part is cleared, and all of it goes back
        for (const u32 format : {0x13u, 0x0Au, 0x16u, 0x14u, 0x15u, 0x19u}) for (const u32 bh : {0u, 2u}) {
            constexpr u64 kPicture = kOut + 0x8000;
            const u32 bpp = format == 0x13 ? 2 : format == 0x19 ? 8 : 4;
            const BlockLinear bl{kW * bpp, kH, 1, bh, 0};
            const u64 moved = renderer.tiler().moved;
            Rig q(&renderer);
            q.Setup(colours, 1.0f);
            launch(q, tic, kPicture, 0x8000);
            CHECK(q.Submit(gap), "depth in place (a), %x: %s", format, gap.c_str());
            std::vector<u8> was(bl.size()), now(bl.size());
            q.Get(kPicture, was.data(), was.size());
            launch(q, tic, kPicture, 0x8000);
            q.Inc(0x121C, {0});
            q.Inc(0x0FE0, {u32(kPicture >> 32), u32(kPicture), format, bh << 4});
            q.Inc(0x1228, {kW, kH, 1});
            q.Inc(0x1538, {1});
            q.ClearValues(0, 0, 0, 0, 1.0f, 0x5A);
            q.Inc(0x0E00, {1}); q.Inc(0x0E04, {8u | (40u << 16)}); q.Inc(0x0E08, {3u | (21u << 16)});
            q.Inc(0x10F8, {0x100u});
            q.Inc(0x19D0, {3});
            launch(q, tic, kOut, 0x10000); // (it reaches all of it: the picture goes there first)
            CHECK(q.Submit(gap), "depth in place (b), %x: %s", format, gap.c_str());
            q.Get(kPicture, now.data(), now.size());
            int wrong = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    const u64 at = bl.Offset(x * bpp, y);
                    u64 want = 0, got = 0;
                    std::memcpy(&want, &was[at], bpp);
                    std::memcpy(&got, &now[at], bpp);
                    if (x >= 8 && x < 40 && y >= 3 && y < 21)
                        want = format == 0x13 ? 0xFFFF : format == 0x0A ? 0x3F800000 : format == 0x16 ? 0x5AFFFFFF : format == 0x14 ? 0xFFFFFF5A : format == 0x15 ? want | 0xFFFFFF : (want & ~u64{0xFFFFFFFFFF}) | 0x5A3F800000;
                    wrong += got != want;
                }
            CHECK(!wrong, "depth in place: format %x, blocks of %u: %d pixels differ", format, 1u << bh, wrong);
            if (dev->caps().host_import && dev->caps().direct_images && vk::Tiler::On()) CHECK(renderer.tiler().moved >= moved + 2, "depth in place: format %x, blocks of %u: on the device (%llu)", format, 1u << bh, (unsigned long long)(renderer.tiler().moved - moved));
        }
        // 22b1b: pictures that programs write as storage images stay in the graphics card's memory (SurfaceCache::Mirror) through a chain of
        // programs and draws, without a wait; guest memory has them when somebody looks, and what the processor or a target wrote
        // there afterwards is seen.
        for (u32 bh = 0; bh < 3; ++bh) {
            using namespace shader_asm;
            shader_asm::Asm ia;
            ia.Emit(s2r(0, 0x21)); ia.Emit(s2r(1, 0x22)); ia.Emit(s2r(2, 0x25)); ia.Emit(s2r(3, 0x26));
            ia.Emit(R(0x5c18, 0, 2, 0) | (u64{3} << 39)); ia.Emit(R(0x5c18, 1, 3, 1) | (u64{3} << 39));
            ia.Emit((0xdaull << 56) | (2ull << 53) | (4ull << 50) | (3ull << 36) | (6ull << 28) | (1ull << 20) | (0ull << 8) | 4 | (7ull << 16)); // TLDS.LZ r4..r7
            ia.Emit(SustP(4, 0, 3, HandleImm(4)));
            ia.Exit();
            const auto copy_words = ia.Finish();
            constexpr u64 kA = kOut + 0x8000, kB = kOut + 0xC000, kC = kOut + 0x10000;
            Rig q(&renderer);
            q.Setup(colours, 1.0f);
            const auto picture = [&](u64 at) { return tic_tsc::BlockLinear(0x08, 2, at, kW, kH, 1, bh); };
            const auto copy = [&](const tic_tsc::Words& from, u64 to, u32 n) { // (each with places of its own for what it reads: nothing is recorded over)
                const u64 code = kRegion + 0xC00, qmd_at = kQmd + 0x100 * (n + 1), cb = kCbuf + 0x400 + 0x100 * n;
                q.Put(code, copy_words.data(), copy_words.size() * 8);
                const u32 handles[2] = {(8 + 2 * n) | (7u << 20), 9 + 2 * n};
                q.Put(cb + 3 * 4, &handles[0], 4); q.Put(cb + 4 * 4, &handles[1], 4);
                const auto image = picture(to);
                q.Put(kTicPool + (8 + 2 * n) * 32, from.w, 32); q.Put(kTicPool + (9 + 2 * n) * 32, image.w, 32);
                const auto smp = tic_tsc::Sampler(1, 1, 1);
                q.Put(kTscPool + 7 * 32, smp.w, 32);
                u32 qmd[64] = {};
                auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
                set(583, 580, 1); set(579, 576, 7); set(287, 256, 0xC00);
                set(415, 384, kW / 8); set(431, 416, kH / 8); set(447, 432, 1); set(607, 592, 8); set(623, 608, 8); set(639, 624, 1);
                set(642, 642, 1); set(959 + 128, 928 + 128, u32(cb)); set(967 + 128, 960 + 128, u32(cb >> 32)); set(991 + 128, 975 + 128, 0x100);
                q.Put(qmd_at, qmd, sizeof qmd);
                q.IncSub(1, 0x000, {0xB1C0});
                q.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
                q.IncSub(1, 0x2608, {2});
                q.IncSub(1, 0x1574, {u32(kTicPool >> 32), u32(kTicPool), 63});
                q.IncSub(1, 0x155C, {u32(kTscPool >> 32), u32(kTscPool), 15});
                q.IncSub(1, 0x02B4, {u32(qmd_at >> 8)});
                q.IncSub(1, 0x02BC, {3});
            };
            auto inside = [](u32 x, u32 y) { return x >= 8 && x < 40 && y >= 3 && y < 21; };
            q.Put(kTexture, tex.data(), tex.size());
            q.Put(kC, std::vector<u8>(0x4000, 0x77).data(), 0x4000);
            const u64 waited = renderer.waits().read, mirrored = renderer.surface_cache().mirrored;
            copy(tic, kA, 0);
            copy(picture(kA), kB, 1);
            q.Inc(0x121C, {1}); // a rectangle of B becomes blue
            q.Inc(0x0800, {u32(kB >> 32), u32(kB), kW, kH, 0xD5, bh << 4});
            q.ClearValues(0, 0, 1, 1, 0, 0);
            q.Inc(0x0E00, {1}); q.Inc(0x0E04, {8u | (40u << 16)}); q.Inc(0x0E08, {3u | (21u << 16)});
            q.Inc(0x10F8, {0x100u}); q.Inc(0x19D0, {0x3C});
            copy(picture(kB), kC, 2);
            CHECK(q.Submit(gap), "images in the card's memory: %s", gap.c_str());
            const u64 waits = renderer.waits().read - waited;
            const BlockLinear bl{kW * 4, kH, 1, bh, 0};
            const auto differ = [&](u64 at, const std::function<std::array<u8, 4>(u32, u32)>& want) {
                std::vector<u8> got(bl.size());
                q.Get(at, got.data(), got.size());
                int wrong = 0;
                for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) wrong += std::memcmp(&got[bl.Offset(x * 4, y)], want(x, y).data(), 4) != 0;
                return wrong;
            };
            const auto blue = [&](u32 x, u32 y) { return inside(x, y) ? std::array<u8, 4>{0, 0, 255, 255} : texel0(x, y); };
            CHECK(!differ(kC, blue), "images in the card's memory, blocks of %u: the last picture, %d pixels", 1u << bh, differ(kC, blue));
            CHECK(!differ(kB, blue) && !differ(kA, texel0), "images in the card's memory, blocks of %u: the ones before", 1u << bh);
            if (dev->caps().direct_images) {
                CHECK(renderer.surface_cache().mirrored >= mirrored + 3, "images in the card's memory: used");
                if (dev->caps().host_import && vk::Tiler::On()) CHECK(!waits, "images in the card's memory: %llu waits", (unsigned long long)waits);
            }
            // the processor writes A: the next program reads that
            std::vector<u8> grey(bl.size(), 0x40);
            q.Put(kA, grey.data(), grey.size());
            copy(picture(kA), kC, 0);
            CHECK(q.Submit(gap), "images in the card's memory (b): %s", gap.c_str());
            CHECK(!differ(kC, [](u32, u32) { return std::array<u8, 4>{0x40, 0x40, 0x40, 0x40}; }), "images in the card's memory: after the processor wrote");
            // the processor reads what a program wrote, picture after picture: from the fourth on the bytes are sent with the work itself
            const u64 ahead = renderer.surface_cache().sent_ahead;
            for (u32 round = 0; round < 8; ++round) {
                const u8 v = static_cast<u8>(0x51 + 7 * round);
                q.Put(kA, std::vector<u8>(bl.size(), v).data(), bl.size());
                copy(picture(kA), kC, 0);
                CHECK(q.Submit(gap), "images that the processor reads: %s", gap.c_str());
                CHECK(!differ(kC, [v](u32, u32) { return std::array<u8, 4>{v, v, v, v}; }), "images that the processor reads: picture %u", round);
                if (round % 3 == 2) { // and writes into: that is not lost either
                    q.Put(kC, std::vector<u8>(64, 0x22).data(), 64);
                    copy(picture(kC), kB, 1);
                    CHECK(q.Submit(gap), "images that the processor writes: %s", gap.c_str());
                    CHECK(!differ(kB, [&](u32 x, u32 y) { return bl.Offset(x * 4, y) < 64 ? std::array<u8, 4>{0x22, 0x22, 0x22, 0x22} : std::array<u8, 4>{v, v, v, v}; }), "images that the processor writes: picture %u", round);
                }
            }
            if (std::getenv("NEXUS_TEST_TRACKED") && dev->caps().direct_images && dev->caps().host_import && vk::Tiler::On())
{
                CHECK(renderer.surface_cache().sent_ahead > ahead, "images that the processor reads are sent ahead");
                // the processor looks no more: after a while they stay on the card
                const u64 sent = renderer.surface_cache().sent_ahead, given_up = renderer.surface_cache().no_longer_sent;
                for (u32 round = 0; round < 300; ++round) {
                    copy(picture(kA), kC, 0);
                    CHECK(q.Submit(gap), "images that nobody reads any more: %s", gap.c_str());
                }
                CHECK(renderer.surface_cache().no_longer_sent > given_up && renderer.surface_cache().sent_ahead - sent < 230, "images that nobody reads any more: sent %llu times", (unsigned long long)(renderer.surface_cache().sent_ahead - sent));
                CHECK(!differ(kC, [](u32, u32) { return std::array<u8, 4>{0x51 + 49, 0x51 + 49, 0x51 + 49, 0x51 + 49}; }), "images that nobody reads any more: what they hold");
            }
            // and what it writes over a picture that a program made stays
            copy(tic, kB, 1);
            CHECK(q.Submit(gap), "images in the card's memory (c): %s", gap.c_str());
            q.Put(kB, grey.data(), 64);
            copy(picture(kB), kC, 2);
            CHECK(q.Submit(gap), "images in the card's memory (d): %s", gap.c_str());
            CHECK(!differ(kC, [&](u32 x, u32 y) { return bl.Offset(x * 4, y) < 64 ? std::array<u8, 4>{0x40, 0x40, 0x40, 0x40} : texel0(x, y); }), "images in the card's memory: the processor's bytes and the program's");
        }
        { // the description of a frame (gpu/vk/scene_log.h): passes, what their targets hold, a launch
            Rig q(&renderer);
            renderer.scene().Finish(); // (what was kept from tests before)
            renderer.scene().Start();
            q.Setup(colours, 1.0f);
            q.Target(0xD5, false, kW);
            q.Depth(0xA, kOut + 0x8000);
            q.ClearValues(0, 0.2f, 1, 0.5f, 0.25f, 0);
            q.Inc(0x10F8, {0});
            q.Inc(0x19D0, {0x3D});
            q.Inc(0x19D0, {0x3D});
            launch(q, tic);
            CHECK(q.Submit(gap), "a frame described: %s", gap.c_str());
            const auto said = renderer.scene().Finish();
            std::string all;
            for (const auto& s : said) all += s + "\n";
            CHECK(said.size() == 2 && all.find("2x clear") != std::string::npos && all.find("0 (0..0), 0.2 (0.2..0.2), 1 (1..1), 0.50") != std::string::npos && all.find("0.25 (0.25..0.25)") != std::string::npos &&
                  all.find("launch 0x") != std::string::npos && all.find("64x32") != std::string::npos, "a frame described:\n%s", all.c_str());
        }
        { // constants that were drawn (Ocarina of Time draws those of its light): the card brings them where a program reads them, and nobody waits
            Rig q(&renderer);
            using shader_programs::Ldc;
            shader_asm::Asm k;
            k.Emit(Ldc(4, 1, 0)); k.Emit(Ldc(5, 1, 4));
            for (u32 n = 0; n < 4; ++n) k.Emit(Ldc(8 + n, 0, 0x100 + 4 * n));
            for (u32 n = 0; n < 4; ++n) k.Emit(shader_programs::Top(0xeedc) | (8 + n) | (u64{4} << 8) | (u64{4 * n} << 20) | (u64{7} << 16) | (u64{1} << 45));
            k.Exit();
            const auto words = k.Finish();
            constexpr u64 kProgram = kRegion + 0x1000, kDesc = kGpu + 0xF9000, kTo = kGpu + 0xC8000, kPtr = kGpu + 0xC9000;
            q.Put(kProgram, words.data(), words.size() * 8);
            const u64 to = kTo;
            q.Put(kPtr, &to, 8);
            q.Put(kTo, std::vector<u8>(64, 0).data(), 64);
            q.Setup(colours, 1.0f);
            q.Target(0xC0, true, 16 * 16);
            q.Inc(0x0808, {16 * 16, 8}); // 16 x 8 texels of four floats, in rows
            q.ClearValues(0.25f, 0.5f, 0.75f, 2.0f, 0, 0);
            q.Inc(0x10F8, {0});
            q.Inc(0x19D0, {0x3C});
            u32 qmd[64] = {};
            auto set = [&qmd](u32 hi, u32 lo, u32 v) { for (u32 b = lo; b <= hi; ++b) { const u32 bit = (v >> (b - lo)) & 1u; qmd[b / 32] = (qmd[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32)); } };
            set(583, 580, 1); set(579, 576, 7); set(287, 256, 0x1000); set(415, 384, 1); set(431, 416, 1); set(447, 432, 1); set(607, 592, 1); set(623, 608, 1); set(639, 624, 1);
            set(640, 640, 1); set(959, 928, u32(kTarget)); set(967, 960, u32(kTarget >> 32)); set(991, 975, 0x200);
            set(641, 641, 1); set(959 + 64, 928 + 64, u32(kPtr)); set(967 + 64, 960 + 64, u32(kPtr >> 32)); set(991 + 64, 975 + 64, 0x100);
            q.Put(kDesc, qmd, sizeof qmd);
            const auto before = renderer.waits().read + renderer.waits().write;
            const u64 back = renderer.surface_cache().stats().through_host;
            q.IncSub(1, 0x000, {0xB1C0}); q.IncSub(1, 0x1608, {u32(kRegion >> 32), u32(kRegion)});
            q.IncSub(1, 0x02B4, {u32(kDesc >> 8)}); q.IncSub(1, 0x02BC, {3});
            CHECK(q.Submit(gap), "constants that were drawn: %s", gap.c_str());
            const u64 waited = renderer.waits().read + renderer.waits().write - before, came = renderer.surface_cache().stats().through_host - back;
            float got[4] = {};
            q.Get(kTo, got, 16);
            CHECK(got[0] == 0.25f && got[1] == 0.5f && got[2] == 0.75f && got[3] == 2.0f, "constants that were drawn: %g %g %g %g", got[0], got[1], got[2], got[3]);
            if (dev->caps().direct_images && dev->caps().host_import && gpu::vk::Tiler::On() && !Rig::Swapped()) CHECK(!waited && !came, "constants that were drawn: %llu waits, %llu brought by the processor", (unsigned long long)waited, (unsigned long long)came);
        }
        { // the same as small pictures on one sheet, and the draw that makes a target bright without green has a line of its own
            Rig q(&renderer);
            renderer.scene().Finish();
            renderer.scene().StartSheet();
            const float glare[3][4] = {{50, 0, 50, 0}, {50, 0, 50, 0}, {1, 1, 1, 0}};
            q.Setup(glare, 1.0f);
            q.Target(0xCA, false, kW);
            q.ClearValues(0.5f, 0.5f, 0.5f, 1, 0.5f, 0);
            q.Inc(0x10F8, {0});
            q.Inc(0x19D0, {0x3C});
            q.Draw();
            launch(q, tic);
            CHECK(q.Submit(gap), "a sheet: %s", gap.c_str());
            std::string all;
            for (const auto& s : renderer.scene().Finish()) all += s + "\n";
            std::vector<u8> px;
            u32 w = 0, h = 0;
            CHECK(renderer.scene().Sheet(px, w, h) && w == 1920 && h == 90 && all.find("[0]") != std::string::npos && all.find("without green: 0 -> ") != std::string::npos, "a sheet (%u x %u):\n%s", w, h, all.c_str());
            if (px.size() > 4 * 1920) CHECK(px[(80 * 1920 + 80) * 4] > 200 && px[(80 * 1920 + 80) * 4 + 1] < 200, "a sheet: its first picture is %u %u %u", px[(80 * 1920 + 80) * 4], px[(80 * 1920 + 80) * 4 + 1], px[(80 * 1920 + 80) * 4 + 2]);
            if (const char* to = std::getenv("NEXUS_TEST_SHEET")) { std::ofstream(to, std::ios::binary).write(reinterpret_cast<const char*>(px.data()), static_cast<std::streamsize>(px.size())); std::printf("%s\n", all.c_str()); }
        }
        { // a copy over all of a picture that was drawn: the drawing need not come back first, and what is drawn next goes over the copy
            Rig q(&renderer);
            q.Setup(colours, 1.0f);
            q.Target(0xD5, false, kW);
            q.Draw();
            constexpr u64 kFrom = kGpu + 0x20000;
            std::vector<u32> rows(kW * kH);
            for (u32 k = 0; k < rows.size(); ++k) rows[k] = 0x01020304u * (k % 50 + 1);
            q.Put(kFrom, rows.data(), rows.size() * 4);
            const u64 before = renderer.surface_cache().overwritten, back = renderer.surface_cache().stats().write_backs;
            q.IncSub(4, 0x000, {0xB0B5});
            q.IncSub(4, 0x0400, {u32(kFrom >> 32), u32(kFrom), u32(kTarget >> 32), u32(kTarget), kW * 4, kW * 4, kW * 4, kH});
            q.IncSub(4, 0x070C, {0x1000, kW * 4, kH, 1, 0, 0});
            q.IncSub(4, 0x0300, {0x282});
            q.ClearValues(0, 0, 0, 1.0f, 0, 0);
            q.Inc(0x10F8, {0});
            q.Inc(0x19D0, {0x20}); // alpha alone
            CHECK(q.Submit(gap), "a copy over a drawn picture: %s", gap.c_str());
            CHECK(renderer.surface_cache().overwritten == before + 1 && renderer.surface_cache().stats().write_backs <= back + 1, "a copy over a drawn picture: nothing comes back for it (but at the end)");
            const BlockLinear bl{kW * 4, kH, 1, 0, 0};
            std::vector<u8> got(bl.size());
            q.Get(kTarget, got.data(), got.size());
            int wrong = 0;
            for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) { u32 v; std::memcpy(&v, &got[bl.Offset(x * 4, y)], 4); wrong += v != (rows[y * kW + x] | 0xFF000000u); }
            CHECK(!wrong, "a copy over a drawn picture: %d pixels differ", wrong);
        }
        { // a draw described: where its corners are, what its pixels would be
            Rig q(&renderer);
            renderer.scene().Finish();
            renderer.scene().Start();
            q.Setup(colours, 1.0f);
            q.Target(0xD5, false, kW);
            q.Draw();
            CHECK(q.Submit(gap), "a draw described: %s", gap.c_str());
            std::string all;
            for (const auto& s : renderer.scene().Finish()) all += s + "\n";
            CHECK(all.find("corners: (-1 -1 ") != std::string::npos && all.find("its middle, with white textures: 0.3333") != std::string::npos && all.find("viewport scale") != std::string::npos &&
                  all.find("on the card: " + std::to_string(kW * kH) + " samples covered") != std::string::npos && all.find("there afterwards: colour d5") != std::string::npos, "a draw described:\n%s", all.c_str());
            if (std::getenv("NEXUS_TEST_TOLD")) std::printf("%s\n", all.c_str());
        }
        if (auto apart = dev->caps().depth_clip_control ? vk::Device::Create({}, gap) : nullptr; apart) { // draws that the card loses: what loses them is found, and put right where it is the driver
            vk::VulkanRenderer own(*apart);
            own.pipeline_cache().lose_minus_one = true;
            Rig q(&own);
            const auto told = [&](u32 cull) {
                own.scene().Finish();
                own.scene().Start();
                q.Inc(0x1918, {cull});
                q.Inc(0x191C, {0x900}); q.Inc(0x1920, {0x408}); // (both faces)
                q.Draw();
                CHECK(q.Submit(gap), "a draw that is lost: %s", gap.c_str());
                std::string all;
                for (const auto& s : own.scene().Finish()) all += s + "\n";
                return all;
            };
            q.Setup(colours, 1.0f);
            q.Target(0xD5, false, kW);
            const std::string culled = told(1);
            const std::string all = std::to_string(kW * kH);
            CHECK(culled.find("LOST") != std::string::npos && culled.find("Drawn again: 0 samples; without culling " + all + "; without the depth planes 0; without any test " + all) != std::string::npos, "a culled draw:\n%s", culled.c_str());
            Rig p(&own);
            p.Setup(colours, 1.0f, -1.0f);
            p.Target(0xD5, false, kW);
            p.Inc(0x0D7C, {0}); p.Inc(0x193C, {0x181D}); // depths from -1 to 1, clipped
            own.scene().Finish();
            own.scene().Start();
            own.Undescribed();
            std::vector<u8> px(kW * kH * 4, 0), was(px);
            p.Put(kTarget, was.data(), was.size());
            p.Draw();
            CHECK(p.Submit(gap), "a draw that the driver loses: %s", gap.c_str());
            std::string lost;
            for (const auto& s : own.scene().Finish()) lost += s + "\n";
            p.Get(kTarget, px.data(), px.size());
            CHECK(px == was && lost.find("the depths are halved") != std::string::npos && !apart->caps().depth_clip_control, "a draw that the driver loses:\n%s", lost.c_str());
            p.Draw();
            CHECK(p.Submit(gap), "a draw that the driver lost: %s", gap.c_str());
            p.Get(kTarget, px.data(), px.size());
            CHECK(std::count(px.begin(), px.end(), 0) < 100 && px != was, "a draw that the driver lost, the next time");
        }
        // 22b2: 64 textures (two arrays of handles, the index not bounded) in one program, with global memory: the
        // descriptors of the ones past the 32nd once took the place of the memory table's
        {
            auto tldb = [](u32 rd, u32 ra, u32 rb) { return Top(0xddb8) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16) | (u64{0xF} << 31) | (u64{1} << 29); };
            auto word = [](u32 rd, u32 at, u32 off) { return Top(0xef94) | rd | (u64{at} << 8) | (u64{off} << 20) | (u64{2} << 36) | (u64{7} << 16); };
            shader_asm::Asm b;
            b.Emit(s2r(0, 0x21)); b.Emit(s2r(1, 0x22)); b.Emit(s2r(2, 0x25)); b.Emit(s2r(3, 0x26));
            b.Emit(R(0x5c18, 0, 2, 0) | (u64{3} << 39));
            b.Emit(R(0x5c18, 1, 3, 1) | (u64{3} << 39));
            b.Emit(R(0x5c18, 9, 0xFF, 2) );                                        // (r9 = ctaid.x)
            b.Emit(R(0x5c18, 16, 9, 0xFF) | (u64{2} << 39));                      // r16 = r9 * 4
            b.Emit(R(0x5c10, 9, 0xFF, 0xFF));                                      // level 0
            b.Emit(word(8, 16, 0x40)); b.Emit(tldb(12, 0, 8));
            b.Emit(word(8, 16, 0xC0)); b.Emit(tldb(4, 0, 8));
            b.Emit(R(0x5c10, 7, 15, 0xFF));                                        // alpha from the first
            b.Emit(R(0x5c18, 8, 1, 0) | (u64{6} << 39));
            b.Emit(R(0x5c18, 8, 8, 0xFF) | (u64{4} << 39));
            b.Emit(shader_programs::Ldc(10, 0, 0));
            b.Emit(shader_programs::Ldc(11, 0, 4));
            b.Emit(R(0x5c10, 10, 10, 8));
            b.Emit(Top(0xeede) | 4 | (u64{10} << 8) | (u64{1} << 45) | (u64{7} << 16));
            b.Exit();
            const auto w = b.Finish();
            Rig q(&renderer);
            launch(q, tic);
            q.Put(kRegion + 0x800, w.data(), w.size() * 8);
            u32 handles[64];
            for (u32& h : handles) h = 5u | (7u << 20);
            q.Put(kSem + 0x40, handles, sizeof handles);
            u32 qmd[64];
            q.Get(kQmd, qmd, sizeof qmd);
            qmd[(928 + 128) / 32] = u32(kSem); // constant buffer 2, 0x200 bytes
            qmd[(960 + 128) / 32] = (qmd[(960 + 128) / 32] & 0x7FFF) | 0x200u << 15;
            qmd[(960 + 128) / 32] = (qmd[(960 + 128) / 32] & ~0xFFu) | u32(kSem >> 32);
            q.Put(kQmd, qmd, sizeof qmd);
            CHECK(q.Submit(gap), "64 textures in a launch: %s", gap.c_str());
            q.Get(kOut, out.data(), out.size() * 4);
            bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    const auto t = texel0(x, y);
                    for (int c = 0; c < 4; ++c) bad += !(std::fabs(out[(y * kW + x) * 4 + c] - t[c] / 255.0f) <= 1e-6f);
                }
            CHECK(bad == 0, "64 textures in a launch: %d components differ", bad);
        }
        // 22c: texture buffers. The program fetches (TLDS.LZ 1D) element y * 64 + x; the header (TIC type
        // ONE_D_BUFFER) makes it a buffer read. (a) A8B8G8R8 UNORM at an address aligned to 4 bytes only,
        // 2040 of the 2048 elements, X and Z sources swapped, W source one: past the end zeros (and the
        // constant one). (b) R32 UINT: the bits unchanged. (c) a 1D fetch of an ordinary 2D texture: refused.
        {
            shader_asm::Asm b;
            b.Emit(s2r(0, 0x21)); b.Emit(s2r(1, 0x22)); b.Emit(s2r(2, 0x25)); b.Emit(s2r(3, 0x26));
            b.Emit(R(0x5c18, 0, 2, 0) | (u64{3} << 39));
            b.Emit(R(0x5c18, 1, 3, 1) | (u64{3} << 39));
            b.Emit(R(0x5c18, 8, 1, 0) | (u64{6} << 39));                          // r8 = (y << 6) + x
            b.Emit((0xdaull << 56) | (4ull << 50) | (3ull << 36) | (6ull << 28) | (0xFFull << 20) | (8ull << 8) | 4 | (7ull << 16) | (1ull << 59)); // TLDS.LZ 1D
            b.Emit(R(0x5c18, 8, 8, 0xFF) | (u64{4} << 39));
            b.Emit(shader_programs::Ldc(10, 0, 0));
            b.Emit(shader_programs::Ldc(11, 0, 4));
            b.Emit(R(0x5c10, 10, 10, 8));
            b.Emit(Top(0xeede) | 4 | (u64{10} << 8) | (u64{1} << 45) | (u64{7} << 16));
            b.Exit();
            const auto bwords = b.Finish();
            std::vector<u32> data(2049);
            for (u32 i = 0; i < data.size(); ++i) data[i] = 0x9E3779B9u * (i + 1);
            auto run = [&](Rig& rb, const tic_tsc::Words& t) {
                launch(rb, t);
                rb.Put(kRegion + 0x800, bwords.data(), bwords.size() * 8);
                rb.Put(kTexture + 4, data.data(), data.size() * 4);
                return rb.Submit(gap);
            };
            Rig ra(&renderer);
            auto bt = tic_tsc::Buffer(0x08, 2, kTexture + 4, 2040);
            bt.Set(21, 19, 4).Set(27, 25, 2).Set(30, 28, 7);
            CHECK(run(ra, bt), "texture buffer: %s", gap.c_str());
            ra.Get(kOut, out.data(), out.size() * 4);
            int bad_in = 0, bad_out = 0;
            for (u32 i = 0; i < 2048; ++i) {
                const u32 v = data[i];
                const float want[4] = {i < 2040 ? (v >> 16 & 0xFF) / 255.0f : 0, i < 2040 ? (v >> 8 & 0xFF) / 255.0f : 0, i < 2040 ? (v & 0xFF) / 255.0f : 0, 1.0f};
                for (int c = 0; c < 4; ++c) (i < 2040 ? bad_in : bad_out) += std::fabs(out[i * 4 + c] - want[c]) > 1e-6f;
            }
            CHECK(bad_in == 0, "texture buffer RGBA8: %d components differ", bad_in);
            CHECK(bad_out == 0, "texture buffer past its end: zeros (%d components differ)", bad_out);
            Rig ri(&renderer);
            CHECK(run(ri, tic_tsc::Buffer(0x0f, 4, kTexture + 4, 2048)), "integer texture buffer: %s", gap.c_str());
            std::vector<u32> bits(2048 * 4);
            ri.Get(kOut, bits.data(), bits.size() * 4);
            int badi = 0;
            for (u32 i = 0; i < 2048; ++i) badi += bits[i * 4] != data[i] || bits[i * 4 + 1] != 0;
            CHECK(badi == 0, "texture buffer R32 UINT: %d elements differ", badi);
            Rig rc(&renderer);
            std::string told;
            rc.gpu.on_unknown = [&](const std::string& s) { told += s; };
            CHECK(run(rc, tic) && told.find("read as zeros") != std::string::npos, "a 1D fetch of a 2D texture: %s", (gap + told).c_str());
            rc.Get(kOut, bits.data(), bits.size() * 4);
            CHECK(std::all_of(bits.begin(), bits.end(), [](u32 v) { return v == 0; }), "gives zeros");
        }
        // 22d: storage images. 64x32 threads: each loads its texel of image 3 (RGBA8 UNORM), stores it to
        // layer 1 of image 4 (an RGBA16F array, formatted), stores a byte x + y to image 6 (R8, raw), and
        // adds x to the one texel of image 5 (R32 UINT) through a handle read from c[0][0x20]; then the size
        // of image 4 (TXQ) to a buffer. A second launch in the same submission reads image 4 back as raw
        // 64-bit texels and writes them to a pitch image: it must see the first one's stores.
        {
            using namespace shader_asm;
            const auto ldc = [](u32 rd, u32 off) { return shader_programs::Ldc(rd, 0, off); };
            const u64 xy[6] = {s2r(0, 0x21), s2r(1, 0x22), s2r(2, 0x25), s2r(3, 0x26), R(0x5c18, 0, 2, 0) | (u64{3} << 39), R(0x5c18, 1, 3, 1) | (u64{3} << 39)};
            Asm one;
            for (u64 w : xy) one.Emit(w);
            one.Emit(SuldP(4, 0, 3, HandleImm(3)));
            one.Mov32i(2, 1);                                                    // the layer
            one.Emit(SustP(4, 0, 4, HandleImm(4)));
            one.Emit(R(0x5c10, 12, 0, 1));                                       // x + y
            one.Emit(SustD(12, 0, 3, HandleImm(6), 0));
            one.Emit(ldc(13, 0x20));
            one.Mov32i(14, 0); one.Mov32i(15, 0);
            one.Emit(Suatom(255, 14, 0, 3, 13, 0));
            one.Emit((0xdf48ull << 48) | (7ull << 16) | 16 | (255ull << 8) | (1ull << 22) | (0xFull << 31) | (4ull << 36)); // TXQ r16..r19: the size of image 4
            one.Emit(ldc(10, 0)); one.Emit(ldc(11, 4));
            one.Emit(Top(0xeede) | 16 | (u64{10} << 8) | (u64{1} << 45) | (u64{7} << 16));
            one.Exit();
            Asm two;
            for (u64 w : xy) two.Emit(w);
            two.Mov32i(2, 1);
            two.Emit(SuldD(4, 0, 4, HandleImm(4), 5));
            two.Emit(SustD(4, 0, 3, HandleImm(7), 5));
            two.Exit();
            const auto w1 = one.Finish(), w2 = two.Finish();
            constexpr u64 kImgB = kGpu + 0xC9000, kImgC = kGpu + 0xD2000, kImgD = kGpu + 0xD3000, kImgE = kGpu + 0xE8000;
            const BlockLinear bl{kW * 8, kH, 1, 1, 0}, by{kW, kH, 1, 0, 0};
            const u64 layer_b = bl.size();
            CHECK(kImgB + 2 * layer_b <= kImgC && kImgE + kH * 512 <= kGpu + 0xF9000, "the images fit");
            Rig ri(&renderer);
            launch(ri, tic);
            ri.Put(kRegion + 0x800, w1.data(), w1.size() * 8);
            ri.Put(kRegion + 0xC00, w2.data(), w2.size() * 8);
            const u32 handles[5] = {5, 6, 8, 9, 10}; // texture handles 3..7: headers
            ri.Put(kCbuf + 0x200 + 3 * 4, handles, sizeof handles);
            const u32 bindless = 8;
            ri.Put(kCbuf + 0x320, &bindless, 4);
            const tic_tsc::Words heads[4] = {tic_tsc::BlockLinear(0x03, 7, kImgB, kW, kH, 5, 1, 0, 2), tic_tsc::BlockLinear(0x0f, 4, kImgC, 1, 1),
                                             tic_tsc::BlockLinear(0x1d, 4, kImgD, kW, kH), tic_tsc::Pitch(0x04, 4, kImgE, kW, kH, 512)};
            const u32 at[4] = {6, 8, 9, 10};
            for (int k = 0; k < 4; ++k) ri.Put(kTicPool + at[k] * 32, heads[k].w, 32);
            const std::vector<u8> zero(0x10000);
            ri.Put(kImgB, zero.data(), 2 * layer_b);
            ri.Put(kImgC, zero.data(), 512);
            ri.Put(kImgD, zero.data(), by.size());
            ri.Put(kImgE, zero.data(), kH * 512);
            // the second launch: the same QMD but for its program
            u32 qmd[64];
            ri.Get(kQmd, qmd, sizeof qmd);
            qmd[8] = 0xC00;
            ri.Put(kQmd + 0x100, qmd, sizeof qmd);
            ri.IncSub(1, 0x02B4, {u32((kQmd + 0x100) >> 8)});
            ri.IncSub(1, 0x02BC, {3});
            CHECK(ri.Submit(gap), "storage images: %s", gap.c_str());
            std::vector<u8> b(2 * layer_b), d(by.size()), e(kH * 512);
            ri.Get(kImgB, b.data(), b.size()); ri.Get(kImgD, d.data(), d.size()); ri.Get(kImgE, e.data(), e.size());
            int badb = 0, badd = 0, bade = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    const auto t = texel0(x, y);
                    u16 px[4], back[4];
                    std::memcpy(px, &b[layer_b + bl.Offset(x * 8, y)], 8);
                    std::memcpy(back, &e[y * 512 + x * 8], 8);
                    for (int c = 0; c < 4; ++c) badb += std::fabs(shader::ir::HalfToFloat(px[c]) - t[c] / 255.0f) > 0.0006f;
                    bade += std::memcmp(px, back, 8) != 0;
                    badd += d[by.Offset(x, y)] != u8(x + y);
                }
            u32 sum = 0, size[4] = {};
            ri.Get(kImgC, &sum, 4);
            ri.Get(kOut, size, 16);
            CHECK(badb == 0, "storage image, formatted load and store: %d components differ", badb);
            CHECK(badd == 0, "storage image, byte stores side by side: %d differ", badd);
            CHECK(bade == 0, "storage image, a later launch reads the stores: %d texels differ", bade);
            CHECK(sum == kH * (kW * (kW - 1) / 2), "storage image, atomic adds: %u", sum);
            CHECK(size[0] == kW && size[1] == kH && size[2] == 2 && size[3] == 1, "the size of a storage image: %u %u %u %u", size[0], size[1], size[2], size[3]);
        }
        // a 3D texture for the program's 2D fetch: zeros, and told
        Rig q(&renderer);
        std::string told;
        q.gpu.on_unknown = [&](const std::string& s) { told += s; };
        launch(q, tic_tsc::BlockLinear(0x08, 2, kTexture, 16, 16, 2));
        CHECK(q.Submit(gap) && told.find("of type 2") != std::string::npos, "compute: a texture of another kind: %s", (gap + told).c_str());
    }

    // ---- textures: the pixel program samples handle 3 at the interpolated (u, v) = attribute 1 ----
    const float uv[3][4] = {{0, 0, 0, 0}, {2, 0, 0, 0}, {0, 2, 0, 0}}; // u = (x + 0.5) / width, v = (y + 0.5) / height
    auto texture_rig = [&](Rig& r, const tic_tsc::Words& tic, const tic_tsc::Words& tsc) {
        r.Setup(uv, 0.0f);
        const auto ps = shader_programs::PixelWithTexture();
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        r.Target(0xD5, true, kW * 4);
        const u32 handle_word = 5u | (7u << 20); // TIC 5, TSC 7
        r.Put(kCbuf + 0x200 + 3 * 4, &handle_word, 4);
        r.Inc(0x2380, {0x100, u32((kCbuf + 0x200) >> 32), u32(kCbuf + 0x200)});
        r.Inc(0x2410 + 4 * 32, {1u | (2u << 4)});                     // pixel group: constant buffer slot 2
        r.Inc(0x2608, {2});                                           // SET_BINDLESS_TEXTURE: slot 2
        r.Inc(0x1574, {u32(kTicPool >> 32), u32(kTicPool), 15});      // SET_TEX_HEADER_POOL_A/B/C
        r.Inc(0x155C, {u32(kTscPool >> 32), u32(kTscPool), 15});      // SET_TEX_SAMPLER_POOL_A/B/C
        r.Put(kTicPool + 5 * 32, tic.w, 32);
        r.Put(kTscPool + 7 * 32, tsc.w, 32);
    };
    auto texel0 = [](u32 x, u32 y) { return std::array<u8, 4>{u8(x * 4), u8(y * 8), 100, 255}; };
    auto texel1 = [](u32 x, u32 y) { return std::array<u8, 4>{u8(200 - x), u8(50 + y), 7, 128}; };
    // a 64x32 A8B8G8R8 block-linear texture (block height 4 GOBs) with two levels, filled through its layout
    auto bl_tic = tic_tsc::BlockLinear(0x08, 2, kTexture, kW, kH, 1, 2, 1);
    {
        TextureLayout l;
        std::string why;
        CHECK(LayoutTexture(DecodeTic(bl_tic.w), TextureComponents(0x08), l, why) && l.levels == 2, "texture layout: %s", why.c_str());
        // filled by hand, not through LayoutTexture: level 0 is 256 bytes x 32 rows in 4-GOB blocks
        // (8192 bytes); level 1 follows at 8192, 128 bytes x 16 rows, its blocks auto-sized to 2 GOBs
        CHECK(l.total_bytes == 8192 + 2048, "texture size %llu", (unsigned long long)l.total_bytes);
        std::vector<u8> mem(8192 + 2048, 0xEE);
        const BlockLinear lv0{kW * 4, kH, 1, 2, 0}, lv1{kW * 2, kH / 2, 1, 1, 0};
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) std::memcpy(&mem[lv0.Offset(x * 4, y)], texel0(x, y).data(), 4);
        for (u32 y = 0; y < kH / 2; ++y)
            for (u32 x = 0; x < kW / 2; ++x) std::memcpy(&mem[8192 + lv1.Offset(x * 4, y)], texel1(x, y).data(), 4);
        auto sample_check = [&](const char* what, u32 view_min, auto expected) {
            Rig r(&renderer);
            auto tic = bl_tic;
            tic.Set(227, 224, view_min);
            texture_rig(r, tic, tic_tsc::Sampler(1, 1, 2));
            r.Put(kTexture, mem.data(), mem.size());
            r.Draw();
            CHECK(r.Submit(gap), "%s: %s", what, gap.c_str());
            std::vector<u8> px(kW * kH * 4);
            r.Get(kTarget, px.data(), px.size());
            int bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x)
                    if (std::memcmp(&px[(y * kW + x) * 4], expected(x, y).data(), 4) != 0) ++bad;
            CHECK(bad == 0, "%s: %d pixels differ", what, bad);
        };
        // 9: level 0, nearest: every pixel is its texel
        sample_check("block-linear texture, level 0", 0, texel0);
        // 10: the view starts at level 1 (32x16): pixel (x, y) shows level 1's texel (x/2, y/2)
        sample_check("block-linear texture, level 1", 1, [&](u32 x, u32 y) { return texel1(x / 2, y / 2); });
    }
    { // 10s: a streamed texture: 256 x 256 in a sparse reservation of two big pages, of which only the first has memory
        Rig r(&renderer);
        AddressSpace& as = *r.ch.address_space;
        const u64 at = as.Reserve(0x40000, 0x20000, 0, false, 0, true);
        CHECK(at && as.Remap(at, 0x20000, r.mem, kCpu + 0x40000, 0xFE), "the first page");
        texture_rig(r, tic_tsc::BlockLinear(0x08, 2, at, 256, 256, 1, 2, 0), tic_tsc::Sampler(1, 1, 1));
        const BlockLinear bl{256 * 4, 256, 1, 2, 0};
        const auto texel = [](u32 x, u32 y) { return std::array<u8, 4>{u8(x), u8(y), 9, 255}; };
        std::vector<u8> page(0x20000);
        for (u32 y = 0; y < 128; ++y) for (u32 x = 0; x < 256; ++x) std::memcpy(&page[bl.Offset(x * 4, y)], texel(x, y).data(), 4);
        r.Put(kGpu + 0x40000, page.data(), page.size());
        auto look = [&](const char* what, bool second) {
            r.Draw();
            CHECK(r.Submit(gap), "%s: %s", what, gap.c_str());
            std::vector<u8> px(kW * kH * 4);
            r.Get(kTarget, px.data(), px.size());
            int bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    const auto e = y < 16 || second ? texel(x * 4 + 2, y % 16 * 8 + 4) : std::array<u8, 4>{};
                    bad += std::memcmp(&px[(y * kW + x) * 4], e.data(), 4) != 0;
                }
            CHECK(bad == 0, "sparse %s: %d pixels differ", what, bad);
        };
        look("half of a sparse texture", false);
        const u64 uploads = renderer.texture_cache().uploads, watched = renderer.texture_cache().watched;
        look("the same again", false);
        CHECK(renderer.texture_cache().uploads == uploads && (!std::getenv("NEXUS_TEST_TRACKED") || renderer.texture_cache().watched > watched), "kept, without being read again where memory can be watched");
        CHECK(as.Remap(at + 0x20000, 0x20000, r.mem, kCpu + 0x40000, 0xFE), "the second page");
        look("the whole of it", true);
        CHECK(as.Remap(at + 0x20000, 0x20000, nullptr, 0, 0), "taken away");
        look("half of it again", false);
    }
    { // 10a: vertex programs A and B
        const float colours[3][4] = {{1, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 0, 0}};
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        const auto a = shader_programs::VertexA(), b = shader_programs::VertexB();
        r.Put(kRegion + 0x800, a.data(), a.size());
        r.Put(kRegion + 0xC00, b.data(), b.size());
        r.Inc(0x2000, {1u}); r.Inc(0x2004, {0x800}); r.Inc(0x2010, {0});
        r.Inc(0x2000 + 1 * 64, {1u | (1u << 4)}); r.Inc(0x2004 + 1 * 64, {0xC00});
        r.Draw();
        CHECK(r.Submit(gap), "vertex programs A and B: %s", gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        for (u32 i = 0; i < kW * kH; ++i) bad += px[i * 4] != 255 || (px[i * 4 + 1] != 127 && px[i * 4 + 1] != 128) || px[i * 4 + 2] != 0;
        CHECK(bad == 0, "vertex programs A and B: %d pixels differ (%u %u %u)", bad, px[0], px[1], px[2]);
    }
    for (const u32 writes : {0u, 2u}) { // 10a2: a pixel program that reads what the vertex program does not write: (0, 0, 0, 1)
        const float colours[3][4] = {{1, 1, 1, 0.5f}, {1, 1, 1, 0.5f}, {1, 1, 1, 0.5f}};
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        shader_programs::Header h;
        h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
        h.Set(192, 4, 0xF); h.Set(196, 4, 0xF); h.Set(432, 4, writes); h.Set(428, 4, 0xF);
        shader_asm::Asm a;
        a.Emit(shader_programs::Ald(0, 0x80, 4));
        a.Emit(shader_programs::Ald(4, 0x90, 4));
        a.Emit(shader_programs::Ast(0, 0x70, 4));
        if (writes) a.Emit(shader_programs::Ast(5, 0x84, 1));
        a.Exit();
        const auto vs = shader_programs::Bytes(h, a), ps = shader_programs::PixelFlat();
        r.Put(kRegion, vs.data(), vs.size());
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        r.Draw();
        CHECK(r.Submit(gap), "inputs nobody writes: %s", gap.c_str());
        std::vector<u32> px(kW * kH);
        r.Get(kTarget, px.data(), px.size() * 4);
        int bad = 0;
        for (u32 v : px) bad += v != (writes ? 0xFF00FF00u : 0xFF000000u);
        CHECK(bad == 0, "inputs nobody writes (%u): %d pixels differ (%08x)", writes, bad, px[0]);
    }
    // 10b: an array of textures, the element picked by each pixel's column (so neighbours in a quad differ), its
    // sampler kept in a word of its own: handle = c[2][0x40 + 4 (x & 7)] | c[2][0x80] << 20. Element 0 is the texture
    // above from its second level on, 5 holds integers, 6 is a cube map (nothing the program can read: zeros).
    for (const bool bias : {false, true}) {
        using namespace shader_asm;
        using shader_programs::Ldc;
        shader_programs::Header h;
        h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
        for (u32 c = 0; c < 2; ++c) h.Set(192 + 2 * c, 2, 2);
        h.Set(576, 4, 0xF);
        Asm a;
        for (u32 c = 0; c < 2; ++c) a.Emit(shader_programs::Ipa(c, 0x80 + 4 * c, 0));
        a.Emit(0x1e00000000000000ull | (7ull << 16) | (u64{0x42800000u} << 20) | (0ull << 8) | 4);               // r4 = 64 u
        a.Emit(0x5cb0000000000000ull | (7ull << 16) | (4ull << 20) | (3ull << 39) | (2ull << 10) | (2ull << 8) | 4); // to an integer
        a.Emit(0x0400000000000000ull | (7ull << 16) | (7ull << 20) | (4ull << 8) | 4);                             // & 7
        a.Emit(0x3848000000000000ull | (7ull << 16) | (2ull << 20) | (4ull << 8) | 4);                             // << 2
        a.Emit(Ldc(5, 2, 0x40) - (u64{255} << 8) + (u64{4} << 8));
        a.Emit(Ldc(6, 2, 0x80));
        a.Emit(0x3848000000000000ull | (7ull << 16) | (20ull << 20) | (6ull << 8) | 6);
        a.Emit(0x5c40000000000000ull | (1ull << 41) | (7ull << 16) | (6ull << 20) | (5ull << 8) | 8); // the handle, in r8
        a.Mov32i(9, 0xC0800000u);                                                                      // a bias of -4: level 0 still
        a.Emit((0xdeb8ull << 48) | (7ull << 16) | (0xFull << 31) | (1ull << 29) | (8ull << 20) | (bias ? 2ull << 37 : 0) | (0ull << 8) | 0);
        a.Exit();
        const auto ps = shader_programs::Bytes(h, a);
        Rig r(&renderer);
        auto level1 = bl_tic;
        level1.Set(227, 224, 1);
        texture_rig(r, level1, tic_tsc::Sampler(1, 1, 2));
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        const BlockLinear lv1{kW * 2, kH / 2, 1, 1, 0};
        std::vector<u8> mem(8192 + 2048, 0xEE);
        for (u32 y = 0; y < kH / 2; ++y)
            for (u32 x = 0; x < kW / 2; ++x) std::memcpy(&mem[8192 + lv1.Offset(x * 4, y)], texel1(x, y).data(), 4);
        r.Put(kTexture, mem.data(), mem.size());
        u32 words[17] = {5};
        for (u32 k = 1; k < 8; ++k) {
            words[k] = 7 + k; // (the pool has 16)
            const u64 at = kTexture + 0x3000 + k * 0x200;
            const u32 px = k == 5 ? 0x3F800000u : 0xFF000000u | k * 0x010203u * 8;
            const auto tic = k == 6 ? tic_tsc::BlockLinear(0x08, 2, at, 4, 4, 2) : k == 5 ? tic_tsc::BlockLinear(0x0f, 4, at, 1, 1) : tic_tsc::BlockLinear(0x08, 2, at, 1, 1);
            r.Put(kTicPool + (7 + k) * 32, tic.w, 32);
            r.Put(at, &px, 4);
        }
        words[16] = 7; // the sampler
        r.Put(kCbuf + 0x200 + 0x40, words, sizeof words);
        r.Draw();
        CHECK(r.Submit(gap), "an array of textures: %s", gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad[8] = {};
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const u32 k = x & 7;
                u8 want[4] = {u8(k * 0x18), u8(k * 0x10), u8(k * 8), 255};
                if (k == 0) std::memcpy(want, texel1(x / 2, y / 2).data(), 4);
                if (k == 6) std::memset(want, 0, 4);
                // (the integer element: its header's sources give 1.0's bits in red, zeros and an integer one)
                bad[k] += std::memcmp(&px[(y * kW + x) * 4], want, k == 5 ? 0 : 4) != 0 || (k == 5 && (px[(y * kW + x) * 4] != 255 || px[(y * kW + x) * 4 + 1] != 0));
            }
        for (u32 k = 0; k < 8; ++k)
            CHECK(bad[k] == 0, "an array of textures%s, element %u: %d pixels differ (%02x %02x %02x %02x)", bias ? " with a bias" : "", k, bad[k], px[k * 4], px[k * 4 + 1], px[k * 4 + 2], px[k * 4 + 3]);
    }
    if (dev->caps().texture_astc_ldr) { // 10c: ASTC: NEXUS's decoder against the device's, random blocks of every size, plain and sRGB
        std::string why;
        vk::DeviceOptions without;
        without.astc = false;
        auto plain = vk::Device::Create(without, why);
        CHECK(plain && !plain->caps().texture_astc_ldr, "a device without ASTC: %s", why.c_str());
        vk::VulkanRenderer other(*plain);
        u32 seed = 99;
        const auto rnd = [&] { seed = seed * 1664525 + 1013904223; return seed >> 8; };
        for (const u32 comps : {0x40u, 0x50u, 0x41u, 0x51u, 0x42u, 0x55u, 0x52u, 0x44u, 0x56u, 0x57u, 0x53u, 0x45u, 0x54u, 0x46u})
            for (const bool srgb : {false, true}) {
                int bad = 0, plainly = 0, worst = 0;
                for (int round = 0; round < 12; ++round) {
                    auto tic = tic_tsc::BlockLinear(comps, 2, kTexture, kW, kH);
                    if (srgb) tic.Set(150, 150, 1);
                    const TextureHeader th = DecodeTic(tic.w);
                    CHECK(th.srgb == srgb, "the header's sRGB bit");
                    TextureLayout l;
                    CHECK(LayoutTexture(th, TextureComponents(comps), l, why), "ASTC layout: %s", why.c_str());
                    std::vector<u8> mem(l.total_bytes);
                    for (size_t i = 0; i + 16 <= mem.size(); i += 16) { // random blocks, half of them with a plausible mode
                        for (u32 k = 0; k < 16; ++k) mem[i + k] = u8(rnd());
                        const u32 r = rnd();
                        if (r % 16 == 0) { mem[i] = 0xFC; mem[i + 1] = u8((mem[i + 1] & 0xE1) | 0x0D); std::memset(&mem[i + 2], 0xFF, 6); mem[i + 1] |= 0xF0; }
                        else if (r & 16) { // 4 x 4 weights of 8 levels and endpoint modes the LDR profile has
                            static const u8 kModes[10] = {0, 1, 4, 5, 6, 8, 9, 10, 12, 13};
                            const u32 parts = (r >> 5) & 3, mode = 0x53 | (r >> 9 & 1 && parts < 3 ? 0x400 : 0);
                            u32 w = 0;
                            std::memcpy(&w, &mem[i], 4);
                            w = (w & ~0x1FFFu) | (mode & 0x7FF) | parts << 11;
                            const u32 cem = kModes[(r >> 12) % (parts ? 5 : 10)];
                            if (parts) w = (w & ~(63u << 23)) | cem << 25;
                            else w = (w & ~(15u << 13)) | cem << 13;
                            std::memcpy(&mem[i], &w, 4);
                        }
                    }
                    std::vector<u8> got[2];
                    for (int d = 0; d < 2; ++d) {
                        Rig r(d ? static_cast<Renderer*>(&other) : &renderer);
                        texture_rig(r, tic, tic_tsc::Sampler(1, 1, 2));
                        r.Target(srgb ? 0xD6 : 0xD5, true, kW * 4);
                        if (srgb) r.Inc(0x15B8, {1}); // sRGB targets are written encoded
                        r.Put(kTexture, mem.data(), mem.size());
                        r.Draw();
                        CHECK(r.Submit(gap), "ASTC %x: %s", comps, gap.c_str());
                        got[d].resize(kW * kH * 4);
                        r.Get(kTarget, got[d].data(), got[d].size());
                    }
                    for (size_t i = 0; i < got[0].size(); i += 4) {
                        const int e = std::max({std::abs(got[0][i] - got[1][i]), std::abs(got[0][i + 1] - got[1][i + 1]), std::abs(got[0][i + 2] - got[1][i + 2]), std::abs(got[0][i + 3] - got[1][i + 3])});
                        bad += e > 1;
                        worst = std::max(worst, e);
                        plainly += !(got[1][i] == 255 && got[1][i + 1] == 0 && got[1][i + 2] == 255 && got[1][i + 3] == 255);
                    }
                }
                CHECK(bad == 0, "ASTC %x%s: %d of %u texels differ (worst %d)", comps, srgb ? " sRGB" : "", bad, 12 * kW * kH, worst);
                CHECK(plainly > 12 * int(kW * kH) / 4, "ASTC %x: only %d texels are not the error colour", comps, plainly);
            }
    } else std::printf("note: ASTC decoding not compared (the device has none)\n");
    { // 10c2: larger ones that the device lacks: made into BC by the graphics card, against those that the processor unpacks
        std::string why;
        vk::DeviceOptions with, without;
        with.astc = without.astc = false;
        without.recode = false;
        auto packs = vk::Device::Create(with, why), unpacks = vk::Device::Create(without, why);
        CHECK(packs && unpacks, "devices without ASTC: %s", why.c_str());
        vk::VulkanRenderer first(*packs), other(*unpacks);
        u32 seed = 99;
        const auto rnd = [&] { seed = seed * 1664525 + 1013904223; return seed >> 8; };
        for (const u32 comps : {0x40u, 0x44u}) // BC7, or BC5 or BC4 where the header names two components or one
            for (const u32 seen : {4u, 2u, 1u})
                for (const u32 lod : {0u, 1u, 2u}) {
                    auto tic = tic_tsc::BlockLinear(comps, 2, kTexture, 256, 128, 1, 1, 2);
                    if (seen == 2) tic.Set(21, 19, 5).Set(24, 22, 3).Set(27, 25, 0).Set(30, 28, 7); // A, G, 0, 1
                    if (seen == 1) tic.Set(21, 19, 4).Set(24, 22, 4).Set(27, 25, 4).Set(30, 28, 4); // B
                    tic.Set(227, 224, lod).Set(231, 228, lod);
                    TextureLayout l;
                    CHECK(LayoutTexture(DecodeTic(tic.w), TextureComponents(comps), l, why) && l.levels == 3, "ASTC with levels: %s", why.c_str());
                    std::vector<u8> mem(l.total_bytes);
                    for (size_t i = 0; i + 16 <= mem.size(); i += 16) { // one colour each
                        mem[i] = 0xFC; mem[i + 1] = 0xFD; std::memset(&mem[i + 2], 0xFF, 6);
                        for (u32 k = 8; k < 16; ++k) mem[i + k] = u8(rnd());
                    }
                    std::vector<u8> got[2];
                    for (int d = 0; d < 2; ++d) {
                        Rig r(d ? static_cast<Renderer*>(&other) : &first);
                        texture_rig(r, tic, tic_tsc::Sampler(1, 1, 2));
                        r.Put(kTexture, mem.data(), mem.size());
                        r.Draw();
                        CHECK(r.Submit(gap), "ASTC %x made into BC: %s", comps, gap.c_str());
                        got[d].resize(kW * kH * 4);
                        r.Get(kTarget, got[d].data(), got[d].size());
                    }
                    int worst = 0, set = 0;
                    for (size_t i = 0; i < got[0].size(); ++i) { worst = std::max(worst, std::abs(got[0][i] - got[1][i])); set += got[1][i] != 0; }
                    CHECK(worst <= 1 && set > int(kW * kH), "ASTC %x made into BC, %u components, level %u: off by %d (%d not 0)", comps, seen, lod, worst, set);
                }
        CHECK(!vk::Recoder::On(*packs) || (first.recoded() == 54 && !other.recoded()), "levels made into BC: %llu and %llu", static_cast<unsigned long long>(first.recoded()), static_cast<unsigned long long>(other.recoded()));
    }
    // Random texels of a format, drawn by this renderer and by one for a device without it (NEXUS unpacks them there).
    const auto unpacked_alike = [&](const char* name, Renderer& other, u32 comps, u32 kind) { // kind 12: sRGB
        std::string why;
        u32 seed = 7;
        const auto rnd = [&] { seed = seed * 1664525 + 1013904223; return seed >> 8; };
        const bool srgb = kind == 12;
        int bad = 0, worst = 0, varied = 0;
        for (int round = 0; round < 24; ++round) {
            auto tic = tic_tsc::BlockLinear(comps, srgb ? 2 : kind, kTexture, kW, kH);
            if (srgb) tic.Set(150, 150, 1);
            TextureLayout l;
            CHECK(LayoutTexture(DecodeTic(tic.w), TextureComponents(comps), l, why), "%s layout: %s", name, why.c_str());
            std::vector<u8> mem(l.total_bytes);
            for (u8& v : mem) v = u8(rnd());
            if (comps == 0x02) for (size_t k = 0; k + 4 <= mem.size(); k += 4) { const u32 f = 0x3E800000 | (rnd() & 0xFFFFFF); std::memcpy(&mem[k], &f, 4); } // floats that show
            std::vector<u8> got[2];
            for (int d = 0; d < 2; ++d) {
                Rig r(d ? &other : static_cast<Renderer*>(&renderer));
                texture_rig(r, tic, tic_tsc::Sampler(1, 1, 2));
                r.Target(srgb ? 0xD6 : 0xD5, true, kW * 4);
                if (srgb) r.Inc(0x15B8, {1});
                r.Put(kTexture, mem.data(), mem.size());
                r.Draw();
                CHECK(r.Submit(gap), "%s %x: %s", name, comps, gap.c_str());
                got[d].resize(kW * kH * 4);
                r.Get(kTarget, got[d].data(), got[d].size());
            }
            for (size_t i = 0; i < got[0].size(); ++i) {
                const int e = std::abs(got[0][i] - got[1][i]);
                bad += e > 1;
                worst = std::max(worst, e);
                varied += got[1][i] != 0 && got[1][i] != 255;
            }
        }
        CHECK(bad == 0, "%s %x, kind %u: %d of %u values differ (worst %d)", name, comps, kind, bad, 24 * kW * kH * 4, worst);
        CHECK(varied > 24 * int(kW * kH) / 8, "%s %x: only %d values between the ends", name, comps, varied);
    };
    if (dev->caps().texture_etc2) { // 10d: ETC2 and EAC: NEXUS's decoder against the device's, random blocks
        std::string why;
        vk::DeviceOptions without;
        without.etc2 = false;
        auto plain = vk::Device::Create(without, why);
        CHECK(plain && !plain->caps().texture_etc2, "a device without ETC2: %s", why.c_str());
        vk::VulkanRenderer other(*plain);
        for (const u32 comps : {0x06u, 0x0Au, 0x0Bu, 0x19u, 0x1Au})
            for (const u32 kind : {2u, comps >= 0x19 ? 1u : 12u}) unpacked_alike("ETC2", other, comps, kind); // UNORM; SNORM, or sRGB
    } else std::printf("note: ETC2 decoding not compared (the device has none)\n");
    { // 10e: the small, 96-bit and 8-bit sRGB formats that some devices lack
        std::string why;
        vk::DeviceOptions without;
        without.odd_formats = false;
        auto plain = vk::Device::Create(without, why);
        CHECK(plain && !plain->caps().odd_formats, "a device without odd formats: %s", why.c_str());
        vk::VulkanRenderer other(*plain);
        for (const auto& [comps, kind] : {std::pair{0x12u, 2u}, {0x13u, 2u}, {0x14u, 2u}, {0x15u, 2u}, {0x1Eu, 2u}, {0x1Du, 12u}, {0x18u, 12u}, {0x02u, 7u}}) unpacked_alike("odd format", other, comps, kind);
    }
    { // 11: a pitch texture with the red and blue sources swapped
        std::vector<u8> mem(kW * 4 * kH);
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) std::memcpy(&mem[(y * kW + x) * 4], texel0(x, y).data(), 4);
        auto tic = tic_tsc::Pitch(0x08, 2, kTexture, kW, kH, kW * 4);
        tic.Set(21, 19, 4).Set(27, 25, 2); // X = B, Z = R
        Rig r(&renderer);
        texture_rig(r, tic, tic_tsc::Sampler(1, 1, 1));
        r.Put(kTexture, mem.data(), mem.size());
        r.Draw();
        CHECK(r.Submit(gap), "pitch texture: %s", gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                auto t = texel0(x, y);
                std::swap(t[0], t[2]);
                if (std::memcmp(&px[(y * kW + x) * 4], t.data(), 4) != 0) ++bad;
            }
        CHECK(bad == 0, "pitch texture with swizzle: %d pixels differ", bad);
        CHECK(renderer.samplers() >= 2, "samplers cached by descriptor");
    }
    { // 27: the texture cache (gpu/vk/textures.h). One rig, a 64x32 pitch texture sampled 1:1:
      // (a) first draw: an image made and uploaded; (b) the same bytes: reused, nothing uploaded;
      // (c) the CPU changes the texture: uploaded again into the same image, the new texels shown;
      // (d) a render target at the texture's address is cleared (it stays on the device in the
      //     surface cache): the next draw samples the cleared colour, not the cached image;
      // (e) a second texture at another address with a budget of one image: the first is evicted,
      //     and sampling the first again makes it anew, with the right texels.
        nexus::gpu::vk::TextureCache& tc = renderer.texture_cache();
        std::vector<u8> mem0(kW * 4 * kH), mem1(kW * 4 * kH);
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                std::memcpy(&mem0[(y * kW + x) * 4], texel0(x, y).data(), 4);
                std::memcpy(&mem1[(y * kW + x) * 4], texel1(x, y).data(), 4);
            }
        auto tic = tic_tsc::Pitch(0x08, 2, kTexture, kW, kH, kW * 4);
        Rig r(&renderer);
        texture_rig(r, tic, tic_tsc::Sampler(1, 1, 1));
        auto shows = [&](const char* what, auto expected) {
            std::vector<u8> px(kW * kH * 4);
            r.Get(kTarget, px.data(), px.size());
            int bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x)
                    if (std::memcmp(&px[(y * kW + x) * 4], expected(x, y).data(), 4) != 0) ++bad;
            CHECK(bad == 0, "texture cache, %s: %d pixels differ", what, bad);
        };
        const u64 c0 = tc.creates, u0 = tc.uploads, h0 = tc.hits;
        r.Put(kTexture, mem0.data(), mem0.size());
        r.Draw();
        CHECK(r.Submit(gap), "texture cache (a): %s", gap.c_str());
        shows("first draw", texel0);
        CHECK(tc.creates == c0 + 1 && tc.uploads == u0 + 1 && tc.hits == h0, "first draw: one image made and uploaded (creates %llu, uploads %llu, hits %llu)",
              (unsigned long long)(tc.creates - c0), (unsigned long long)(tc.uploads - u0), (unsigned long long)(tc.hits - h0));
        r.Draw();
        CHECK(r.Submit(gap), "texture cache (b): %s", gap.c_str());
        shows("same bytes", texel0);
        CHECK(tc.creates == c0 + 1 && tc.uploads == u0 + 1 && tc.hits == h0 + 1, "same bytes: reused, not uploaded");
        r.Put(kTexture, mem1.data(), mem1.size());
        r.Draw();
        CHECK(r.Submit(gap), "texture cache (c): %s", gap.c_str());
        shows("after a CPU write", texel1);
        CHECK(tc.creates == c0 + 1 && tc.uploads == u0 + 2, "CPU write: uploaded again into the same image");
        // (d) target 0 at the texture's address, cleared to (0, 51, 255, 128), then back to kTarget
        r.Inc(0x0800, {u32(kTexture >> 32), u32(kTexture), kW * 4, kH, 0xD5, 1u << 12});
        r.ClearValues(0.0f, 0.2f, 1.0f, 0.5f, 0, 0);
        r.Inc(0x10F8, {0});
        r.Inc(0x19D0, {0x3C});
        r.Target(0xD5, true, kW * 4);
        r.Draw();
        CHECK(r.Submit(gap), "texture cache (d): %s", gap.c_str());
        shows("a render target cleared at the texture", [](u32, u32) { return std::array<u8, 4>{0, 51, 255, 128}; });
        // (e) eviction
        const VkDeviceSize budget = tc.budget();
        renderer.fixed_budgets = true;
        tc.set_budget(1);
        const u64 e0 = tc.evictions;
        auto tic2 = tic_tsc::Pitch(0x08, 2, kTexture + 0x8000, kW, kH, kW * 4);
        r.Put(kTexture + 0x8000, mem1.data(), mem1.size());
        r.Put(kTicPool + 5 * 32, tic2.w, 32);
        r.Draw();
        CHECK(r.Submit(gap), "texture cache (e): %s", gap.c_str());
        shows("a second texture", texel1);
        r.Put(kTexture, mem0.data(), mem0.size());
        r.Put(kTicPool + 5 * 32, tic.w, 32);
        const u64 c1 = tc.creates;
        r.Draw();
        CHECK(r.Submit(gap), "texture cache (e2): %s", gap.c_str());
        shows("the first texture after eviction", texel0);
        CHECK(tc.evictions >= e0 + 2 && tc.creates == c1 + 1 && tc.entries() == 1, "budget of one image: evicted and made again (evictions %llu, entries %zu)",
              (unsigned long long)(tc.evictions - e0), tc.entries());
        tc.set_budget(budget);
        renderer.fixed_budgets = false;
    }
    // Texture benchmark (NEXUS_BENCH only; printed, not checked): a 1024x1024 pitch RGBA8 texture
    // (4 MiB) sampled into the 64x32 target, 20 submissions of one draw each, with the texture cache
    // and without it (every draw converts and uploads the texture).
    if (std::getenv("NEXUS_BENCH")) {
        constexpr u64 kGpu4 = 0x400000000ull, kCpu4 = 0x30000000ull;
        constexpr u32 TW = 1024, TH = 1024;
        Rig r(&renderer);
        texture_rig(r, tic_tsc::Pitch(0x08, 2, kGpu4, TW, TH, TW * 4), tic_tsc::Sampler(1, 1, 1));
        auto big = std::make_shared<FlatMemory>(kCpu4, 4u << 20);
        AddressSpace& as = *r.ch.address_space;
        as.Reserve(4u << 20, 0x20000, 0, true, kGpu4);
        as.Map(big, kCpu4, 4u << 20, 0x20000, 0, true, kGpu4);
        std::vector<u8> tex(TW * TH * 4);
        for (size_t i = 0; i < tex.size(); ++i) tex[i] = u8(i * 7);
        big->Write(kCpu4, tex.data(), tex.size());
        auto now = [] { return std::chrono::steady_clock::now(); };
        auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        double per[2];
        for (int on = 1; on >= 0; --on) {
            renderer.set_texture_cache(on);
            r.Draw();
            CHECK(r.Submit(gap), "texture bench warm-up: %s", gap.c_str());
            auto t0 = now();
            for (int k = 0; k < 20; ++k) { r.Draw(); CHECK(r.Submit(gap), "texture bench: %s", gap.c_str()); }
            per[on] = ms(t0, now()) / 20;
        }
        renderer.set_texture_cache(true);
        std::printf("bench: 1024x1024 RGBA8 texture, one draw per submission: %.2f ms with the texture cache, %.2f ms without\n", per[1], per[0]);
    }
    { // 12b: a cube map: six 16x16 faces of one colour each; the pixel program samples it at level zero in
      // the interpolated direction (attribute 1, the same at every vertex): every pixel shows that face
        using namespace shader_programs;
        Header h;
        h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
        for (u32 c = 0; c < 3; ++c) h.Set(192 + 2 * c, 2, 2);
        h.Set(576, 4, 0xF);
        shader_asm::Asm a;
        for (u32 c = 0; c < 3; ++c) a.Emit(Ipa(c, 0x80 + 4 * c, 0));
        // TEX.LZ cube, rgba to r0..r3, direction in r0..r2, handle 3 (TexV(1, false, 0xF, 3, false, 0, 0, RZ, 3))
        a.Emit((u64{0xc038} << 48) | (u64{1} << 55) | (u64{3} << 36) | (u64{0xF} << 31) | (u64{3} << 29) | (u64{0xFF} << 20) | (u64{0} << 8) | 0 | (u64{7} << 16));
        a.Exit();
        const auto ps = Bytes(h, a);
        const u32 face = 16;
        auto tic = tic_tsc::BlockLinear(0x08, 2, kTexture, face, face, 3);
        TextureLayout l;
        std::string why;
        CHECK(LayoutTexture(DecodeTic(tic.w), TextureComponents(0x08), l, why) && l.layers == 6, "cube layout: %s", why.c_str());
        // each face: 64 bytes x 16 rows in one-GOB-high blocks? the header asks for 1-GOB blocks: 2 GOBs of 512 bytes = 1024 bytes a face
        CHECK(l.layer_stride == 1024, "cube face stride %llu", (unsigned long long)l.layer_stride);
        std::vector<u8> mem(6 * 1024);
        const BlockLinear fl{face * 4, face, 1, 0, 0};
        const u8 colour[6][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}, {0, 255, 255, 255}, {255, 0, 255, 255}};
        for (u32 f = 0; f < 6; ++f)
            for (u32 y = 0; y < face; ++y)
                for (u32 x = 0; x < face; ++x) std::memcpy(&mem[f * 1024 + fl.Offset(x * 4, y)], colour[f], 4);
        const float dirs[6][3] = {{1, 0.2f, 0.1f}, {-1, 0.1f, 0.2f}, {0.1f, 1, 0.2f}, {0.2f, -1, 0.1f}, {0.1f, 0.2f, 1}, {0.2f, 0.1f, -1}};
        for (u32 f = 0; f < 6; ++f) {
            Rig r(&renderer);
            float dir[3][4];
            for (auto& d : dir) { d[0] = dirs[f][0]; d[1] = dirs[f][1]; d[2] = dirs[f][2]; d[3] = 0; }
            texture_rig(r, tic, tic_tsc::Sampler(1, 1, 1));
            r.Setup(dir, 0.0f);
            r.Put(kRegion + 0x400, ps.data(), ps.size());
            r.Put(kTexture, mem.data(), mem.size());
            r.Draw();
            CHECK(r.Submit(gap), "cube face %u: %s", f, gap.c_str());
            const auto px = read_px(r);
            int bad = 0;
            for (u32 i = 0; i < kW * kH; ++i) bad += std::memcmp(&px[i * 4], colour[f], 4) != 0;
            CHECK(bad == 0, "cube face %u: %d pixels differ", f, bad);
            Rig a6(&renderer); // the same memory as a 2D array of six layers
            texture_rig(a6, tic_tsc::BlockLinear(0x08, 2, kTexture, face, face, 5, 0, 0, 6), tic_tsc::Sampler(1, 1, 1));
            a6.Setup(dir, 0.0f);
            a6.Put(kRegion + 0x400, ps.data(), ps.size());
            a6.Put(kTexture, mem.data(), mem.size());
            a6.Draw();
            CHECK(a6.Submit(gap) && std::memcmp(read_px(a6).data(), px.data(), px.size()) == 0, "face %u of an array of six layers: %s", f, gap.c_str());
        }
    }
    { // 12e: a cube array (TIC type CUBE_ARRAY, DEPTH = 2 cubes = 12 layers, deko3d's layout): each face of
      // cube k has its own colour; the pixel program samples cube 1 (TEX.LZ CUBE.ARRAY, the layer in r0)
      // in a direction per face: every pixel shows that face of cube 1.
        using namespace shader_programs;
        Header h;
        h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
        for (u32 c = 0; c < 3; ++c) h.Set(192 + 2 * c, 2, 2);
        h.Set(576, 4, 0xF);
        shader_asm::Asm a;
        for (u32 c = 0; c < 3; ++c) a.Emit(Ipa(c + 1, 0x80 + 4 * c, 0)); // direction to r1..r3
        a.Mov32i(0, 1);                                                     // layer: cube 1
        a.Emit((u64{0xc038} << 48) | (u64{1} << 55) | (u64{3} << 36) | (u64{0xF} << 31) | (u64{3} << 29) | (u64{1} << 28) | (u64{0xFF} << 20) | (u64{0} << 8) | 0 | (u64{7} << 16));
        a.Exit();
        const auto ps = Bytes(h, a);
        const u32 face = 16;
        auto tic = tic_tsc::BlockLinear(0x08, 2, kTexture, face, face, 8, 0, 0, 2); // CUBE_ARRAY, DEPTH 2 (cubes)
        TextureLayout l;
        std::string why;
        const bool laid = LayoutTexture(DecodeTic(tic.w), TextureComponents(0x08), l, why);
        CHECK(laid && l.layers == 12 && l.layer_stride == 1024, "cube array layout: 12 layers of 1024 bytes (%s, %u)", why.c_str(), l.layers);
        { // a 1D array (TIC type 1D_ARRAY): height 1, the layer count in DEPTH
            TextureLayout l1;
            const bool ok1 = LayoutTexture(DecodeTic(tic_tsc::BlockLinear(0x08, 2, kTexture, 64, 1, 4, 0, 0, 3).w), TextureComponents(0x08), l1, why);
            CHECK(ok1 && l1.layers == 3 && l1.level[0].height == 1 && l1.level[0].width == 64, "1D array layout: 3 layers of 64x1 (%s)", why.c_str());
        }
        if (laid && l.layers == 12) {
            std::vector<u8> mem(12 * 1024);
            const BlockLinear fl{face * 4, face, 1, 0, 0};
            auto colour = [](u32 k) { return std::array<u8, 4>{u8(40 * k + 10), u8(255 - 20 * k), u8(k * 17), 255}; };
            for (u32 k = 0; k < 12; ++k)
                for (u32 y = 0; y < face; ++y)
                    for (u32 x = 0; x < face; ++x) std::memcpy(&mem[k * 1024 + fl.Offset(x * 4, y)], colour(k).data(), 4);
            const float dirs[6][3] = {{1, 0.2f, 0.1f}, {-1, 0.1f, 0.2f}, {0.1f, 1, 0.2f}, {0.2f, -1, 0.1f}, {0.1f, 0.2f, 1}, {0.2f, 0.1f, -1}};
            for (u32 f = 0; f < 6; ++f) {
                Rig r(&renderer);
                float dir[3][4];
                for (auto& d : dir) { d[0] = dirs[f][0]; d[1] = dirs[f][1]; d[2] = dirs[f][2]; d[3] = 0; }
                texture_rig(r, tic, tic_tsc::Sampler(1, 1, 1));
                r.Setup(dir, 0.0f);
                r.Put(kRegion + 0x400, ps.data(), ps.size());
                r.Put(kTexture, mem.data(), mem.size());
                r.Draw();
                const bool ok = r.Submit(gap);
                if (!ok && gap.find("imageCubeArray") != std::string::npos) { std::printf("note: cube arrays not tested (%s)\n", gap.c_str()); break; }
                CHECK(ok, "cube array face %u: %s", f, gap.c_str());
                const auto px = read_px(r);
                int bad = 0;
                for (u32 i = 0; i < kW * kH; ++i) bad += std::memcmp(&px[i * 4], colour(6 + f).data(), 4) != 0;
                CHECK(bad == 0, "cube array: cube 1 face %u shown (%d pixels differ; first %u,%u,%u)", f, bad, px[0], px[1], px[2]);
            }
        }
    }
    { // 28: multisampling, 4x (SET_ANTI_ALIAS 2X2): a 64x32-pixel target stored as 128x64 texels, one per
      // sample, sample s of pixel (x, y) at (2x + (s & 1), 2y + (s >> 1)). Standard sample positions in
      // sixteenths, written out here from the Vulkan specification: (6,2) (14,6) (2,10) (10,14).
        if (!dev->caps().sample_rate_shading) std::printf("note: multisampling not tested (no sample rate shading)\n");
        else {
        constexpr u32 TW = 128, TH = 64;
        const u32 sx[4] = {6, 14, 2, 10}, sy[4] = {2, 6, 10, 14};
        auto rig = [&](Rig& r, bool triangle, float z = 0.5f) {
            const float c[3][4] = {{1, 0.2f, 0, 0}, {1, 0.2f, 0, 0}, {1, 0.2f, 0, 0}};
            r.Setup(c, 1.0f, z);
            r.Inc(0x121C, {1});
            r.Inc(0x0800, {u32(kTarget >> 32), u32(kTarget), TW * 4, TH, 0xD5, 1u << 12});
            r.Inc(0x15D0, {2});                                             // SET_ANTI_ALIAS: MODE_2X2
            r.Inc(0x1534, {1});                                             // SET_ANTI_ALIAS_ENABLE
            if (triangle) { // pixels (0,0) (64,0) (0,32): the edge x / 64 + y / 32 = 1
                float v[3][8];
                r.Get(kVerts, v, sizeof v);
                v[0][0] = -1; v[0][1] = -1; v[1][0] = 1; v[1][1] = -1; v[2][0] = -1; v[2][1] = 1;
                r.Put(kVerts, v, sizeof v);
            }
        };
        std::vector<u32> before(TW * TH), px(TW * TH);
        for (u32 i = 0; i < before.size(); ++i) before[i] = Pattern(i);
        auto inside = [&](u32 X, u32 Y, bool centre) {
            const u32 s = (X & 1) | (Y & 1) << 1;
            const u32 fx = (X / 2) * 16 + (centre ? 8 : sx[s]), fy = (Y / 2) * 16 + (centre ? 8 : sy[s]); // sixteenths
            return fx + 2 * fy < 64 * 16;
        };
        const u32 kRed = 0xFF0033FFu; // (1, 0.2, 0, 1) as A8B8G8R8
        { // (a) an edge: covered samples get the colour, the others keep the guest's bytes
            Rig r(&renderer);
            rig(r, true);
            r.Put(kTarget, before.data(), before.size() * 4);
            r.Draw();
            CHECK(r.Submit(gap), "4x draw: %s", gap.c_str());
            r.Get(kTarget, px.data(), px.size() * 4);
            int bad = 0, partial = 0;
            for (u32 Y = 0; Y < TH; ++Y)
                for (u32 X = 0; X < TW; ++X) bad += px[Y * TW + X] != (inside(X, Y, false) ? kRed : before[Y * TW + X]);
            for (u32 y = 0; y < 32; ++y)
                for (u32 x = 0; x < 64; ++x) {
                    int n = 0;
                    for (u32 s = 0; s < 4; ++s) n += inside(2 * x + (s & 1), 2 * y + (s >> 1), false);
                    partial += n > 0 && n < 4;
                }
            CHECK(bad == 0 && partial > 20, "4x coverage at the documented sample positions: %d of 8192 texels differ (%d partly covered pixels)", bad, partial);
        }
        { // (b) SET_SAMPLE_MASK 0b0101: only samples 0 and 2 are written; (b2) masks that differ: refused
            Rig r(&renderer);
            rig(r, false);
            r.Inc(0x0FBC, {5, 5, 5, 5});
            r.Put(kTarget, before.data(), before.size() * 4);
            r.Draw();
            CHECK(r.Submit(gap), "4x sample mask: %s", gap.c_str());
            r.Get(kTarget, px.data(), px.size() * 4);
            int bad = 0;
            for (u32 Y = 0; Y < TH; ++Y)
                for (u32 X = 0; X < TW; ++X) bad += px[Y * TW + X] != ((X & 1) ? before[Y * TW + X] : kRed);
            CHECK(bad == 0, "4x sample mask 0101: %d texels differ", bad);
            std::string told;
            r.gpu.on_unknown = [&](const std::string& m) { told += m; };
            r.Inc(0x0FBC, {5, 1, 5, 5});
            r.Draw();
            CHECK(r.Submit(gap) && told.find("sample masks") != std::string::npos, "differing sample masks told: %s%s", gap.c_str(), told.c_str());
        }
        { // (c) SET_ANTI_ALIAS_ENABLE off: every sample follows the pixel's centre
            Rig r(&renderer);
            rig(r, true);
            r.Inc(0x1534, {0});
            r.Put(kTarget, before.data(), before.size() * 4);
            r.Draw();
            const bool ok = r.Submit(gap);
            if (!dev->caps().sample_locations) CHECK(ok, "4x target, multisampling off, on a device with fixed sample positions: %s", gap.c_str());
            else {
                CHECK(ok, "4x target, multisampling off: %s", gap.c_str());
                r.Get(kTarget, px.data(), px.size() * 4);
                int bad = 0, ties = 0;
                for (u32 Y = 0; Y < TH; ++Y)
                    for (u32 X = 0; X < TW; ++X) {
                        if ((X / 2) * 16 + 8 + 2 * ((Y / 2) * 16 + 8) == 64 * 16) { ++ties; continue; }
                        bad += px[Y * TW + X] != (inside(X, Y, true) ? kRed : before[Y * TW + X]);
                    }
                CHECK(bad == 0, "4x target, multisampling off: %d texels differ (%d on the edge not compared)", bad, ties);
            }
        }
        for (const u32 zfmt : {0x16u, 0x0Au}) { // (d) depth (and stencil), S8Z24 and ZF32: random guest contents survive the
            // way into the multisampled image and back; the draw writes depth 0.25 where it passes GREATER
            Rig r(&renderer);
            rig(r, true, 0.25f);
            r.Inc(0x0FE0, {u32(kDepth >> 32), u32(kDepth), zfmt, 0});
            r.Inc(0x1228, {TW, TH, 1});
            r.Inc(0x1538, {1});
            const BlockLinear zl{TW * 4, TH, 1, 0, 0};
            std::vector<u8> z0(zl.size()), z1(zl.size());
            for (u32 i = 0; i + 4 <= z0.size(); i += 4) {
                const u32 v = zfmt == 0x16 ? Pattern(i) : std::bit_cast<u32>((Pattern(i) >> 8) / 16777216.0f);
                std::memcpy(&z0[i], &v, 4);
            }
            r.Put(kDepth, z0.data(), z0.size());
            r.Inc(0x12CC, {1});
            r.Inc(0x12E8, {1});
            r.Inc(0x130C, {0x204});                                         // GREATER: 0.25 > stored
            if (zfmt == 0x16) { // stencil: replace with 0x81 where the draw passes
                r.Inc(0x1380, {1});
                r.Inc(0x1384, {0x1E00, 0x1E00, 0x1E01, 0x207});
                r.Inc(0x1394, {0x81, 0xFF, 0xFF});
            }
            r.Draw();
            CHECK(r.Submit(gap), "4x depth (format %x): %s", zfmt, gap.c_str());
            r.Get(kDepth, z1.data(), z1.size());
            int bad = 0, written = 0;
            for (u32 Y = 0; Y < TH; ++Y)
                for (u32 X = 0; X < TW; ++X) {
                    u32 a, b;
                    std::memcpy(&a, &z0[zl.Offset(X * 4, Y)], 4);
                    std::memcpy(&b, &z1[zl.Offset(X * 4, Y)], 4);
                    const float d = zfmt == 0x16 ? (a & 0xFFFFFF) / 16777215.0f : std::bit_cast<float>(a);
                    u32 want = a;
                    if (inside(X, Y, false) && 0.25f > d) { want = zfmt == 0x16 ? (0x81u << 24 | 0x400000u) : std::bit_cast<u32>(0.25f); ++written; }
                    if (zfmt == 0x16 && want != a) bad += (b >> 24) != 0x81 || std::abs(i32(b & 0xFFFFFF) - 0x400000) > 1; // 0.25 rounds to one of two
                    else bad += b != want;
                }
            CHECK(bad == 0 && written > 200, "4x depth (format %x): %d of 8192 texels differ (%d written)", zfmt, bad, written);
        }
        { // (e) a pixel program that writes its sample index (PIXLD MY_INDEX) / 4 as red, then a program that
          // fetches sample 2 of the result with TLD.MS (texture header MULTI_SAMPLE_COUNT 2X2)
            using namespace shader_programs;
            Header h;
            h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
            h.Set(576, 4, 0xF);
            shader_asm::Asm a;
            a.Emit(Top(0xefe8) | 0 | (u64{0xFF} << 8) | (u64{5} << 31) | (u64{7} << 16) | (u64{7} << 45)); // PIXLD.MY_INDEX r0
            a.Emit(Top(0x5c10) | 0 | (u64{0} << 8) | (u64{0} << 20) | (u64{7} << 16));                       // IADD r0 = r0 + r0
            a.Emit(Top(0x5cb8) | 0 | (u64{0} << 20) | (u64{2} << 8) | (u64{2} << 10) | (u64{7} << 16));      // I2F.F32.U32 r0
            a.Mov32i(4, std::bit_cast<u32>(0.125f));
            a.Emit(Top(0x5c68) | 0 | (u64{0} << 8) | (u64{4} << 20) | (u64{7} << 16));                       // FMUL r0 = r0 * 0.125
            a.Mov32i(1, 0); a.Mov32i(2, 0); a.Mov32i(3, std::bit_cast<u32>(1.0f));
            a.Exit();
            const auto ps = Bytes(h, a);
            Rig r(&renderer);
            rig(r, false);
            r.Put(kRegion + 0x400, ps.data(), ps.size());
            r.Put(kTarget, before.data(), before.size() * 4);
            r.Draw();
            CHECK(r.Submit(gap), "4x per-sample program: %s", gap.c_str());
            r.Get(kTarget, px.data(), px.size() * 4);
            int bad = 0;
            for (u32 Y = 0; Y < TH; ++Y)
                for (u32 X = 0; X < TW; ++X) { const u32 s = (X & 1) | (Y & 1) << 1; bad += std::abs(int(px[Y * TW + X] & 0xFF) - int(std::lround(s * 63.75f))) > 1; }
            CHECK(bad == 0, "PIXLD.MY_INDEX: %d of 8192 texels differ", bad);
            // the fetch: a pitch 4x texture of random texels; pixel (x, y) shows sample 2 of texture pixel (x, y)
            Header h2;
            h2.Set(0, 5, 2); h2.Set(5, 5, 3); h2.Set(10, 4, 5);
            h2.Set(192, 2, 2); h2.Set(194, 2, 2);
            h2.Set(576, 4, 0xF);
            shader_asm::Asm b;
            for (u32 c = 0; c < 2; ++c) {
                b.Emit(Ipa(c, 0x80 + 4 * c, 0));
                b.Emit(Top(0x5cb0) | c | (u64{c} << 20) | (u64{2} << 8) | (u64{2} << 10) | (u64{3} << 39) | (u64{7} << 16)); // F2I.U32.F32.TRUNC
            }
            b.Mov32i(4, 2);
            b.Emit((u64{0xdc38} << 48) | (u64{1} << 50) | (u64{3} << 36) | (u64{0xF} << 31) | (u64{1} << 29) | (u64{4} << 20) | (u64{0} << 8) | 0 | (u64{7} << 16)); // TLD.LZ.MS 2D
            b.Exit();
            const auto ps2 = Bytes(h2, b);
            Rig q(&renderer);
            const float coord[3][4] = {{0, 0, 0, 0}, {128, 0, 0, 0}, {0, 64, 0, 0}};
            auto tic = tic_tsc::BlockLinear(0x08, 2, kTexture, 64, 32, 1, 0);
            tic.Set(235, 232, 2);
            texture_rig(q, tic, tic_tsc::Sampler(1, 1, 1));
            q.Setup(coord, 0.0f);
            q.Put(kRegion + 0x400, ps2.data(), ps2.size());
            const BlockLinear tl{TW * 4, TH, 1, 0, 0};
            std::vector<u8> tex(tl.size());
            for (u32 Y = 0; Y < TH; ++Y)
                for (u32 X = 0; X < TW; ++X) std::memcpy(&tex[tl.Offset(X * 4, Y)], &before[Y * TW + X], 4);
            q.Put(kTexture, tex.data(), tex.size());
            q.Draw();
            CHECK(q.Submit(gap), "multisampled texture fetch: %s", gap.c_str());
            const auto got = read_px(q);
            bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) { u32 v; std::memcpy(&v, &got[(y * kW + x) * 4], 4); bad += v != before[(2 * y + 1) * TW + 2 * x]; }
            CHECK(bad == 0, "TLD.MS sample 2: %d of 2048 pixels differ", bad);
            // the same header with an ordinary sample: zeros, and told
            Rig n(&renderer);
            std::string told;
            n.gpu.on_unknown = [&](const std::string& s) { told += s; };
            texture_rig(n, tic, tic_tsc::Sampler(1, 1, 1));
            n.Draw();
            CHECK(n.Submit(gap) && told.find("read as zeros") != std::string::npos, "a multisampled texture sampled without .MS: %s", (gap + told).c_str());
        }
        { // (f) the draw of (a), then deko3d's resolve (dkCmdBufResolveImage: the 2D engine, centre origin, bilinear,
          // SRC_X0 = SRC_Y0 = (2 - 1) / 2, two texels a pixel): each pixel
          // is the average of its four samples, so an edge pixel's red is 255 * covered / 4
            Rig r(&renderer);
            rig(r, true);
            std::vector<u32> black(TW * TH, 0xFF000000u);
            r.Put(kTarget, black.data(), black.size() * 4);
            r.Draw();
            const u64 dst = kGpu + 0xE8000;
            r.ch.classes.insert(0x902D);
            r.IncSub(3, 0x000, {0x902D});
            r.IncSub(3, 0x200, {0xD5, 1, 0, 1, 0, 64 * 4, 64, 32, u32(dst >> 32), u32(dst)});
            r.IncSub(3, 0x230, {0xD5, 1, 0, 1});
            r.IncSub(3, 0x244, {TW * 4, TW, TH, u32(kTarget >> 32), u32(kTarget)});
            r.IncSub(3, 0x290, {0});
            r.IncSub(3, 0x2AC, {3});
            r.IncSub(3, 0x88C, {0x10});
            r.IncSub(3, 0x8B0, {0, 0, 64, 32, 0, 2, 0, 2, 0x80000000, 0, 0x80000000}); // DU_DX = DV_DY = 2, SRC_X0 = SRC_Y0 = 0.5
            r.IncSub(3, 0x8DC, {0});
            const bool ok = r.Submit(gap);
            CHECK(ok, "4x resolve through the 2D engine: %s", gap.c_str());
            std::vector<u32> out(64 * 32);
            r.Get(dst, out.data(), out.size() * 4);
            int bad = 0;
            for (u32 y = 0; y < 32; ++y)
                for (u32 x = 0; x < 64; ++x) {
                    int n = 0;
                    for (u32 s = 0; s < 4; ++s) n += inside(2 * x + (s & 1), 2 * y + (s >> 1), false);
                    bad += std::abs(int(out[y * 64 + x] & 0xFF) - n * 255 / 4) > 1;
                }
            CHECK(bad == 0, "4x resolve: %d of 2048 pixels differ", bad);
            CHECK(renderer.blits() > 0, "4x resolve: on the device");
        }
        { // (g) 16 samples: refused
            Rig r(&renderer);
            rig(r, false);
            r.Inc(0x15D0, {6});
            r.Draw();
            CHECK(!r.Submit(gap) && gap.find("SET_ANTI_ALIAS") != std::string::npos, "16 samples refused: %s", gap.c_str());
        }
        }
    }
    { // 12c: an integer texture (R32 UINT): the program is compiled again with an unsigned sampled type,
      // and the texel's bits reach an RU32_GU32_BU32_AU32 target unchanged: (texel, 0, 0, 1)
        Rig r(&renderer);
        texture_rig(r, tic_tsc::BlockLinear(0x0f, 4, kTexture, kW, kH, 1, 2), tic_tsc::Sampler(1, 1, 1));
        r.Target(0xC2, true, kW * 16);
        const BlockLinear tl{kW * 4, kH, 1, 2, 0};
        std::vector<u8> mem(tl.size());
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) { const u32 v = 0x80000000u + x * 1000 + y; std::memcpy(&mem[tl.Offset(x * 4, y)], &v, 4); }
        r.Put(kTexture, mem.data(), mem.size());
        r.Draw();
        CHECK(r.Submit(gap), "integer texture: %s", gap.c_str());
        std::vector<u32> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size() * 4);
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const u32* p = &px[(y * kW + x) * 4];
                if (p[0] != 0x80000000u + x * 1000 + y || p[1] != 0 || p[2] != 0 || p[3] != 1) ++bad;
            }
        CHECK(bad == 0, "integer texture: %d pixels differ", bad);
        // a sampler with linear filtering changes nothing: integers are not filtered
        Rig q(&renderer);
        texture_rig(q, tic_tsc::BlockLinear(0x0f, 4, kTexture, kW, kH, 1, 2), tic_tsc::Sampler(2, 2, 1));
        q.Target(0xC2, true, kW * 16);
        q.Draw();
        std::vector<u32> px2(kW * kH * 4);
        q.Put(kTexture, mem.data(), mem.size());
        CHECK(q.Submit(gap), "an integer texture with a linear sampler: %s", gap.c_str());
        q.Get(kTarget, px2.data(), px2.size() * 4);
        CHECK(px2 == px, "an integer texture with a linear sampler: the texels as they are");
    }
    { // 12d: stencil texturing. An S8Z24 texture (stencil in 31:24) whose header selects the stencil
      // (X source G, deko3d's DkDsSource_Stencil swizzle), sampled as an unsigned integer: the
      // RU32 target gets (stencil, 0, 0, 1); the depth bits do not leak in. The same header sampled
      // as a float texture: refused.
        auto tic = tic_tsc::BlockLinear(0x2b, 4, kTexture, kW, kH, 1, 2);
        tic.Set(21, 19, 3).Set(24, 22, 0).Set(27, 25, 0).Set(30, 28, 6);
        Rig r(&renderer);
        texture_rig(r, tic, tic_tsc::Sampler(1, 1, 1));
        r.Target(0xC2, true, kW * 16);
        const BlockLinear tl{kW * 4, kH, 1, 2, 0};
        std::vector<u8> mem(tl.size());
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) { const u32 v = (u32(x * 3 + y) & 0xFF) << 24 | 0xABCDEFu; std::memcpy(&mem[tl.Offset(x * 4, y)], &v, 4); }
        r.Put(kTexture, mem.data(), mem.size());
        r.Draw();
        CHECK(r.Submit(gap), "stencil texture: %s", gap.c_str());
        std::vector<u32> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size() * 4);
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const u32* p = &px[(y * kW + x) * 4];
                if (p[0] != (u32(x * 3 + y) & 0xFF) || p[1] != 0 || p[2] != 0 || p[3] != 1) ++bad;
            }
        CHECK(bad == 0, "stencil texture: %d pixels differ (pixel 5,1: %u)", bad, px[(1 * kW + 5) * 4]);
        auto ftic = tic_tsc::BlockLinear(0x2b, 2, kTexture, kW, kH, 1, 2); // UNORM data types: the shader samples floats
        ftic.Set(21, 19, 3).Set(24, 22, 0).Set(27, 25, 0).Set(30, 28, 7);
        Rig q(&renderer);
        texture_rig(q, ftic, tic_tsc::Sampler(1, 1, 1));
        q.Draw();
        std::string told;
        q.gpu.on_unknown = [&](const std::string& m) { told += m; };
        CHECK(q.Submit(gap) && told.find("stencil") != std::string::npos, "stencil texture sampled as float: zeros, and told %s%s", gap.c_str(), told.c_str());
    }
    for (const auto& [zfmt, components, source] : {std::array<u32, 3>{0x16, 0x2b, 3}, {0x14, 0x29, 2}, {0x19, 0x30, 3}}) { // 12e: the stencil of a target that was just drawn: from there, not through memory (Unreal Engine reads one in every picture)
        auto tic = tic_tsc::BlockLinear(components, 4, kTexture, kW, kH, 1, 0);
        tic.Set(21, 19, source).Set(24, 22, 0).Set(27, 25, 0).Set(30, 28, 6);
        Rig r(&renderer);
        texture_rig(r, tic, tic_tsc::Sampler(1, 1, 1));
        r.Depth(zfmt, kTexture);
        r.ClearValues(0, 0, 0, 0, 0.5f, 0x11);
        r.Inc(0x10F8, {0});
        r.Inc(0x19D0, {0x3});
        r.ClearValues(0, 0, 0, 0, 0.5f, 0x5A);
        r.Inc(0x0D6C, {(50u << 16) | 10u, (30u << 16) | 2u});
        r.Inc(0x10F8, {0x10});
        r.Inc(0x19D0, {0x2}); // 0x5A inside the rectangle
        r.Inc(0x1538, {0});
        r.Target(0xC2, true, kW * 16);
        const auto before = renderer.surface_cache().stats();
        r.Draw();
        CHECK(r.Submit(gap), "the stencil of a target: %s", gap.c_str());
        const auto after = renderer.surface_cache().stats();
        CHECK(after.copies == before.copies + 1, "the stencil of a target (%x) stays on the device: %d copies", zfmt, int(after.copies - before.copies));
        std::vector<u32> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size() * 4);
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) bad += px[(y * kW + x) * 4] != (x >= 10 && x < 50 && y >= 2 && y < 30 ? 0x5Au : 0x11u);
        CHECK(bad == 0, "the stencil of a target (%x): %d pixels differ (%x)", zfmt, bad, px[(10 * kW + 20) * 4]);
    }
    for (int k = 0; k < 2; ++k) { // 11b: a viewport without a width, or without a height, covers nothing
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        r.Inc(0x0A00, {Fb(k ? kW / 2.0f : 0.0f), Fb(k ? 0.0f : kH / 2.0f)});
        r.Draw();
        CHECK(r.Submit(gap), "an empty viewport: %s", gap.c_str());
        const auto px = read_px(r);
        CHECK(std::all_of(px.begin(), px.end(), [](u8 v) { return v == 0; }), "an empty viewport covers nothing");
    }
    { // 12: what may be bound where the program samples a 2D texture: a cube map or an array give their first
      // layer; what it cannot read, or nothing, gives zeros and is told once. The first layer is (10, 20, 30, 255).
        std::vector<u32> texels(16 * 1024, 0xFF808080u);
        for (u32 i = 0; i < 256; ++i) texels[i] = 0xFF1E140Au;
        const struct { const char* what; tic_tsc::Words tic; bool there; const char* told; } cases[] = {
            {"a cube map", tic_tsc::BlockLinear(0x08, 2, kTexture, 16, 16, 3), true, ""},
            {"a cube map array", tic_tsc::BlockLinear(0x08, 2, kTexture, 16, 16, 8, 0, 0, 2), true, ""},
            {"a 2D array", tic_tsc::BlockLinear(0x08, 2, kTexture, 16, 16, 5, 0, 0, 3), true, ""},
            {"a 3D texture", tic_tsc::BlockLinear(0x08, 2, kTexture, 16, 16, 2), false, "of type 2"},
            {"nothing", {}, false, "no address"},
            {"an address that is not mapped", tic_tsc::BlockLinear(0x08, 2, 0x7000000000, 16, 16, 1), false, "unmapped address"},
        };
        for (const auto& c : cases) {
            Rig r(&renderer);
            std::vector<std::string> told;
            r.gpu.on_unknown = [&](const std::string& s) { told.push_back(s); };
            texture_rig(r, c.tic, tic_tsc::Sampler(1, 1, 1));
            r.Put(kTexture, texels.data(), texels.size() * 4);
            r.Draw();
            r.Draw();
            CHECK(r.Submit(gap), "%s for a 2D sampler: %s", c.what, gap.c_str());
            CHECK(c.there ? told.empty() : told.size() == 1 && told[0].find(c.told) != std::string::npos, "%s: told %zu times: %s", c.what, told.size(), told.empty() ? "" : told[0].c_str());
            const auto px = read_px(r);
            const u8 want[2][4] = {{0, 0, 0, 0}, {10, 20, 30, 255}};
            int bad = 0;
            for (u32 i = 0; i < kW * kH; ++i) bad += std::memcmp(&px[i * 4], want[c.there], 4) != 0;
            CHECK(bad == 0, "%s for a 2D sampler: %d pixels differ (%u %u %u %u)", c.what, bad, px[0], px[1], px[2], px[3]);
        }
        Rig r(&renderer); // a header past the pool's end, as a handle that was never set may name
        texture_rig(r, {}, tic_tsc::Sampler(1, 1, 1));
        const u32 beyond = 0xFFFFFu;
        r.Put(kCbuf + 0x200 + 3 * 4, &beyond, 4);
        r.Draw();
        CHECK(r.Submit(gap), "a handle past the pool: %s", gap.c_str());
        // the constant buffer with the handles is not mapped: every one is zero
        Rig u(&renderer);
        std::string told;
        u.gpu.on_unknown = [&](const std::string& s) { told += s; };
        texture_rig(u, {}, tic_tsc::Sampler(1, 1, 1));
        u.Inc(0x2380, {0x100, 0x70, 0});
        u.Inc(0x2410 + 4 * 32, {1u | (2u << 4)});
        u.Draw();
        CHECK(u.Submit(gap) && !told.empty(), "constants that are not mapped: %s", (gap + told).c_str());
    }
    { // 13: samplers and headers beyond the ordinary. Pixel (x, y) samples (u0 + (u1 - u0) (x + 0.5) / kW, the same for v).
        const auto& caps = dev->caps();
        std::vector<u8> px(kW * kH * 4);
        auto draw = [&](Rig& r, const std::vector<u8>& texels, const tic_tsc::Words& tic, const tic_tsc::Words& tsc, float u0, float u1, float v0, float v1) {
            texture_rig(r, tic, tsc);
            r.Put(kTexture, texels.data(), texels.size());
            float v[3][8];
            r.Get(kVerts, v, sizeof v);
            const float at[3][2] = {{u0, v0}, {u0 + 2 * (u1 - u0), v0}, {u0, v0 + 2 * (v1 - v0)}};
            for (int i = 0; i < 3; ++i) { v[i][4] = at[i][0]; v[i][5] = at[i][1]; }
            r.Put(kVerts, v, sizeof v);
            r.Draw();
            if (!r.Submit(gap)) return false;
            r.Get(kTarget, px.data(), px.size());
            return true;
        };
        auto differ = [&](auto expected, int tolerance = 0) { // pixels that differ from expected(x, y)
            int bad = 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    const std::array<u8, 4> e = expected(x, y);
                    for (int k = 0; k < 4; ++k) if (std::abs(int(px[(y * kW + x) * 4 + k]) - int(e[k])) > tolerance) { ++bad; break; }
                }
            return bad;
        };
        std::vector<u8> plain(kW * 4 * kH);
        for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) std::memcpy(&plain[(y * kW + x) * 4], texel0(x, y).data(), 4);
        const auto pitch = tic_tsc::Pitch(0x08, 2, kTexture, kW, kH, kW * 4);
        { // coordinates in texels, by the header and by the sampler
            for (int by_sampler = 0; by_sampler < 2; ++by_sampler) {
                auto tic = pitch;
                auto tsc = tic_tsc::Sampler(1, 1, 1);
                if (by_sampler) tsc.Set(57, 57, 1); else tic.Set(191, 191, 0);
                Rig r(&renderer);
                const bool ok = draw(r, plain, tic, tsc, 0, kW, 0, kH);
                CHECK(ok && differ(texel0) == 0, "coordinates in texels (%s): %d pixels differ %s", by_sampler ? "sampler" : "header", ok ? differ(texel0) : -1, gap.c_str());
            }
        }
        { // OpenGL's clamp without filtering is clamp to edge; u from -0.5 to 1.5
            Rig r(&renderer);
            const bool ok = draw(r, plain, pitch, tic_tsc::Sampler(1, 1, 1, 4), -0.5f, 1.5f, 0, 1);
            auto want = [&](u32 x, u32 y) { return texel0(static_cast<u32>(std::clamp(static_cast<int>(2 * x + 1) - 32, 0, 63)), y); };
            CHECK(ok && differ(want) == 0, "OpenGL clamp: %d pixels differ %s", ok ? differ(want) : -1, gap.c_str());
        }
        { // a border colour of its own; u from 1 to 2
            auto tsc = tic_tsc::Sampler(1, 1, 1, 3);
            const float border[4] = {0.2f, 0.4f, 0.6f, 0.8f};
            for (u32 k = 0; k < 4; ++k) tsc.w[4 + k] = Fb(border[k]);
            Rig r(&renderer);
            const bool ok = draw(r, plain, pitch, tsc, 1, 2, 0, 1);
            auto want = [](u32, u32) { return std::array<u8, 4>{51, 102, 153, 204}; };
            if (caps.custom_border_color) CHECK(ok && differ(want) == 0, "a custom border colour: %d pixels differ %s", ok ? differ(want) : -1, gap.c_str());
            else CHECK(ok, "a custom border colour: %s", gap.c_str());
        }
        { // the user's least anisotropy: only for textures with mipmaps that are filtered throughout
            vk::Capabilities more = caps;
            more.sampler_anisotropy = true;
            more.least_anisotropy = 8;
            const auto got = [&](u32 filter, u32 mip, u32 asked) {
                auto tsc = tic_tsc::Sampler(filter == 3 ? 2 : filter, filter, mip);
                tsc.Set(22, 20, asked);
                vk::TexturePlan tex;
                vk::SamplerPlan plan;
                std::vector<std::string> left_out;
                if (const std::string e = vk::PlanSampler(tsc.w, tex, more, plan, left_out); !e.empty()) return -1.0f;
                return plan.info.anisotropyEnable ? plan.info.maxAnisotropy : 0.0f;
            };
            CHECK(got(2, 3, 0) == 8 && got(3, 3, 1) == 8 && got(3, 3, 7) == 16, "at least 8: %g %g %g", got(2, 3, 0), got(3, 3, 1), got(3, 3, 7));
            CHECK(got(1, 3, 0) == 0 && got(2, 1, 0) == 0, "not without filtering or mipmaps: %g %g", got(1, 3, 0), got(2, 1, 0));
            more.least_anisotropy = 0;
            CHECK(got(2, 3, 0) == 0 && got(3, 3, 1) == 2, "as the game asks");
        }
        for (u32 reduction : {1u, 2u}) { // the minimum and maximum of the texels a linear filter touches: two columns, 10 and 200
            std::vector<u8> two(64, 0); // (pitch 32)
            two[0] = 10; two[1] = 200;
            auto tic = tic_tsc::Pitch(0x1d, 2, kTexture, 2, 1, 32); // (one component: the formats every device with this feature has it for)
            tic.Set(24, 22, 2).Set(27, 25, 2).Set(30, 28, 2);
            auto tsc = tic_tsc::Sampler(2, 2, 1);
            tsc.Set(43, 42, reduction);
            Rig r(&renderer);
            const bool ok = draw(r, two, tic, tsc, 0.4f, 0.6f, 0, 1); // (always between the two)
            const u8 v = reduction == 1 ? 10 : 200;
            auto want = [&](u32, u32) { return std::array<u8, 4>{v, v, v, v}; };
            if (caps.filter_minmax) CHECK(ok && differ(want) == 0, "sampler reduction %u: %d pixels differ (%d) %s", reduction, ok ? differ(want) : -1, px[0], gap.c_str());
            else CHECK(ok, "sampler reduction on a device without: %s", gap.c_str());
        }
        { // the header's level bias and lower clamp: one level further, in the texture with two levels
            std::vector<u8> mem(8192 + 2048, 0xEE);
            const BlockLinear lv0{kW * 4, kH, 1, 2, 0}, lv1{kW * 2, kH / 2, 1, 1, 0};
            for (u32 y = 0; y < kH; ++y) for (u32 x = 0; x < kW; ++x) std::memcpy(&mem[lv0.Offset(x * 4, y)], texel0(x, y).data(), 4);
            for (u32 y = 0; y < kH / 2; ++y) for (u32 x = 0; x < kW / 2; ++x) std::memcpy(&mem[8192 + lv1.Offset(x * 4, y)], texel1(x, y).data(), 4);
            auto half = [&](u32 x, u32 y) { return texel1(x / 2, y / 2); };
            for (int clamp = 0; clamp < 2; ++clamp) {
                auto tic = bl_tic;
                if (clamp) tic.Set(247, 236, 256); else tic.Set(210, 198, 256);
                Rig r(&renderer);
                const bool ok = draw(r, mem, tic, tic_tsc::Sampler(1, 1, 2), 0, 1, 0, 1);
                CHECK(ok && differ(half) == 0, "the texture header's level %s: %d pixels differ %s", clamp ? "clamp" : "bias", ok ? differ(half) : -1, gap.c_str());
            }
        }
        { // the 16-bit formats with 4 and 5 bits to a component: 0xA5C3
            const u32 v = 0xA5C3;
            struct { u32 components; u32 r, g, b, a, max_a, max; const char* name; } f[3] = {
                {0x12, v & 15, v >> 4 & 15, v >> 8 & 15, v >> 12, 15, 15, "A4B4G4R4"},
                {0x13, v & 1, v >> 1 & 31, v >> 6 & 31, v >> 11, 31, 31, "A5B5G5R1"},
                {0x14, v & 31, v >> 5 & 31, v >> 10 & 31, v >> 15, 1, 31, "A1B5G5R5"}};
            for (const auto& c : f) {
                std::vector<u8> t(64);
                for (u32 i = 0; i < 32; ++i) { t[2 * i] = v & 0xFF; t[2 * i + 1] = v >> 8; }
                Rig r(&renderer);
                const bool ok = draw(r, t, tic_tsc::Pitch(c.components, 2, kTexture, 16, 2, 32), tic_tsc::Sampler(1, 1, 1), 0, 1, 0, 1);
                auto to8 = [](u32 x, u32 m) { return static_cast<u8>(std::lround(x * 255.0 / m)); };
                const u32 max_r = c.components == 0x13 ? 1 : c.max;
                auto want = [&](u32, u32) { return std::array<u8, 4>{to8(c.r, max_r), to8(c.g, c.max), to8(c.b, c.max), to8(c.a, c.max_a)}; };
                CHECK(ok && differ(want, 1) == 0, "%s: %d pixels differ (%d %d %d %d) %s", c.name, ok ? differ(want, 1) : -1, px[0], px[1], px[2], px[3], gap.c_str());
            }
            Rig r(&renderer); // and with 4 bits to each of two: 0xA5
            const bool ok = draw(r, std::vector<u8>(32, 0xA5), tic_tsc::Pitch(0x1e, 2, kTexture, 16, 2, 32), tic_tsc::Sampler(1, 1, 1), 0, 1, 0, 1);
            CHECK(ok ? px[0] == 5 * 17 && px[1] == 10 * 17 : gap.find("G4R4") != std::string::npos, "G4R4: %d %d %s", px[0], px[1], gap.c_str());
        }
    }
    // Slices of a 3D colour target, each drawn by an instance whose geometry program names it (as engines fill the table
    // of colours that their last pass looks up), then the 3D texture read by the next draw: straight, and between two slices.
    if (dev->caps().geometry) {
        using namespace shader_programs;
        constexpr u32 kDepth3 = 4, kSide = 16;
        constexpr u64 kVolume = kGpu + 0xE4000;
        for (const u32 way : {0u, 1u, 2u, 3u, 4u, 5u}) { // 2, 3: a program that only names the slice and lets its triangle through (how games made with Unreal Engine do it); 4, 5: the index of a vertex bounded by the number of them
            const bool deep_blocks = way & 1, through = way & 2, bounded = way & 4;
            Header vh;
            vh.Set(0, 5, 1); vh.Set(5, 5, 3); vh.Set(10, 4, 1);
            vh.Set(192, 4, 0xF); vh.Set(336 + 14, 1, 1); vh.Set(428, 4, 0xF); vh.Set(432, 4, 1); vh.Set(436, 4, 1);
            shader_asm::Asm va;
            va.Emit(Ald(0, 0x80, 4));
            va.Emit(Ald(5, 0x2F8, 1));
            va.Emit(0x5cb8000000000000ull | kPT | (5ull << 20) | (2ull << 10) | (2ull << 8) | 4); // I2F r4 = the instance
            va.Emit(Top(0x3848) | 0ull | 6 | (u64{4} << 8) | kPT);                               // (a copy: r6 = r4)
            va.Emit(Ast(0, 0x70, 4));
            va.Emit(Ast(4, 0x80, 1));
            va.Emit(Ast(5, 0x90, 1));
            va.Exit();
            Header gh;
            gh.Set(0, 5, 1); gh.Set(5, 5, 3); gh.Set(10, 4, 4);
            gh.Set(120, 4, 7); gh.Set(128, 12, 3);
            if (through) gh.Set(24, 1, 1);
            gh.Set(192, 4, 1); gh.Set(196, 4, 1); gh.Set(184, 8, 0xF0); gh.Set(424 + 1, 1, 1); gh.Set(428, 4, 0xF); gh.Set(432, 4, 1);
            shader_asm::Asm ga;
            ga.Mov32i(0, 0);
            if (through) {
                ga.Mov32i(1, 0);
                ga.Emit(AldV(3, 0x90, 1, 1));
                ga.Emit(Ast(3, 0x64, 1));
            }
            if (bounded) {
                ga.Emit(Top(0xf0c8) | 9 | (u64{0x1D} << 20) | kPT);                                       // S2R r9 = invocation info
                ga.Emit(Top(0x3828) | 9 | (u64{9} << 8) | (u64{16} << 20) | kPT);                         // SHR.U32 r9 = r9 >> 16
                ga.Emit(Top(0x3810) | 9 | (u64{9} << 8) | (u64{0x7FFFF} << 20) | (u64{1} << 56) | kPT);   // IADD r9 = r9 - 1
            }
            for (u32 k = 0; k < 3 && !through; ++k) {
                ga.Mov32i(1, k);
                if (bounded) ga.Emit(Top(0x5c21) | 1 | (u64{1} << 8) | (u64{9} << 20) | (u64{7} << 39) | kPT); // IMNMX.S32 r1 = min(r1, r9)
                ga.Emit(Top(0xefd0) | 1 | (u64{1} << 8) | kPT);
                ga.Emit(AldV(4, 0x70, 4, 1));
                ga.Emit(AldV(2, 0x80, 1, 1));
                ga.Emit(AldV(3, 0x90, 1, 1));
                ga.Emit(Ast(4, 0x70, 4) );
                ga.Emit(Ast(2, 0x80, 1));
                ga.Emit(Ast(3, 0x64, 1));
                ga.Emit(Top(0xf6e0) | 0 | (u64{0} << 8) | (u64{1} << 39) | kPT);
            }
            if (!through) ga.Emit(Top(0xf6e0) | 0 | (u64{0} << 8) | (u64{2} << 39) | kPT);
            ga.Exit();
            Header ph;
            ph.Set(0, 5, 2); ph.Set(5, 5, 3); ph.Set(10, 4, 5); ph.Set(192, 2, 2); ph.Set(576, 4, 0xF);
            shader_asm::Asm pa;
            pa.Emit(Ipa(0, 0x80, 0));
            pa.Emit(0x1e00000000000000ull | kPT | (u64{0x3E800000u} << 20) | (0ull << 8) | 0); // a quarter of it
            pa.Mov32i(1, 0); pa.Mov32i(2, 0x3F800000u); pa.Mov32i(3, 0x3F800000u);
            pa.Exit();
            const auto vs = Bytes(vh, va), gs = Bytes(gh, ga), ps = Bytes(ph, pa);
            Rig r(&renderer);
            r.Setup(colours, 1.0f);
            r.Put(kRegion, vs.data(), vs.size());
            r.Put(kRegion + 0x400, ps.data(), ps.size());
            r.Put(kRegion + 0x800, gs.data(), gs.size());
            r.Inc(0x2000 + 4 * 64, {1u | (4u << 4)}); r.Inc(0x2004 + 4 * 64, {0x800});
            r.Inc(0x121C, {1});
            const u32 depth_log2 = deep_blocks ? 2 : 0;
            r.Inc(0x0800, {u32(kVolume >> 32), u32(kVolume), kSide, kSide, 0xD5, (1u << 4) | (depth_log2 << 8) | (1u << 16), kDepth3, 0, 0});
            r.Inc(0x0A00, {Fb(kSide / 2.0f), Fb(kSide / 2.0f), Fb(1.0f), Fb(kSide / 2.0f), Fb(kSide / 2.0f), Fb(0.0f)});
            r.Inc(0x0FF4, {kSide << 16, kSide << 16});
            r.Inc(0x15CC, {1u << 16}); // SET_RT_LAYER: the program chooses
            for (u32 k = 0; k < kDepth3; ++k) { r.Inc(0x1618, {5u | (k ? 1u << 26 : 0u)}); r.Inc(0xD74, {0}); r.Inc(0xD78, {4}); r.Inc(0x1614, {0}); }
            CHECK(r.Submit(gap), "slices of a 3D target: %s", gap.c_str());
            const BlockLinear bl{kSide * 4, kSide, kDepth3, 1, depth_log2};
            std::vector<u8> mem(bl.size());
            r.Get(kVolume, mem.data(), mem.size());
            int bad = 0;
            for (u32 z = 0; z < kDepth3; ++z)
                for (u32 y = 0; y < kSide; ++y)
                    for (u32 x = 0; x < kSide; ++x) {
                        const u8* p = &mem[bl.Offset(x * 4, y, z)];
                        bad += std::abs(p[0] - static_cast<int>(z * 63.75f + 0.5f)) > 1 || p[1] != 0 || p[2] != 255 || p[3] != 255;
                    }
            CHECK(bad == 0, "slices of a 3D target (blocks %u deep%s): %d texels differ", 1u << depth_log2, through ? ", triangles let through" : bounded ? ", vertices bounded" : "", bad);
        }
    }
    // SET_FILL_VIA_TRIANGLE: a triangle with half the target's corners fills all of the rectangle around it, for either
    // way of turning, its colours continued beyond its edge; one that turns away is culled; a flat input is the
    // provoking vertex's everywhere.
    if (!dev->caps().geometry) std::printf("rectangles from triangles: the device has no geometry shaders\n");
    else for (u32 test = 0; test < 6; ++test) {
        const bool other_way = test & 1, flat = test >= 4;
        Rig r(&renderer);
        const float c[3][4] = {{0.25f, 0.5f, 0.0f, 1}, {0.75f, 0.5f, 0.0f, 1}, {0.25f, 0.5f, 0.5f, 1}};
        r.Setup(c, 1.0f);
        float v[3][8];
        const float xy[3][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {-0.5f, 0.5f}};
        for (u32 k = 0; k < 3; ++k) {
            const u32 from = other_way && k ? 3 - k : k;
            const float w = test == 2 || test == 3 ? 2.0f : 1.0f; // (the pixel program reads its inputs divided by w)
            v[k][0] = xy[from][0] * w; v[k][1] = xy[from][1] * w; v[k][2] = 0.5f * w; v[k][3] = w;
            for (u32 q = 0; q < 4; ++q) v[k][4 + q] = c[from][q];
        }
        r.Put(kVerts, v, sizeof v);
        if (flat) { const auto ps = shader_programs::PixelFlat(); r.Put(kRegion + 0x400, ps.data(), ps.size()); }
        r.Inc(0x113C, {2});
        if (flat) r.Inc(0x1684, {1}); // SET_PROVOKING_VERTEX: the last
        r.Inc(0x1918, {u32(test == 2 || test == 3), 0x901, 0x405}); // cull what turns clockwise
        r.Target(0xD5, true, kW * 4);
        r.Put(kTarget, std::vector<u8>(kW * kH * 4, 0).data(), kW * kH * 4);
        renderer.notices.clear();
        r.Draw();
        CHECK(r.Submit(gap) && renderer.notices.empty(), "a rectangle from a triangle: %s", gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        const u32 last = other_way ? 1 : 2; // (the third vertex sent)
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                const bool in = x >= kW / 4 && x < 3 * kW / 4 && y >= kH / 4 && y < 3 * kH / 4 && test != 2; // (down is +y: the first way turns clockwise)
                const float b1 = (x + 0.5f - kW / 4.0f) / (kW / 2.0f), b2 = (y + 0.5f - kH / 4.0f) / (kH / 2.0f);
                for (int q = 0; q < 4; ++q) {
                    float e = !in ? 0 : flat ? c[last][q] : q == 3 ? 1 : (1 - b1 - b2) * c[0][q] + b1 * c[1][q] + b2 * c[2][q];
                    if (test == 3 && q < 3) e /= 2;
                    if (std::abs(px[(y * kW + x) * 4 + q] - e * 255.0f) > 1.5f) { ++bad; break; }
                }
            }
        CHECK(bad == 0, "a rectangle from a triangle, test %u: %d pixels differ", test, bad);
    }
    // A target of alpha only (A8): its byte is the pixel's alpha, blended as alpha and not as colour, cleared to the
    // clear value's alpha, written when the mask has alpha.
    for (u32 test = 0; test < 4; ++test) {
        Rig r(&renderer);
        r.Setup(colours, 0.5f);
        r.Target(0xF7, true, kW);
        r.Put(kTarget, std::vector<u8>(kW * kH, 0x11).data(), kW * kH);
        r.ClearValues(1.0f, 1.0f, 1.0f, 0.25f, 1.0f, 0);
        r.Inc(0x19D0, {test == 3 ? 0x1Cu : 0x3Cu}); // CLEAR_SURFACE: red, green and blue; or all four
        if (test == 1) { // colour would be added as it is; alpha: source x (1 - what is there) + what is there x its own alpha
            r.Inc(0x1360, {1});
            r.Inc(0x133C, {1, 0x8006, 0x4001, 0x4001, 0x8006, 0x4305});
            r.Inc(0x1358, {0x4304});
        }
        if (test == 2) r.Inc(0x1A00, {0x0111});
        if (test != 3) r.Draw();
        CHECK(r.Submit(gap), "a target of alpha only: %s", gap.c_str());
        std::vector<u8> px(kW * kH);
        r.Get(kTarget, px.data(), px.size());
        const float want = test == 0 ? 127.5f : test == 1 ? 255 * (0.5f * 0.75f + 0.25f * 0.25f) : test == 2 ? 63.75f : 0x11;
        int bad = 0;
        for (u8 p : px) bad += std::abs(p - want) > 1.5f;
        CHECK(bad == 0, "a target of alpha only, test %u: %d pixels differ (%u, not %.1f)", test, bad, px[0], want);
    }
    // OpenGL's fixed attributes: colours, fog and texture coordinates between the programs; colours flat when
    // SET_SHADE_MODE says so.
    for (u32 mode : {0x1D01u, 0x1D00u, 1u}) {
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        const auto vs = shader_programs::VertexFixed(), ps = shader_programs::PixelFixed();
        r.Put(kRegion, vs.data(), vs.size());
        r.Put(kRegion + 0x400, ps.data(), ps.size());
        r.Inc(0x12D4, {mode});
        r.Target(0xD5, true, kW * 4);
        r.Draw();
        CHECK(r.Submit(gap), "a draw with fixed attributes: %s", gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                float e[3];
                Expected(colours, x, y, e);
                const float want[4] = {mode == 0x1D01 ? e[0] : colours[0][0], mode == 0x1D01 ? e[1] : colours[0][1], e[2], e[0]};
                for (int c = 0; c < 4; ++c) if (std::abs(px[(y * kW + x) * 4 + c] - want[c] * 255.0f) > 1.5f) { ++bad; break; }
            }
        CHECK(bad == 0, "fixed attributes, shade mode %x: %d pixels differ", mode, bad);
    }
    // Tessellation: the triangle cut into smaller ones, which together give the triangle's own picture; the control
    // program's stores name no vertex. Two of the three spacings change the cut and not the picture.
    if (!dev->caps().tessellation) std::printf("tessellation: the device has none\n");
    else for (u32 way = 0; way < 4; ++way) { // (3: without a control program, the levels from the registers)
        const u32 spacing = way % 3;
        Rig r(&renderer);
        r.Setup(colours, 1.0f);
        const auto control = shader_programs::TessControl(), evaluation = shader_programs::TessEvaluation();
        r.Put(kRegion + 0x800, control.data(), control.size());
        r.Put(kRegion + 0x1000, evaluation.data(), evaluation.size());
        if (way < 3) { r.Inc(0x2000 + 2 * 64, {1u | (2u << 4)}); r.Inc(0x2004 + 2 * 64, {0x800}); }
        else r.Inc(0x0324, {Fb(2), Fb(3), Fb(5), 0, Fb(4), 0});
        r.Inc(0x2000 + 3 * 64, {1u | (3u << 4)}); r.Inc(0x2004 + 3 * 64, {0x1000});
        r.Inc(0x0320, {1u | (spacing << 4) | (2u << 8)});   // triangles
        r.Inc(0x0DCC, {3});                                 // patches of three vertices
        r.Target(0xD5, true, kW * 4);
        r.Put(kTarget, std::vector<u8>(kW * kH * 4, 0).data(), kW * kH * 4);
        r.Inc(0x1618, {spacing ? 14u : 4u}); r.Inc(0xD74, {0}); r.Inc(0xD78, {3}); r.Inc(0x1614, {0}); // (patches too when it says triangles)
        CHECK(r.Submit(gap), "tessellated draw %u: %s", way, gap.c_str());
        std::vector<u8> px(kW * kH * 4);
        r.Get(kTarget, px.data(), px.size());
        int bad = 0;
        for (u32 y = 0; y < kH; ++y)
            for (u32 x = 0; x < kW; ++x) {
                float e[3];
                Expected(colours, x, y, e);
                const u8* p = &px[(y * kW + x) * 4];
                for (int c = 0; c < 3; ++c) if (std::abs(p[c] - e[c] * 255.0f) > 2.0f) { ++bad; break; }
                if (p[3] != 255) ++bad;
            }
        CHECK(bad == 0, "tessellation, way %u: %d pixels differ", way, bad);
    }
    // Pipelines made by other threads: a piece of the scene is not there or there in full, never something else; a draw
    // that may be the only one waits, also for a pipeline that is being made.
    for (u32 way = 0; way < 5; ++way) {
        vk::VulkanRenderer own(*dev);
        own.pipeline_cache().background = true;
        Rig r(&own);
        r.Setup(colours, way * 0.25f);
        r.Target(0xD5, true, kW * 4);
        r.Depth(0x0A, kDepth);
        r.Inc(0x12CC, {way == 2 || way == 4 ? 0u : 1u});
        r.Inc(0x130C, {0x207}); // always
        const std::vector<u8> before(kW * kH * 4, 0x5A);
        r.Put(kTarget, before.data(), before.size());
        const auto draw = [&](u32 vertices) { r.Inc(0x1618, {4}); r.Inc(0xD74, {0}); r.Inc(0xD78, {vertices}); r.Inc(0x1614, {0}); CHECK(r.Submit(gap) , "a draw with pipelines made in the background: %s", gap.c_str()); };
        const auto picture = [&] { // 0 untouched, 1 drawn, 2 neither
            std::vector<u8> px(before.size());
            r.Get(kTarget, px.data(), px.size());
            if (px == before) return 0;
            for (u32 y = 0; y < kH; ++y)
                for (u32 x = 0; x < kW; ++x) {
                    float e[3];
                    Expected(colours, x, y, e);
                    for (int k = 0; k < 3; ++k) if (std::fabs(px[(y * kW + x) * 4 + k] - e[k] * 255.0f) > 1.01f) return 2;
                }
            return 1;
        };
        if (way == 0) { // the same piece in every picture: there after a while
            u32 pictures = 0;
            int seen = 0;
            for (; pictures < 5000 && !seen; ++pictures) {
                const u64 out = own.left_out();
                draw(9); // (the last six vertices are nowhere)
                seen = picture();
                CHECK(seen == (own.left_out() == out ? 1 : 0), "picture %u: %d", pictures, seen);
                if (!seen) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            CHECK(seen == 1 && own.pipelines() == 1 && !own.pipeline_cache().waiting(), "the scene is complete after %u pictures", pictures);
            std::printf("a pipeline made in the background: there with picture %u\n", pictures);
        } else if (way >= 3) { // the programs by other threads as well; 4: no depth test, and no more patience
            const auto programs = r.gpu.shader_cache = own.NewShaderCache();
            programs->background = true;
            programs->patience.most = own.pipeline_cache().patience.most = std::chrono::nanoseconds(0);
            u32 pictures = 0;
            int seen = 0;
            for (; pictures < 5000 && !seen; ++pictures) {
                const u64 out = own.left_out() + programs->left_out;
                draw(9);
                seen = picture();
                CHECK(seen == (own.left_out() + programs->left_out == out ? 1 : 0), "programs in the background, picture %u: %d", pictures, seen);
                if (!seen) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            CHECK(seen == 1 && (way == 3 || programs->left_out), "programs in the background: complete after %u pictures", pictures);
            const auto fresh = r.gpu.shader_cache = own.NewShaderCache(); // what cannot wait compiles for itself, also what others have begun
            fresh->background = true;
            fresh->patience.most = std::chrono::nanoseconds(0);
            r.Put(kTarget, before.data(), before.size());
            draw(9);
            const u64 out = own.left_out() + fresh->left_out;
            r.Put(kTarget, before.data(), before.size());
            draw(3);
            CHECK(picture() == 1 && own.left_out() + fresh->left_out == out, "programs in the background: a draw that cannot wait");
        } else { // 1: a small draw right after a piece that was left out, with the same pipeline; 2: no depth test
            own.pipeline_cache().patience.most = std::chrono::seconds(60);
            if (way == 1) draw(9);
            const u64 out = own.left_out();
            draw(way == 1 ? 3 : 9);
            CHECK(picture() == 1 && own.left_out() == out, "a draw that cannot wait is drawn (%u)", way);
        }
    }
    { // a draw that cannot wait, its pipeline not there in no time: one without optimisation draws it, until the good one takes its place
        vk::VulkanRenderer own(*dev);
        own.pipeline_cache().background = true;
        own.pipeline_cache().moment_ms = 0;
        Rig r(&own);
        r.Setup(colours, 1.0f);
        r.Target(0xD5, true, kW * 4);
        std::vector<u8> first(kW * kH * 4), px(first);
        for (u32 n = 0; n < 200 || (own.pipeline_cache().replaced() < own.pipeline_cache().quick() && n < 20000); ++n) {
            r.Put(kTarget, std::vector<u8>(px.size(), 0x5A).data(), px.size());
            r.Draw();
            CHECK(r.Submit(gap), "a pipeline made quickly first: %s", gap.c_str());
            r.Get(kTarget, px.data(), px.size());
            if (!n) { first = px; int bad = 0; float e[3]; for (u32 x = 0; x < kW; ++x) { Expected(colours, x, 5, e); bad += std::fabs(px[(5 * kW + x) * 4] - e[0] * 255.0f) > 1.01f; } CHECK(!bad, "a pipeline made quickly first: %d pixels", bad); }
            CHECK(px == first, "a pipeline made quickly first: picture %u is another one", n);
        }
        CHECK(own.pipeline_cache().quick() <= 1 && own.pipeline_cache().replaced() == own.pipeline_cache().quick() && own.pipelines() == 1, "a pipeline made quickly first: %zu, replaced %zu", own.pipeline_cache().quick(), own.pipeline_cache().replaced());
    }
    if (g_shaders) {
        const size_t made = renderer.pipeline_cache().made_in_draws();
        if (g_prebuilt) CHECK(made <= 2, "%zu pipelines were made at a draw though all were known", made); // (a test with a shader cache of its own)
        else CHECK(made > 100 && disk.pipelines()->size() + 2 >= made, "%zu pipelines made, %zu noted", made, disk.pipelines()->size());
        CHECK(disk.Save().empty(), "the cache is written");
    }
    if (dev->caps().host_import && dev->caps().direct_images && vk::Tiler::On()) { // a buffer in the card's memory over game memory with a hole: there and back on the card
        for (const bool gone : {false, true}) { // the hole: nothing mapped for the card, or mapped, but the game gave the memory behind it back
        constexpr u64 kHeap = 0x4000000000, kAt = 0x300000000, kPart = 0x20000;
        vk::VulkanRenderer own(*dev);
        auto heap = std::make_shared<mem::AddressSpace>();
        AddressSpace as;
        as.Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as.Reserve(64 * kPart, 0x20000, 0, true, kAt, true);
        for (u64 k : {0, 1, 2, 3}) { // (each an allocation of its own)
            if (k == 2 && !gone) continue;
            CHECK(heap->MapNew(kHeap + k * kPart, kPart, mem::PermRW) == mem::Result::Ok, "a hole: memory");
            as.Map(heap, kHeap + k * kPart, kPart, 0x20000, 0, true, kAt + k * kPart);
        }
        if (gone) CHECK(heap->Unmap(kHeap + 2 * kPart, kPart) == mem::Result::Ok, "a hole: given back");
        std::vector<u8> was(4 * kPart), now(4 * kPart);
        for (size_t k = 0; k < was.size(); ++k) was[k] = k / kPart == 2 ? 0 : static_cast<u8>(k * 31 + k / kPart + 1);
        for (u64 k : {0, 1, 3}) as.Write(kAt + k * kPart, was.data() + k * kPart, kPart);
        vk::SurfaceCache& cache = const_cast<vk::SurfaceCache&>(own.surface_cache());
        cache.BeginOperation();
        vk::CachedSurface* m = nullptr;
        std::string why = cache.Mirror(as, kAt, 4 * kPart, m, true);
        CHECK(why.empty() && m && (gone || (!m->place && m->pieces.size() == 2)), "a hole: a buffer over it (%s), %zu pieces", why.c_str(), m ? m->pieces.size() : 0);
        vk::Device::Buffer seen;
        CHECK(m && dev->CreateBuffer(4 * kPart, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, seen, why, true), "a hole: %s", why.c_str());
        if (m && seen.map) {
            CHECK(dev->Submit([&](VkCommandBuffer cmd) { const VkBufferCopy c{m->mirror.offset, 0, 4 * kPart}; dev->fn().vkCmdCopyBuffer(cmd, m->mirror.buffer, seen.buffer, 1, &c); }, why), "a hole: %s", why.c_str());
            CHECK(!std::memcmp(seen.map, was.data(), was.size()), "a hole: what the buffer holds");
            CHECK(dev->Record([&](VkCommandBuffer cmd) { dev->fn().vkCmdFillBuffer(cmd, m->mirror.buffer, m->mirror.offset, 4 * kPart, 0xA5A5A5A5); }, why), "a hole: %s", why.c_str());
            cache.WroteMirror(m);
            const u64 waits = dev->waits();
            CHECK(cache.FlushPlace({}, &as).empty() && !m->dirty && dev->waits() == waits, "a hole: back without a wait: %d, %llu", m->dirty, (unsigned long long)(dev->waits() - waits));
            // the processor, right behind it: it must wait for the card, or it finds what was there before
            CHECK(heap->Read(kHeap, now.data(), 2 * kPart) == MemFault::None && heap->Read(kHeap + 3 * kPart, now.data() + 3 * kPart, kPart) == MemFault::None, "a hole: read");
            int early = 0;
            for (size_t k = 0; k < now.size(); ++k) early += k / kPart != 2 && now[k] != 0xA5;
            CHECK(!early, "a hole: %d bytes were read before the card had written them", early);
            CHECK(dev->Flush(why), "a hole: %s", why.c_str());
            as.ReadZeros(kAt, now.data(), now.size());
            int bad = 0;
            for (size_t k = 0; k < now.size(); ++k) bad += now[k] != (k / kPart == 2 ? 0 : 0xA5);
            CHECK(!bad, "a hole: %d bytes of game memory are wrong", bad);
        }
        dev->DestroyBuffer(seen);
        }
    }
    if (dev->caps().host_import && dev->caps().direct_images && vk::Tiler::On()) { // a program's code on the same pages as a buffer that the card writes: looked at again and again without a wait
        constexpr u64 kHeap = 0x4000000000, kAt = 0x300000000, kPart = 0x20000;
        vk::VulkanRenderer own(*dev);
        auto heap = std::make_shared<mem::AddressSpace>();
        AddressSpace as;
        as.Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as.Reserve(4 * kPart, 0x20000, 0, true, kAt);
        CHECK(heap->MapNew(kHeap, kPart, mem::PermRW) == mem::Result::Ok, "code beside a buffer: memory");
        as.Map(heap, kHeap, kPart, 0x20000, 0, true, kAt);
        std::vector<u8> code(3000);
        for (size_t k = 0; k < code.size(); ++k) code[k] = u8(k * 7 + 3);
        as.Write(kAt + 0x7B00, code.data(), code.size());
        vk::SurfaceCache& cache = const_cast<vk::SurfaceCache&>(own.surface_cache());
        AccessObserver& o = own;
        MemoryStamp stamp;
        o.Mark(as, kAt + 0x7B00, code.size(), stamp);
        cache.BeginOperation();
        vk::CachedSurface* m = nullptr;
        std::string why = cache.Mirror(as, kAt, 0x10000, m, true);
        CHECK(why.empty() && m, "code beside a buffer: %s", why.c_str());
        if (m) {
            const u64 waits = dev->waits();
            CHECK(dev->Record([&](VkCommandBuffer cmd) { dev->fn().vkCmdFillBuffer(cmd, m->mirror.buffer, m->mirror.offset, 0x4000, 0xA5A5A5A5); }, why), "code beside a buffer: %s", why.c_str());
            cache.WroteMirror(m);
            CHECK(o.SameCode(as, kAt + 0x7B00, code, stamp) && m->dirty && dev->waits() == waits, "code beside a buffer: %llu waits", (unsigned long long)(dev->waits() - waits));
            CHECK(cache.FlushPlace({}).empty() && !m->dirty, "code beside a buffer: written back"); // (by the processor: all of the page, the code too)
            CHECK(o.SameCode(as, kAt + 0x7B00, code, stamp), "code beside a buffer: still the same");
            cache.WroteMirror(m);
            code[100] ^= 1;
            CHECK(heap->Write(kHeap + 0x7B00 + 100, &code[100], 1) == MemFault::None, "code beside a buffer: other code");
            code[100] ^= 1;
            CHECK(!o.SameCode(as, kAt + 0x7B00, code, stamp), "code beside a buffer: other code is taken for the old");
        }
    }
    if (dev->caps().host_import) { // of a large heap only what the graphics card has mapped is taken in: the rest takes no room until the game uses it
        constexpr u64 MiB = 1u << 20, kHeap = 0x4000000000, kAt = 0x200000000;
        vk::GuestMemoryView view(*dev);
        auto heap = std::make_shared<mem::AddressSpace>();
        CHECK(heap->MapNew(kHeap, 512 * MiB, mem::PermRW) == mem::Result::Ok, "a heap");
        AddressSpace as;
        as.Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as.Reserve(512 * MiB, 0x20000, 0, true, kAt);
        const auto map = [&](u64 at, u64 size) { as.Map(heap, kHeap + at * MiB, size * MiB, 0x20000, 0, true, kAt + at * MiB); };
        map(10, 1); map(11, 1); map(71, 3); map(300, 1);
        if (dev->caps().direct_images) { // nothing before somebody asks
            CHECK(view.Prepare(as).empty() && !view.stats().imports && !view.Find(kAt + 71 * MiB, 4), "a heap: nothing taken in unasked");
            CHECK(view.Reach(as, kAt + 71 * MiB, 3 * MiB) && view.stats().imported_bytes == 4 * MiB && !view.Find(kAt + 300 * MiB, 4), "a heap: a part of it");
            view.BeginOperation();
        }
        view.Want(as, kAt, 512 * MiB);
        std::string e = view.Prepare(as);
        auto st = view.stats();
        CHECK(e.empty() && st.imports == 3 && st.imported_bytes == 8 * MiB, "a heap taken in: %s, %llu pieces, %llu KiB", e.c_str(), (unsigned long long)st.imports, (unsigned long long)(st.imported_bytes >> 10));
        CHECK(view.Find(kAt + 71 * MiB, 3 * MiB) && view.Find(kAt + 300 * MiB, MiB) && !view.Find(kAt + 200 * MiB, 4), "a heap taken in: places");
        const u64 before = view.Find(kAt + 10 * MiB, 4);
        map(12, 58); // more beside it: what is held stays as it is
        view.BeginOperation();
        e = view.Prepare(as);
        st = view.stats();
        CHECK(e.empty() && view.Find(kAt + 10 * MiB, 4) == before && view.Find(kAt + 12 * MiB, 58 * MiB) && st.imported_bytes == 66 * MiB, "a heap taken in: more of it (%llu KiB in %llu)", (unsigned long long)(st.imported_bytes >> 10), (unsigned long long)st.imports);
        view.Reset();
        if (dev->caps().direct_images) { // a budget: what was not asked for the longest goes, and comes back when it is asked for
            map(74, 226); map(301, 211);
            view.SetBudget(200 * MiB);
            for (u64 at = 10; at + 2 <= 512; at += 8) {
                view.BeginOperation();
                CHECK(view.Reach(as, kAt + 32 * MiB, 4) && view.Reach(as, kAt + at * MiB, MiB) && view.stats().imported_bytes <= 300 * MiB, "a budget: at %llu MiB, %llu MiB", (unsigned long long)at, (unsigned long long)(view.stats().imported_bytes >> 20));
            }
            CHECK(view.given_back() > 4 && !view.Find(kAt + 100 * MiB, 4) && view.Find(kAt + 32 * MiB, 4), "a budget: %llu steps went", (unsigned long long)view.given_back());
            view.WantAll(1); // a program that can write anywhere does not have all of it taken in either
            view.BeginOperation();
            CHECK(view.Prepare(as).empty() && view.stats().imported_bytes <= 300 * MiB && view.Reach(as, kAt + 100 * MiB, 4), "a budget: everything asked for");
            view.BeginOperation();
            CHECK(view.Reach(as, kAt + 10 * MiB, 500 * MiB) == 0 && view.stats().imported_bytes <= 300 * MiB && !view.left_out.empty(), "a budget: one operation that wants more");
            view.SetBudget(1024 * MiB);
            view.BeginOperation();
            CHECK(view.Prepare(as).empty() && view.Find(kAt + 10 * MiB, 4) && view.Find(kAt + 500 * MiB, 4) && view.left_out.empty(), "a budget: all of it, when there is room");
            view.Reset();
        }
        if (dev->caps().direct_images) { // a computer whose memory runs out: what pictures use stays, however little is left; what nobody asked for lately goes
            vk::GuestMemoryView v(*dev);
            v.Pretend(u64{16} << 30, u64{500} << 20);
            const auto picture = [&](u64 from, u64 to) {
                bool all = true;
                for (u64 at = from; at + 2 <= to; at += 16) { v.BeginOperation(); all &= v.Reach(as, kAt + at * MiB, MiB) != 0; }
                return all;
            };
            CHECK(picture(10, 512), "little memory left: the first picture");
            const u64 built = v.stats().rebuilds;
            for (int k = 0; k < 20; ++k) CHECK(picture(10, 512), "little memory left: a picture");
            CHECK(v.stats().rebuilds == built && !v.given_back(), "little memory left: the parts that all pictures use are taken in once (%llu more tables)", (unsigned long long)(v.stats().rebuilds - built));
            for (int k = 0; k < 12; ++k) { v.PretendLater(std::chrono::seconds(1)); for (int n = 0; n < 8; ++n) CHECK(picture(10, 130), "little memory left: a part of it"); }
            CHECK(v.given_back() >= 10 && !v.Find(kAt + 400 * MiB, 4) && v.stats().imported_bytes <= 200 * MiB, "little memory left: what nobody uses goes (%llu steps, %llu MiB stay)", (unsigned long long)v.given_back(), (unsigned long long)(v.stats().imported_bytes >> 20));
            CHECK(picture(10, 512), "little memory left: and comes back");
            v.Reset();
        }
    }
    if (dev->busy_ns()) { // the clock: draws and launches by their programs
        const std::string most = dev->BusyMostFor();
        CHECK(most.find("draws with pixel program") != std::string::npos && most.find("launches of program") != std::string::npos && most.find("targets brought from memory") != std::string::npos && most.find("memory brought into the card's own for programs") != std::string::npos && most.find("groups of") != std::string::npos, "the card's time by program:%s", most.c_str());
        if (std::getenv("NEXUS_TEST_TIMES")) std::printf("%.0f ms in all%s\n", double(dev->busy_ns()) / 1e6, most.c_str());
    }
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
