// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell Shader Program Header (SPH): the 80 bytes in front of every graphics shader program,
// telling the GPU the stage, the local memory it needs and which attributes it reads and writes.
// Layout from NVIDIA's "Shader Program Header Specification" (open-gpu-doc, MIT); this parser is
// original NEXUS code. Compute programs have no SPH (their settings are in the launch descriptor).
#pragma once

#include <array>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::gpu::shader {

enum class SphType : u8 { Invalid = 0, Vtg = 1, Ps = 2 };
enum class ShaderType : u8 { Invalid = 0, Vertex = 1, TessellationInit = 2, Tessellation = 3, Geometry = 4, Pixel = 5 };
enum class OutputTopology : u8 { None = 0, PointList = 1, LineStrip = 6, TriangleStrip = 7 };
// How a pixel shader input is interpolated.
enum class PixelImap : u8 { Unused = 0, Constant = 1, Perspective = 2, ScreenLinear = 3 };

// What programs pass to each other: the generic attributes and OpenGL's older fixed ones, colours (0x280: front, front
// specular, back, back specular), fog (0x2E8) and ten texture coordinates (0x300). A component has the number
// (address - 0x80) / 4. In Vulkan the fixed ones take locations 14 to 28, which such programs leave
// free. (Not the last ones: a graphics card counts the position, the point size and clip distances with them, 128 components in all.)
constexpr u32 kVaryingSlots = 50, kVaryingWords = 7; // 50 x 4 components, a bit each
constexpr bool GenericAttribute(u32 a) { return a >= 0x80 && a < 0x280; }
constexpr bool FixedAttribute(u32 a) { return (a >= 0x280 && a < 0x2C0) || (a & ~3u) == 0x2E8 || (a >= 0x300 && a < 0x3A0); }
constexpr bool Varying(u32 a) { return GenericAttribute(a) || FixedAttribute(a); }
constexpr u32 VaryingLocation(u32 a) { return a < 0x280 ? (a - 0x80) / 16 : a < 0x2C0 ? 18 - (a - 0x280) / 16 : a < 0x300 ? 14 : 28 - (a - 0x300) / 16; }

struct ShaderHeader {
    static constexpr u32 kSize = 80;
    std::array<u32, 20> words{};

    // CommonWord0..4
    SphType sph_type = SphType::Invalid;
    u8 version = 0;
    ShaderType shader_type = ShaderType::Invalid;
    bool mrt_enable = false, kills_pixels = false, does_global_store = false, does_load_or_store = false, does_fp64 = false;
    u8 sass_version = 0, stream_out_mask = 0;
    u32 local_memory_low = 0, local_memory_high = 0, crs_size = 0; // bytes (CRS: per warp)
    u8 per_patch_attribute_count = 0, threads_per_input_primitive = 0;
    OutputTopology output_topology = OutputTopology::None;
    u16 max_output_vertex_count = 0;
    bool passes_through = false; // a geometry program that emits nothing itself: its primitive goes on as it came, with what the program adds for all of it
    u8 store_req_start = 0, store_req_end = 0;
    enum class Mesh : u8 { No, Task, Mesh } mesh = Mesh::No; // what it runs as, by the draw's state and not the header (SET_MESH_CONTROL)
    u32 shared_bytes = 0;                                    // of such a program (SET_MESH_SHADER_B)

    // Attribute maps. Generic attribute vectors 0..31 (attribute addresses 0x80 + 16 * i); a
    // component mask per vector (bit 0 = x ... bit 3 = w). For pixel shaders, each input component
    // also has an interpolation mode.
    std::array<u8, 32> input_generic{}, output_generic{};
    std::array<std::array<PixelImap, 4>, kVaryingSlots> pixel_input_mode{}; // by (address - 0x80) / 16
    u8 input_system_b = 0, output_system_b = 0;   // primitive id, layer, viewport, point size, position x..w
    u16 input_system_c = 0, output_system_c = 0;  // clip distances, point sprite, fog, tess coord, instance/vertex id
    u32 input_system_a = 0, output_system_a = 0;  // tessellation factors (bits 4..9 of the 24-bit field)
    // Pixel shader outputs: a component mask per render target, sample mask and depth.
    std::array<u8, 8> omap_target{};
    bool omap_sample_mask = false, omap_depth = false;

    u32 Bits(u32 first, u32 count) const; // bits of the 640-bit header, bit 0 = word 0 bit 0
    bool IsPixel() const { return sph_type == SphType::Ps; }
    u32 LocalMemorySize() const { return local_memory_low + local_memory_high; }
};

// Parses the header. Returns an empty string, or what is inconsistent (the header type does not
// match the shader type, an unknown type or topology): such a program is not translated.
std::string ParseShaderHeader(const u32* words, ShaderHeader& out);
// The attributes that a program of another kind than a pixel program writes by its header's output map: their addresses, in its order.
std::vector<u32> OutputMap(const ShaderHeader& h);

} // namespace nexus::gpu::shader
