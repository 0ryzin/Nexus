// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Shader Program Header parser. Field positions: the tables of NVIDIA's SPH specification
// (open-gpu-doc), fields packed from bit 0 in the order the tables list them:
//   bits   0..159  CommonWord0..4 (both types)
//   type 1 (VTG): 160 ImapSystemValuesA(24) 184 B(8) 192 ImapGenericVector[32](4 each)
//                 320 ImapColor(16) 336 ImapSystemValuesC(16) 352 ImapFixedFncTexture[10](4) 392 reserved(8)
//                 400 OmapSystemValuesA(24) 424 B(8) 432 OmapGenericVector[32](4) 560 OmapColor(16)
//                 576 OmapSystemValuesC(16) 592 OmapFixedFncTexture[10](4) 632 reserved(8)
//   type 2 (PS):  160 ImapSystemValuesA(24) 184 B(8) 192 ImapPixelVector[32](8: 2 bits per component)
//                 448 ImapPixelColor(16) 464 ImapSystemValuesC(16) 480 ImapPixelTexture[10](8) 560 reserved(16)
//                 576 OmapTarget[8](4) 608 OmapSampleMask 609 OmapDepth 610 reserved(30)
#include "gpu/shader/shader_header.h"

#include <cstring>

namespace nexus::gpu::shader {

u32 ShaderHeader::Bits(u32 first, u32 count) const {
    u64 v = 0;
    for (u32 k = 0; k < count; ++k) {
        const u32 b = first + k;
        v |= static_cast<u64>((words[b / 32] >> (b % 32)) & 1) << k;
    }
    return static_cast<u32>(v);
}

std::string ParseShaderHeader(const u32* w, ShaderHeader& h) {
    h = ShaderHeader{};
    std::memcpy(h.words.data(), w, ShaderHeader::kSize);
    const u32 w0 = w[0];
    h.sph_type = static_cast<SphType>(w0 & 0x1F);
    h.version = static_cast<u8>((w0 >> 5) & 0x1F);
    h.shader_type = static_cast<ShaderType>((w0 >> 10) & 0xF);
    h.mrt_enable = (w0 >> 14) & 1;
    h.kills_pixels = (w0 >> 15) & 1;
    h.does_global_store = (w0 >> 16) & 1;
    h.sass_version = static_cast<u8>((w0 >> 17) & 0xF);
    h.passes_through = h.shader_type == ShaderType::Geometry && (w0 >> 24 & 1); // (the bit: a fact taken from the Lichii engine's header layout)
    h.does_load_or_store = (w0 >> 26) & 1;
    h.does_fp64 = (w0 >> 27) & 1;
    h.stream_out_mask = static_cast<u8>(w0 >> 28);
    h.local_memory_low = w[1] & 0xFFFFFF;
    h.per_patch_attribute_count = static_cast<u8>(w[1] >> 24);
    h.local_memory_high = w[2] & 0xFFFFFF;
    h.threads_per_input_primitive = static_cast<u8>(w[2] >> 24);
    h.crs_size = w[3] & 0xFFFFFF;
    h.output_topology = static_cast<OutputTopology>((w[3] >> 24) & 0xF);
    h.max_output_vertex_count = static_cast<u16>(w[4] & 0xFFF);
    h.store_req_start = static_cast<u8>((w[4] >> 12) & 0xFF);
    h.store_req_end = static_cast<u8>(w[4] >> 24);

    if (h.sph_type != SphType::Vtg && h.sph_type != SphType::Ps) return "unknown SPH type " + std::to_string(w0 & 0x1F);
    const unsigned st = static_cast<unsigned>(h.shader_type);
    if (st < 1 || st > 5) return "unknown shader type " + std::to_string(st);
    if ((h.sph_type == SphType::Ps) != (h.shader_type == ShaderType::Pixel))
        return "SPH type " + std::to_string(w0 & 0x1F) + " does not match shader type " + std::to_string(st);
    if (h.shader_type == ShaderType::Geometry && !h.passes_through) {
        const auto t = h.output_topology;
        if (t != OutputTopology::PointList && t != OutputTopology::LineStrip && t != OutputTopology::TriangleStrip)
            return "geometry shader output topology " + std::to_string(static_cast<unsigned>(t)) + " is not one of 1, 6, 7";
    }

    h.input_system_a = h.Bits(160, 24);
    h.input_system_b = static_cast<u8>(h.Bits(184, 8));
    if (h.sph_type == SphType::Vtg) {
        for (u32 i = 0; i < 32; ++i) {
            h.input_generic[i] = static_cast<u8>(h.Bits(192 + 4 * i, 4));
            h.output_generic[i] = static_cast<u8>(h.Bits(432 + 4 * i, 4));
        }
        h.input_system_c = static_cast<u16>(h.Bits(336, 16));
        h.output_system_a = h.Bits(400, 24);
        h.output_system_b = static_cast<u8>(h.Bits(424, 8));
        h.output_system_c = static_cast<u16>(h.Bits(576, 16));
    } else {
        for (u32 i = 0; i < 32; ++i) {
            u8 mask = 0;
            for (u32 c = 0; c < 4; ++c) {
                const auto m = static_cast<PixelImap>(h.Bits(192 + 8 * i + 2 * c, 2));
                h.pixel_input_mode[i][c] = m;
                if (m != PixelImap::Unused) mask |= 1u << c;
            }
            h.input_generic[i] = mask;
        }
        h.input_system_c = static_cast<u16>(h.Bits(464, 16));
        for (u32 c = 0; c < 8; ++c) h.pixel_input_mode[32 + c / 4][c % 4] = static_cast<PixelImap>(h.Bits(448 + 2 * c, 2)); // ImapColor
        for (u32 c = 0; c < 40; ++c) h.pixel_input_mode[40 + c / 4][c % 4] = static_cast<PixelImap>(h.Bits(480 + 2 * c, 2)); // ImapFixedFncTexture
        if (h.input_system_c >> 10 & 1) h.pixel_input_mode[38][2] = PixelImap::Perspective; // fog
        for (u32 t = 0; t < 8; ++t) h.omap_target[t] = static_cast<u8>(h.Bits(576 + 4 * t, 4));
        h.omap_sample_mask = h.Bits(608, 1);
        h.omap_depth = h.Bits(609, 1);
    }
    return {};
}

std::vector<u32> OutputMap(const ShaderHeader& h) {
    std::vector<u32> out;
    if (h.IsPixel()) return out;
    for (u32 k = 0; k < 232; ++k) if (h.Bits(400 + k, 1)) out.push_back(4 * k); // a bit for each component, by its address
    return out;
}

} // namespace nexus::gpu::shader
