// SPDX-License-Identifier: GPL-3.0-or-later
// Original NEXUS code.
#include "gpu/vk/table_run.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>

#include "gpu/shader/ir_interp.h"
#include "gpu/vk/formats.h"

namespace nexus::gpu::vk {
namespace {
namespace ir = shader::ir;

float F(u32 v) { return std::bit_cast<float>(v); }
u32 Depth(const ColorSurface& c) { return c.layers.volume ? c.layers.count : 1; }

// The constants a stage reads, copied once: the threads share them.
struct Constants {
    std::array<std::vector<u32>, 18> words;
    Constants(const DrawStage& s, AddressSpace& as) {
        for (u32 i = 0; i < 18; ++i) {
            const ConstantBufferBinding& k = s.cbufs[i];
            if (!k.valid || !(s.shader->cbufs_used >> i & 1)) continue;
            const u32 n = std::min(k.size, s.shader->cbuf_bytes[i] ? s.shader->cbuf_bytes[i] : 0x10000u);
            words[i].resize(n / 4);
            if (!k.Read(as, 0, words[i].data(), n & ~3u))
                for (u32 at = 0; at + 4 <= n; at += 4) if (!k.Read(as, at, &words[i][at / 4], 4)) words[i][at / 4] = 0;
        }
    }
    u32 At(u32 slot, u32 offset) const { return slot < 18 && offset / 4 < words[slot].size() ? words[slot][offset / 4] : 0; }
};

bool Plain(const DrawStage& s) {
    return s.enabled && s.shader && s.shader->Ok() && s.shader->textures.empty() && s.shader->images.empty() && !s.shader->uses_global && !s.shader->iface.first_program && !s.shader->iface.ampere;
}

bool Encode(u32 nv_format, const float v[4], u8* out) {
    const auto unorm = [](float x, float top) { return x > 0 ? static_cast<u32>(std::lround(std::min(x, 1.0f) * top)) : 0u; }; // (not a number: 0)
    if (nv_format == 0xD1 || nv_format == 0xDF) { // A2B10G10R10, A2R10G10B10
        const u32 r = unorm(v[0], 1023), g = unorm(v[1], 1023), b = unorm(v[2], 1023), a = unorm(v[3], 3);
        const u32 w = nv_format == 0xD1 ? r | g << 10 | b << 20 | a << 30 : b | g << 10 | r << 20 | a << 30;
        std::memcpy(out, &w, 4);
        return true;
    }
    if (nv_format == 0xCA) { // RGBA16F
        for (int k = 0; k < 4; ++k) { const u16 h = static_cast<u16>(ir::FloatToHalf(v[k])); std::memcpy(out + 2 * k, &h, 2); }
        return true;
    }
    return false;
}
} // namespace

// A vertex's 16 attributes, from the streams.
static void Attributes(const DrawCall& d, AddressSpace& as, u32 vertex, u32 instance, std::array<u32, 4>* to) {
    const auto reg = [&](u32 m) { return d.regs[m / 4]; };
    for (u32 i = 0; i < 16; ++i) {
        to[i] = {0, 0, 0, 0x3F800000};
        const u32 a = reg(0x1160 + 4 * i), s = a & 0x1F;
        if (!(d.stages[1].shader->input_slots >> i & 1) || a & 0x40 || s >= 16 || !(reg(0x1C00 + 16 * s) & 0x1000)) continue;
        const u32 each = reg(0x1880 + 4 * s) & 1 ? instance / std::max(reg(0x1C0C + 16 * s), 1u) : vertex;
        const VkFormat f = VertexAttributeFormat(a);
        u8 raw[16] = {};
        const u64 at = ((u64{reg(0x1C04 + 16 * s) & 0xFF} << 32) | reg(0x1C08 + 16 * s)) + u64{each} * (reg(0x1C00 + 16 * s) & 0xFFF) + ((a >> 7) & 0x3FFF);
        if (f == VK_FORMAT_UNDEFINED || !as.Read(at, raw, VertexFormatBytes(f))) continue;
        DecodeVertex(f, raw, to[i].data());
    }
}

bool CanRunTable(const DrawCall& d, const ColorSurface& c) {
    if (c.pitch || !c.layers.volume || c.width > 64 || c.height > 64 || c.layers.count < 8 || c.layers.count > 64 || c.layers.first_slice) return false;
    if (c.nv_format != 0xD1 && c.nv_format != 0xDF && c.nv_format != 0xCA) return false;
    if (d.mesh || d.indexed || (d.topology != 4 && d.topology != 5) || d.vertex_count < 3 || d.vertex_count > 6 || d.instance_count > 256) return false;
    for (u32 j : {0u, 2u, 3u}) if (d.stages[j].enabled) return false;
    if (d.stages[4].enabled && !Plain(d.stages[4])) return false;
    return Plain(d.stages[1]) && Plain(d.stages[5]) && d.regs;
}

bool Uniform(const ColorSurface& c, const std::vector<u8>& volume) {
    for (u32 z = 0; z < Depth(c); ++z)
        for (u32 y = 0; y < c.height; ++y)
            for (u32 x = 0; x < c.width; ++x)
                if (std::memcmp(&volume[c.bl.Offset(x * c.bpp, y, z)], volume.data(), c.bpp)) return false;
    return true;
}

bool GradesColours(const ColorSurface& c, const std::vector<u8>& volume) {
    if ((c.nv_format != 0xD1 && c.nv_format != 0xDF) || c.width < 8 || c.width != c.height || Depth(c) != c.width) return false;
    const bool red_high = c.nv_format == 0xDF;
    const auto texel = [&](u32 x, u32 y, u32 z) {
        u32 v;
        std::memcpy(&v, &volume[c.bl.Offset(x * 4, y, z)], 4);
        const std::array<i32, 3> t = {static_cast<i32>(v & 1023), static_cast<i32>(v >> 10 & 1023), static_cast<i32>(v >> 20 & 1023)};
        return red_high ? std::array<i32, 3>{t[2], t[1], t[0]} : t;
    };
    const u32 last = c.width - 1;
    const auto black = texel(0, 0, 0), white = texel(last, last, last), red = texel(last, 0, 0), green = texel(0, last, 0), blue = texel(0, 0, last);
    std::array<i32, 3> before = black;
    for (u32 k = 1; k <= last; ++k) { // (a grade may bend a colour back a little)
        const auto now = texel(k, k, k);
        for (u32 i = 0; i < 3; ++i) if (now[i] + 48 < before[i]) return false;
        before = now;
    }
    for (u32 i = 0; i < 3; ++i) if (black[i] > 400 || white[i] < 600) return false;
    return red[0] > black[0] + 150 && green[1] > black[1] + 150 && blue[2] > black[2] + 150 && red[0] > red[2] && green[1] > green[0] - 48 && blue[2] > blue[0];
}

u32 TexelsApart(const ColorSurface& c, const std::vector<u8>& a, const std::vector<u8>& b) {
    u32 n = 0;
    for (u32 z = 0; z < Depth(c); ++z)
        for (u32 y = 0; y < c.height; ++y)
            for (u32 x = 0; x < c.width; ++x) {
                u32 v = 0, w = 0;
                std::memcpy(&v, &a[c.bl.Offset(x * c.bpp, y, z)], 4);
                std::memcpy(&w, &b[c.bl.Offset(x * c.bpp, y, z)], 4);
                bool apart = false;
                for (const u32 s : {0u, 10u, 20u}) apart |= std::abs(static_cast<int>(v >> s & 1023) - static_cast<int>(w >> s & 1023)) > 24;
                n += apart;
            }
    return n;
}

bool RunTable(const DrawCall& d, const ColorSurface& c, AddressSpace& as, std::vector<u8>& volume, std::string& told) {
    const auto reg = [&](u32 m) { return d.regs[m / 4]; };
    ir::Program vp, gp, pp;
    const bool routed = d.stages[4].enabled; // a geometry program names the slice
    for (const u32 j : {1u, 4u, 5u}) {
        if (j == 4 && !routed) continue;
        const shader::CompiledShader& s = *d.stages[j].shader;
        const shader::CompiledShader again = shader::CompileGraphics(s.stage, s.guest, s.iface, shader::DenormMode::Preserve, j == 1 ? &vp : j == 4 ? &gp : &pp);
        if (!again.Ok()) { told += "\n    not run on the processor: " + again.error; return false; }
    }
    const Constants vc(d.stages[1], as), pc(d.stages[5], as), gc(d.stages[routed ? 4 : 1], as);
    // ---- the vertices: the program once for each, in each instance ----
    struct Vertex { float pos[4] = {}; std::map<u32, u32> out; u32 layer = 0; };
    std::vector<std::array<u32, 4>> attributes(u64{d.vertex_count} * 16);
    const u32 first = d.first_vertex + reg(0x1434);
    for (u32 s = 0; s < 16; ++s)
        for (u32 i = 0; i < 16; ++i)
            if ((reg(0x1160 + 4 * i) & 0x5F) == s && d.stages[1].shader->input_slots >> i & 1 && reg(0x1C00 + 16 * s) & 0x1000 && reg(0x1880 + 4 * s) & 1) { told += "\n    not run on the processor: a stream for each instance"; return false; }
    for (u32 v = 0; v < d.vertex_count; ++v) Attributes(d, as, first + v, 0, &attributes[v * 16]);
    std::vector<std::vector<Vertex>> instances(d.instance_count, std::vector<Vertex>(d.vertex_count));
    std::string error;
    for (u32 n = 0; n < d.instance_count; ++n)
        for (u32 v = 0; v < d.vertex_count; ++v) {
            ir::ThreadState t;
            t.cbuf = [&](u32 slot, u32 offset) { return vc.At(slot, offset); };
            t.input = [&](u32 a, u32) -> u32 {
                if (a >= 0x80 && a < 0x180) return attributes[v * 16 + (a - 0x80) / 16][a / 4 % 4];
                return a == 0x2F8 ? d.instance + n : a == 0x2FC ? first + v : 0;
            };
            if (ir::Run(vp, t, 100000, &error) != ir::RunResult::Exit) { told += "\n    not run on the processor: the vertex program: " + error; return false; }
            Vertex& o = instances[n][v];
            for (u32 k = 0; k < 4; ++k) if (const auto it = t.outputs.find(0x70 + 4 * k); it != t.outputs.end()) o.pos[k] = F(it->second);
            if (const auto it = t.outputs.find(0x64); it != t.outputs.end()) o.layer = it->second;
            o.out = std::move(t.outputs);
        }
    const bool by_program = reg(0x15CC) & 0x10000;
    std::vector<std::vector<std::array<Vertex, 3>>> triangles(d.instance_count);
    std::string lost;
    for (u32 n = 0; n < d.instance_count; ++n)
        for (u32 k = 0; k + 2 < d.vertex_count; k += d.topology == 4 ? 3 : 1) {
            std::array<Vertex, 3> tri = {instances[n][k], instances[n][k + 1], instances[n][k + 2]};
            if (routed) {
                ir::ThreadState t;
                t.cbuf = [&](u32 slot, u32 offset) { return gc.At(slot, offset); };
                t.special = [](u32 sr) { return sr == 0x1D ? 3u << 16 : 0u; };
                t.vertex_input = [&](u32 v, u32 a) -> u32 { const auto it = tri[std::min(v, 2u)].out.find(a); return it == tri[std::min(v, 2u)].out.end() ? 0 : it->second; };
                if (ir::Run(gp, t, 100000, &error) != ir::RunResult::Exit) { told += "\n    not run on the processor: the geometry program: " + error; return false; }
                if (!gp.header.passes_through && t.emitted.size() < 3) { lost = "; the geometry program emitted " + std::to_string(t.emitted.size()) + " vertices"; continue; }
                std::array<Vertex, 3> own = tri;
                for (u32 i = 0; i < 3; ++i) {
                    if (gp.header.passes_through) for (const auto& [a, v] : t.outputs) own[i].out[a] = v;
                    else own[i].out = t.emitted[i];
                    for (u32 q = 0; q < 4; ++q) if (const auto it = own[i].out.find(0x70 + 4 * q); it != own[i].out.end()) own[i].pos[q] = F(it->second);
                    const auto it = own[i].out.find(0x64);
                    own[i].layer = it == own[i].out.end() ? 0 : it->second;
                }
                tri = own;
            }
            triangles[n].push_back(std::move(tri));
        }
    char b[200];
    { // what the vertex program is given and gives, for one vertex: a wrong place of the picture comes from one of these
        std::map<u32, u32> constants, inputs;
        ir::ThreadState t;
        t.cbuf = [&](u32 slot, u32 offset) { return constants[slot << 16 | offset] = vc.At(slot, offset); };
        t.input = [&](u32 a, u32) -> u32 { return inputs[a] = a >= 0x80 && a < 0x180 ? attributes[16 + (a - 0x80) / 16][a / 4 % 4] : a == 0x2F8 ? d.instance : a == 0x2FC ? first + 1 : 0; };
        if (d.vertex_count > 1) ir::Run(vp, t, 100000, &error);
        const auto list = [&](const char* what, const std::map<u32, u32>& of) {
            told += what;
            u32 n = 0;
            for (const auto& [at, v] : of) if (n++ < 48) { std::snprintf(b, sizeof b, " %x=%x(%g)", at, v, F(v)); told += b; }
        };
        list("\n    vertex 1: constants", constants);
        list("; inputs", inputs);
        list("; outputs", {t.outputs.begin(), t.outputs.end()});
        std::snprintf(b, sizeof b, "; components missing for the pixel program: %x %x %x", d.stages[5].shader->iface.missing_inputs[0], d.stages[5].shader->iface.missing_inputs[1], d.stages[5].shader->iface.missing_inputs[2]);
        told += b;
    }
    for (const u32 n : {0u, d.instance_count - 1}) {
        std::snprintf(b, sizeof b, "\n    on the processor: instance %u, layer %u:", d.instance + n, !by_program ? reg(0x15CC) & 0xFFFF : triangles[n].empty() ? ~0u : triangles[n][0][0].layer);
        told += b;
        for (const Vertex& v : instances[n]) { std::snprintf(b, sizeof b, " (%g %g %g %g)", v.pos[0], v.pos[1], v.pos[2], v.pos[3]); told += b; }
    }
    std::snprintf(b, sizeof b, "; viewport scale %g %g %g, offset %g %g %g; clip %x %x; scissor %x %x %x; cull %x %x %x; written %x; layer %x; z clip %x %x", F(reg(0xA00)), F(reg(0xA04)), F(reg(0xA08)), F(reg(0xA0C)),
                  F(reg(0xA10)), F(reg(0xA14)), reg(0xFF4), reg(0xFF8), reg(0xE00), reg(0xE04), reg(0xE08), reg(0x1918), reg(0x191C), reg(0x1920), reg(0x1A00), reg(0x15CC), reg(0x193C), reg(0xD7C));
    told += b;
    if (routed) {
        const shader::ShaderHeader& h = gp.header;
        std::snprintf(b, sizeof b, "; a geometry program of %zu bytes that %s (topology %u, %u vertices, %u threads); not passed on: %x %x %x %x", d.stages[4].shader->guest.size(), h.passes_through ? "lets triangles through" : "makes its own",
                      static_cast<u32>(h.output_topology), h.max_output_vertex_count, h.threads_per_input_primitive, reg(0x1240), reg(0x1244), reg(0x1248), reg(0x124C));
        told += b + lost + "; it writes";
        for (const u32 a : gp.outputs) { std::snprintf(b, sizeof b, " %x", a); told += b; }
        told += "; reads";
        for (const auto& [a, mode] : gp.inputs) { (void)mode; std::snprintf(b, sizeof b, " %x", a); told += b; }
        told += "; special registers";
        for (const u32 s : gp.specials) { std::snprintf(b, sizeof b, " %x", s); told += b; }
    }
    // ---- the pixels ----
    const float sx = F(reg(0xA00)), sy = F(reg(0xA04)), ox = F(reg(0xA0C)), oy = F(reg(0xA10));
    std::atomic<u32> next{0}, covered{0};
    std::atomic<bool> failed{false};
    const auto work = [&] {
        for (u32 n; (n = next++) < d.instance_count && !failed;) {
            if (triangles[n].empty()) continue;
            const u32 z = by_program ? triangles[n][0][0].layer : reg(0x15CC) & 0xFFFF;
            if (z >= Depth(c)) continue;
            for (u32 y = 0; y < c.height; ++y)
                for (u32 x = 0; x < c.width; ++x)
                    for (const std::array<Vertex, 3>& one : triangles[n]) {
                        const Vertex* const tri[3] = {&one[0], &one[1], &one[2]};
                        float px[3], py[3];
                        for (int i = 0; i < 3; ++i) { px[i] = tri[i]->pos[0] / tri[i]->pos[3] * sx + ox; py[i] = tri[i]->pos[1] / tri[i]->pos[3] * sy + oy; }
                        const float at_x = static_cast<float>(x) + 0.5f, at_y = static_cast<float>(y) + 0.5f;
                        const float area = (px[1] - px[0]) * (py[2] - py[0]) - (px[2] - px[0]) * (py[1] - py[0]);
                        if (!(std::fabs(area) > 1e-6f)) continue;
                        const float w1 = ((at_x - px[0]) * (py[2] - py[0]) - (px[2] - px[0]) * (at_y - py[0])) / area;
                        const float w2 = ((px[1] - px[0]) * (at_y - py[0]) - (at_x - px[0]) * (py[1] - py[0])) / area;
                        const float w[3] = {1 - w1 - w2, w1, w2};
                        if (w[0] < -1e-5f || w[1] < -1e-5f || w[2] < -1e-5f) continue;
                        ir::ThreadState t;
                        t.cbuf = [&](u32 slot, u32 offset) { return pc.At(slot, offset); };
                        t.input = [&](u32 a, u32 mode) -> u32 {
                            const u32 how = mode & 0xF;
                            if (how == ir::InFragCoord) return std::bit_cast<u32>(a == 0x70 ? at_x : a == 0x74 ? at_y : a == 0x78 ? tri[0]->pos[2] : 1.0f);
                            if (a == 0x64) return z;
                            float sum = 0, q = 0;
                            for (int i = 0; i < 3; ++i) {
                                const auto it = tri[i]->out.find(a);
                                const u32 v = it != tri[i]->out.end() ? it->second : 0;
                                if (how == ir::InRaw) return v;
                                const float r = how == ir::InPerspective ? w[i] / tri[i]->pos[3] : w[i];
                                sum += r * F(v);
                                q += r;
                            }
                            return std::bit_cast<u32>(sum / q);
                        };
                        const ir::RunResult r = ir::Run(pp, t);
                        if (r == ir::RunResult::Kill) break;
                        if (r != ir::RunResult::Exit) { failed = true; return; }
                        float v[4] = {0, 0, 0, 1};
                        for (int i = 0; i < 4; ++i) if (pp.color_reg[0][i] >= 0) v[i] = F(t.r[pp.color_reg[0][i]]);
                        Encode(c.nv_format, v, &volume[c.bl.Offset(x * c.bpp, y, z)]);
                        ++covered;
                        break;
                    }
        }
    };
    std::vector<std::thread> threads;
    for (u32 k = 1; k < std::clamp(std::thread::hardware_concurrency(), 1u, 8u); ++k) threads.emplace_back(work);
    work();
    for (std::thread& t : threads) t.join();
    if (failed) { told += "\n    not run on the processor: the pixel program did not end"; return false; }
    std::snprintf(b, sizeof b, "\n    on the processor: %u pixels, %s", covered.load(), Uniform(c, volume) ? "every texel the same" : "texels differ, as they should");
    told += b;
    for (const u32 q : {0u, 1u, 2u, 3u}) { // texels along the diagonal
        u32 w = 0;
        std::memcpy(&w, &volume[c.bl.Offset((c.width - 1) * q / 3 * c.bpp, (c.height - 1) * q / 3, (Depth(c) - 1) * q / 3)], 4);
        std::snprintf(b, sizeof b, " %08x", w);
        told += b;
    }
    return covered * 2 >= c.width * c.height * Depth(c); // (what a draw leaves out would be whatever was in memory)
}

std::string DescribeDraw(const DrawCall& d, AddressSpace& as, float box[4], bool& inside) {
    inside = false;
    box[0] = box[1] = INFINITY;
    box[2] = box[3] = -INFINITY;
    const auto reg = [&](u32 m) { return d.regs[m / 4]; };
    char b[300];
    std::string s;
    const DrawStage &vs = d.stages[1], &ps = d.stages[5];
    if (!d.regs || !vs.shader || !vs.shader->Ok() || vs.shader->iface.first_program) return s;
    ir::Program vp, pp;
    if (const shader::CompiledShader c = shader::CompileGraphics(vs.shader->stage, vs.shader->guest, vs.shader->iface, shader::DenormMode::Preserve, &vp); !c.Ok()) return s;
    const Constants vc(vs, as);
    std::map<u32, u32> out[3];
    std::string error;
    u32 globals = 0, unmapped = 0;
    std::vector<u32> special(256, 0);
    for (u32 v = 0; v < 256 && v < d.vertex_count; ++v) {
        u32 index = d.first_vertex + v;
        if (d.inline_indices) index = v < d.inline_indices->size() ? (*d.inline_indices)[v] : 0;
        else if (d.indexed) { index = 0; as.Read(d.index_address + u64{d.first_vertex + v} * d.index_size, &index, std::min(d.index_size, 4u)); }
        index += reg(0x1434);
        std::array<std::array<u32, 4>, 16> attribute{};
        Attributes(d, as, index, d.instance, attribute.data());
        ir::ThreadState t;
        t.cbuf = [&](u32 slot, u32 offset) { return vc.At(slot, offset); };
        t.input = [&](u32 a, u32) -> u32 { return a >= 0x80 && a < 0x180 ? attribute[(a - 0x80) / 16][a / 4 % 4] : a == 0x2F8 ? d.instance : a == 0x2FC ? index : 0; };
        t.texture = [](const ir::TexInfo&, const u32*) { return std::array<u32, 4>{0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000}; };
        t.global_read = [&](u64 at, u32& value) { ++globals; if (as.Read(at, &value, 4)) return true; ++unmapped; return false; };
        const ir::RunResult r = ir::Run(vp, t, 200000, &error);
        if (r != ir::RunResult::Exit) return "\n    its vertex program does not end on the processor: " + error;
        const auto at = [&](u32 a) { const auto it = t.outputs.find(a); return it == t.outputs.end() ? a == 0x7C ? 1.0f : 0.0f : F(it->second); }; // (as the console has what is not written)
        const float z = at(0x78), w = at(0x7C);
        inside = (inside || !v) && w > 0 && z <= w && z >= (reg(0x0D7C) & 1 ? 0.0f : -w);
        const float x = at(0x70) / at(0x7C) * F(reg(0xA00)) + F(reg(0xA0C)), y = at(0x74) / at(0x7C) * F(reg(0xA04)) + F(reg(0xA10));
        if (std::isfinite(x) && std::isfinite(y)) { box[0] = std::min(box[0], x); box[1] = std::min(box[1], y); box[2] = std::max(box[2], x); box[3] = std::max(box[3], y); }
        if (v >= 3) continue;
        std::snprintf(b, sizeof b, "%s (%g %g %g %g)", v ? "" : "\n    corners:", at(0x70), at(0x74), at(0x78), at(0x7C));
        s += b;
        out[v] = std::move(t.outputs);
    }
    std::snprintf(b, sizeof b, "; %u vertices of topology %u, from %u%s, within (%g %g) (%g %g)", d.vertex_count, d.topology, d.first_vertex, d.indexed ? " by indices" : "", box[0], box[1], box[2], box[3]);
    s += b;
    for (const auto& [a, v] : out[0]) if (a < 0x70 || (a >= 0x2C0 && a < 0x2E0)) { std::snprintf(b, sizeof b, "%s %x=%x(%g)", a < 0x70 ? "; layer, viewport or point size" : "; clip distance", a, v, F(v)); s += b; }
    s += "; others of the first:";
    u32 n = 0;
    for (const auto& [a, v] : out[0]) if ((a < 0x70 || a >= 0x80) && n++ < 16) { std::snprintf(b, sizeof b, " %x=%x(%g)", a, v, F(v)); s += b; }
    std::snprintf(b, sizeof b, "; %u words of memory read%s%u unmapped", globals, ", ", unmapped);
    s += b;
    if (ps.enabled && ps.shader && ps.shader->Ok() && shader::CompileGraphics(ps.shader->stage, ps.shader->guest, ps.shader->iface, shader::DenormMode::Preserve, &pp).Ok()) {
        const Constants pc(ps, as);
        ir::ThreadState t;
        globals = unmapped = 0;
        t.cbuf = [&](u32 slot, u32 offset) { return pc.At(slot, offset); };
        t.input = [&](u32 a, u32 mode) -> u32 {
            if ((mode & 0xF) == ir::InFragCoord) return 0x3F800000;
            const auto of = [&](u32 v) { const auto it = out[v].find(a); return it == out[v].end() ? 0u : it->second; };
            return (mode & 0xF) == ir::InRaw ? of(0) : std::bit_cast<u32>((F(of(0)) + F(of(1)) + F(of(2))) / 3);
        };
        t.texture = [](const ir::TexInfo&, const u32*) { return std::array<u32, 4>{0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000}; };
        t.global_read = [&](u64 at, u32& value) { ++globals; if (as.Read(at, &value, 4)) return true; ++unmapped; return false; };
        const ir::RunResult r = ir::Run(pp, t, 200000, &error);
        s += "\n    its middle, with white textures:";
        if (r == ir::RunResult::Kill) s += " left out by the program";
        else if (r != ir::RunResult::Exit) s += " the program does not end";
        else for (int k = 0; k < 4; ++k) { std::snprintf(b, sizeof b, " %g", pp.color_reg[0][k] >= 0 ? F(t.r[pp.color_reg[0][k]]) : -1.0f); s += b; }
        std::snprintf(b, sizeof b, "; %u words of memory read, %u unmapped", globals, unmapped);
        s += b;
    }
    std::snprintf(b, sizeof b, "\n    viewport scale %g %g %g, offset %g %g %g; scissor %x %x %x; cull %x %x %x; depth test %x write %x how %x, range %x halves %x clip %x; written %x; layer %x; clip planes %x; origin %x", F(reg(0xA00)), F(reg(0xA04)),
                  F(reg(0xA08)), F(reg(0xA0C)), F(reg(0xA10)), F(reg(0xA14)), reg(0xE00), reg(0xE04), reg(0xE08), reg(0x1918), reg(0x191C), reg(0x1920), reg(0x12CC), reg(0x12E8), reg(0x130C), reg(0xD7C), reg(0x192C), reg(0x193C), reg(0x1A00),
                  reg(0x15CC), reg(0x1510), reg(0x13AC));
    s += b;
    std::snprintf(b, sizeof b, "; blending %x%x: %x %x %x, %x %x %x", reg(0x1360), reg(0x133C), reg(0x1340), reg(0x1344), reg(0x1348), reg(0x134C), reg(0x1350), reg(0x1358));
    return s + b;
}

bool NeutralTable(const ColorSurface& c, std::vector<u8>& volume) {
    if (c.width != 32 || c.height != 32 || Depth(c) != 32 || (c.nv_format != 0xD1 && c.nv_format != 0xDF)) return false;
    const auto shown = [](u32 k) {
        const float light = std::exp2((static_cast<float>(k) / 31 - 444.0f / 1023) * 14) * 0.18f - std::exp2(-444.0f / 1023 * 14) * 0.18f;
        const float x = std::max(light, 0.0f), s = std::clamp(x * (2.51f * x + 0.03f) / (x * (2.43f * x + 0.59f) + 0.14f), 0.0f, 1.0f); // (a common film curve, K. Narkowicz)
        return (s <= 0.0031308f ? 12.92f * s : 1.055f * std::pow(s, 1 / 2.4f) - 0.055f) / 1.05f;
    };
    for (u32 z = 0; z < 32; ++z)
        for (u32 y = 0; y < 32; ++y)
            for (u32 x = 0; x < 32; ++x) {
                const float v[4] = {shown(x), shown(y), shown(z), 0};
                Encode(c.nv_format, v, &volume[c.bl.Offset(x * c.bpp, y, z)]);
            }
    return true;
}

} // namespace nexus::gpu::vk
