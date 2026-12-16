// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS renderer interface: what the Maxwell 3D engine hands over for each draw, after it has read
// the shader programs from GPU memory and compiled them with NEXUS's shader compiler. The Vulkan
// renderer (GPU step E) implements it; tests implement it to observe draws. Original NEXUS code.
#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "gpu/shader/cache.h"

namespace nexus::gpu {

class AddressSpace;

struct ConstantBufferBinding {
    bool valid = false;
    u64 address = 0; // GPU virtual address
    u32 size = 0;    // bytes
};

struct DrawStage {
    bool enabled = false;
    shader::SpirvStage stage = shader::SpirvStage::Vertex;
    u64 program_address = 0;                              // the program's header
    std::shared_ptr<const shader::CompiledShader> shader; // compiled (Ok()) for every enabled stage
    u32 binding_group = 0;
    std::array<ConstantBufferBinding, 18> cbufs{};        // the group's constant buffers by shader slot
};

struct DrawCall {
    u32 topology = 0;          // BEGIN_OP / the packed draw's TOPOLOGY (NVB197 numbering)
    u32 first_vertex = 0, vertex_count = 0; // indexed: the first index and the index count
    bool indexed = false;      // DRAW_INDEX_BUFFER* (SET_INDEX_BUFFER_A..F; base vertex in SET_GLOBAL_BASE_VERTEX_INDEX)
    u32 index_size = 0;        // bytes per index: 1, 2 or 4
    u64 index_address = 0, index_limit = 0; // SET_INDEX_BUFFER_A/B and C/D (the last byte that may be read)
    const std::vector<u32>* inline_indices = nullptr; // DRAW_INLINE_INDEX*: the indices themselves (index_size 4)
    u32 instance = 0;          // instance id of this draw (BEGIN_INSTANCE_ID first/subsequent)
    std::array<DrawStage, 6> stages{}; // pipeline slots: 0 vertex A, 1 vertex B, 2 tessellation init,
                                       // 3 tessellation, 4 geometry, 5 pixel
    const u32* regs = nullptr;         // the 3D engine's method registers (0x1000 words), valid during Draw:
                                       // render targets, vertex streams, viewports and the rest of the state
};

// CLEAR_SURFACE: the method's value (Z, STENCIL, R/G/B/A enables, MRT_SELECT, RT_ARRAY_INDEX) and
// the 3D engine's registers (clear values, targets, clear rectangle and control).
struct ClearCall {
    u32 value = 0;
    const u32* regs = nullptr;
};

class Renderer {
public:
    virtual ~Renderer() = default;
    // Clears targets as CLEAR_SURFACE asks. Returns an empty string, or what NEXUS cannot do yet.
    virtual std::string Clear(const ClearCall&, AddressSpace&) { return "this renderer does not clear surfaces"; }
    // Carries out the draw. Returns an empty string, or what NEXUS cannot do yet (the channel then
    // stops with that gap).
    virtual std::string Draw(const DrawCall& draw, AddressSpace& as) = 0;
};

} // namespace nexus::gpu
