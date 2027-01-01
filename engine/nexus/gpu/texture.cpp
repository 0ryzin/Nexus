// SPDX-License-Identifier: GPL-3.0-or-later
// Maxwell texture headers, samplers and texture layout. Original NEXUS code; see texture.h for
// the sources.
#include "gpu/texture.h"

#include <algorithm>
#include <bit>

#include "gpu/gpu.h"
#include "gpu/renderer.h"
#include "gpu/shader/draw_value.h"

namespace nexus::gpu {

TextureHeader DecodeTic(const u32 w[8]) {
    auto B = [w](u32 hi, u32 lo) { return DescriptorBits(w, hi, lo); };
    TextureHeader h;
    h.components = B(6, 0);
    // The colour names of depth-stencil texels: the same bits under another name (G24R8 is Z24S8, and so on).
    if (h.components == 0x0e) h.components = 0x29;
    else if (h.components == 0x0d) h.components = 0x2b;
    else if (h.components == 0x05) h.components = 0x30;
    h.r_type = B(9, 7); h.g_type = B(12, 10); h.b_type = B(15, 13); h.a_type = B(18, 16);
    h.source[0] = B(21, 19); h.source[1] = B(24, 22); h.source[2] = B(27, 25); h.source[3] = B(30, 28);
    h.pack_components = B(31, 31);
    h.version = static_cast<TicVersion>(B(87, 85));
    if (h.version == TicVersion::Pitch || h.version == TicVersion::PitchColorKey) {
        h.address = (u64{B(63, 37)} << 5) | (u64{B(79, 64)} << 32);
        h.pitch = B(111, 96) << 5;
    } else if (h.version == TicVersion::OneDBuffer) { // clb197tex.h TEXHEAD_1D: a byte address and a 32-bit width
        h.address = u64{B(63, 32)} | (u64{B(79, 64)} << 32);
    } else {
        h.gob_depth_offset = B(38, 37);
        h.address = (u64{B(63, 41)} << 9) | (u64{B(79, 64)} << 32);
        h.block_width_log2 = B(98, 96);
        h.block_height_log2 = B(101, 99);
        h.block_depth_log2 = B(104, 102);
        h.tile_width_in_gobs = B(108, 106);
        h.gob3d = B(109, 109);
    }
    h.depth_texture = B(123, 123);
    h.max_mip_level = B(127, 124);
    h.width = B(143, 128) + 1;
    if (h.version == TicVersion::OneDBuffer) h.width = (B(111, 96) << 16 | B(143, 128)) + 1;
    h.srgb = B(150, 150);
    h.type = static_cast<TicType>(B(154, 151));
    h.height = B(175, 160) + 1;
    h.depth = B(189, 176) + 1;
    h.normalized_coords = B(191, 191);
    h.mip_lod_bias = B(210, 198);
    h.view_min_mip = B(227, 224);
    h.view_max_mip = B(231, 228);
    h.multi_sample_count = B(235, 232);
    h.min_lod_clamp = B(247, 236);
    return h;
}

SamplerState DecodeTsc(const u32 w[8]) {
    auto B = [w](u32 hi, u32 lo) { return DescriptorBits(w, hi, lo); };
    SamplerState s;
    s.address_u = B(2, 0); s.address_v = B(5, 3); s.address_p = B(8, 6);
    s.depth_compare = B(9, 9);
    s.compare_func = B(12, 10);
    s.srgb = B(13, 13);
    s.max_anisotropy = B(22, 20);
    s.mag_filter = B(32 + 2, 32 + 0);
    s.min_lod_clamp_integer = B(32 + 3, 32 + 3);
    s.min_filter = B(32 + 5, 32 + 4);
    s.mip_filter = B(32 + 7, 32 + 6);
    s.cube_interface = B(32 + 9, 32 + 8);
    s.reduction = B(32 + 11, 32 + 10);
    s.mip_lod_bias = B(32 + 24, 32 + 12);
    s.force_unnormalized = B(32 + 25, 32 + 25);
    s.trilin_opt = B(32 + 30, 32 + 26);
    s.min_lod_clamp = B(64 + 11, 64 + 0);
    s.max_lod_clamp = B(64 + 23, 64 + 12);
    for (int i = 0; i < 4; ++i) s.border[i] = std::bit_cast<float>(w[4 + i]);
    return s;
}

TextureStorage TextureComponents(u32 c) {
    switch (c) {
    case 0x01: return {"R32_G32_B32_A32", 16};
    case 0x02: return {"R32_G32_B32", 12};
    case 0x03: return {"R16_G16_B16_A16", 8};
    case 0x04: return {"R32_G32", 8};
    case 0x08: return {"A8B8G8R8", 4};
    case 0x09: return {"A2B10G10R10", 4};
    case 0x0c: return {"R16_G16", 4};
    case 0x0f: return {"R32", 4};
    case 0x12: return {"A4B4G4R4", 2};
    case 0x13: return {"A5B5G5R1", 2};
    case 0x14: return {"A1B5G5R5", 2};
    case 0x15: return {"B5G6R5", 2};
    case 0x18: return {"G8R8", 2};
    case 0x1b: return {"R16", 2};
    case 0x1d: return {"R8", 1};
    case 0x1e: return {"G4R4", 1};
    case 0x20: return {"E5B9G9R9_SHAREDEXP", 4};
    case 0x21: return {"BF10GF11RF11", 4};
    case 0x24: return {"DXT1", 8, 4, 4};
    case 0x25: return {"DXT23", 16, 4, 4};
    case 0x26: return {"DXT45", 16, 4, 4};
    case 0x27: return {"DXN1", 8, 4, 4};
    case 0x28: return {"DXN2", 16, 4, 4};
    // depth formats (names list the highest bits first: docs/stage2/RENDERER.md, "Depth format bit order")
    case 0x29: return {"Z24S8", 4};
    case 0x2a: return {"X8Z24", 4};
    case 0x2b: return {"S8Z24", 4};
    case 0x2f: return {"ZF32", 4};
    case 0x30: return {"ZF32_X24S8", 8};
    case 0x3a: return {"Z16", 2};
    case 0x10: return {"BC6H_SF16", 16, 4, 4};
    case 0x11: return {"BC6H_UF16", 16, 4, 4};
    case 0x17: return {"BC7U", 16, 4, 4};
    case 0x06: return {"ETC2_RGB", 8, 4, 4};
    case 0x0a: return {"ETC2_RGB_PTA", 8, 4, 4};
    case 0x0b: return {"ETC2_RGBA", 16, 4, 4};
    case 0x19: return {"EAC", 8, 4, 4};
    case 0x1a: return {"EACX2", 16, 4, 4};
    case 0x40: return {"ASTC_2D_4X4", 16, 4, 4};
    case 0x50: return {"ASTC_2D_5X4", 16, 5, 4};
    case 0x41: return {"ASTC_2D_5X5", 16, 5, 5};
    case 0x51: return {"ASTC_2D_6X5", 16, 6, 5};
    case 0x42: return {"ASTC_2D_6X6", 16, 6, 6};
    case 0x55: return {"ASTC_2D_8X5", 16, 8, 5};
    case 0x52: return {"ASTC_2D_8X6", 16, 8, 6};
    case 0x44: return {"ASTC_2D_8X8", 16, 8, 8};
    case 0x56: return {"ASTC_2D_10X5", 16, 10, 5};
    case 0x57: return {"ASTC_2D_10X6", 16, 10, 6};
    case 0x53: return {"ASTC_2D_10X8", 16, 10, 8};
    case 0x45: return {"ASTC_2D_10X10", 16, 10, 10};
    case 0x54: return {"ASTC_2D_12X10", 16, 12, 10};
    case 0x46: return {"ASTC_2D_12X12", 16, 12, 12};
    // Not known yet: depth/stencil, the 4- and 5-bit packed, video and subsampled formats.
    default: return {};
    }
}

u32 AutoBlockHeight(u32 log2, u32 rows) {
    while (log2 > 0 && (kGobHeight << (log2 - 1)) >= rows) --log2;
    return log2;
}

u32 AutoBlockDepth(u32 log2, u32 slices) {
    while (log2 > 0 && (1u << (log2 - 1)) >= slices) --log2;
    return log2;
}

bool LayoutTexture(const TextureHeader& h, const TextureStorage& s, TextureLayout& out, std::string& why) {
    out = TextureLayout{};
    if (!s.bytes) { why = "unknown texture format"; return false; }
    const bool pitch = h.version == TicVersion::Pitch;
    if (!pitch && h.version != TicVersion::BlockLinear) { why = "texture header version " + std::to_string(static_cast<u32>(h.version)); return false; }
    u32 width = h.width, height = h.height, depth = 1, layers = 1, levels = h.max_mip_level + 1;
    if (h.multi_sample_count) { // a texel for every sample (gpu/vk/ms_copy.h; the cell of each mode)
        static const u8 kX[6] = {0, 1, 1, 2, 2, 1}, kY[6] = {0, 0, 1, 1, 1, 0};
        if (h.multi_sample_count > 5) { why = "textures with 16 samples or a coverage mode (MULTI_SAMPLE_COUNT " + std::to_string(h.multi_sample_count) + ")"; return false; }
        if ((h.type != TicType::D2 && h.type != TicType::D2NoMipmap && h.type != TicType::D2Array) || h.max_mip_level) { why = "multisampled textures other than 2D ones with one level"; return false; }
        width <<= kX[h.multi_sample_count];
        height <<= kY[h.multi_sample_count];
    }
    switch (h.type) {
    case TicType::D1: height = 1; break;
    case TicType::D2: break;
    case TicType::D2NoMipmap: levels = 1; break;
    case TicType::D3: depth = h.depth; break;
    case TicType::D2Array: layers = h.depth; break; // layer count in DEPTH_MINUS_ONE + 1 (assumed)
    case TicType::Cube: layers = 6; break;
    // deko3d tic_generate.cpp: a 1D array has height 1 and its layer count in DEPTH; a cube array
    // has its cube count in DEPTH, six faces (layers) each
    case TicType::D1Array: height = 1; layers = h.depth; break;
    case TicType::CubeArray: layers = 6 * h.depth; break;
    default: why = "texture type " + std::to_string(static_cast<u32>(h.type)); return false;
    }
    if (pitch && (levels != 1 || layers != 1 || depth != 1 || h.type == TicType::D1)) {
        why = "pitch textures other than single-level 2D"; return false;
    }
    if (!pitch && (h.block_width_log2 || h.tile_width_in_gobs || h.gob3d || h.gob_depth_offset)) {
        why = "block-linear texture tiling (block width, tile width, GOB3D, GOB depth offset) other than the default"; return false;
    }
    if (!pitch && (h.block_height_log2 > 5 || h.block_depth_log2 > 5)) { why = "texture block size"; return false; }
    out.layers = layers;
    out.levels = levels;
    u64 offset = 0;
    u64 block0 = 0;
    for (u32 i = 0; i < levels; ++i) {
        TextureLevel l;
        l.width = std::max(1u, width >> i);
        l.height = std::max(1u, height >> i);
        l.depth = std::max(1u, depth >> i);
        l.width_el = (l.width + s.block_w - 1) / s.block_w;
        l.height_el = (l.height + s.block_h - 1) / s.block_h;
        l.element_bytes = s.bytes;
        l.offset = offset;
        if (pitch) {
            if (h.pitch < u64{l.width_el} * s.bytes) { why = "texture pitch smaller than a row"; return false; }
            l.pitch = h.pitch;
            l.bytes = u64{h.pitch} * l.height_el;
        } else {
            l.block_linear = true;
            l.bl = BlockLinear{l.width_el * s.bytes, l.height_el, l.depth, AutoBlockHeight(h.block_height_log2, l.height_el),
                               levels == 1 ? h.block_depth_log2 : AutoBlockDepth(h.block_depth_log2, l.depth)}; // (a volume with one level keeps its blocks' depth: found in Lichii's texture_cache/util.cpp)
            l.bytes = l.bl.size();
            if (i == 0) block0 = l.bl.block_bytes();
        }
        offset += l.bytes;
        out.level.push_back(l);
        if (offset > (1ull << 30)) { why = "a texture larger than 1 GiB"; return false; }
    }
    // More levels than its size allows (the header may say so; they take their place in memory): the last one is a texel, and Vulkan takes no more.
    if (const u32 most = static_cast<u32>(std::bit_width(std::max({out.level[0].width, out.level[0].height, out.level[0].depth}))); levels > most) { out.levels = most; out.level.resize(most); }
    out.layer_stride = block0 ? (offset + block0 - 1) / block0 * block0 : offset;
    out.total_bytes = out.layer_stride * (layers - 1) + offset;
    if (out.total_bytes > (1ull << 30)) { why = "a texture larger than 1 GiB"; return false; }
    return true;
}

bool CloseReads::First(u64 address, void* to, size_t n) {
    if (!as.Read(address, to, n)) return false;
    if ((address & 4095) + n <= 4096) if (const u8* const host = as.Lying(address >> 12)) pages_[next_++ & 7] = {address >> 12, host};
    return true;
}

bool ConstantBufferBinding::Read(AddressSpace& as, u32 offset, void* to, size_t n) const {
    if (!host) return as.Read(address + offset, to, n);
    std::memcpy(to, reinterpret_cast<const u8*>(host->data()) + offset, n);
    return true;
}

namespace {
// The word a texture handle names: at a word index of the texture constant buffer (SET_BINDLESS_TEXTURE),
// the constant buffer word a program reads it from (shader::ir::kHandleInCbuf), or one put together from several.
bool ReadHandle(const u32* regs, const ConstantBufferBinding* cbufs, const HandleExprs& exprs, CloseReads& as, u32 handle, u32& word, std::string& why) {
    const auto read = [&](u32 slot, u32 offset, u32& out) {
        if (slot >= 18) { why = "texture handle constant buffer slot " + std::to_string(slot); return false; }
        const ConstantBufferBinding& cb = cbufs[slot];
        if (!cb.valid || u64{offset} + 4 > cb.size) {
            why = "texture handle " + std::to_string(offset / 4) + " outside the bound texture constant buffer (slot " + std::to_string(slot) + ")";
            return false;
        }
        if (!(cb.host ? cb.Read(as.as, offset, &out, 4) : as.Read(cb.address + offset, &out, 4))) { why = "the texture constant buffer is in unmapped GPU memory"; return false; }
        return true;
    };
    handle &= ~shader::ir::kHandleKind;
    if (handle & shader::ir::kHandleInCbuf) return read(handle >> 16 & 0x1F, (handle & 0x3FFF) * 4, word);
    if (handle & shader::ir::kHandleExpr) { // of several words
        const u32 i = handle & ~shader::ir::kHandleExpr;
        if (i >= exprs.size()) { why = "a texture handle the program does not describe"; return false; }
        if (!exprs[i].steps.empty()) {
            const bool ok = shader::DrawValue(exprs[i].steps, read, [&](u64 at, u32& w) { return as.Read(at, &w, 4); }, word);
            if (!ok && why.empty()) why = "a texture handle is read from memory that is not mapped";
            return ok;
        }
        word = exprs[i].constant;
        for (const auto& t : exprs[i].terms) {
            u32 w = 0;
            if (!read(t.slot, t.offset, w)) return false;
            w &= t.mask;
            word |= t.shift >= 0 ? w << t.shift : w >> -t.shift;
        }
        return true;
    }
    return read(regs[0x2608 / 4] & 0x1F, handle * 4, word); // SET_BINDLESS_TEXTURE: CONSTANT_BUFFER_SLOT_SELECT
}
bool ReadHeader(const u32* regs, CloseReads& as, u32 index, u32 tic[8], std::string& why) {
    const u64 pool = (u64{regs[0x1574 / 4] & 0xFF} << 32) | regs[0x1578 / 4];
    const u32 max = regs[0x157C / 4] & 0x3FFFFF;
    if (index > max) { why = "texture header index " + std::to_string(index) + " past the pool's maximum " + std::to_string(max); return false; }
    if (!as.Read(pool + u64{index} * 32, tic, 32)) { why = "the texture header pool is in unmapped GPU memory"; return false; }
    return true;
}
} // namespace

bool ReadTextureHeader(const u32* regs, const ConstantBufferBinding* cbufs, const HandleExprs& exprs, AddressSpace& space, u32 handle, u32 tic[8], std::string& why) {
    u32 word = 0;
    CloseReads as(space);
    return ReadHandle(regs, cbufs, exprs, as, handle, word, why) && ReadHeader(regs, as, word & 0xFFFFF, tic, why);
}

bool IsDepthFormat(u32 components) {
    switch (components) { case 0x3a: case 0x2a: case 0x2b: case 0x29: case 0x2f: case 0x30: return true; default: return false; }
}

u32 SampledType(const TextureHeader& h) {
    if (!IsDepthFormat(h.components)) return h.r_type == 3 || h.r_type == 4 ? h.r_type : 0;
    const u32 depth = h.components == 0x29 ? 3 : 2, stencil = h.components == 0x29 ? 2 : h.components == 0x2b || h.components == 0x30 ? 3 : ~0u;
    for (u32 src : h.source) { if (src == depth) return 0; if (src == stencil) { const u32 t = stencil == 2 ? h.r_type : h.g_type; return t == 3 || t == 4 ? t : 0; } }
    return 0;
}

bool TextureFitsUse(const TextureHeader& h, const shader::ir::TexBinding& use) {
    using shader::ir::TexDim;
    const bool whole = h.r_type == 3 || h.r_type == 4; // integers are not compared
    if (!h.address || (use.shadow && whole && !IsDepthFormat(h.components)) || use.ms != (h.multi_sample_count != 0)) return false;
    switch (h.type) {
    // (a plain texture is an array of one layer, and an array's or a cube's first layer a plain texture: texture_plan.cpp)
    case TicType::D1: case TicType::D1Array: return use.dim == TexDim::D1;
    case TicType::D1Buffer: return use.dim == TexDim::D1 && !use.array && !use.shadow;
    case TicType::D2: case TicType::D2NoMipmap: return use.dim == TexDim::D2;
    case TicType::D2Array: return use.dim == TexDim::D2 || (use.dim == TexDim::Cube && h.width == h.height && h.depth >= 6 && !use.ms);
    case TicType::D3: return use.dim == TexDim::D3;
    case TicType::Cube: case TicType::CubeArray: return use.dim == TexDim::Cube || use.dim == TexDim::D2;
    default: return false;
    }
}

bool ReadTextureWords(const u32* regs, const ConstantBufferBinding* cbufs, const shader::CompiledShader& sh, AddressSpace& space, int sampler_via_header, u32* to, std::string& why) {
    CloseReads as(space);
    const auto reg = [regs](u32 m) { return regs[m / 4]; };
    const u64 tics = (u64{reg(0x1574) & 0xFF} << 32) | reg(0x1578), tscs = (u64{reg(0x155C) & 0xFF} << 32) | reg(0x1560);
    const u32 tic_max = reg(0x157C) & 0x3FFFFF, tsc_max = reg(0x1564) & 0xFFFFF;
    const bool via_header = sampler_via_header < 0 ? (reg(0x1234) & 1) : sampler_via_header != 0;
    for (const auto& [handle, use] : sh.textures) {
        u32 word = 0;
        if (!ReadHandle(regs, cbufs, sh.handle_exprs, as, handle, word, why)) return false;
        const u32 tic = word & 0xFFFFF, tsc = via_header ? tic : word >> 20;
        if (tic > tic_max || tsc > tsc_max || !as.Read(tics + u64{tic} * 32, to, 32) || !as.Read(tscs + u64{tsc} * 32, to + 8, 32)) return false;
        to += 16;
    }
    for (const auto& u : sh.images) {
        u32 word = 0;
        if (!ReadHandle(regs, cbufs, sh.handle_exprs, as, u.handle, word, why) || (word & 0xFFFFF) > tic_max || !as.Read(tics + u64{word & 0xFFFFF} * 32, to, 32)) return false;
        to += 8;
    }
    return true;
}

bool ReadTextureDescriptors(const u32* regs, const ConstantBufferBinding* cbufs, const HandleExprs& exprs, CloseReads& as, u32 handle, TextureDescriptors& out,
                            std::string& why, int sampler_via_header) {
    u32 word = 0;
    return ReadHandle(regs, cbufs, exprs, as, handle, word, why) && ReadTextureDescriptorsOf(regs, as, word, out, why, sampler_via_header);
}
bool ReadTextureDescriptorsOf(const u32* regs, CloseReads& as, u32 word, TextureDescriptors& out, std::string& why, int sampler_via_header) {
    auto reg = [regs](u32 m) { return regs[m / 4]; };
    out.tic_index = word & 0xFFFFF;
    const bool via_header = sampler_via_header < 0 ? (reg(0x1234) & 1) : sampler_via_header != 0; // SET_SAMPLER_BINDING or the QMD
    out.tsc_index = via_header ? out.tic_index : word >> 20;
    if (!ReadHeader(regs, as, out.tic_index, out.tic, why)) return false;
    const u64 tsc_pool = (u64{reg(0x155C) & 0xFF} << 32) | reg(0x1560);
    const u32 tsc_max = reg(0x1564) & 0xFFFFF;
    if (out.tsc_index > tsc_max) { why = "sampler index " + std::to_string(out.tsc_index) + " past the pool's maximum " + std::to_string(tsc_max); return false; }
    if (!as.Read(tsc_pool + u64{out.tsc_index} * 32, out.tsc, 32)) { why = "the sampler pool is in unmapped GPU memory"; return false; }
    return true;
}

} // namespace nexus::gpu
