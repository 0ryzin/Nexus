// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS SPIR-V generation from the shader IR. Original NEXUS code; opcode and enumerant numbers
// are from the SPIR-V specification (Khronos).
//
// Targets SPIR-V 1.3 (Vulkan 1.1) with SPV_KHR_float_controls: modules ask for denormals,
// signed zeros, infinities and NaNs to be preserved, as Maxwell does, so the device must report
// shaderDenormPreserveFloat32 and shaderSignedZeroInfNanPreserveFloat32 (Vulkan 1.2 float
// controls). lavapipe was found to flush denormals without it, and cannot preserve them at all:
// DenormMode::Flush asks for flushing explicitly (DenormFlushToZero) on such devices, so the
// behaviour is defined, and the IR interpreter has the same mode for comparisons. Control flow is written as
// loops and selections (structure.h); a graph without such a shape as a `switch` over the block index
// inside one loop, which is valid for any graph.
//
// Semantics that SPIR-V leaves looser than the IR are made exact: negate and absolute value
// operate on the sign bit, shifts by 32 or more give 0 (arithmetic: the sign), saturation maps
// NaN and -0 to +0, min/max ignore a NaN operand (NMin/NMax). One difference remains: GLSL.std.450
// Fma is not required to round once. On GPUs it is a fused operation; on others the result may
// differ in the last bit.
#pragma once

#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "gpu/shader/ir.h"

namespace nexus::gpu::shader {

// Numeric type of a vertex input or colour output (the vertex attribute or render-target format
// decides it at draw time; Vulkan requires the shader to match).
enum class AttrType : u8 { Float, Sint, Uint };

// What the renderer tells the compiler about a graphics stage's surroundings.
// The memory table (gpu/vk/global_pages.h): parts of 16 MiB of a 40-bit address space, each of pages of 4 KiB.
constexpr u32 kPageParts = 1u << 16, kPagesInPart = 1u << 12;
// Where a program leaves addresses that are not in the memory table (in the scratch area the table's first word points to):
// this many of 64 bits, from here; which of them follows from the address (bits 25 and up).
constexpr u32 kMissesAt = 8192, kMisses = 64;

struct StageInterface {
    // A vertex program of a draw whose counts only the graphics card knows (gpu/renderer.h, DrawCall::indirect): its vertex and
    // instance ids have the first ones taken off by the program itself, and the words of a constant buffer where the console's macro would have
    // put the base vertex and the base instance (slot << 16 | offset; ~0: none) are the draw's own.
    bool indirect = false;
    bool ids_keep_base = false; // its vertex ids have the first (or base) vertex in them
    u32 base_vertex_word = ~0u, base_instance_word = ~0u;
    bool ampere = false;                       // the program is of the Switch 2's GPU (ampere.h), its code 128 bytes after the header
    std::array<AttrType, 32> vertex_input{};   // generic vertex inputs 0..31
    std::array<AttrType, 8> color_output{};    // render targets 0..7
    u32 cbuf_binding_base = 0;                 // constant buffer i at binding base + i (set 0)
    u32 texture_binding_base = 32;
    bool y_negate = false;
    u32 global_table_binding = 63;             // global memory translation table (set 0); TestCompute: 64
    u32 geometry_input_vertices = 3;           // 1 points, 2 lines, 4 lines with adjacency, 3 triangles, 6 with adjacency
    u32 tess_domain = 1;                       // 0 isolines, 1 triangles, 2 quads
    u32 tess_spacing = 0;                      // 0 equal, 1 fractional even, 2 fractional odd
    bool tess_cw = false, tess_points = false; // winding (else counter-clockwise), point mode
    // Texture handles whose image holds integers (from the bound texture's format): sampled with a
    // signed or unsigned integer type; the results reach the registers as their bits. Others: float.
    std::map<u32, AttrType> texture_kind;
    // Texture handles whose header is a buffer (TIC type ONE_D_BUFFER): the program's ordinary 1D
    // fetch reads a uniform texel buffer. The value packs the header's X..W sources (three bits
    // each, X lowest; 0 zero, 2..5 R..A, 6 integer one, 7 float one): Vulkan's buffer views have no
    // swizzle, so it is compiled in.
    std::map<u32, u32> texture_buffer;
    // The driver's gathers choose their four texels a hair differently from NVIDIA's (AMD's and Intel's: found in
    // Lichii): their coordinates get 1/512 of a texel. Set by the cache, from its device; not part of the key.
    bool gather_nudge = false;
    // The device's subgroups can have more than the 32 threads of a guest warp (AMD: 64): each 32 of them are taken
    // as one warp. Set like gather_nudge.
    bool wide_lanes = false;
    // The records of storage images (ir::ImageWord) have the device's addresses, not the guest's. Set like gather_nudge.
    bool direct_images = false;
    // The renderer has a pool of textures (set 1: gpu/vk/texture_pool.h) for handles that are not known before a program runs. Set
    // like gather_nudge.
    bool texture_pool = false;
    // Texture handles sampled with coordinates in texels (the header's NORMALIZED_COORDS off, or the sampler's
    // FORCE_UNNORMALIZED_COORDS): the program divides them by the size.
    u32 first_program = 0; // vertex programs A and B run as one: the bytes of A (its header too), which come first
    // Generic input components (slot * 4 + component) that the program before this one does not write: they read as
    // (0, 0, 0, 1) (Vulkan leaves them undefined; what the hardware gives is taken from OpenGL's default attribute).
    std::array<u32, kVaryingWords> missing_inputs{};
    // Geometry programs that let their primitive through (ShaderHeader::passes_through): the generic components that go on as
    // they came, of those that the program before writes (SET_POST_VTG_SHADER_ATTRIBUTE_SKIP_MASK clear), and the position.
    std::array<u32, kVaryingWords> passed{};
    bool flat_colors = false; // a pixel program: SET_SHADE_MODE is flat
    std::set<u32> texture_rect;
    // Elements of an array of textures (Program::array_handles) that hold no texture the program can read: not bound,
    // and zeros if the program picks one after all.
    std::set<u32> texture_absent;
    // Comparing samples of a texture that the device cannot compare (a colour texture: games put a white one where
    // no shadow map is), or whose sampler has DEPTH_COMPARE off: the program compares what it reads, by
    // DEPTH_COMPARE_FUNC 0..7, after filtering; 8: no comparison, the value itself.
    std::map<u32, u32> texture_compare;
    // Storage images: a uniform buffer { uvec4 w[4 * uses]; } with a record of ir::kImageWords words for
    // each use (CompiledShader::images), and what is compiled in of each (ir::kShapeKnown); empty until
    // the images have been looked up.
    u32 image_binding = 62;
    std::vector<u32> image_shape;
    // Constant buffer words that are part of the program: its jump tables (BRX), by slot << 16 | offset.
    std::map<u32, u32> constants;
    // Pixel shaders: the alpha test (SET_ALPHA_TEST/FUNC/REF) on colour output 0's alpha before the
    // outputs are written; a failing pixel is killed. alpha_func in Vulkan's VkCompareOp order (0 never
    // .. 7 always; 7: no test).
    u32 alpha_func = 7;
    float alpha_ref = 0.0f;
    // Pixel shaders: SET_CONSTANT_COLOR_RENDERING: every target gets this colour (its bits), whatever the program computes.
    bool constant_color = false;
    u32 constant_targets = 0; // how many
    std::array<u32, 4> constant_rgba{};
    // Compute: threads per block (CTA_THREAD_DIMENSION0..2), local memory per thread and shared
    // memory per block (the launch's QMD).
    u32 compute_block[3] = {1, 1, 1};
    u32 compute_local_bytes = 0, compute_shared_bytes = 0;
    // The last program before rasterisation in draws of points (Vulkan needs PointSize written): > 0,
    // the value of SET_POINT_SIZE; 0, nothing. The program's own output is used instead when
    // point_size_program (SET_ATTRIBUTE_POINT_SIZE) and it writes one: deko3d always leaves the
    // attribute enabled and sizes points of programs that write none with SET_POINT_SIZE.
    float point_size = 0.0f;
    bool point_size_program = false;
    // Transform feedback (the last program before rasterisation): what each word of a buffer's vertex
    // captures, as attribute addresses, by buffer << 16 | byte offset, and the bytes from vertex to vertex.
    std::map<u32, u32> feedback;
    std::array<u32, 4> feedback_stride{};
    // SET_RT_LAYER CONTROL V_SELECTS_LAYER: the register chooses the layer, so what the program writes
    // to its layer output goes nowhere.
    bool ignore_layer = false;
    // Pixel programs: SET_POINT_SPRITE_SELECT ORIGIN bottom: the point coordinate's t grows upwards.
    bool point_origin_bottom = false;
    // Pixel programs: SET_BLEND_* uses the second source: colour output 1 is target 0's (index 1).
    bool dual_source = false;
    // The last program before rasterisation: SET_USER_CLIP_ENABLE, the clip distances that clip.
    u8 clip_planes = 0xFF;
    // The last program before rasterisation: SET_VIEWPORT_COORDINATE_SWIZZLE, three bits for each of x (2:0), y (6:4),
    // z (10:8) and w (14:12): which component of the position it takes (0 x, 2 y, 4 z, 6 w; odd: negated).
    static constexpr u16 kHalveDepth = 0x0800; // in z's place: z becomes (z + w) / 2, clip depths from -w to w for a device that takes 0 to w
    u16 position_swizzle = kPositionAsIs;
    static constexpr u16 kPositionAsIs = 0x6420;
    // Pixel programs: SET_PS_SATURATE, four bits for each colour output: 0 clamp what is written to a float target or a
    // normalised one, 1 to -1..1 instead of 0..1.
    u32 color_saturate = 0;
    u8 alpha_to_red = 0; // a pixel program: bit k, output k goes to a target of alpha only, which is kept as red
    // The last program before rasterisation, with the viewport transform off (SET_VIEWPORT_SCALE_OFFSET): its positions
    // are pixels of a window of this size, which it turns into clip coordinates. 0: the transform is on.
    u16 window_width = 0, window_height = 0;
    // The last program before rasterisation: clips itself at the near (kClipNear, or kClipNearW where the depth range
    // starts at -w) or far plane with a clip distance of its own. For depth that is clamped at the other plane only.
    u8 clip_z = 0;
    static constexpr u8 kClipNear = 1, kClipFar = 2, kClipNearW = 3;
    // Task and mesh programs (SET_MESH_SHADER_A and B, SET_MESH_INIT_SHADER), and what a mesh program writes for each of its
    // primitives: the output map of the geometry program's header (OutputMap).
    struct Mesh {
        u32 vertices = 0, primitives = 0; // at most
        u32 corners = 3;                  // of a primitive
        u32 threads = 32;                 // of the program's group
        u32 payload_words = 0;            // between the two (0: no task program)
        u32 shared_bytes = 0;             // of the program's group (LDS, STS)
        std::vector<u32> of_primitive;
        bool operator==(const Mesh&) const = default;
    } mesh;
    std::array<u32, kVaryingWords> per_primitive{}; // pixel programs: the generic components that a mesh program wrote for the whole primitive
    // Pixel programs: SET_CT_MRT_ENABLE off: colour output 0 goes to this many targets. 0: each output to its own.
    u8 color_broadcast = 0;
};
// Vertex programs that read their vertex id (CompiledShader::reads_vertex_id) have a push constant at offset 0:
// an int that is added to Vulkan's vertex index, which counts from the draw's first vertex or base vertex.

enum class SpirvStage {
    // Test entry point: a compute shader with one invocation. Binding 0 (set 0) is a storage
    // buffer { uint r[256]; uint p[8]; uint result; }: registers and predicates are loaded from
    // it, the program runs, and they are written back with result = 1 (exit) or 2 (kill).
    // Constant buffer i is a uniform buffer { uvec4 data[4096]; } at binding 1 + i; the k-th
    // texture handle used (ascending) a combined image and sampler at binding 19 + k.
    TestCompute,
    // Vertex shader: generic inputs at Location = attribute slot (vec4 of StageInterface type),
    // vertex and instance index; outputs Position, PointSize, ClipDistance[8] and each generic
    // output component as a float at Location = slot, Component = component.
    Vertex,
    // Pixel shader: FragCoord, generic input components as floats at Location/Component with the
    // header's interpolation (Flat for constant, NoPerspective, Centroid); colour outputs at
    // Location = render target; SampleMask; FragDepth (DepthReplacing). KIL becomes OpKill.
    Fragment,
    // Geometry shader: per-vertex inputs as arrays (generic components at Location/Component,
    // Position), PrimitiveId, InvocationId; outputs as the vertex shader's plus Layer and
    // ViewportIndex; OUT becomes OpEmitVertex / OpEndPrimitive. The input primitive comes from the
    // draw (StageInterface), the output topology, vertex count and invocations from the header.
    Geometry,
    // Tessellation control and evaluation shaders. Per-vertex inputs are arrays of 32
    // (gl_MaxPatchVertices); control outputs per vertex are arrays of the header's output vertex
    // count, indexed by the AST's vertex register; patch attributes: TessLevelOuter[4] (0x000),
    // TessLevelInner[2] (0x010), patch attribute N at Location 31 - N (decorated Patch). The
    // evaluation domain, spacing, winding and point mode come from the draw state (StageInterface).
    TessControl,
    TessEval,
    // Compute shader (a MAXWELL_COMPUTE_B launch; a program without a header): the workgroup size
    // and the local and shared memory sizes come from the launch (StageInterface); registers start
    // at zero; S2R thread and block ids are LocalInvocationId and WorkgroupId; constant buffers,
    // textures and the global memory table at the interface's bindings, as for graphics.
    Compute,
    // Task and mesh programs (SET_MESH_CONTROL; VK_EXT_mesh_shader, SPIR-V 1.4). What they write as memory (ir::StageStore) is
    // kept in the workgroup's memory and handed on when all threads have ended.
    Task,
    Mesh,
};

enum class DenormMode {
    Preserve, // Maxwell's behaviour (instructions without .FTZ); needs shaderDenormPreserveFloat32
    Flush,    // denormals become zero (needs shaderDenormFlushToZeroFloat32), a declared difference
    Unspecified, // no request: the device decides (lavapipe supports neither mode and flushes)
};

struct SpirvResult {
    std::vector<u32> words;
    std::string error; // non-empty: no module (the program was not translated, or a bad target)
    // Where the program's buffers are, told to it with the records of its storage images (behind them, kHintWords for each): the
    // base pointers, by (constant buffer slot, offset); slot ~0: not one that is known. A program told nothing looks in the table.
    std::vector<std::pair<u32, u32>> global_hints = {};
};
constexpr u32 kHintWords = 8; // guest address (2 words), bytes, 0; the device's address (2 words), 0, 0

SpirvResult EmitSpirv(const ir::Program& p, SpirvStage stage, DenormMode denorm = DenormMode::Preserve,
                      const StageInterface* iface = nullptr);

// Structural self-check of a module (header, instruction lengths, every result id defined once
// and within the bound). Not a substitute for spirv-val, which CI runs on generated modules.
std::string CheckSpirvStructure(const std::vector<u32>& words);

} // namespace nexus::gpu::shader
