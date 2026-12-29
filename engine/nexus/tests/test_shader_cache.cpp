// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader cache: hits, misses, invalidation by content, interface and configuration,
// persistence, and rejection of stale, corrupt, truncated and foreign files.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "gpu/shader/cache.h"
#include "shader_programs.h"

using namespace nexus::gpu::shader;
using nexus::u8;
using nexus::u32;
using nexus::u64;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static std::vector<u8> ReadAll(const std::string& p) {
    std::vector<u8> d;
    if (FILE* f = std::fopen(p.c_str(), "rb")) { int c; while ((c = std::fgetc(f)) != EOF) d.push_back(static_cast<u8>(c)); std::fclose(f); }
    return d;
}
static void WriteAll(const std::string& p, const std::vector<u8>& d) {
    if (FILE* f = std::fopen(p.c_str(), "wb")) { std::fwrite(d.data(), 1, d.size(), f); std::fclose(f); }
}

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string file = dir + "/nexus_shader_cache_test.bin";
    CacheConfig cfg;
    cfg.device = "test device 1";
    const auto vs = shader_programs::Vertex(), ps = shader_programs::Pixel(), bad = shader_programs::Pixel(true);
    StageInterface vi, fi;
    fi.cbuf_binding_base = 90;
    {
        ShaderCache c(cfg);
        auto a = c.Get(SpirvStage::Vertex, vs, vi);
        CHECK(a->Ok() && !a->spirv.empty() && CheckSpirvStructure(a->spirv).empty(), "vertex compiled: %s", a->error.c_str());
        auto b = c.Get(SpirvStage::Vertex, vs, vi);
        CHECK(a == b && c.stats().hits == 1 && c.stats().misses == 1, "second lookup hits");
        auto f = c.Get(SpirvStage::Fragment, ps, fi);
        CHECK(f->Ok() && c.stats().misses == 2, "pixel compiled: %s", f->error.c_str());
        StageInterface vi2 = vi;
        vi2.vertex_input[0] = AttrType::Uint;
        auto d = c.Get(SpirvStage::Vertex, vs, vi2);
        CHECK(d != a && d->Ok() && d->spirv != a->spirv && c.stats().misses == 3, "another interface: another entry");
        auto e = c.Get(SpirvStage::Vertex, shader_programs::Vertex(0x1234), vi);
        CHECK(e != a && e->Ok() && c.stats().misses == 4, "changed code: recompiled");
        auto r = c.Get(SpirvStage::Fragment, bad, fi);
        CHECK(!r->Ok() && r->error.find("not translated yet") != std::string::npos && r->spirv.empty(), "refusal cached with its reason: %s", r->error.c_str());
        CHECK(c.Get(SpirvStage::Fragment, bad, fi) == r && c.stats().hits == 2, "refusal served from the cache");
        auto w = c.Get(SpirvStage::Fragment, vs, fi);
        CHECK(!w->Ok() && w->error.find("not a pixel program") != std::string::npos, "stage mismatch refused: %s", w->error.c_str());
        std::string err;
        CHECK(c.Save(file, &err), "save: %s", err.c_str());
        CHECK(c.size() == 6, "six entries");
    }
    { // persistence: the same configuration loads everything and compiles nothing
        ShaderCache c(cfg);
        std::string why;
        CHECK(c.Load(file, &why) && c.size() == 6 && c.stats().loaded == 6, "load: %s", why.c_str());
        auto a = c.Get(SpirvStage::Vertex, vs, vi);
        auto r = c.Get(SpirvStage::Fragment, bad, fi);
        CHECK(a->Ok() && !r->Ok() && c.stats().hits == 2 && c.stats().misses == 0, "loaded entries hit");
        CHECK(a->spirv == CompileGraphics(SpirvStage::Vertex, vs, vi, cfg.denorm).spirv, "loaded SPIR-V is what the compiler produces");
    }
    { // The layout of the file, for what a later build reads of it (the program and its interface): test build 24 had changed it
      // under the same number, so nobody's shaders were loaded. If this fails, raise kFormat in cache.cpp, and keep the older layout readable.
        CacheConfig one;
        one.compiler_version = 1;
        one.device = "layout";
        StageInterface i;
        i.cbuf_binding_base = 0x11; i.texture_binding_base = 0x12; i.geometry_input_vertices = 2; i.global_table_binding = 0x13;
        i.texture_kind[0x14] = AttrType::Sint; i.texture_buffer[0x15] = 0x16; i.texture_rect.insert(0x17); i.first_program = 0x18;
        for (u32 k = 0; k < i.missing_inputs.size(); ++k) i.missing_inputs[k] = 0x20 + k;
        for (u32 k = 0; k < i.passed.size(); ++k) i.passed[k] = 0x30 + k;
        i.texture_absent.insert(0x40); i.texture_compare[0x41] = 3; i.constants[0x42] = 0x43; i.feedback[0x44] = 0x45; i.image_binding = 0x46;
        i.image_shape = {0x47}; i.window_width = 0x48; i.window_height = 0x49;
        const std::string at = dir + "/nexus_shader_cache_layout.bin";
        { ShaderCache c(one); c.Get(SpirvStage::Fragment, vs, i); CHECK(c.Save(at), "save"); }
        const std::vector<u8> d = ReadAll(at);
        const std::vector<u8>::const_iterator program = std::search(d.begin(), d.end(), vs.begin(), vs.end());
        CHECK(program != d.end(), "the program is in the file");
        u64 h = 0xcbf29ce484222325ull; // (its number, and the entry's part before the program; the key and the checksum in between belong to the compiler)
        for (size_t k = 0; k < static_cast<size_t>(program - d.begin()); ++k) if (k < 8 || k >= 16 + 4 + one.device.size() + 4 + 20) h = (h ^ d[k]) * 0x100000001B3ull;
        CHECK(h == 0x2c35239c094230ecull, "the layout of the file is another one than it was: %016llx", static_cast<unsigned long long>(h));
        one.compiler_version = 2;
        ShaderCache c(one);
        std::string why;
        CHECK(c.Load(at, &why) && c.carried().size() == 1 && c.carried().begin()->second == ShaderCache::Key(one, SpirvStage::Fragment, vs, i), "a later build reads all of it: %s", why.c_str());
        std::vector<u8> older = d; // as test build 24 wrote it
        older[4] = 30; // (this program has no texture handles to tell the two apart)
        WriteAll(at, older);
        ShaderCache c30(one);
        CHECK(c30.Load(at, &why) && c30.carried().size() == 1, "the files of test build 24 are read: %s", why.c_str());
        older[4] = 31;
        WriteAll(at, older);
        ShaderCache c31(one);
        CHECK(c31.Load(at, &why) && c31.carried().size() == 1, "and those between: %s", why.c_str());
        std::remove(at.c_str());
    }
    { // another compiler version, device or denormal mode: nothing compiled is used, the programs are compiled again
        for (int k = 0; k < 3; ++k) {
            CacheConfig other = cfg;
            if (k == 0) other.compiler_version += 1;
            if (k == 1) other.device = "test device 2";
            if (k == 2) other.denorm = DenormMode::Flush;
            ShaderCache c(other);
            std::string why;
            CHECK(c.Load(file, &why) && c.size() == 6 && c.stats().loaded == 0 && c.carried().size() == 6 && why.find("6 programs compiled again") != std::string::npos, "stale file %d: %s", k, why.c_str());
            const u64 before = c.stats().misses;
            const auto a = c.Get(SpirvStage::Vertex, vs, vi);
            CHECK(a->Ok() && c.stats().misses == before && c.carried().at(ShaderCache::Key(cfg, SpirvStage::Vertex, vs, vi)) == a->cache_key, "ready before its draw %d", k);
        }
    }
    const std::vector<u8> good = ReadAll(file);
    { // a corrupt last entry: the others load, the bad one does not
        std::vector<u8> d = good;
        d[d.size() - 3] ^= 0x40;
        WriteAll(file, d);
        ShaderCache c(cfg);
        std::string why;
        c.Load(file, &why);
        CHECK(c.size() == 5 && why.find("checksum") != std::string::npos, "corrupt entry stops the load: %s (%zu)", why.c_str(), c.size());
    }
    { // truncated
        std::vector<u8> d(good.begin(), good.begin() + static_cast<long>(good.size() / 2));
        WriteAll(file, d);
        ShaderCache c(cfg);
        std::string why;
        c.Load(file, &why);
        CHECK(c.size() < 6 && why.find("truncated") != std::string::npos, "truncated file: %s", why.c_str());
    }
    { // not a cache, and a missing file
        WriteAll(file, std::vector<u8>{'h', 'e', 'l', 'l', 'o'});
        ShaderCache c(cfg);
        std::string why;
        CHECK(!c.Load(file, &why) && why.find("not a NEXUS shader cache") != std::string::npos, "foreign file: %s", why.c_str());
        std::remove(file.c_str());
        CHECK(!c.Load(file, &why) && why == "no cache file", "missing file");
    }
    { // keys: stable for the same input, different for any changed part
        const u64 k = ShaderCache::Key(cfg, SpirvStage::Vertex, vs, vi);
        CHECK(k == ShaderCache::Key(cfg, SpirvStage::Vertex, vs, vi), "key is stable");
        std::vector<u8> v2 = vs;
        v2[100] ^= 1;
        CacheConfig c2 = cfg;
        c2.device += "x";
        CHECK(k != ShaderCache::Key(cfg, SpirvStage::Vertex, v2, vi) && k != ShaderCache::Key(c2, SpirvStage::Vertex, vs, vi) &&
              k != ShaderCache::Key(cfg, SpirvStage::Fragment, vs, vi), "key covers code, device and stage");
        // every part of the interface (regression: the texture binding base, Y direction and
        // geometry input were missing from the key and the cache file, 16 Dec 2026)
        StageInterface t = vi, y = vi, g = vi, d = vi, sp = vi, cw = vi, pt = vi, gt = vi;
        gt.global_table_binding += 1;
        CHECK(k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, gt), "key covers the global table binding");
        t.texture_binding_base += 1;
        y.y_negate = true;
        g.geometry_input_vertices = 6;
        d.tess_domain = 2; sp.tess_spacing = 1; cw.tess_cw = true; pt.tess_points = true;
        CHECK(k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, t) && k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, y) &&
              k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, g), "key covers the texture binding base, Y direction, geometry input");
        CHECK(k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, d) && k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, sp) &&
              k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, cw) && k != ShaderCache::Key(cfg, SpirvStage::Vertex, vs, pt), "key covers the tessellation state");
    }
    { // the interface's newer fields survive a save and load
        StageInterface y = fi;
        y.y_negate = true;
        y.texture_binding_base = 77;
        {
            ShaderCache c(cfg);
            c.Get(SpirvStage::Fragment, ps, y);
            std::string err;
            CHECK(c.Save(file, &err), "save: %s", err.c_str());
        }
        ShaderCache c(cfg);
        std::string why;
        CHECK(c.Load(file, &why) && c.size() == 1, "load: %s", why.c_str());
        auto e = c.Get(SpirvStage::Fragment, ps, y);
        CHECK(e->Ok() && c.stats().hits == 1 && c.stats().misses == 0 && e->iface.y_negate && e->iface.texture_binding_base == 77, "interface fields persisted");
        auto other = c.Get(SpirvStage::Fragment, ps, fi);
        CHECK(other != e && c.stats().misses == 1, "a different Y direction is a different entry");
        std::remove(file.c_str());
    }
    { // the program's resource use is recorded and survives a save and load
        StageInterface y = fi;
        y.texture_binding_base = 5;
        {
            ShaderCache c(cfg);
            auto e = c.Get(SpirvStage::Fragment, shader_programs::PixelWithTexture(), y);
            CHECK(e->Ok() && e->textures.size() == 1 && e->textures[0].first == 3 && e->textures[0].second.dim == ir::TexDim::D2, "texture handle recorded: %s", e->error.c_str());
            CHECK(e->cbufs_used == 0, "no constant buffers read");
            auto v = c.Get(SpirvStage::Vertex, shader_programs::Vertex(), StageInterface{});
            CHECK(v->Ok() && v->input_slots == 0x3, "vertex inputs 0 and 1 recorded (%x)", v->input_slots);
            auto p = c.Get(SpirvStage::Fragment, shader_programs::Pixel(), fi);
            CHECK(p->Ok() && p->cbufs_used == (1u << 3), "constant buffer 3 recorded (%x)", p->cbufs_used);
            CHECK(!p->reads_front_face, "no front-face input");
            auto ff = c.Get(SpirvStage::Fragment, shader_programs::PixelFrontFace(), fi);
            CHECK(ff->Ok() && ff->reads_front_face, "front-face input recorded: %s", ff->error.c_str());
            StageInterface yi = y;
            yi.texture_kind[3] = AttrType::Uint;
            auto ui = c.Get(SpirvStage::Fragment, shader_programs::PixelWithTexture(), yi);
            CHECK(ui->Ok() && ui != e && ui->spirv != e->spirv && ui->iface.texture_kind.at(3) == AttrType::Uint, "an integer texture handle is another entry: %s", ui->error.c_str());
            CHECK(CheckSpirvStructure(ui->spirv).empty(), "integer-texture SPIR-V structure");
            StageInterface yb = y;
            yb.texture_buffer[3] = 0xB1A;
            auto bu = c.Get(SpirvStage::Fragment, shader_programs::PixelWithTexture(), yb);
            CHECK(!bu->Ok() && bu->error.find("texture buffer") != std::string::npos, "sampling (not fetching) a texture buffer refused: %s", bu->error.c_str());
            std::string err;
            CHECK(c.Save(file, &err), "save: %s", err.c_str());
        }
        ShaderCache c(cfg);
        std::string why;
        CHECK(c.Load(file, &why), "load: %s", why.c_str());
        auto e = c.Get(SpirvStage::Fragment, shader_programs::PixelWithTexture(), y);
        CHECK(c.stats().hits == 1 && e->textures.size() == 1 && e->textures[0].first == 3, "texture handle persisted");
        CHECK(c.Get(SpirvStage::Vertex, shader_programs::Vertex(), StageInterface{})->input_slots == 0x3 &&
              c.Get(SpirvStage::Fragment, shader_programs::Pixel(), fi)->cbufs_used == (1u << 3) && c.stats().hits == 3,
              "inputs and constant buffers persisted");
        std::remove(file.c_str());
    }
    { // a shader in which the graphics card was lost is left out, and named, by later builds as well
        ShaderCache c(cfg);
        CacheConfig before = cfg;
        before.compiler_version ^= 0x1234;
        const StageInterface vi{};
        c.Suspect(ShaderCache::Key(before, SpirvStage::Vertex, shader_programs::Vertex(), vi), before.compiler_version, "a write of address 0");
        for (int k = 0; k < 2; ++k) {
            const auto v = c.Get(SpirvStage::Vertex, shader_programs::Vertex(), vi);
            CHECK(!v->Ok() && v->error.find("a write of address 0") != std::string::npos && v->error.find("0 loops") != std::string::npos, "the suspect: %s", v->error.c_str());
        }
        CHECK(c.Get(SpirvStage::Fragment, shader_programs::PixelFrontFace(), StageInterface{})->Ok(), "another shader");
    }
    { // the registers live at exit include the depth output (regression: the optimiser could drop
      // the depth write in CompileGraphics, 16 Dec 2026)
        ir::Program p;
        p.depth_reg = 5;
        p.sample_mask_reg = 4;
        for (auto& t : p.color_reg) t.fill(-1);
        p.color_reg[0] = {0, 1, 2, 3};
        const ir::LiveAtExit live = LiveOutputs(p);
        CHECK(live.regs[0] && live.regs[3] && live.regs[4] && live.regs[5] && !live.regs[6], "colours, sample mask and depth live");
    }
    std::printf("shader cache: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
