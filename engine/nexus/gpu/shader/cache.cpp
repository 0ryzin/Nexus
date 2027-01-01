// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader cache (see cache.h). Original NEXUS code.
#include "common/work.h"
#include "gpu/shader/cache.h"

#include "common/named_thread.h"
#include "shader_version.h"
#include "gpu/shader/ampere.h"
#include "common/quick_hash.h"

#include <thread>
#include <atomic>
#include <algorithm>
#include <fstream>

#include "common/paths.h"
#include "gpu/shader/draw_value.h"
#include "gpu/shader/global_bases.h"

#include <bit>

#include <chrono>
#include <cstdio>
#include <cstring>

#include "gpu/shader/opt.h"
#include "gpu/shader/translate.h"

namespace nexus::gpu::shader {

const u32 kShaderCompilerVersion = NEXUS_SHADER_SOURCE;

namespace {

// FNV-1a, 64 bits: a spreading hash, not a security measure (hits compare the bytes).
struct Hash {
    u64 h = 0xCBF29CE484222325ull;
    void Bytes(const void* p, size_t n) { const u8* b = static_cast<const u8*>(p); for (size_t k = 0; k < n; ++k) { h ^= b[k]; h *= 0x100000001B3ull; } }
    void U32(u32 v) { Bytes(&v, 4); }
    void Str(const std::string& s) { U32(static_cast<u32>(s.size())); Bytes(s.data(), s.size()); }
};

template <typename H> void HashIface(H& h, const StageInterface& i) {
    for (AttrType t : i.vertex_input) h.U32(static_cast<u32>(t));
    for (AttrType t : i.color_output) h.U32(static_cast<u32>(t));
    h.U32(i.cbuf_binding_base);
    h.U32(i.texture_binding_base);
    h.U32(i.y_negate);
    h.U32(i.geometry_input_vertices);
    h.U32(i.tess_domain);
    h.U32(i.tess_spacing);
    h.U32(i.tess_cw);
    h.U32(i.tess_points);
    h.U32(i.global_table_binding);
    h.U32(static_cast<u32>(i.texture_kind.size()));
    for (auto [handle, kind] : i.texture_kind) { h.U32(handle); h.U32(static_cast<u32>(kind)); }
    h.U32(static_cast<u32>(i.texture_buffer.size()));
    for (auto [handle, sources] : i.texture_buffer) { h.U32(handle); h.U32(sources); }
    h.U32(static_cast<u32>(i.texture_rect.size()));
    for (u32 handle : i.texture_rect) h.U32(handle);
    h.U32(i.first_program);
    for (u32 w : i.missing_inputs) h.U32(w);
    if (i.passed != decltype(i.passed){}) for (u32 w : i.passed) h.U32(w);
    if (i.per_primitive != decltype(i.per_primitive){}) for (u32 w : i.per_primitive) h.U32(w);
    if (i.mesh.threads && i.mesh != StageInterface::Mesh{}) {
        for (u32 w : {i.mesh.vertices, i.mesh.primitives, i.mesh.corners, i.mesh.threads, i.mesh.payload_words, i.mesh.shared_bytes}) h.U32(w);
        for (u32 w : i.mesh.of_primitive) h.U32(w);
    }
    h.U32(static_cast<u32>(i.texture_absent.size()));
    for (u32 handle : i.texture_absent) h.U32(handle);
    h.U32(static_cast<u32>(i.texture_compare.size()));
    for (auto [handle, func] : i.texture_compare) { h.U32(handle); h.U32(func); }
    h.U32(static_cast<u32>(i.constants.size()));
    for (auto [at, v] : i.constants) { h.U32(at); h.U32(v); }
    h.U32(static_cast<u32>(i.feedback.size()));
    for (auto [at, a] : i.feedback) { h.U32(at); h.U32(a); }
    for (u32 s : i.feedback_stride) h.U32(s);
    h.U32(i.image_binding);
    h.U32(static_cast<u32>(i.image_shape.size()));
    for (u32 s : i.image_shape) h.U32(s);
    h.U32(i.alpha_func);
    h.U32(std::bit_cast<u32>(i.alpha_ref));
    for (u32 k = 0; k < 3; ++k) h.U32(i.compute_block[k]);
    h.U32(i.compute_local_bytes);
    h.U32(i.compute_shared_bytes);
    h.U32(std::bit_cast<u32>(i.point_size));
    h.U32(u32{i.point_size_program} | u32{i.ignore_layer} << 1 | u32{i.point_origin_bottom} << 2 | u32{i.dual_source} << 3 | u32{i.clip_planes} << 8 | u32{i.position_swizzle} << 16);
    h.U32(i.color_saturate);
    h.U32(u32{i.window_width} | u32{i.window_height} << 16);
    h.U32(u32{i.clip_z} | u32{i.color_broadcast} << 8 | u32{i.flat_colors} << 16 | u32{i.alpha_to_red} << 24);
    if (i.constant_color) { h.U32(0x434F4C52u + i.constant_targets); for (u32 v : i.constant_rgba) h.U32(v); }
    if (i.ampere) h.U32(0x414D5045u);
    if (i.indirect) { h.U32(0x494E4452u + i.ids_keep_base); h.U32(i.base_vertex_word); h.U32(i.base_instance_word); }
}
bool SameIface(const StageInterface& a, const StageInterface& b) {
    return a.constant_color == b.constant_color && a.constant_targets == b.constant_targets && a.constant_rgba == b.constant_rgba && a.indirect == b.indirect && a.ids_keep_base == b.ids_keep_base && a.base_vertex_word == b.base_vertex_word && a.base_instance_word == b.base_instance_word && a.vertex_input == b.vertex_input && a.color_output == b.color_output && a.cbuf_binding_base == b.cbuf_binding_base &&
           a.texture_binding_base == b.texture_binding_base && a.y_negate == b.y_negate && a.geometry_input_vertices == b.geometry_input_vertices &&
           a.tess_domain == b.tess_domain && a.tess_spacing == b.tess_spacing && a.tess_cw == b.tess_cw && a.tess_points == b.tess_points &&
           a.global_table_binding == b.global_table_binding && a.texture_kind == b.texture_kind && a.texture_buffer == b.texture_buffer && a.texture_rect == b.texture_rect && a.texture_absent == b.texture_absent && a.texture_compare == b.texture_compare && a.first_program == b.first_program && a.missing_inputs == b.missing_inputs && a.passed == b.passed &&
           a.image_binding == b.image_binding && a.image_shape == b.image_shape && a.constants == b.constants && a.feedback == b.feedback && a.feedback_stride == b.feedback_stride &&
           a.alpha_func == b.alpha_func && std::bit_cast<u32>(a.alpha_ref) == std::bit_cast<u32>(b.alpha_ref) &&
           std::equal(a.compute_block, a.compute_block + 3, b.compute_block) && a.compute_local_bytes == b.compute_local_bytes &&
           a.compute_shared_bytes == b.compute_shared_bytes && std::bit_cast<u32>(a.point_size) == std::bit_cast<u32>(b.point_size) &&
           a.point_size_program == b.point_size_program && a.ignore_layer == b.ignore_layer && a.point_origin_bottom == b.point_origin_bottom &&
           a.dual_source == b.dual_source && a.clip_planes == b.clip_planes && a.position_swizzle == b.position_swizzle && a.color_saturate == b.color_saturate &&
           a.window_width == b.window_width && a.window_height == b.window_height && a.clip_z == b.clip_z && a.color_broadcast == b.color_broadcast && a.mesh == b.mesh && a.per_primitive == b.per_primitive && a.flat_colors == b.flat_colors && a.alpha_to_red == b.alpha_to_red && a.ampere == b.ampere;
}

constexpr u32 kMagic = 0x4353584E; // "NXSC"
constexpr u32 kFormat = 34; // 34: draws whose counts the card knows; 33: arrays of storage buffers are understood (what was not before is made again); 32: handles that are worked out before the draw; 31: what a geometry program passes on (test build 24 wrote it as 30 already, and read none of the older files: test_shader_cache watches the layout now); 30: which global memory is written; 29: Ampere programs; 28: targets of alpha only; 27: OpenGL's fixed attributes, flat colours; 26: window size, near and far clipping, broadcast colour; 25: handles of several words; 24: position swizzle, colour saturation; 23: unnormalised textures, vertex id, dual source, clip planes; 22: constant buffer sizes; 21: transform feedback; 20: jump tables; 19: storage images; 18: point size, layer and point origin choices, layer and viewport outputs; 16: texture buffers; 17: multisampled textures; 2: texture binding base, Y direction, geometry input; 3: tessellation state; 4: global table binding;
                            // 5: the program's textures, global and local memory use; 6: constant buffers and input slots used; 7: front-face input; 8: integer texture handles; 9: alpha test; 10: global memory base pointers; 11: compute; 12: biased sampling outside pixel programs;
                            // 13: shared memory of exactly the declared size; 14: a sorted global memory table of any length;
                            // 15: point size for draws of points

struct Writer {
    std::vector<u8> d;
    void U32(u32 v) { const u8* p = reinterpret_cast<const u8*>(&v); d.insert(d.end(), p, p + 4); }
    void U64(u64 v) { const u8* p = reinterpret_cast<const u8*>(&v); d.insert(d.end(), p, p + 8); }
    void Bytes(const void* p, size_t n) { if (!n) return; const u8* b = static_cast<const u8*>(p); d.insert(d.end(), b, b + n); }
    void Str(const std::string& s) { U32(static_cast<u32>(s.size())); Bytes(s.data(), s.size()); }
};
struct Reader {
    const std::vector<u8>& d;
    size_t at = 0;
    bool ok = true;
    bool Take(void* p, size_t n) {
        if (!ok || n > d.size() - at) { ok = false; return false; }
        if (n) std::memcpy(p, d.data() + at, n); // (an empty field: p may be null)
        at += n;
        return true;
    }
    u32 U32() { u32 v = 0; Take(&v, 4); return v; }
    u64 U64() { u64 v = 0; Take(&v, 8); return v; }
    std::string Str(u32 max) { const u32 n = U32(); if (!ok || n > max) { ok = false; return {}; } std::string s(n, '\0'); Take(s.data(), n); return s; }
};

} // namespace

ir::LiveAtExit LiveOutputs(const ir::Program& p) {
    ir::LiveAtExit live; // vertex and geometry outputs are stores; pixel outputs are registers
    for (const auto& t : p.color_reg) for (int r : t) if (r >= 0) live.regs[r] = true;
    if (p.sample_mask_reg >= 0) live.regs[p.sample_mask_reg] = true;
    if (p.depth_reg >= 0) live.regs[p.depth_reg] = true;
    return live;
}

CompiledShader CompileGraphics(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, DenormMode denorm, ir::Program* program) {
    CompiledShader out;
    out.stage = stage;
    out.iface = iface;
    out.guest = guest;
    const bool compute = stage == SpirvStage::Compute; // compute programs have no header
    const u32 head = compute ? 0u : iface.ampere ? kAmpereHeader : ShaderHeader::kSize; // from a program to its code
    const auto cfg_of = [&iface](const CodeReader& r, u32 size, const ConstantReader& c) { Cfg g = iface.ampere ? BuildAmpereCfg(r, size, c) : BuildCfg(r, 8, size, c); g.texture_pool = iface.texture_pool; return g; };
    if (guest.size() < head + 8) { out.error = "program shorter than its header"; return out; }
    ShaderHeader header;
    if (!compute) {
        u32 words[20];
        std::memcpy(words, guest.data(), ShaderHeader::kSize);
        if (std::string e = ParseShaderHeader(words, header); !e.empty()) { out.error = "shader header: " + e; return out; }
        if (stage == SpirvStage::Task || stage == SpirvStage::Mesh) {
            header.mesh = stage == SpirvStage::Task ? ShaderHeader::Mesh::Task : ShaderHeader::Mesh::Mesh;
            header.shared_bytes = iface.mesh.shared_bytes;
        }
    }
    if (iface.flat_colors)
        for (u32 slot : {32u, 33u})
            for (PixelImap& m : header.pixel_input_mode[slot]) if (m != PixelImap::Unused) m = PixelImap::Constant;
    ir::Program first; // vertex program A
    if (iface.first_program) {
        if (stage != SpirvStage::Vertex || iface.first_program < head + 8 || iface.first_program > guest.size() - head - 8) {
            out.error = "vertex program A: a bad size";
            return out;
        }
        CodeReader read_a = [&guest, &iface, head](u32 o, u64& w) {
            if (o + 8 > iface.first_program - head) return false;
            std::memcpy(&w, guest.data() + head + o, 8);
            return true;
        };
        ConstantReader constants_a = [&iface](u32 slot, u32 offset, u32& v) {
            auto it = iface.constants.find(slot << 16 | (offset & 0xFFFF));
            if (it != iface.constants.end()) v = it->second;
            return it != iface.constants.end();
        };
        first = Translate(cfg_of(read_a, iface.first_program - head, constants_a), read_a, header);
        if (!first.Translated()) { out.error = "vertex program A: " + first.unsupported[0].what; return out; }
        u32 words[20];
        std::memcpy(words, guest.data() + iface.first_program, ShaderHeader::kSize);
        if (std::string e = ParseShaderHeader(words, header); !e.empty()) { out.error = "shader header: " + e; return out; }
    }
    const u8* code = guest.data() + iface.first_program + head;
    const u32 code_size = static_cast<u32>(guest.size() - iface.first_program - head);
    CodeReader read = [code, code_size](u32 o, u64& w) {
        if (o + 8 > code_size) return false;
        std::memcpy(&w, code + o, 8);
        return true;
    };
    ConstantReader constants = [&iface](u32 slot, u32 offset, u32& v) {
        auto it = iface.constants.find(slot << 16 | (offset & 0xFFFF));
        if (it == iface.constants.end()) return false;
        v = it->second;
        return true;
    };
    ir::Program p = compute ? Translate(cfg_of(read, code_size, constants), read, iface.compute_local_bytes, iface.compute_shared_bytes, iface.image_shape)
                            : Translate(cfg_of(read, code_size, constants), read, header, iface.image_shape);
    if (!p.Translated()) {
        out.error = p.unsupported[0].what;
        if (p.unsupported.size() > 1) out.error += " (and " + std::to_string(p.unsupported.size() - 1) + " more)";
        for (auto [h, b] : p.textures) out.textures.push_back({h, b}); // (which pictures it was given: Compute::NetworkStandIn)
        out.images = p.images;
        out.handle_exprs = p.handle_exprs;
        return out;
    }
    if (stage == SpirvStage::Mesh) // (it writes them as memory)
        for (u32 a : OutputMap(header)) if (a != 0x60 && a != 0x64 && a != 0x68) p.outputs.insert(a);
    if (iface.first_program)
        if (std::string e = ir::Join(first, p); !e.empty()) { out.error = "vertex programs A and B: " + e; return out; }
    const auto generic = [](u32 key) { return !(key & ir::kPatchKey) && Varying(key & 0xFFFF); };
    for (auto [key, mode] : p.inputs) if (generic(key)) out.generic_inputs[((key & 0xFFFF) - 0x80) / 128] |= 1u << ((key & 0xFFFF) - 0x80) / 4 % 32;
    for (u32 key : p.outputs) if (generic(key)) out.generic_outputs[((key & 0xFFFF) - 0x80) / 128] |= 1u << ((key & 0xFFFF) - 0x80) / 4 % 32;
    if (iface.missing_inputs != decltype(iface.missing_inputs){} && stage != SpirvStage::Vertex) {
        const auto missing = [&](u32 a) { return Varying(a) && (iface.missing_inputs[(a - 0x80) / 128] >> ((a - 0x80) / 4 % 32) & 1); };
        for (ir::Inst& in : p.insts)
            if (in.op == ir::Opcode::GetInput && !(in.aux & (ir::InPatch | ir::InOutput)) && missing(in.imm)) {
                in.op = ir::Opcode::Imm;
                in.imm = in.imm % 16 == 12 ? 0x3F800000u : 0;
                in.nargs = 0;
                in.aux = 0;
            }
        std::erase_if(p.inputs, [&](const auto& i) { return generic(i.first) && missing(i.first & 0xFFFF); });
    }
    if (stage == SpirvStage::Mesh)
        for (u32 a : iface.mesh.of_primitive) if (generic(a)) out.generic_outputs[(a - 0x80) / 128] |= 1u << (a - 0x80) / 4 % 32;
    if (stage == SpirvStage::Geometry && header.passes_through) // what goes on beside the program's own (EmitSpirv does it)
        for (u32 k = 0; k < iface.passed.size(); ++k) out.generic_outputs[k] |= iface.passed[k];
    if (program) *program = p;
    ir::Optimize(p, LiveOutputs(p));
    SpirvResult r = EmitSpirv(p, stage, denorm, &iface);
    out.global_hints = r.global_hints;
    out.uses_pool = p.uses_pool;
    if (!r.error.empty()) { out.error = "SPIR-V: " + r.error; return out; }
    if (std::string e = CheckSpirvStructure(r.words); !e.empty()) { out.error = "SPIR-V structure: " + e; return out; }
    out.spirv = std::move(r.words);
    if (const char* to = std::getenv("NEXUS_SPIRV_OUT"); to && (stage == SpirvStage::Task || stage == SpirvStage::Mesh || out.uses_pool || iface.per_primitive != decltype(iface.per_primitive){})) { // for spirv-val
        static std::atomic<u32> n{0};
        std::ofstream(std::string(to) + "/mesh" + std::to_string(n++) + ".spv", std::ios::binary).write(reinterpret_cast<const char*>(out.spirv.data()), static_cast<std::streamsize>(out.spirv.size() * 4));
    }
    for (auto [h, b] : p.textures) out.textures.push_back({h, b});
    out.images = p.images;
    out.handle_exprs = p.handle_exprs;
    out.array_handles = p.array_handles;
    out.uses_global = p.uses_global;
    out.local_bytes = p.local_bytes;
    for (u32 i = 0; i < p.cbufs_used.size(); ++i) if (p.cbufs_used[i]) out.cbufs_used |= 1u << i;
    for (const ir::Block& b : p.blocks)
        for (u32 id : b.code) {
            const ir::Inst& in = p.insts[id];
            if (in.op != ir::Opcode::GetCbuf) continue;
            const ir::Inst& off = p.insts[in.args[0]];
            const u32 need = off.op == ir::Opcode::Imm ? std::min((off.imm | 15u) + 1, 0x10000u) : 0x10000u;
            for (u32 k = in.imm; k < (in.nargs > 1 ? out.cbuf_bytes.size() : in.imm + 1); ++k) out.cbuf_bytes[k] = std::max(out.cbuf_bytes[k], off.imm > 0xFFFFFFF0u ? 0x10000u : need);
        }
    for (auto [key, mode] : p.inputs) {
        (void)mode;
        const u32 a = key & 0xFFFF;
        if (key & ir::kPatchKey) continue;
        if (a >= 0x80 && a < 0x280) out.input_slots |= 1u << ((a - 0x80) / 16);
        if (a == 0x3FC && stage == SpirvStage::Fragment) out.reads_front_face = true;
        if (a == 0x2FC && stage == SpirvStage::Vertex) out.reads_vertex_id = true;
        if (a == 0x2F8 && stage == SpirvStage::Vertex) out.reads_instance_id = true;
    }
    for (u32 a : iface.mesh.of_primitive) {
        if (stage != SpirvStage::Mesh) break;
        if (a == 0x64) out.writes_layer = !iface.ignore_layer;
        if (a == 0x68) out.writes_viewport = true;
    }
    if (stage != SpirvStage::Fragment && stage != SpirvStage::TessControl)
        for (u32 a : p.outputs) {
            if (a == 0x64) out.writes_layer = !iface.ignore_layer;
            if (a == 0x68) out.writes_viewport = true;
        }
    for (const ir::Block& b : p.blocks)
        for (u32 id : b.code) {
            if (p.insts[id].op == ir::Opcode::Vote) out.uses_vote = true;
            if (p.insts[id].op == ir::Opcode::Ballot) out.uses_lanes = true;
            if (p.insts[id].op == ir::Opcode::Wide || p.insts[id].op == ir::Opcode::WideCmp) out.uses_float64 = true;
            if (p.insts[id].op == ir::Opcode::GetSpecial && (p.insts[id].imm == 0 || (p.insts[id].imm >= 0x38 && p.insts[id].imm <= 0x3C))) out.uses_lanes = true;
            if (p.insts[id].op == ir::Opcode::Shuffle) (p.insts[id].imm ? out.uses_quad : out.uses_shuffle) = true;
            if (p.insts[id].op == ir::Opcode::GetInput && ((p.insts[id].aux & ir::InOffset) || ((p.insts[id].aux & ir::InCentroid) && !(p.inputs.at(p.insts[id].imm) & ir::InCentroid)))) out.interpolates_at_offset = true;
        }
    if (p.uses_global) {
        const GlobalBases g = FindGlobalBases(p);
        out.global_bases.assign(g.bases.begin(), g.bases.end());
        out.global_images.assign(g.images.begin(), g.images.end());
        out.global_unresolved = g.unresolved;
        out.global_written = g.written;
        out.global_images_written = g.written_images;
        out.global_stores_anywhere = g.stores_anywhere;
        for (const ir::Inst& in : p.insts)
            if (in.op == ir::Opcode::GlobalStore || in.op == ir::Opcode::GlobalAtomic) out.global_writes = true;
    }
    return out;
}

u64 ShaderCache::Key(const CacheConfig& c, SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface) {
    Hash h;
    h.U32(c.compiler_version);
    h.U32(static_cast<u32>(c.denorm));
    h.Str(c.device);
    h.U32(static_cast<u32>(c.gather_nudge) | static_cast<u32>(c.wide_lanes) << 1 | static_cast<u32>(c.direct_images) << 2 | static_cast<u32>(c.texture_pool) << 3);
    h.U32(static_cast<u32>(stage));
    HashIface(h, iface);
    h.U32(static_cast<u32>(guest.size()));
    h.Bytes(guest.data(), guest.size());
    return h.h;
}

u64 ShaderCache::HashCode(const std::vector<u8>& guest) {
    QuickHash h;
    h.U32(static_cast<u32>(guest.size()));
    h.Bytes(guest.data(), guest.size());
    return h.h ? h.h : 1;
}
u64 ShaderCache::Quick(SpirvStage stage, u64 code_hash, const StageInterface& iface) {
    QuickHash h;
    h.h = QuickHash::Mix(h.h, code_hash);
    h.U32(static_cast<u32>(stage));
    HashIface(h, iface);
    return h.h;
}

void NoteFlatInputs(CompiledShader& ps) {
    ps.flat_inputs = false;
    if (ps.stage == SpirvStage::Mesh && ps.guest.size() >= ShaderHeader::kSize) { // (as Emitter::DeclareMesh)
        u32 w[ShaderHeader::kSize / 4];
        std::memcpy(w, ps.guest.data(), sizeof w);
        ShaderHeader h;
        const StageInterface::Mesh& m = ps.iface.mesh;
        if (ParseShaderHeader(w, h).empty())
            ps.mesh_bytes = 128 * ((m.vertices + 31) / 32 * static_cast<u32>(OutputMap(h).size()) + (m.primitives + 31) / 32 * static_cast<u32>(m.of_primitive.size())) + 4 * m.primitives * m.corners + 4 + m.shared_bytes;
    }
    if (ps.stage != SpirvStage::Fragment) return;
    ps.flat_inputs = true; // (what cannot be read is taken as having some)
    if (ps.guest.size() < ShaderHeader::kSize) return;
    u32 w[ShaderHeader::kSize / 4];
    std::memcpy(w, ps.guest.data(), sizeof w);
    ShaderHeader h;
    if (!ParseShaderHeader(w, h).empty()) return;
    for (u32 slot = 0; slot < 32; ++slot)
        if (ps.input_slots >> slot & 1)
            for (u32 c = 0; c < 4; ++c)
                if (h.pixel_input_mode[slot][c] == PixelImap::Constant) return;
    for (u32 slot = 32; slot < kVaryingSlots; ++slot)
        for (PixelImap m : h.pixel_input_mode[slot])
            if (m == PixelImap::Constant || (m != PixelImap::Unused && slot < 36 && ps.iface.flat_colors)) return;
    ps.flat_inputs = false;
}

std::string Describe(const CompiledShader& s) {
    u32 loops = 0, choices = 0, barriers = 0, atomics = 0;
    for (size_t k = 5; k < s.spirv.size() && s.spirv[k] >> 16; k += s.spirv[k] >> 16) {
        const u32 op = s.spirv[k] & 0xFFFF;
        loops += op == 246;    // OpLoopMerge
        choices += op == 247;  // OpSelectionMerge
        barriers += op == 224; // OpControlBarrier
        atomics += op >= 227 && op <= 242;
    }
    std::string out = std::to_string(s.guest.size()) + " bytes, " + std::to_string(loops) + " loops, " + std::to_string(choices) + " selections, " + std::to_string(barriers) + " barriers, " + std::to_string(atomics) + " atomics, " +
                      std::to_string(s.textures.size()) + " textures, " + std::to_string(s.images.size()) + " images (";
    for (const ir::ImageUse& i : s.images) out += std::string(i.query ? "size of " : "") + (i.buffer ? "buffer" : i.dim == ir::TexDim::D3 ? "3D" : i.dim == ir::TexDim::D1 ? "1D" : "2D") + (i.array ? " array" : "") + (i.typed ? " typed " : " raw ");
    out += "), " + std::to_string(s.global_bases.size()) + " buffers" + (s.global_writes ? " (writes)" : "") + (s.uses_vote ? ", vote" : "") + (s.uses_shuffle ? ", shuffle" : "") + (s.uses_lanes ? ", lanes" : "") + ", local " + std::to_string(s.local_bytes);
    if (s.stage != SpirvStage::Compute) return out;
    out += ", shared " + std::to_string(s.iface.compute_shared_bytes) + ", block " + std::to_string(s.iface.compute_block[0]) + "x" + std::to_string(s.iface.compute_block[1]) + "x" + std::to_string(s.iface.compute_block[2]);
    if (s.iface.ampere) return out;
    std::map<std::string, u32> names;
    for (size_t at = 8; at + 8 <= s.guest.size(); at += 8) {
        if (at % 32 == 0) continue; // (scheduling)
        u64 raw = 0;
        std::memcpy(&raw, s.guest.data() + at, 8);
        ++names[OpName(Decode(raw).op)];
    }
    out += ":";
    for (const auto& [name, n] : names) out += " " + name + " " + std::to_string(n);
    return out;
}

void ShaderCache::Suspect(u64 key, u32 version, const std::string& why) { suspects_.push_back({key, version, why}); }

std::shared_ptr<const CompiledShader> ShaderCache::Get(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 code_hash) {
    auto found = Find(stage, guest, iface, code_hash);
    if (suspects_.empty() || !found->Ok()) return found;
    std::lock_guard<std::mutex> l(lock_);
    const auto [it, first] = judged_.try_emplace(found->cache_key);
    if (first)
        for (const Suspected& s : suspects_) {
            CacheConfig then = config_;
            then.compiler_version = s.version;
            if ((s.version == config_.compiler_version ? found->cache_key : Key(then, stage, guest, iface)) != s.key) continue;
            auto refused = std::make_shared<CompiledShader>();
            refused->stage = stage;
            refused->error = "left out, because the graphics card stopped in it before (" + (s.why.empty() ? std::string("nothing more is known") : s.why) + "). It has " + Describe(*found);
            refused->cache_key = found->cache_key;
            it->second = refused;
            break;
        }
    return it->second ? it->second : found;
}
std::shared_ptr<const CompiledShader> ShaderCache::Look(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 quick, u64 code_hash) {
    auto [lo, hi] = quick_.equal_range(quick);
    for (auto it = lo; it != hi; ++it) {
        Quicker& q = it->second;
        const CompiledShader& e = *q.shader;
        if (e.stage != stage || e.guest.size() != guest.size() || !SameIface(e.iface, iface)) continue;
        if (code_hash && q.same == code_hash) return q.shader; // (compared before: programs are tens of KiB, and asked for at every draw)
        if (e.guest != guest) continue;
        q.same = code_hash;
        return q.shader;
    }
    if (lo != hi) ++stats_.collisions;
    return nullptr;
}
std::shared_ptr<const CompiledShader> ShaderCache::Find(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 code_hash) {
    const u64 quick = Quick(stage, code_hash ? code_hash : HashCode(guest), iface);
    {
        std::unique_lock<std::mutex> l(lock_);
        if (auto e = Look(stage, guest, iface, quick, code_hash)) { ++stats_.hits; return e; }
        if (const auto p = pending_.find(quick); p != pending_.end()) { // another thread has it: it is waited for, or taken from it
            const std::shared_ptr<Job> j = p->second;
            if (j->started) {
                finished_.wait(l, [&] { return j->done; });
                if (auto e = Look(stage, guest, iface, quick, code_hash)) { ++stats_.hits; return e; }
            } else {
                jobs_.erase(std::find(jobs_.begin(), jobs_.end(), j));
                pending_.erase(p);
            }
        }
        ++stats_.misses;
    }
    return Make(stage, guest, iface, quick, false);
}
std::shared_ptr<const CompiledShader> ShaderCache::Make(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 quick, bool apart) {
    StageInterface on_device = iface;
    on_device.gather_nudge = config_.gather_nudge;
    on_device.wide_lanes = config_.wide_lanes;
    on_device.direct_images = config_.direct_images;
    on_device.texture_pool = config_.texture_pool;
    const auto from = std::chrono::steady_clock::now();
    auto compiled = std::make_shared<CompiledShader>(CompileGraphics(stage, guest, on_device, config_.denorm));
    const u64 key = compiled->cache_key = Key(config_, stage, guest, iface);
    NoteFlatInputs(*compiled);
    std::lock_guard<std::mutex> l(lock_);
    const u64 took = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
    if (!apart) { // (the time is what the renderer waited)
        stats_.compile_ns += took;
        Work::Did(Work::Programs, took);
    }
    entries_.emplace(key, compiled);
    quick_.emplace(quick, Quicker{compiled});
    return compiled;
}
void ShaderCache::Help() {
    AfterTheGame();
    std::unique_lock<std::mutex> l(lock_);
    for (;;) {
        work_.wait(l, [&] { return stop_ || !jobs_.empty(); });
        if (stop_) return;
        const std::shared_ptr<Job> j = std::move(jobs_.front());
        jobs_.pop_front();
        j->started = true;
        const u64 quick = Quick(j->stage, j->code_hash, j->iface);
        l.unlock();
        try {
            Make(j->stage, j->guest, j->iface, quick, true);
            l.lock();
        } catch (const std::exception& e) {
            auto refused = std::make_shared<CompiledShader>();
            refused->stage = j->stage;
            refused->guest = j->guest;
            refused->iface = j->iface;
            refused->error = std::string("the compiler failed: ") + e.what();
            l.lock();
            quick_.emplace(quick, Quicker{std::move(refused)}); // (not in the file)
        }
        j->done = true;
        pending_.erase(quick);
        finished_.notify_all();
    }
}
std::shared_ptr<const CompiledShader> ShaderCache::GetOrLater(SpirvStage stage, const std::vector<u8>& guest, const StageInterface& iface, u64 code_hash, bool wait_a_little) {
    if (!code_hash) code_hash = HashCode(guest);
    const u64 quick = Quick(stage, code_hash, iface);
    {
        std::unique_lock<std::mutex> l(lock_);
        if (!Look(stage, guest, iface, quick, code_hash)) {
            auto& j = pending_[quick];
            const bool first = !j;
            const auto from = std::chrono::steady_clock::now();
            if (first) {
                j = std::make_shared<Job>(Job{stage, guest, iface, code_hash});
                ++stats_.misses;
                if (threads_.empty())
                    for (unsigned k = 0, n = std::clamp(std::thread::hardware_concurrency() / 3, 1u, 6u); k < n; ++k) threads_.emplace_back([this] { Help(); });
                jobs_.push_back(j);
                work_.notify_one();
            }
            const std::shared_ptr<Job> mine = j; // (it leaves pending_ when it is done)
            if (const auto left = wait_a_little ? patience.Left() : Patience::ns(first ? 1000000 : 0); left.count() > 0) finished_.wait_for(l, left, [&] { return mine->done; });
            const auto waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from);
            if (wait_a_little) patience.Spend(waited);
            stats_.compile_ns += static_cast<u64>(waited.count());
            Work::Did(Work::Programs, static_cast<u64>(waited.count()));
            if (!mine->done) { ++left_out; return nullptr; }
        }
    }
    return Get(stage, guest, iface, code_hash);
}
ShaderCache::~ShaderCache() {
    { std::lock_guard<std::mutex> l(lock_); stop_ = true; }
    work_.notify_all();
    for (std::thread& t : threads_) t.join();
}

bool ShaderCache::Save(const std::string& path, std::string* error) const {
    Writer w;
    w.U32(kMagic);
    w.U32(kFormat);
    w.U32(config_.compiler_version);
    w.U32(static_cast<u32>(config_.denorm));
    w.Str(config_.device);
    {
        std::lock_guard<std::mutex> l(lock_);
        w.U32(static_cast<u32>(entries_.size()));
        for (const auto& [key, e] : entries_) {
            Writer x;
            x.U32(static_cast<u32>(e->stage));
            for (AttrType t : e->iface.vertex_input) x.U32(static_cast<u32>(t));
            for (AttrType t : e->iface.color_output) x.U32(static_cast<u32>(t));
            x.U32(e->iface.cbuf_binding_base);
            x.U32(e->iface.texture_binding_base);
            x.U32(e->iface.y_negate);
            x.U32(e->iface.geometry_input_vertices);
            x.U32(e->iface.tess_domain);
            x.U32(e->iface.tess_spacing);
            x.U32(e->iface.tess_cw);
            x.U32(e->iface.tess_points);
            x.U32(e->iface.global_table_binding);
            x.U32(static_cast<u32>(e->iface.texture_kind.size()));
            for (auto [handle, kind] : e->iface.texture_kind) { x.U32(handle); x.U32(static_cast<u32>(kind)); }
            x.U32(static_cast<u32>(e->iface.texture_buffer.size()));
            for (auto [handle, sources] : e->iface.texture_buffer) { x.U32(handle); x.U32(sources); }
            x.U32(static_cast<u32>(e->iface.texture_rect.size()));
            for (u32 handle : e->iface.texture_rect) x.U32(handle);
            x.U32(e->iface.first_program);
            x.U32(u32{e->iface.ampere} | u32{e->iface.indirect} << 1 | u32{e->iface.ids_keep_base} << 2);
            if (e->iface.indirect) { x.U32(e->iface.base_vertex_word); x.U32(e->iface.base_instance_word); }
            for (u32 w : e->iface.missing_inputs) x.U32(w);
            for (u32 w : e->iface.passed) x.U32(w);
            for (u32 w : e->generic_inputs) x.U32(w);
            for (u32 w : e->generic_outputs) x.U32(w);
            x.U32(static_cast<u32>(e->iface.texture_absent.size()));
            for (u32 handle : e->iface.texture_absent) x.U32(handle);
            x.U32(static_cast<u32>(e->iface.texture_compare.size()));
            for (auto [handle, func] : e->iface.texture_compare) { x.U32(handle); x.U32(func); }
            x.U32(static_cast<u32>(e->iface.constants.size()));
            for (auto [at, v] : e->iface.constants) { x.U32(at); x.U32(v); }
            x.U32(static_cast<u32>(e->iface.feedback.size()));
            for (auto [at, a] : e->iface.feedback) { x.U32(at); x.U32(a); }
            for (u32 s : e->iface.feedback_stride) x.U32(s);
            x.U32(e->iface.image_binding);
            x.U32(static_cast<u32>(e->iface.image_shape.size()));
            for (u32 s : e->iface.image_shape) x.U32(s);
            x.U32(e->iface.alpha_func | u32{e->iface.constant_color} << 3 | e->iface.constant_targets << 4);
            if (e->iface.constant_color) for (u32 v : e->iface.constant_rgba) x.U32(v);
            x.U32(std::bit_cast<u32>(e->iface.alpha_ref));
            for (u32 k = 0; k < 3; ++k) x.U32(e->iface.compute_block[k]);
            x.U32(e->iface.compute_local_bytes);
            x.U32(e->iface.compute_shared_bytes);
            x.U32(std::bit_cast<u32>(e->iface.point_size));
            x.U32(u32{e->iface.point_size_program} | u32{e->iface.ignore_layer} << 1 | u32{e->iface.point_origin_bottom} << 2 | u32{e->iface.dual_source} << 3 | u32{e->iface.clip_planes} << 8 | u32{e->iface.position_swizzle} << 16);
            x.U32(e->iface.color_saturate);
            x.U32(u32{e->iface.window_width} | u32{e->iface.window_height} << 16);
            x.U32(u32{e->iface.clip_z} | u32{e->iface.color_broadcast} << 8 | u32{e->iface.flat_colors} << 16 | u32{e->iface.alpha_to_red} << 24);
            x.U32(static_cast<u32>(e->guest.size()));
            x.Bytes(e->guest.data(), e->guest.size());
            x.U32(static_cast<u32>(e->spirv.size()));
            x.Bytes(e->spirv.data(), e->spirv.size() * 4);
            x.Str(e->error);
            x.U32(static_cast<u32>(e->textures.size()));
            for (auto [h, b] : e->textures) { x.U32(h); x.U32(static_cast<u32>(b.dim)); x.U32(b.array); x.U32(b.shadow); x.U32(b.ms); }
            x.U32(static_cast<u32>(e->images.size()));
            for (const ir::ImageUse& u : e->images) { x.U32(u.handle); x.U32(static_cast<u32>(u.dim) | u32{u.array} << 2 | u32{u.buffer} << 3 | u32{u.typed} << 4 | u32{u.query} << 5); }
            x.U32(static_cast<u32>(e->global_images.size()));
            for (u32 i : e->global_images) x.U32(i);
            x.U32(static_cast<u32>(e->array_handles.size()));
            for (u32 handle : e->array_handles) x.U32(handle);
            x.U32(static_cast<u32>(e->handle_exprs.size()));
            for (const ir::HandleExpr& h : e->handle_exprs) {
                x.U32(static_cast<u32>(h.terms.size()));
                for (const auto& t : h.terms) { x.U32(t.slot); x.U32(t.offset); x.U32(t.mask); x.U32(static_cast<u32>(t.shift)); }
                x.U32(h.constant);
                x.U32(static_cast<u32>(h.steps.size()));
                for (const ir::ValueStep& s : h.steps) { x.U32(static_cast<u32>(s.op)); x.U32(s.imm); for (u32 a : s.args) x.U32(a); }
            }
            x.U32(e->uses_global);
            x.U32(e->local_bytes);
            x.U32(e->cbufs_used);
            for (u32 b : e->cbuf_bytes) x.U32(b);
            x.U32(e->input_slots);
            x.U32(u32{e->reads_front_face} | u32{e->writes_layer} << 1 | u32{e->writes_viewport} << 2 | u32{e->uses_vote} << 3 | u32{e->interpolates_at_offset} << 4 | u32{e->reads_vertex_id} << 5 |
                  u32{e->uses_lanes} << 6 | u32{e->uses_shuffle} << 7 | u32{e->uses_quad} << 8 | u32{e->uses_float64} << 9 | u32{e->uses_pool} << 10 | u32{e->reads_instance_id} << 11);
            x.U32(static_cast<u32>(e->global_bases.size()));
            for (auto [slot, off] : e->global_bases) { x.U32(slot); x.U32(off); }
            x.U32(static_cast<u32>(e->global_hints.size()));
            for (auto [slot, off] : e->global_hints) { x.U32(slot); x.U32(off); }
            x.Str(e->global_unresolved);
            x.U32(u32{e->global_writes} | u32{e->global_stores_anywhere} << 1);
            for (const auto& b : e->global_bases) x.U32(static_cast<u32>(e->global_written.count(b)));
            for (u32 i : e->global_images) x.U32(static_cast<u32>(e->global_images_written.count(i)));
            if (const StageInterface& f = e->iface; f.mesh != StageInterface::Mesh{} || f.per_primitive != decltype(f.per_primitive){}) { // (the few programs around mesh programs)
                for (u32 v : {f.mesh.vertices, f.mesh.primitives, f.mesh.corners, f.mesh.threads, f.mesh.payload_words, f.mesh.shared_bytes, static_cast<u32>(f.mesh.of_primitive.size())}) x.U32(v);
                for (u32 v : f.mesh.of_primitive) x.U32(v);
                for (u32 v : f.per_primitive) x.U32(v);
            }
            Hash h;
            h.Bytes(x.d.data(), x.d.size());
            w.U64(key);
            w.U32(static_cast<u32>(x.d.size()));
            w.U64(h.h);
            w.Bytes(x.d.data(), x.d.size());
        }
    }
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(PathOf(tmp), std::ios::binary);
        f.write(reinterpret_cast<const char*>(w.d.data()), static_cast<std::streamsize>(w.d.size()));
        if (!f.flush()) { if (error) *error = "cannot write " + tmp; return false; }
    }
    std::error_code ec;
    std::filesystem::rename(PathOf(tmp), PathOf(path), ec); // replaced in one step, on Windows too
    if (ec) {
        std::filesystem::remove(PathOf(tmp), ec);
        if (error) *error = "cannot write " + path;
        return false;
    }
    return true;
}

bool ShaderCache::Load(const std::string& path, std::string* reason, const std::function<void(u32, u32)>& progress) {
    auto fail = [&](const std::string& why) {
        if (reason) *reason = why;
        std::lock_guard<std::mutex> l(lock_);
        ++stats_.rejected_files;
        return false;
    };
    std::vector<u8> d;
    {
        std::ifstream f(PathOf(path), std::ios::binary | std::ios::ate);
        if (!f) { if (reason) *reason = "no cache file"; return false; }
        d.resize(static_cast<size_t>(f.tellg()));
        f.seekg(0);
        if (!d.empty() && !f.read(reinterpret_cast<char*>(d.data()), static_cast<std::streamsize>(d.size()))) return fail("cannot be read");
    }
    Reader r{d};
    if (r.U32() != kMagic || !r.ok) return fail("not a NEXUS shader cache");
    const u32 format = r.U32();
    if (format != kFormat && format != 33 && format != 32 && format != 31 && format != 30) return fail("cache format " + std::to_string(format) + ", expected " + std::to_string(kFormat));
    std::string other; // why its compiled programs are of no use
    if (const u32 v = r.U32(); v != config_.compiler_version) other = "written by compiler version " + std::to_string(v) + ", this is " + std::to_string(config_.compiler_version);
    if (const u32 v = r.U32(); v != static_cast<u32>(config_.denorm)) other = "written for another denormal mode";
    if (const std::string dev = r.Str(4096); !r.ok) return fail("truncated header");
    else if (dev != config_.device) other = "written for another device (" + dev + ")";
    struct Again { u64 key; SpirvStage stage; std::vector<u8> guest; StageInterface iface; std::shared_ptr<const CompiledShader> made; };
    std::vector<Again> again;
    const u32 count = r.U32();
    if (!r.ok) return fail("truncated header");
    u32 loaded = 0;
    std::string stopped;
    for (u32 k = 0; k < count; ++k) {
        if (progress && k % 64 == 0 && other.empty()) progress(k, count);
        const u64 key = r.U64();
        const u32 size = r.U32();
        const u64 sum = r.U64();
        if (!r.ok || size > d.size() - r.at) { stopped = "truncated at entry " + std::to_string(k); break; }
        Hash h;
        h.Bytes(d.data() + r.at, size);
        if (h.h != sum) { stopped = "checksum mismatch at entry " + std::to_string(k); break; }
        std::vector<u8> payload(d.begin() + static_cast<long>(r.at), d.begin() + static_cast<long>(r.at + size));
        r.at += size;
        Reader x{payload};
        auto e = std::make_shared<CompiledShader>();
        e->stage = static_cast<SpirvStage>(x.U32());
        for (AttrType& t : e->iface.vertex_input) t = static_cast<AttrType>(x.U32());
        for (AttrType& t : e->iface.color_output) t = static_cast<AttrType>(x.U32());
        e->iface.cbuf_binding_base = x.U32();
        e->iface.texture_binding_base = x.U32();
        e->iface.y_negate = x.U32() != 0;
        e->iface.geometry_input_vertices = x.U32();
        e->iface.tess_domain = x.U32();
        e->iface.tess_spacing = x.U32();
        e->iface.tess_cw = x.U32() != 0;
        e->iface.tess_points = x.U32() != 0;
        e->iface.global_table_binding = x.U32();
        const u32 kn = x.U32();
        if (!x.ok || kn > 8192) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < kn; ++i) { const u32 handle = x.U32(); e->iface.texture_kind[handle] = static_cast<AttrType>(x.U32() % 3); }
        const u32 bn = x.U32();
        if (!x.ok || bn > 8192) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < bn; ++i) { const u32 handle = x.U32(); e->iface.texture_buffer[handle] = x.U32() & 0xFFF; }
        const u32 rn = x.U32();
        if (!x.ok || rn > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < rn; ++i) e->iface.texture_rect.insert(x.U32());
        e->iface.first_program = x.U32();
        const u32 kind = x.U32();
        e->iface.ampere = kind & 1;
        e->iface.indirect = kind >> 1 & 1;
        e->iface.ids_keep_base = kind >> 2 & 1;
        if (e->iface.indirect) { e->iface.base_vertex_word = x.U32(); e->iface.base_instance_word = x.U32(); }
        for (u32& w : e->iface.missing_inputs) w = x.U32();
        for (u32& w : e->iface.passed) w = x.U32();
        for (u32& w : e->generic_inputs) w = x.U32();
        for (u32& w : e->generic_outputs) w = x.U32();
        const u32 an = x.U32();
        if (!x.ok || an > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < an && x.ok; ++i) e->iface.texture_absent.insert(x.U32());
        const u32 cn = x.U32();
        if (!x.ok || cn > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < cn && x.ok; ++i) { const u32 handle = x.U32(); e->iface.texture_compare[handle] = std::min(x.U32(), 8u); }
        const u32 nk = x.U32();
        if (!x.ok || nk > 65536) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < nk; ++i) { const u32 at = x.U32(); e->iface.constants[at] = x.U32(); }
        const u32 nf = x.U32();
        if (!x.ok || nf > 512) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < nf; ++i) { const u32 at = x.U32(); e->iface.feedback[at] = x.U32(); }
        for (u32& s : e->iface.feedback_stride) s = x.U32();
        e->iface.image_binding = x.U32();
        e->iface.direct_images = config_.direct_images;
        e->iface.texture_pool = config_.texture_pool;
        const u32 shapes = x.U32();
        if (!x.ok || shapes > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < shapes; ++i) e->iface.image_shape.push_back(x.U32());
        const u32 output = x.U32();
        e->iface.alpha_func = output & 7;
        e->iface.constant_color = output >> 3 & 1;
        e->iface.constant_targets = output >> 4 & 15;
        if (e->iface.constant_color) for (u32& v : e->iface.constant_rgba) v = x.U32();
        e->iface.alpha_ref = std::bit_cast<float>(x.U32());
        for (u32 k = 0; k < 3; ++k) e->iface.compute_block[k] = x.U32();
        e->iface.compute_local_bytes = x.U32();
        e->iface.compute_shared_bytes = x.U32();
        e->iface.point_size = std::bit_cast<float>(x.U32());
        const u32 flags = x.U32();
        e->iface.point_size_program = flags & 1;
        e->iface.ignore_layer = flags & 2;
        e->iface.point_origin_bottom = flags & 4;
        e->iface.dual_source = flags & 8;
        e->iface.clip_planes = static_cast<u8>(flags >> 8);
        e->iface.position_swizzle = static_cast<u16>(flags >> 16);
        e->iface.color_saturate = x.U32();
        const u32 window = x.U32(), more = x.U32();
        e->iface.window_width = static_cast<u16>(window);
        e->iface.window_height = static_cast<u16>(window >> 16);
        e->iface.clip_z = more & 3;
        e->iface.color_broadcast = static_cast<u8>(std::min(more >> 8 & 0xFF, 8u));
        e->iface.flat_colors = more >> 16 & 1;
        e->iface.alpha_to_red = static_cast<u8>(more >> 24);
        const u32 gn = x.U32();
        if (!x.ok || gn > payload.size()) { stopped = "bad entry " + std::to_string(k); break; }
        e->guest.resize(gn);
        x.Take(e->guest.data(), gn);
        if (!other.empty()) {
            if (static_cast<u32>(e->stage) > static_cast<u32>(SpirvStage::Mesh)) { stopped = "bad entry " + std::to_string(k); break; }
            again.push_back({key, e->stage, std::move(e->guest), std::move(e->iface), nullptr});
            continue;
        }
        const u32 sn = x.U32();
        if (!x.ok || sn > payload.size() / 4) { stopped = "bad entry " + std::to_string(k); break; }
        e->spirv.resize(sn);
        x.Take(e->spirv.data(), sn * 4ull);
        e->error = x.Str(1 << 16);
        const u32 nt = x.U32();
        if (!x.ok || nt > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 t = 0; t < nt; ++t) {
            const u32 h = x.U32(), dim = x.U32(), array = x.U32(), shadow = x.U32(), ms = x.U32();
            e->textures.push_back({h, ir::TexBinding{static_cast<ir::TexDim>(dim & 3), array != 0, shadow != 0, ms != 0}});
        }
        const u32 ni = x.U32();
        if (!x.ok || ni > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < ni; ++i) {
            ir::ImageUse u;
            u.handle = x.U32();
            const u32 b = x.U32();
            u.dim = static_cast<ir::TexDim>(b & 3);
            u.array = b & 4; u.buffer = b & 8; u.typed = b & 16; u.query = b & 32;
            e->images.push_back(u);
        }
        const u32 ng = x.U32();
        if (!x.ok || ng > ni) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < ng; ++i) { e->global_images.push_back(x.U32()); if (e->global_images.back() >= ni) x.ok = false; }
        const u32 na = x.U32();
        if (!x.ok || na > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < na && x.ok; ++i) e->array_handles.insert(x.U32());
        const u32 nh = x.U32();
        if (!x.ok || nh > 1024) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < nh && x.ok; ++i) {
            ir::HandleExpr h;
            const u32 nt = x.U32();
            if (nt > 4) { x.ok = false; break; }
            for (u32 j = 0; j < nt; ++j) { ir::HandleExpr::Term t; t.slot = x.U32(); t.offset = x.U32(); t.mask = x.U32(); t.shift = static_cast<i32>(x.U32()); if (t.shift < -31 || t.shift > 31) x.ok = false; h.terms.push_back(t); }
            h.constant = x.U32();
            if (format >= 32) {
                const u32 ns = x.U32();
                if (!x.ok || ns > 64) { x.ok = false; break; }
                for (u32 j = 0; j < ns; ++j) {
                    ir::ValueStep s;
                    s.op = static_cast<ir::Opcode>(x.U32());
                    s.imm = x.U32();
                    for (u32& a : s.args) a = x.U32();
                    h.steps.push_back(s);
                }
                if (!ValidSteps(h.steps)) { x.ok = false; break; }
            }
            e->handle_exprs.push_back(h);
        }
        if (!x.ok) { stopped = "bad entry " + std::to_string(k); break; }
        e->uses_global = x.U32() != 0;
        e->local_bytes = x.U32();
        e->cbufs_used = x.U32();
        for (u32& b : e->cbuf_bytes) if ((b = x.U32()) > 0x10000) x.ok = false; // (checked at the end)
        e->input_slots = x.U32();
        const u32 uses = x.U32();
        e->reads_front_face = uses & 1;
        e->reads_vertex_id = uses >> 5 & 1;
        e->reads_instance_id = uses >> 11 & 1 || (format < 34 && e->stage == SpirvStage::Vertex);
        e->writes_layer = uses & 2;
        e->writes_viewport = uses & 4;
        e->uses_vote = uses & 8;
        e->uses_lanes = uses & 64;
        e->uses_float64 = uses & 512;
        e->uses_pool = uses & 1024;
        e->uses_shuffle = uses & 128;
        e->uses_quad = uses & 256;
        e->interpolates_at_offset = uses & 16;
        const u32 nb = x.U32();
        if (!x.ok || nb > 4096) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < nb; ++i) { const u32 slot = x.U32(); e->global_bases.push_back({slot, x.U32()}); }
        const u32 hints = x.U32();
        if (!x.ok || hints > 64) { stopped = "bad entry " + std::to_string(k); break; }
        for (u32 i = 0; i < hints; ++i) { const u32 slot = x.U32(); e->global_hints.push_back({slot, x.U32()}); }
        e->global_unresolved = x.Str(1 << 12);
        const u32 stores = x.U32();
        e->global_writes = stores & 1;
        e->global_stores_anywhere = stores & 2;
        for (const auto& b : e->global_bases) if (x.U32()) e->global_written.insert(b);
        for (u32 i : e->global_images) if (x.U32()) e->global_images_written.insert(i);
        if (x.ok && x.at < payload.size()) {
            StageInterface::Mesh& f = e->iface.mesh;
            for (u32* v : {&f.vertices, &f.primitives, &f.corners, &f.threads, &f.payload_words, &f.shared_bytes}) *v = x.U32();
            const u32 of = x.U32();
            if (!x.ok || of > 256) { stopped = "bad entry " + std::to_string(k); break; }
            for (u32 i = 0; i < of; ++i) f.of_primitive.push_back(x.U32());
            for (u32& v : e->iface.per_primitive) v = x.U32();
        }
        if (!x.ok || x.at != payload.size()) { stopped = "bad entry " + std::to_string(k); break; }
        if (format < 33 && e->Ok() && !e->global_unresolved.empty()) { // (what kFormat 33 is about)
            again.push_back({key, e->stage, std::move(e->guest), std::move(e->iface), nullptr});
            continue;
        }
        // the key must be what this configuration computes for the entry (otherwise it is stale)
        if (Key(config_, e->stage, e->guest, e->iface) != key) { stopped = "stale key at entry " + std::to_string(k); break; }
        if (e->Ok() && !CheckSpirvStructure(e->spirv).empty()) { stopped = "invalid SPIR-V at entry " + std::to_string(k); break; }
        std::lock_guard<std::mutex> l(lock_);
        bool present = false;
        auto [lo, hi] = entries_.equal_range(key);
        for (auto it = lo; it != hi; ++it) present |= it->second->guest == e->guest && it->second->stage == e->stage && SameIface(it->second->iface, e->iface);
        e->cache_key = key;
        NoteFlatInputs(*e);
        if (!present) {
            quick_.emplace(Quick(e->stage, HashCode(e->guest), e->iface), Quicker{e});
            entries_.emplace(key, std::move(e));
        }
        ++loaded;
    }
    if (!again.empty() || !other.empty()) {
        const u32 all = static_cast<u32>(again.size());
        std::atomic<u32> next{0}, done{0};
        const auto work = [&](bool tell) {
            for (u32 k; (k = next++) < all;) {
                Again& a = again[k];
                try { a.made = Get(a.stage, a.guest, a.iface); } catch (const std::exception&) {} // (made when a draw needs it, and told then)
                const u32 n = ++done;
                if (tell && progress && n % 8 == 0) progress(n, all);
            }
        };
        std::vector<std::thread> helpers;
        for (u32 k = 1; k < std::min(all, std::clamp(std::thread::hardware_concurrency(), 1u, 16u)); ++k) helpers.emplace_back(work, false);
        work(true);
        for (std::thread& t : helpers) t.join();
        if (other.empty()) loaded += all;
        else {
        u32 made = 0;
        for (const Again& a : again) if (a.made) { carried_[a.key] = a.made->cache_key; ++made; }
        if (progress) progress(all, all);
        if (reason) *reason = other + ": " + std::to_string(made) + " programs compiled again" + (stopped.empty() ? "" : " (" + stopped + ")");
        return made > 0;
        }
    }
    {
        std::lock_guard<std::mutex> l(lock_);
        stats_.loaded += loaded;
    }
    if (!stopped.empty()) { if (reason) *reason = stopped + " (" + std::to_string(loaded) + " entries before it loaded)"; return loaded > 0; }
    if (progress) progress(count, count);
    if (reason) *reason = std::to_string(loaded) + " entries loaded";
    return true;
}

} // namespace nexus::gpu::shader
