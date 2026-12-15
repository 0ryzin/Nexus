// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader cache: hits, misses, invalidation by content, interface and configuration,
// persistence, and rejection of stale, corrupt, truncated and foreign files.
#include <cstdio>
#include <string>
#include <vector>

#include "gpu/shader/cache.h"
#include "shader_programs.h"

using namespace nexus::gpu::shader;
using nexus::u8;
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
    { // another compiler version, device or denormal mode: invalidated
        for (int k = 0; k < 3; ++k) {
            CacheConfig other = cfg;
            if (k == 0) other.compiler_version += 1;
            if (k == 1) other.device = "test device 2";
            if (k == 2) other.denorm = DenormMode::Flush;
            ShaderCache c(other);
            std::string why;
            CHECK(!c.Load(file, &why) && c.size() == 0 && c.stats().rejected_files == 1, "stale file %d rejected: %s", k, why.c_str());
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
    }
    std::printf("shader cache: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
