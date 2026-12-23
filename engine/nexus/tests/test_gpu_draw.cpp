// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU: draws through the command processor. Pushbuffers set up the program region, the
// pipeline stages and constant buffers, then draw; the 3D engine reads the programs from GPU
// memory, compiles them with NEXUS's shader compiler (through the shader cache) and passes the
// draw to a recording renderer. Everything that cannot be drawn stops the channel with a gap.
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <vector>

#include "gpu/gpu.h"
#include "gpu/renderer.h"
#include "shader_programs.h"

using namespace nexus;
using namespace nexus::gpu;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

namespace {

constexpr u64 kCpu = 0x10000000, kSize = 0x100000;
constexpr u64 kGpu = 0x100000000;
constexpr u64 kRegion = kGpu + 0x80000; // program region
constexpr u64 kCbuf = kGpu + 0xC0000;

struct Recorder : Renderer {
    std::vector<DrawCall> draws;
    std::string fail;
    std::string Draw(const DrawCall& d, AddressSpace&) override { draws.push_back(d); return fail; }
};

struct Rig {
    std::shared_ptr<FlatMemory> mem = std::make_shared<FlatMemory>(kCpu, kSize);
    Gpu gpu;
    Channel ch;
    u64 pb = kGpu, pb_start = kGpu;
    std::vector<GpfifoEntry> entries;
    Recorder rec;
    Rig() {
        auto as = std::make_shared<AddressSpace>();
        as->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as->Reserve(kSize, 0x20000, 0, true, kGpu);
        as->Map(mem, kCpu, kSize, 0x20000, 0, true, kGpu);
        ch.address_space = as;
        ch.classes = {0xB197};
        gpu.AddChannel(&ch);
        gpu.clock_ns = [] { return u64{1}; };
        gpu.renderer = &rec;
        Inc(0x000, {0xB197});
        Inc(0x2140, {5u << 4}); // the pixel stage starts enabled; here only where a test says so
    }
    void W(u32 w) { mem->Write(kCpu + (pb - kGpu), &w, 4); pb += 4; }
    void Inc(u32 method, std::initializer_list<u32> d) { W((1u << 29) | (u32(d.size()) << 16) | (method / 4)); for (u32 v : d) W(v); }
    bool Submit(std::string& gap) {
        const u32 n = static_cast<u32>((pb - pb_start) / 4);
        GpfifoEntry e;
        e.raw = (pb_start & 0xFFFFFFFC) | (((pb_start >> 32) & 0xFF) << 32) | (u64{n} << 42);
        pb_start = pb;
        std::vector<GpfifoEntry> v{e};
        return gpu.Submit(ch, v, false, gap) && gpu.Run(gap) && gap.empty();
    }
    void Put(u64 gpu_addr, const std::vector<u8>& b) { mem->Write(kCpu + (gpu_addr - kGpu), b.data(), b.size()); }
    // stage slot j: program at region + offset, binding group
    void Stage(u32 j, u32 type, u32 offset, u32 group) {
        Inc(0x2000 + j * 64, {1u | (type << 4)});   // SET_PIPELINE_SHADER: enable, type
        Inc(0x2004 + j * 64, {offset});             // SET_PIPELINE_PROGRAM
        Inc(0x2010 + j * 64, {group});              // SET_PIPELINE_BINDING
    }
    void BindCbuf(u32 group, u32 slot, u64 addr, u32 size) {
        Inc(0x2380, {size, u32(addr >> 32), u32(addr)}); // SET_CONSTANT_BUFFER_SELECTOR_A/B/C
        Inc(0x2410 + group * 32, {1u | (slot << 4)});    // BIND_GROUP_CONSTANT_BUFFER
    }
    void Draw(u32 topology, u32 first, u32 count) {
        Inc(0x1618, {topology}); // BEGIN
        Inc(0xD74, {first});     // SET_VERTEX_ARRAY_START
        Inc(0xD78, {count});     // DRAW_VERTEX_ARRAY
        Inc(0x1614, {0});        // END
    }
};

} // namespace

int main() {
    const auto vs = shader_programs::Vertex(), ps = shader_programs::Pixel();
    {
        Rig r;
        r.Put(kRegion + 0x0, vs);
        r.Put(kRegion + 0x400, ps);
        r.Inc(0x1608, {u32(kRegion >> 32), u32(kRegion)}); // SET_PROGRAM_REGION_A/B
        r.Stage(1, 1, 0x0, 0);                             // vertex, binding group 0
        r.Inc(0x2140, {1u | (5u << 4)});                   // pixel; its binding group is not written, as by Mesa:
        r.Inc(0x2144, {0x400});                            // a new channel has it at group 4 (gpu/start_values.inc)
        r.BindCbuf(4, 3, kCbuf, 0x100);
        r.BindCbuf(0, 1, kCbuf + 0x100, 0x40);
        r.Draw(4, 5, 3);
        std::string gap;
        CHECK(r.Submit(gap), "draw: %s", gap.c_str());
        CHECK(r.rec.draws.size() == 1, "one draw reached the renderer");
        if (!r.rec.draws.empty()) {
            const DrawCall& d = r.rec.draws[0];
            CHECK(d.topology == 4 && d.first_vertex == 5 && d.vertex_count == 3 && d.instance == 0, "draw parameters");
            CHECK(d.stages[1].enabled && d.stages[1].stage == shader::SpirvStage::Vertex && d.stages[1].program_address == kRegion &&
                  d.stages[1].shader && d.stages[1].shader->Ok() && !d.stages[1].shader->spirv.empty(), "vertex stage compiled");
            CHECK(d.stages[5].enabled && d.stages[5].stage == shader::SpirvStage::Fragment && d.stages[5].program_address == kRegion + 0x400 &&
                  d.stages[5].shader && d.stages[5].shader->Ok(), "pixel stage compiled");
            CHECK(!d.stages[0].enabled && !d.stages[2].enabled && !d.stages[4].enabled, "other stages off");
            CHECK(d.stages[5].binding_group == 4 && d.stages[5].cbufs[3].valid && d.stages[5].cbufs[3].address == kCbuf && d.stages[5].cbufs[3].size == 0x100,
                  "pixel constant buffer 3");
            CHECK(d.stages[1].cbufs[1].valid && d.stages[1].cbufs[1].address == kCbuf + 0x100 && !d.stages[1].cbufs[3].valid, "vertex constant buffer 1");
            CHECK(shader::CheckSpirvStructure(d.stages[5].shader->spirv).empty(), "pixel SPIR-V structure");
        }
        CHECK(r.gpu.shader_cache && r.gpu.shader_cache->stats().misses == 2, "two programs compiled");
        // the same draw again: served from the cache; then the packed form, instances first and subsequent
        r.Draw(4, 0, 6);
        r.Inc(0x1214, {(5u << 28) | (4u << 16) | 2});
        r.Inc(0x1218, {(5u << 28) | (4u << 16) | 2});
        CHECK(r.Submit(gap) && r.rec.draws.size() == 3, "two more draws, the second of two instances (%zu): %s", r.rec.draws.size(), gap.c_str());
        CHECK(r.gpu.shader_cache->stats().misses == 2 && r.gpu.shader_cache->stats().hits == 4, "later draws hit the cache");
        if (r.rec.draws.size() == 3)
            CHECK(r.rec.draws[1].instance_count == 1 && r.rec.draws[2].topology == 5 && r.rec.draws[2].first_vertex == 2 && r.rec.draws[2].vertex_count == 4 && r.rec.draws[2].instance == 0 &&
                  r.rec.draws[2].instance_count == 2, "packed draws and instances");
        // BEGIN with INSTANCE_ID first, then subsequent: instances 0 and 1
        r.Inc(0x1618, {4}); r.Inc(0xD78, {3}); r.Inc(0x1614, {0});
        r.Inc(0x1618, {4 | (1u << 26)}); r.Inc(0xD78, {3}); r.Inc(0x1614, {0});
        CHECK(r.Submit(gap) && r.rec.draws.size() == 4 && r.rec.draws[3].instance == 0 && r.rec.draws[3].instance_count == 2, "BEGIN instance ids");
        // a subsequent instance of another draw, or after a change of state, is a draw of its own with its number
        r.Inc(0x1618, {4}); r.Inc(0xD78, {3}); r.Inc(0x1614, {0});
        r.Inc(0x1618, {4 | (1u << 26)}); r.Inc(0xD78, {6}); r.Inc(0x1614, {0});
        r.Inc(0x1A00, {0x1011});
        r.Inc(0x1618, {4 | (1u << 26)}); r.Inc(0xD78, {6}); r.Inc(0x1614, {0});
        CHECK(r.Submit(gap) && r.rec.draws.size() == 7 && r.rec.draws[4].instance == 0 && r.rec.draws[4].instance_count == 1 && r.rec.draws[5].instance == 1 && r.rec.draws[5].vertex_count == 6 &&
              r.rec.draws[5].instance_count == 1 && r.rec.draws[6].instance == 2, "instances that cannot be joined");
        // indexed draws: DRAW_INDEX_BUFFER with SET_INDEX_BUFFER_A..F, and the packed 16-bit form
        r.Inc(0x17C8, {0x1, 0x2345, 0x1, 0x9999, 2, 7}); // address, limit, 4-byte indices, first index 7
        r.Inc(0x1618, {4}); r.Inc(0x17E0, {9}); r.Inc(0x1614, {0});
        r.Inc(0x17E8, {(5u << 28) | (4u << 16) | 3});
        CHECK(r.Submit(gap) && r.rec.draws.size() == 9, "indexed draws: %s", gap.c_str());
        if (r.rec.draws.size() == 9) {
            const DrawCall& a = r.rec.draws[7];
            const DrawCall& b = r.rec.draws[8];
            CHECK(a.indexed && a.index_size == 4 && a.first_vertex == 7 && a.vertex_count == 9 && a.index_address == 0x100002345ull &&
                  a.index_limit == 0x100009999ull && a.topology == 4, "DRAW_INDEX_BUFFER parameters");
            CHECK(b.indexed && b.index_size == 2 && b.first_vertex == 3 && b.vertex_count == 4 && b.topology == 5 && b.instance == 0,
                  "DRAW_INDEX_BUFFER16_BEGIN_END_INSTANCE_FIRST parameters");
            CHECK(!r.rec.draws[6].indexed, "vertex arrays are not indexed");
        }
        // inline indices: one 32-bit, a 2x16 and a 4x8 method, drawn at END
        std::vector<u32> seen;
        struct Copy : Renderer {
            std::vector<u32>* out;
            std::string Draw(const DrawCall& d, AddressSpace&) override {
                if (d.inline_indices) *out = *d.inline_indices;
                return d.inline_indices && d.indexed && d.index_size == 4 && d.vertex_count == 7 ? "" : "wrong inline draw";
            }
        } copy;
        copy.out = &seen;
        r.gpu.renderer = &copy;
        r.Inc(0x1618, {5}); r.Inc(0x15E8, {9}); r.Inc(0x15F0, {(2u << 16) | 1}); r.Inc(0x1304, {0x08070605}); r.Inc(0x1614, {0});
        CHECK(r.Submit(gap) && seen == std::vector<u32>({9, 1, 2, 5, 6, 7, 8}), "inline indices in order: %s", gap.c_str());
        r.gpu.renderer = &r.rec;
        // the program changes in memory: recompiled
        r.Put(kRegion, shader_programs::Vertex(0x77));
        r.Draw(4, 0, 3);
        CHECK(r.Submit(gap) && r.gpu.shader_cache->stats().misses == 3, "changed program recompiled: %s", gap.c_str());
        // the renderer refuses: the channel stops with its reason
        r.rec.fail = "blending mode 7 is not implemented";
        r.Draw(4, 0, 3);
        CHECK(!r.Submit(gap) && gap.find("blending mode 7") != std::string::npos, "renderer gap: %s", gap.c_str());
    }
    { // a geometry stage: compiled as geometry, its input primitive from the draw's topology
        Rig r;
        r.Put(kRegion, vs);
        r.Put(kRegion + 0x400, ps);
        r.Put(kRegion + 0x800, shader_programs::Geometry());
        r.Inc(0x1608, {u32(kRegion >> 32), u32(kRegion)});
        r.Stage(1, 1, 0x0, 0);
        r.Stage(4, 4, 0x800, 3);
        r.Stage(5, 5, 0x400, 4);
        r.Draw(4, 0, 3);   // triangles
        r.Draw(12, 0, 6);  // triangles with adjacency
        r.Draw(1, 0, 2);   // lines
        std::string gap;
        CHECK(r.Submit(gap) && r.rec.draws.size() == 3, "geometry draws: %s", gap.c_str());
        if (r.rec.draws.size() == 3) {
            const DrawStage& g = r.rec.draws[0].stages[4];
            CHECK(g.enabled && g.stage == shader::SpirvStage::Geometry && g.shader && g.shader->Ok() && g.shader->iface.geometry_input_vertices == 3, "geometry stage, triangles");
            CHECK(r.rec.draws[1].stages[4].shader->iface.geometry_input_vertices == 6 && r.rec.draws[2].stages[4].shader->iface.geometry_input_vertices == 2,
                  "triangles with adjacency: 6 vertices; lines: 2");
            CHECK(r.gpu.shader_cache->stats().misses == 6, "one geometry compile per input primitive (and vertex, and pixel twice: it reads inputs that the geometry program does not write) (%llu)", (unsigned long long)r.gpu.shader_cache->stats().misses);
        }
        r.Draw(7, 0, 4);   // quads: no geometry input primitive
        CHECK(!r.Submit(gap) && gap.find("geometry program with topology 7") != std::string::npos, "quads with a geometry program: %s", gap.c_str());
    }
    { // a program NEXUS cannot translate: the gap names the stage, the address and the instruction
        Rig r;
        r.Put(kRegion, vs);
        r.Put(kRegion + 0x400, shader_programs::Pixel(true));
        r.Inc(0x1608, {u32(kRegion >> 32), u32(kRegion)});
        r.Stage(1, 1, 0, 0);
        r.Stage(5, 5, 0x400, 4);
        r.Draw(4, 0, 3);
        std::string gap;
        CHECK(!r.Submit(gap) && gap.find("pixel program at") != std::string::npos && gap.find("TXA") != std::string::npos && r.rec.draws.empty(),
              "untranslatable program: %s", gap.c_str());
    }
    { // a geometry stage, and no renderer
        Rig r;
        r.Put(kRegion, vs);
        r.Inc(0x1608, {u32(kRegion >> 32), u32(kRegion)});
        r.Stage(1, 1, 0, 0);
        r.Stage(4, 4, 0, 3);
        r.Draw(4, 0, 3);
        std::string gap;
        CHECK(!r.Submit(gap) && gap.find("geometry") != std::string::npos, "geometry stage: %s", gap.c_str());
        Rig n;
        n.gpu.renderer = nullptr;
        n.Put(kRegion, vs);
        n.Inc(0x1608, {u32(kRegion >> 32), u32(kRegion)});
        n.Stage(1, 1, 0, 0);
        n.Draw(4, 0, 3);
        CHECK(!n.Submit(gap) && gap.find("no renderer is attached") != std::string::npos && gap.find("vertex 0x") != std::string::npos,
              "no renderer: %s", gap.c_str());
    }
    { // protocol errors
        Rig r;
        r.Inc(0x1614, {0}); // END without BEGIN
        std::string gap;
        CHECK(!r.Submit(gap) && gap.find("END without BEGIN") != std::string::npos, "END without BEGIN");
        Rig s;
        s.Inc(0x1618, {4 | (1u << 29)}); // split mode
        CHECK(!s.Submit(gap) && gap.find("split mode") != std::string::npos, "BEGIN split mode");
    }
    std::printf("gpu draw: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
