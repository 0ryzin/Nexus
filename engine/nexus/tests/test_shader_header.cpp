// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Shader Program Header parser. The test builds headers from the SPH specification's tables
// as data (field name and width, in table order), computing every position by summing widths,
// so the parser's hand-written offsets are checked against an independent derivation.
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "gpu/shader/shader_header.h"

using namespace nexus;
using namespace nexus::gpu::shader;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

namespace {

using Layout = std::vector<std::pair<std::string, u32>>;
Layout Common() {
    return {{"SphType", 5}, {"Version", 5}, {"ShaderType", 4}, {"MrtEnable", 1}, {"KillsPixels", 1}, {"DoesGlobalStore", 1},
            {"SassVersion", 4}, {"r0", 5}, {"DoesLoadOrStore", 1}, {"DoesFp64", 1}, {"StreamOutMask", 4},
            {"LocalLow", 24}, {"PerPatch", 8}, {"LocalHigh", 24}, {"ThreadsPerPrim", 8},
            {"Crs", 24}, {"Topology", 4}, {"r3", 4}, {"MaxOut", 12}, {"StoreReqStart", 8}, {"r4", 4}, {"StoreReqEnd", 8},
            {"ImapSysA", 24}, {"ImapSysB", 8}};
}
Layout Vtg() {
    Layout l = Common();
    for (int i = 0; i < 32; ++i) l.push_back({"ImapGen" + std::to_string(i), 4});
    l.insert(l.end(), {{"ImapColor", 16}, {"ImapSysC", 16}, {"ImapTex", 40}, {"ImapRes", 8}, {"OmapSysA", 24}, {"OmapSysB", 8}});
    for (int i = 0; i < 32; ++i) l.push_back({"OmapGen" + std::to_string(i), 4});
    l.insert(l.end(), {{"OmapColor", 16}, {"OmapSysC", 16}, {"OmapTex", 40}, {"OmapRes", 8}});
    return l;
}
Layout Ps() {
    Layout l = Common();
    for (int i = 0; i < 32; ++i) l.push_back({"ImapGen" + std::to_string(i), 8});
    l.insert(l.end(), {{"ImapColor", 16}, {"ImapSysC", 16}, {"ImapTex", 80}, {"ImapRes", 16}});
    for (int t = 0; t < 8; ++t) l.push_back({"Target" + std::to_string(t), 4});
    l.insert(l.end(), {{"SampleMask", 1}, {"Depth", 1}, {"OmapRes", 30}});
    return l;
}

struct Builder {
    Layout layout;
    u32 w[20] = {};
    void Set(const std::string& name, u32 value) {
        u32 pos = 0;
        for (auto& [n, width] : layout) {
            if (n == name) {
                for (u32 k = 0; k < width; ++k) {
                    const u32 b = pos + k;
                    w[b / 32] = (w[b / 32] & ~(1u << (b % 32))) | ((k < 32 ? (value >> k) & 1 : 0u) << (b % 32));
                }
                return;
            }
            pos += width;
        }
        std::printf("no field %s\n", name.c_str());
    }
};

} // namespace

int main() {
    CHECK([] { u32 t = 0; for (auto& f : Vtg()) t += f.second; return t; }() == 640, "VTG layout is 640 bits");
    CHECK([] { u32 t = 0; for (auto& f : Ps()) t += f.second; return t; }() == 640, "PS layout is 640 bits");

    std::mt19937 rng(7);
    // Vertex shaders with random fields
    for (int iter = 0; iter < 200; ++iter) {
        Builder b{Vtg()};
        for (auto& [n, width] : b.layout) b.Set(n, width >= 32 ? rng() : rng() & ((1u << width) - 1));
        const u32 st = 1 + rng() % 4; // vertex, tess init, tess, geometry
        b.Set("SphType", 1); b.Set("ShaderType", st);
        const u32 topo[] = {1, 6, 7};
        if (st == 4) b.Set("Topology", topo[rng() % 3]);
        ShaderHeader h;
        const std::string err = ParseShaderHeader(b.w, h);
        CHECK(err.empty(), "vtg parse: %s", err.c_str());
        auto field = [&](const char* n) { Builder c{Vtg()}; std::memcpy(c.w, b.w, 80);
            u32 pos = 0; for (auto& [m, width] : c.layout) { if (m == n) return h.Bits(pos, width); pos += width; } return 0xFFFFFFFFu; };
        CHECK(static_cast<u32>(h.shader_type) == st, "shader type");
        CHECK(h.version == field("Version") && h.sass_version == field("SassVersion") && h.stream_out_mask == field("StreamOutMask"), "word0 fields");
        CHECK(h.mrt_enable == field("MrtEnable") && h.kills_pixels == field("KillsPixels") && h.does_global_store == field("DoesGlobalStore") &&
              h.does_load_or_store == field("DoesLoadOrStore") && h.does_fp64 == field("DoesFp64"), "word0 flags");
        CHECK(h.local_memory_low == field("LocalLow") && h.local_memory_high == field("LocalHigh") && h.crs_size == field("Crs"), "sizes");
        CHECK(h.per_patch_attribute_count == field("PerPatch") && h.threads_per_input_primitive == field("ThreadsPerPrim"), "counts");
        CHECK(h.max_output_vertex_count == field("MaxOut") && h.store_req_start == field("StoreReqStart") && h.store_req_end == field("StoreReqEnd"), "word4");
        CHECK(h.input_system_a == field("ImapSysA") && h.input_system_b == field("ImapSysB") && h.input_system_c == field("ImapSysC"), "imap sys");
        CHECK(h.output_system_a == field("OmapSysA") && h.output_system_b == field("OmapSysB") && h.output_system_c == field("OmapSysC"), "omap sys");
        bool gen = true;
        for (int i = 0; i < 32; ++i)
            gen &= h.input_generic[i] == field(("ImapGen" + std::to_string(i)).c_str()) && h.output_generic[i] == field(("OmapGen" + std::to_string(i)).c_str());
        CHECK(gen, "generic attribute masks");
    }
    // Pixel shaders
    for (int iter = 0; iter < 200; ++iter) {
        Builder b{Ps()};
        for (auto& [n, width] : b.layout) b.Set(n, width >= 32 ? rng() : rng() & ((1u << width) - 1));
        b.Set("SphType", 2); b.Set("ShaderType", 5);
        u32 modes[32][4];
        for (int i = 0; i < 32; ++i) {
            u32 v = 0;
            for (int c = 0; c < 4; ++c) { modes[i][c] = rng() & 3; v |= modes[i][c] << (2 * c); }
            b.Set("ImapGen" + std::to_string(i), v);
        }
        u32 targets[8];
        for (int t = 0; t < 8; ++t) { targets[t] = rng() & 15; b.Set("Target" + std::to_string(t), targets[t]); }
        const bool sm = rng() & 1, dp = rng() & 1;
        b.Set("SampleMask", sm); b.Set("Depth", dp);
        ShaderHeader h;
        const std::string err = ParseShaderHeader(b.w, h);
        CHECK(err.empty() && h.IsPixel(), "ps parse: %s", err.c_str());
        bool ok = true;
        for (int i = 0; i < 32; ++i)
            for (int c = 0; c < 4; ++c) {
                ok &= static_cast<u32>(h.pixel_input_mode[i][c]) == modes[i][c];
                ok &= ((h.input_generic[i] >> c) & 1) == (modes[i][c] != 0);
            }
        CHECK(ok, "pixel input modes");
        ok = true;
        for (int t = 0; t < 8; ++t) ok &= h.omap_target[t] == targets[t];
        CHECK(ok && h.omap_sample_mask == sm && h.omap_depth == dp, "pixel outputs");
    }
    // Inconsistent headers are refused with the reason
    {
        Builder b{Vtg()};
        b.Set("SphType", 1); b.Set("ShaderType", 5);
        ShaderHeader h;
        CHECK(ParseShaderHeader(b.w, h).find("does not match") != std::string::npos, "VTG header on a pixel shader");
        b.Set("SphType", 3); b.Set("ShaderType", 1);
        CHECK(ParseShaderHeader(b.w, h).find("unknown SPH type") != std::string::npos, "SPH type 3");
        b.Set("SphType", 1); b.Set("ShaderType", 0);
        CHECK(ParseShaderHeader(b.w, h).find("unknown shader type") != std::string::npos, "shader type 0");
        b.Set("ShaderType", 4); b.Set("Topology", 2);
        CHECK(ParseShaderHeader(b.w, h).find("topology") != std::string::npos, "geometry topology 2");
        Builder p{Ps()};
        p.Set("SphType", 2); p.Set("ShaderType", 1);
        CHECK(!ParseShaderHeader(p.w, h).empty(), "PS header on a vertex shader");
    }
    std::printf("shader header: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
