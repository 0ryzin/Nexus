// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell to IR translation (see translate.h). Original NEXUS code.
#include "gpu/shader/translator.h"
#include "gpu/shader/ampere.h"

namespace nexus::gpu::shader {

ir::Program Translate(const Cfg& cfg, const CodeReader& read, const ShaderHeader& header, const ImageShapes& images) {
    Program p;
    p.has_header = true;
    p.header = header;
    auto refuse = [&](const std::string& why) { p.unsupported.push_back({0, 0, "shader header: " + why}); return p; };
    if (header.shader_type == ShaderType::Invalid) return refuse("no stage");
    if (header.shader_type == ShaderType::TessellationInit && header.mesh == ShaderHeader::Mesh::No && header.threads_per_input_primitive == 0)
        return refuse("tessellation control shader with no output vertices");
    if (header.shader_type == ShaderType::Geometry && !header.passes_through) {
        if (header.output_topology == OutputTopology::None) return refuse("geometry shader without an output topology");
        if (header.max_output_vertex_count == 0) return refuse("geometry shader with no output vertices");
    }
    if (header.shader_type == ShaderType::Pixel) {
        for (auto& t : p.color_reg) t.fill(-1);
        int next = 0;
        for (u32 t = 0; t < 8; ++t) {
            const u8 m = header.omap_target[t];
            if (m == 0) continue;
            // (four registers for a target with any component, those of the missing ones unused: as the Lichii shader
            // compiler reads them, docs/stage2/SHADERS.md)
            for (u32 c = 0; c < 4; ++c, ++next) if (m >> c & 1) { p.color_reg[t][c] = next; p.regs_used[next] = true; }
        }
        // the sample mask follows the colours; depth is always one further (the register after the
        // sample mask's, whether or not there is one: nouveau's output assignment for Kepler and
        // later, docs/stage2/SHADERS.md)
        const int colours_end = next;
        if (header.omap_sample_mask) { p.sample_mask_reg = next; p.regs_used[next] = true; }
        if (header.omap_depth) { p.depth_reg = colours_end + 1; p.regs_used[p.depth_reg] = true; }
    }
    if (!cfg.error.empty()) {
        p.unsupported.push_back({cfg.error_offset, 0, "control flow: " + cfg.error});
        return p;
    }
    if (cfg.ampere) TranslateAmpere(p, cfg, read, &p.header, 0, 0, images);
    else Translator(p, &p.header, 0, 0, images).Run(cfg, read);
    return p;
}

ir::Program Translate(const Cfg& cfg, const CodeReader& read, u32 local_memory_bytes, u32 shared_memory_bytes, const ImageShapes& images) {
    Program p;
    if (!cfg.error.empty()) {
        p.unsupported.push_back({cfg.error_offset, 0, "control flow: " + cfg.error});
        return p;
    }
    if (cfg.ampere) TranslateAmpere(p, cfg, read, nullptr, local_memory_bytes, shared_memory_bytes, images);
    else Translator(p, nullptr, local_memory_bytes, shared_memory_bytes, images).Run(cfg, read);
    return p;
}

} // namespace nexus::gpu::shader
