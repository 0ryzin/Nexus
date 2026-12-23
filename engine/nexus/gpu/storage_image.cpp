// SPDX-License-Identifier: GPL-3.0-or-later
// Storage image shapes and records. Original NEXUS code; see storage_image.h.
#include "gpu/storage_image.h"

#include <algorithm>
#include <cstdio>

#include "gpu/gpu.h"
#include "gpu/renderer.h"

namespace nexus::gpu {

using namespace shader::ir;

namespace {
u32 Components(u32 components);
std::string Name(const ImageUse& u);
} // namespace

u32 ImageShape(const TextureHeader& h) {
    const bool linear = h.version == TicVersion::Pitch || h.version == TicVersion::OneDBuffer;
    return h.components | h.r_type << 7 | (linear ? kShapeLinear : 0u) | kShapeKnown;
}

namespace {
std::string Name(const ImageUse& u) {
    char b[48];
    if (u.handle & kHandleInCbuf) std::snprintf(b, sizeof b, "handle in c[%u][0x%x]", u.handle >> 16 & 0x1F, (u.handle & 0x3FFF) * 4);
    else std::snprintf(b, sizeof b, "handle %u", u.handle);
    return b;
}

// How many components a format the shader converts has (translate.cpp, FormatLayout).
u32 Components(u32 components) {
    switch (components) {
    case 0x01: case 0x03: case 0x08: case 0x09: return 4;
    case 0x02: case 0x15: case 0x21: return 3;
    case 0x04: case 0x0c: case 0x18: return 2;
    default: return 1;
    }
}

} // namespace

std::string ImageRecord(const ImageUse& u, const TextureHeader& h, u32 w[kImageWords], std::string* note) {
    std::fill(w, w + kImageWords, 0u);
    const TextureStorage st = TextureComponents(h.components);
    if (!st.name) return "texture format " + std::to_string(h.components);
    // what a size query gives
    const bool cube = h.type == TicType::Cube || h.type == TicType::CubeArray;
    const bool one_d = h.type == TicType::D1 || h.type == TicType::D1Array || h.type == TicType::D1Buffer;
    w[ImgQueryWidth] = h.width;
    w[ImgQueryHeight] = one_d ? 0 : h.height;
    w[ImgQueryDepth] = h.type == TicType::D3 ? h.depth | 0x80000000u : h.type == TicType::D1Array || h.type == TicType::D2Array || h.type == TicType::CubeArray ? h.depth : 0;
    w[ImgQueryLevels] = h.type == TicType::D2NoMipmap || h.type == TicType::D1Buffer || h.multi_sample_count ? 1 : h.max_mip_level + 1;
    if (h.type == TicType::D1Array) { w[ImgQueryHeight] = h.depth; w[ImgQueryDepth] = 0; } // width, layers
    if (u.query) return {};

    // the program's image type against the header's: an array's layers are those of a 2D array, a cube or
    // a cube array; other mixes of arrays and plain images only change which layers can be reached
    if ((u.dim == TexDim::D3) != (h.type == TicType::D3)) return "a 3D image used as another type, or the reverse";
    if (one_d != (u.dim == TexDim::D1)) return "a 1D image used as another type, or the reverse";
    if (cube && !u.array) return "a cube map used as a plain 2D image";
    if (u.typed) {
        const u32 n = Components(h.components), types[4] = {h.r_type, h.g_type, h.b_type, h.a_type};
        for (u32 i = 1; i < n; ++i) if (types[i] != types[0]) return std::string("format ") + st.name + " with mixed component data types";
        if (h.r_type < 1 || (h.r_type > 4 && h.r_type != 7)) return std::string("format ") + st.name + " with data type " + std::to_string(h.r_type);
        if (h.srgb && note) *note = std::string("formatted access to an sRGB image (") + st.name + "): taken without conversion";
        // the header's component selection is for sampling; what formatted image accesses make of one that
        // moves components is not confirmed
        for (u32 i = 0; i < n; ++i) if (h.source[i] != 2 + i && note) *note = std::string("formatted access to an image (") + st.name + ") whose header reorders components: taken in memory order";
    }
    if (h.version == TicVersion::OneDBuffer) {
        w[ImgAddrLo] = static_cast<u32>(h.address);
        w[ImgAddrHi] = static_cast<u32>(h.address >> 32);
        w[ImgWidth] = h.width;
        w[ImgHeight] = w[ImgLayers] = 1;
        return {};
    }
    TextureLayout l;
    std::string why;
    if (!LayoutTexture(h, st, l, why)) return why;
    if (h.view_min_mip >= l.levels) return "a view with no levels";
    const TextureLevel& lv = l.level[h.view_min_mip];
    const u64 addr = h.address + lv.offset;
    w[ImgAddrLo] = static_cast<u32>(addr);
    w[ImgAddrHi] = static_cast<u32>(addr >> 32);
    w[ImgWidth] = lv.width_el;
    w[ImgHeight] = lv.height_el;
    w[ImgLayers] = h.type == TicType::D3 ? lv.depth : l.layers;
    w[ImgLayerBytes] = static_cast<u32>(l.layer_stride);
    if (lv.block_linear) {
        w[ImgBlockHeight] = lv.bl.block_height_log2;
        w[ImgBlockDepth] = lv.bl.block_depth_log2;
        w[ImgStride] = lv.bl.blocks_x();
        w[ImgSliceBytes] = static_cast<u32>(lv.bl.block_bytes() * lv.bl.blocks_x() * lv.bl.blocks_y());
    } else {
        w[ImgStride] = lv.pitch;
    }
    return {};
}

std::vector<u32> ImageShapes(const shader::CompiledShader& sh, const u32* regs, const ConstantBufferBinding* cbufs, AddressSpace& as) {
    std::vector<u32> out(sh.images.size(), 0);
    for (size_t k = 0; k < out.size(); ++k) {
        u32 tic[8];
        std::string why;
        if (ReadTextureHeader(regs, cbufs, sh.handle_exprs, as, sh.images[k].handle, tic, why)) if (const TextureHeader h = DecodeTic(tic); h.address && as.Find(h.address)) out[k] = ImageShape(h);
    }
    return out;
}

std::string ImageRecords(const shader::CompiledShader& sh, const u32* regs, const ConstantBufferBinding* cbufs, AddressSpace& as, std::vector<u32>& words, std::vector<std::string>& notices) {
    words.assign(sh.images.size() * kImageWords, 0);
    for (size_t k = 0; k < sh.images.size(); ++k) {
        const ImageUse& u = sh.images[k];
        u32 tic[8];
        std::string why;
        if (!ReadTextureHeader(regs, cbufs, sh.handle_exprs, as, u.handle, tic, why)) continue; // no image: one of no size, whose loads give 0 and whose stores go nowhere (told by ImageShapes' caller)
        const TextureHeader h = DecodeTic(tic);
        if (!h.address || !as.Find(h.address)) continue;
        if (!u.query && (k >= sh.iface.image_shape.size() || sh.iface.image_shape[k] != ImageShape(h))) return "storage image (" + Name(u) + "): the program was compiled for another format";
        u32* const w = &words[k * kImageWords];
        std::string note;
        if (std::string e = ImageRecord(u, h, w, &note); !e.empty()) {
            w[ImgAddrLo] = w[ImgAddrHi] = w[ImgWidth] = w[ImgHeight] = w[ImgLayers] = 0;
            note = e + ": it reads as zeros and nothing is stored in it";
        }
        if (!note.empty()) notices.push_back("storage image (" + Name(u) + "): " + note);
    }
    return {};
}

} // namespace nexus::gpu
