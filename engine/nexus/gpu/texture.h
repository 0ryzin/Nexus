// SPDX-License-Identifier: GPL-3.0-or-later
// Maxwell texture headers (TIC) and samplers (TSC) as the GPU reads them from memory, and the
// memory layout of a texture's levels and layers. Original NEXUS code.
//
// Sources:
//  * Field positions and values: NVIDIA open-gpu-doc clb197tex.h (MIT, vendored unmodified in
//    gpu/third_party/open-gpu-doc).
//  * Texture handles: a bound texture instruction's handle is a word index into the constant
//    buffer chosen by SET_BINDLESS_TEXTURE; the word holds the TIC index in bits 19:0 and the TSC
//    index in bits 31:20 (nouveau's code generator as copied in UAM, commit 5a5afc2: the handle
//    is built with INSBF 0x1400 of the TIC handle into the TSC handle, and bound handles are read
//    from texBindBase + 4 * slot). Facts only; no code copied.
//  * Level and layer layout, and the block-size auto-sizing of texture levels: envytools
//    docs/hw/memory/g80-surface.rst (MIT; documentation, used as a reference). Written for G80 to
//    GF100; that Maxwell (Tegra X1) keeps it is assumed, not confirmed.
#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/host_atomic.h"

#include "common/types.h"
#include "gpu/block_linear.h"
#include "gpu/shader/ir.h"

namespace nexus::gpu {

// The bits hi..lo (inclusive) of an n-word little-endian descriptor.
inline u32 DescriptorBits(const u32* w, u32 hi, u32 lo) {
    u32 v = 0;
    for (u32 b = lo; b <= hi; ++b) v |= ((w[b / 32] >> (b % 32)) & 1u) << (b - lo);
    return v;
}

enum class TicVersion : u32 { OneDBuffer = 0, PitchColorKey = 1, Pitch = 2, BlockLinear = 3, BlockLinearColorKey = 4 };
enum class TicType : u32 { D1 = 0, D2 = 1, D3 = 2, Cube = 3, D1Array = 4, D2Array = 5, D1Buffer = 6, D2NoMipmap = 7, CubeArray = 8 };

struct TextureHeader {
    u32 components = 0;                 // COMPONENTS (format)
    u32 r_type = 0, g_type = 0, b_type = 0, a_type = 0; // R..A_DATA_TYPE: 1 SNORM, 2 UNORM, 3 SINT, 4 UINT, 5/6 *_FORCE_FP16, 7 FLOAT
    u32 source[4] = {};                 // X..W_SOURCE: 0 zero, 2 R, 3 G, 4 B, 5 A, 6 one (int), 7 one (float)
    bool pack_components = false;
    TicVersion version = TicVersion::OneDBuffer;
    u64 address = 0;
    u32 pitch = 0;                      // pitch headers: bytes per row
    u32 gob_depth_offset = 0;
    u32 block_width_log2 = 0, block_height_log2 = 0, block_depth_log2 = 0; // GOBS_PER_BLOCK_*
    u32 tile_width_in_gobs = 0;
    bool gob3d = false;
    bool depth_texture = false;
    u32 max_mip_level = 0;
    u32 width = 1, height = 1, depth = 1; // *_MINUS_ONE + 1 (depth: slices or array layers)
    bool srgb = false, normalized_coords = false;
    TicType type = TicType::D1;
    u32 mip_lod_bias = 0, min_lod_clamp = 0;  // raw fields
    u32 view_min_mip = 0, view_max_mip = 0;   // RES_VIEW_MIN/MAX_MIP_LEVEL
    u32 multi_sample_count = 0;
};
TextureHeader DecodeTic(const u32 w[8]);

struct SamplerState {
    u32 address_u = 0, address_v = 0, address_p = 0; // 0 wrap, 1 mirror, 2 clamp to edge, 3 border, 4 clamp (OpenGL), 5..7 mirror once
    bool depth_compare = false;
    u32 compare_func = 0;               // 0 never, 1 less, 2 equal, 3 lequal, 4 greater, 5 notequal, 6 gequal, 7 always
    bool srgb = false;
    u32 max_anisotropy = 0;             // 0: 1:1, 1: 2:1, 2: 4:1, 3: 6:1, 4: 8:1, 5: 10:1, 6: 12:1, 7: 16:1
    u32 mag_filter = 0;                 // 1 point, 2 linear, 3/4 VCAA
    u32 min_filter = 0;                 // 1 point, 2 linear, 3 anisotropic
    u32 mip_filter = 0;                 // 1 none, 2 point, 3 linear
    bool min_lod_clamp_integer = false;
    u32 cube_interface = 0, reduction = 0;
    u32 mip_lod_bias = 0;               // raw 13-bit field
    bool force_unnormalized = false;
    u32 trilin_opt = 0;
    u32 min_lod_clamp = 0, max_lod_clamp = 0; // raw 12-bit fields
    float border[4] = {};
};
SamplerState DecodeTsc(const u32 w[8]);

// A texture format's storage: bytes per element, where an element is one texel or one
// compressed block of block_w x block_h texels. Null name for a format NEXUS does not know.
struct TextureStorage {
    const char* name = nullptr;
    u32 bytes = 0, block_w = 1, block_h = 1;
};
TextureStorage TextureComponents(u32 components);

// One level of one layer, in elements (texels or compressed blocks).
struct TextureLevel {
    u64 offset = 0;          // from the texture's address
    u32 width = 1, height = 1, depth = 1;          // in texels
    u32 width_el = 1, height_el = 1;               // in elements
    bool block_linear = false;
    BlockLinear bl;          // block-linear levels (effective block size after auto-sizing)
    u32 pitch = 0;           // pitch levels
    u32 element_bytes = 0;
    u64 bytes = 0;
    // Byte offset of element (x, y) of slice z, from the level's start.
    u64 Offset(u32 x_el, u32 y_el, u32 z) const {
        return block_linear ? bl.Offset(x_el * element_bytes, y_el, z) : u64{y_el} * pitch + u64{x_el} * element_bytes;
    }
};

struct TextureLayout {
    u32 layers = 1, levels = 1;
    u64 layer_stride = 0;    // bytes between layers
    std::vector<TextureLevel> level; // level i of layer 0 (layer k adds k * layer_stride)
    u64 total_bytes = 0;
};
// The layout of the texture's levels and layers. False, with the reason, for what NEXUS cannot lay
// out (an unsupported header version, type, tiling or size).
bool LayoutTexture(const TextureHeader& h, const TextureStorage& s, TextureLayout& out, std::string& why);

// The auto-sized block height/depth (log2 GOBs) for a level of `rows` element rows and `slices`
// slices: the largest that is not more than twice what is needed (envytools' rule).
u32 AutoBlockHeight(u32 log2, u32 rows);
u32 AutoBlockDepth(u32 log2, u32 slices);

struct ConstantBufferBinding;
class AddressSpace;
namespace shader { struct CompiledShader; }

// A bound texture handle's descriptors: the word at handle * 4 in the stage's constant buffer that
// SET_BINDLESS_TEXTURE selects holds the TIC index (19:0) and TSC index (31:20); with
// SET_SAMPLER_BINDING VIA_HEADER_BINDING the TSC index is the TIC index. The 32-byte TIC and TSC
// are read from SET_TEX_HEADER_POOL and SET_TEX_SAMPLER_POOL, within the pools' maximum indices.
// `regs` are the 3D engine's registers. False, with the reason, when they cannot be read.
struct TextureDescriptors {
    u32 tic_index = 0, tsc_index = 0;
    u32 tic[8] = {}, tsc[8] = {};
};
// What a texture and its sampler mean for a program that reads them in one way. It only depends on those words (and on what the
// renderer can sample), and a game's draws name the same few hundred again and again. Only of those that can be read.
struct TextureTraits {
    static constexpr u32 kPlaces = 2048;
    std::array<u32, 17> key{}; // the header, the sampler, the way (0: an empty place)
    u64 address = 0;
    i32 compare = -1, buffer = -1; // StageInterface::texture_compare, texture_buffer
    u8 kind = 0;                   // 3: signed integers, 4: unsigned
    bool rect = false;
    static size_t Place(const std::array<u32, 17>& k) {
        u64 h = k[16];
        for (size_t i = 0; i < 16; i += 2) h = (h ^ (u64{k[i]} | u64{k[i + 1]} << 32)) * 0x9E3779B97F4A7C15ull, h ^= h >> 29;
        return h >> 7 & (kPlaces - 1);
    }
};
// Those of a program's textures, as they were read for its compilation.
struct PlannedTextures { virtual ~PlannedTextures() = default; };
struct TextureMemo { std::shared_ptr<PlannedTextures> planned; }; // (null until the renderer has seen them)
struct ReadDescriptors {
    std::vector<std::pair<u32, TextureDescriptors>> of; // by handle
    // The same textures as for an earlier draw with the same program: what the renderer made of them then (TextureSet::Add).
    std::shared_ptr<struct TextureMemo> memo;
    const TextureDescriptors* Find(u32 handle, size_t likely) const {
        if (likely < of.size() && of[likely].first == handle) return &of[likely].second;
        for (const auto& [h, d] : of) if (h == handle) return &d;
        return nullptr;
    }
};
// `sampler_via_header`: -1 reads SET_SAMPLER_BINDING (3D); 0 or 1 is the compute QMD's SAMPLER_INDEX.
constexpr u32 kStageTextures = 128; // texture bindings set aside for each stage
// Whether a header's component sizes are those of a depth format.
bool IsDepthFormat(u32 components);
// What a program reads from it: 0 floats, 3 signed or 4 unsigned integers (as R_DATA_TYPE). Of a depth-stencil texture the header's
// sources choose the part (depth: floats, stencil: unsigned), whichever component of the format it is in.
u32 SampledType(const TextureHeader& h);
// Whether a texture is of the kind the program reads (its dimensions, layers, samples and depth comparison).
bool TextureFitsUse(const TextureHeader& h, const shader::ir::TexBinding& use);
using HandleExprs = std::vector<shader::ir::HandleExpr>; // the compiled program's (CompiledShader::handle_exprs)
// The same for the handle itself.
// Small reads close to each other, one after another with nothing in between that could change memory: a draw's texture handles and
// headers. (Each looked up by itself was a fifth of the work for a draw.)
class CloseReads {
public:
    explicit CloseReads(AddressSpace& as) : as(as) {}
    bool Read(u64 address, void* to, size_t n) {
        if ((address & 4095) + n <= 4096) for (const Page& p : pages_) if (p.number == address >> 12) { HostLoad(to, p.host + (address & 4095), n); return true; }
        return First(address, to, n);
    }
    AddressSpace& as;
private:
    bool First(u64 address, void* to, size_t n);
    struct Page { u64 number = ~u64{0}; const u8* host = nullptr; };
    std::array<Page, 8> pages_;
    u32 next_ = 0;
};
bool ReadTextureDescriptorsOf(const u32* regs, CloseReads& as, u32 word, TextureDescriptors& out, std::string& why, int sampler_via_header = -1);
// Every word of a program's textures (16 each: the header's, the sampler's) and storage images (8 each), one after another; false: not all can be read.
bool ReadTextureWords(const u32* regs, const ConstantBufferBinding* cbufs, const shader::CompiledShader& sh, AddressSpace& as, int sampler_via_header, u32* to, std::string& why);
bool ReadTextureDescriptors(const u32* regs, const ConstantBufferBinding* stage_cbufs, const HandleExprs& exprs, CloseReads& as, u32 handle,
                            TextureDescriptors& out, std::string& why, int sampler_via_header = -1);
inline bool ReadTextureDescriptors(const u32* regs, const ConstantBufferBinding* stage_cbufs, const HandleExprs& exprs, AddressSpace& as, u32 handle,
                                   TextureDescriptors& out, std::string& why, int sampler_via_header = -1) {
    CloseReads r(as);
    return ReadTextureDescriptors(regs, stage_cbufs, exprs, r, handle, out, why, sampler_via_header);
}

} // namespace nexus::gpu
