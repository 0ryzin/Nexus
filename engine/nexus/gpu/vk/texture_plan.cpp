// SPDX-License-Identifier: GPL-3.0-or-later
// Texture and sampler plans for the Vulkan renderer. Original NEXUS code; see texture_plan.h.
#include "gpu/vk/texture_plan.h"

#include "gpu/astc.h"
#include "gpu/etc2.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "gpu/vk/formats.h"

namespace nexus::gpu::vk {

namespace {
bool EtcOf(const TextureHeader& h, EtcKind& k) {
    switch (h.components) {
    case 0x06: k = EtcKind::Rgb; return true;
    case 0x0a: k = EtcKind::RgbA1; return true;
    case 0x0b: k = EtcKind::Rgba; return true;
    case 0x19: k = h.r_type == 1 ? EtcKind::R11Signed : EtcKind::R11; return true;
    case 0x1a: k = h.r_type == 1 ? EtcKind::Rg11Signed : EtcKind::Rg11; return true;
    default: return false;
    }
}
} // namespace
namespace {
// What an uncompressed format that a device may lack becomes, and how many bytes its texels then have.
VkFormat OddFormat(VkFormat f, u32& bytes) {
    switch (f) {
    case VK_FORMAT_R32G32B32_SFLOAT: bytes = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case VK_FORMAT_R32G32B32_UINT: bytes = 16; return VK_FORMAT_R32G32B32A32_UINT;
    case VK_FORMAT_R32G32B32_SINT: bytes = 16; return VK_FORMAT_R32G32B32A32_SINT;
    case VK_FORMAT_R8_SRGB: case VK_FORMAT_R8G8_SRGB: bytes = 4; return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_R4G4_UNORM_PACK8: case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16: bytes = 8; return VK_FORMAT_R16G16B16A16_UNORM; // (5 and 6 bits are not whole parts of 8)
    default: return VK_FORMAT_UNDEFINED;
    }
}
void UnpackOdd(VkFormat f, const u8* in, u64 texels, u8* out) {
    struct Field { u8 at, bits; };
    const auto packed = [&](u32 size, std::initializer_list<Field> fields) {
        for (u64 i = 0; i < texels; ++i, in += size, out += 8) {
            u32 v = 0;
            std::memcpy(&v, in, size);
            u16 px[4] = {0, 0, 0, 0xFFFF};
            size_t k = 0;
            for (const Field& c : fields) { const u32 top = (1u << c.bits) - 1; px[k++] = static_cast<u16>(((v >> c.at & top) * 65535u + top / 2) / top); }
            std::memcpy(out, px, 8);
        }
    };
    switch (f) {
    case VK_FORMAT_R4G4_UNORM_PACK8: return packed(1, {{4, 4}, {0, 4}});
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16: return packed(2, {{12, 4}, {8, 4}, {4, 4}, {0, 4}});
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16: return packed(2, {{11, 5}, {6, 5}, {1, 5}, {0, 1}});
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: return packed(2, {{10, 5}, {5, 5}, {0, 5}, {15, 1}});
    case VK_FORMAT_B5G6R5_UNORM_PACK16: return packed(2, {{0, 5}, {5, 6}, {11, 5}});
    case VK_FORMAT_R8_SRGB: case VK_FORMAT_R8G8_SRGB:
        for (u32 n = f == VK_FORMAT_R8_SRGB ? 1 : 2; texels; --texels, in += n, out += 4) { out[0] = in[0]; out[1] = n > 1 ? in[1] : 0; out[2] = 0; out[3] = 255; }
        return;
    default: { // three 32-bit components
        const u32 one = f == VK_FORMAT_R32G32B32_SFLOAT ? 0x3F800000 : 1;
        for (; texels; --texels, in += 12, out += 16) { std::memcpy(out, in, 12); std::memcpy(out + 12, &one, 4); }
    }
    }
}
} // namespace

bool TexturePlan::Pack(const Device& dev) {
    const TextureLevel& top = layout.level[0];
    if (!unpacked || odd != VK_FORMAT_UNDEFINED || header.components < 0x40 || image_type != VK_IMAGE_TYPE_2D || top.depth != 1 || u64{top.width} * top.height < 64 * 64) return false;
    // what the program sees of it: one component or two go by themselves, nearer to what they are
    u32 seen[4], n = 0;
    for (const u32 s : header.source) if (s >= 2 && s <= 5 && std::find(seen, seen + n, s - 2) == seen + n) seen[n++] = s - 2;
    u32 what = 0;
    VkFormat f = header.srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    if (!header.srgb && n && n <= 2) {
        what = (seen[0] + 1) | (n == 2 ? (seen[1] + 1) << 8 : 0);
        f = n == 2 ? VK_FORMAT_BC5_UNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK;
    }
    constexpr VkFormatFeatureFlags kWant = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((dev.FormatProperties(f).optimalTilingFeatures & kWant) != kWant) return false;
    if (what) {
        VkComponentSwizzle* const to[4] = {&swizzle.r, &swizzle.g, &swizzle.b, &swizzle.a};
        for (u32 i = 0; i < 4; ++i) if (const u32 s = header.source[i]; s >= 2 && s <= 5) *to[i] = s - 2 == seen[0] ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_G;
    }
    format = f;
    packed = what + 1;
    return true;
}

void TexturePlan::Unpack(const u8* blocks, u32 width, u32 height, u8* out) const {
    if (odd != VK_FORMAT_UNDEFINED) return UnpackOdd(odd, blocks, u64{width} * height, out);
    if (EtcKind k; EtcOf(header, k)) DecodeEtc(blocks, width, height, k, out);
    else DecodeAstc(blocks, width, height, storage.block_w, storage.block_h, header.srgb, out);
}

std::string PlanTexture(const u32 tic[8], const shader::ir::TexBinding& use, shader::AttrType kind, const Device& dev, TexturePlan& out) {
    out = TexturePlan{};
    TextureHeader& h = out.header;
    h = DecodeTic(tic);
    out.storage = TextureComponents(h.components);
    std::string why;
    // Depth formats: which TIC component holds the depth (nouveau's nv50_formats.c: R, except G
    // for Z24S8) and its data type (UNORM, FLOAT for the ZF32 forms)
    int depth_comp = -1;
    u32 depth_type = 0;
    switch (h.components) {
    case 0x3a: case 0x2a: case 0x2b: depth_comp = 0; depth_type = 2; break; // Z16, X8Z24, S8Z24
    case 0x29: depth_comp = 1; depth_type = 2; break;                      // Z24S8
    case 0x2f: case 0x30: depth_comp = 0; depth_type = 7; break;           // ZF32, ZF32_X24S8
    default: break;
    }
    // the stencil component (deko3d tic_generate.cpp: depth R and stencil G, except Z24S8 the other way)
    const int stencil_comp = h.components == 0x2b || h.components == 0x30 ? 1 : h.components == 0x29 ? 0 : -1;
    bool wants_stencil = false;
    if (stencil_comp >= 0)
        for (u32 src : h.source) if (src == 2u + static_cast<u32>(stencil_comp)) wants_stencil = true;
    // A header that selects both: Vulkan's views have one of them, the one that the first of the two sources names;
    // the other reads as zero.
    const char* const kOne = "of a depth-stencil texture whose header selects both, the program gets one: the other reads as zero";
    if (wants_stencil)
        for (u32 src : h.source) {
            if (src == 2u + static_cast<u32>(stencil_comp)) break;
            if (depth_comp >= 0 && src == 2u + static_cast<u32>(depth_comp)) { wants_stencil = false; break; }
        }
    if (wants_stencil) {
        VkComponentSwizzle s[4];
        for (int i = 0; i < 4; ++i) {
            const u32 src = h.source[i];
            if (src == 2u + static_cast<u32>(stencil_comp)) s[i] = VK_COMPONENT_SWIZZLE_R;
            else if (src == 0) s[i] = VK_COMPONENT_SWIZZLE_ZERO;
            else if (src == 6 || src == 7) s[i] = VK_COMPONENT_SWIZZLE_ONE;
            else { s[i] = VK_COMPONENT_SWIZZLE_ZERO; out.left_out = kOne; }
        }
        if (kind != shader::AttrType::Uint) return "a stencil texture sampled as a float or signed texture (stencil is read as an unsigned integer)";
        if (use.shadow) return "depth-compare sampling of a stencil texture";
        out.stencil = true;
        out.format = VK_FORMAT_R8_UINT;
        out.swizzle = {s[0], s[1], s[2], s[3]};
    } else if (depth_comp >= 0) {
        const u32 types[4] = {h.r_type, h.g_type, h.b_type, h.a_type};
        if (types[depth_comp] != depth_type) return std::string("depth texture ") + out.storage.name + " whose depth component has another data type";
        if (kind != shader::AttrType::Float) return "a depth texture sampled as an integer texture";
        out.depth = true;
        out.format = VK_FORMAT_D32_SFLOAT;
        // the header's sources may select the depth component or constants; Vulkan returns depth in R
        VkComponentSwizzle s[4];
        for (int i = 0; i < 4; ++i) {
            const u32 src = h.source[i];
            if (src == 2u + static_cast<u32>(depth_comp)) s[i] = VK_COMPONENT_SWIZZLE_R;
            else if (src == 0) s[i] = VK_COMPONENT_SWIZZLE_ZERO;
            else if (src == 6 || src == 7) s[i] = VK_COMPONENT_SWIZZLE_ONE;
            else { s[i] = VK_COMPONENT_SWIZZLE_ZERO; if (stencil_comp >= 0 && src == 2u + static_cast<u32>(stencil_comp)) out.left_out = kOne; }
        }
        out.swizzle = {s[0], s[1], s[2], s[3]};
        out.shadow = use.shadow;
    } else {
        if (use.shadow) return "depth-compare (shadow) sampling of a colour texture";
        bool integer = false;
        out.format = TextureFormat(h, integer, why);
        if (out.format == VK_FORMAT_UNDEFINED) return why;
        if (h.components >= 0x40 && !dev.caps().texture_astc_ldr) {
            out.unpacked = 4;
            out.format = h.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        }
        EtcKind etc;
        if (EtcOf(h, etc) && !dev.caps().texture_etc2) {
            out.unpacked = EtcTexelBytes(etc);
            const bool snorm = h.r_type == 1;
            out.format = h.components == 0x19 ? (snorm ? VK_FORMAT_R16_SNORM : VK_FORMAT_R16_UNORM) : h.components == 0x1a ? (snorm ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_UNORM)
                       : h.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        }
        if (u32 bytes = 0; h.type != TicType::D1Buffer && !h.multi_sample_count)
            if (const VkFormat other = OddFormat(out.format, bytes); other != VK_FORMAT_UNDEFINED) {
                VkFormatProperties fp{};
                fp = dev.FormatProperties(out.format);
                constexpr VkFormatFeatureFlags kWant = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
                if (!dev.caps().odd_formats || (fp.optimalTilingFeatures & (integer ? kWant & ~VkFormatFeatureFlags(VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) : kWant)) != (integer ? kWant & ~VkFormatFeatureFlags(VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) : kWant)) {
                    out.odd = out.format;
                    out.format = other;
                    out.unpacked = bytes;
                }
            }
        const shader::AttrType want = !integer ? shader::AttrType::Float : h.r_type == 3 ? shader::AttrType::Sint : shader::AttrType::Uint;
        if (want != kind) return "a texture whose integer or float format differs from the type the shader was compiled for";
        if (!TextureSwizzle(h, out.swizzle)) return "a texture component source the header does not define";
    }
    if (h.type == TicType::D1Buffer) { // the swizzle is compiled into the program (StageInterface::texture_buffer)
        if (h.version != TicVersion::OneDBuffer) return "a texture buffer with header version " + std::to_string(static_cast<u32>(h.version));
        if (use.dim != shader::ir::TexDim::D1 || use.array || use.shadow) return "a texture buffer bound to a different image type in the shader";
        if (out.depth || out.stencil) return "a texture buffer with a depth format";
        if (out.storage.block_w > 1 || out.storage.block_h > 1) return "a texture buffer with a compressed format";
        VkFormatProperties bp{};
        bp = dev.FormatProperties(out.format);
        if (!(bp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) return std::string("the Vulkan device has no texel buffers of format ") + out.storage.name;
        if (h.width == 0 || h.width > dev.caps().limits.texel_buffer_elements)
            return "a texture buffer of " + std::to_string(h.width) + " elements (the Vulkan device allows " + std::to_string(dev.caps().limits.texel_buffer_elements) + ")";
        out.buffer = true;
        out.texels = h.width;
        return {};
    }
    out.integer = kind != shader::AttrType::Float;
    // (coordinates in texels are divided by the size in the program: StageInterface::texture_rect)
    if (!LayoutTexture(h, out.storage, out.layout, why)) return why;

    if (use.ms != (h.multi_sample_count != 0))
        return use.ms ? "a multisample fetch from a texture that is not multisampled" : "a multisampled texture used without a multisample fetch";
    if (use.ms) {
        SampleCellOf(h.multi_sample_count, out.cell);
        out.sample_kind = out.depth ? SampleKind::Depth : kind == shader::AttrType::Sint ? SampleKind::Sint : kind == shader::AttrType::Uint ? SampleKind::Uint : SampleKind::Float;
    }
    // the shader's image type against the header's
    using shader::ir::TexDim;
    switch (h.type) {
    // The program's kind of image decides the view, as far as the header's layers allow it: a plain texture is an
    // array of one layer; a program without an array index sees an array's first layer (or cube), and one that reads
    // a cube map as a 2D texture its first face.
    case TicType::D1: case TicType::D1Array:
        if (use.dim != TexDim::D1) return "a 1D texture bound to a different image type in the shader";
        out.image_type = VK_IMAGE_TYPE_1D;
        out.view_type = use.array ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
        out.view_layers = use.array ? out.layout.layers : 1;
        break;
    case TicType::D3:
        if (use.dim != TexDim::D3) return "a 3D texture bound to a different image type in the shader";
        out.image_type = VK_IMAGE_TYPE_3D;
        out.view_type = VK_IMAGE_VIEW_TYPE_3D;
        break;
    case TicType::D2: case TicType::D2NoMipmap: case TicType::D2Array: case TicType::Cube: case TicType::CubeArray: {
        // a cube's six faces are stored as six layers (envytools: a cube is laid out as a 2D array of six), in the
        // order +X, -X, +Y, -Y, +Z, -Z (as Vulkan's; assumed for the GPU)
        const bool cube_header = h.type == TicType::Cube || h.type == TicType::CubeArray;
        if (cube_header && h.width != h.height) return "a cube map whose faces are not square";
        if (use.dim == TexDim::D2) {
            out.view_type = use.array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            out.view_layers = use.array ? out.layout.layers : 1;
            out.cube = cube_header && !use.ms;
        } else if (use.dim == TexDim::Cube && h.width == h.height && out.layout.layers >= 6) {
            if (use.array && !dev.caps().image_cube_array) return "cube array textures (the Vulkan device has no imageCubeArray)";
            out.view_type = use.array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
            out.view_layers = use.array ? out.layout.layers / 6 * 6 : 6;
            out.cube = true;
        } else {
            return "a 2D or cube texture bound to a different image type in the shader";
        }
        break;
    }
    default:
        return "texture type " + std::to_string(static_cast<u32>(h.type)) + "";
    }
    // the levels the view shows (RES_VIEW_MIN/MAX_MIP_LEVEL, within the texture's levels)
    out.base_level = h.view_min_mip;
    const u32 last = std::min(h.view_max_mip, out.layout.levels - 1);
    out.base_level = std::min(out.base_level, last); // (a view that starts past the last level: the last one)
    out.level_count = last - out.base_level + 1;

    VkFormatProperties fp{};
    fp = dev.FormatProperties(out.format);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
        return std::string("the Vulkan device cannot sample texture format ") + out.storage.name;
    if (out.depth) {
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) return "the Vulkan device cannot upload 32-bit float depth textures";
        out.depth_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    }
    return {};
}

u8 StencilTexel(u32 c, const u8* p) {
    switch (c) {
    case 0x2b: return p[3]; // S8Z24: 31:24
    case 0x29: return p[0]; // Z24S8: 7:0
    case 0x30: return p[4]; // ZF32_X24S8: the second word's low byte
    default: return 0;
    }
}

bool DepthTexel(u32 c, const u8* p, float& out, bool any_range) {
    u32 w = 0;
    switch (c) {
    case 0x3a: { u16 v; std::memcpy(&v, p, 2); out = v / 65535.0f; return true; }        // Z16
    case 0x2a: case 0x2b: std::memcpy(&w, p, 4); out = (w & 0xFFFFFF) / 16777215.0f; return true; // X8Z24, S8Z24: depth 23:0
    case 0x29: std::memcpy(&w, p, 4); out = (w >> 8) / 16777215.0f; return true;      // Z24S8: depth 31:8
    case 0x2f: case 0x30: std::memcpy(&out, p, 4); return any_range ? out == out : out >= 0.0f && out <= 1.0f; // ZF32 (first word)
    default: return false;
    }
}

VkResult SamplerPlan::Create(const Functions& f, VkDevice device, VkSampler& out) const {
    VkSamplerCreateInfo ci = info;
    VkSamplerReductionModeCreateInfo red{VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    red.reductionMode = reduction;
    if (reduction != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE) { red.pNext = ci.pNext; ci.pNext = &red; }
    VkSamplerCustomBorderColorCreateInfoEXT bc{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    bc.customBorderColor = border; // (format undefined: customBorderColorWithoutFormat)
    if (custom_border) { bc.pNext = ci.pNext; ci.pNext = &bc; }
    return f.vkCreateSampler(device, &ci, nullptr, &out);
}

std::string PlanSampler(const u32 tsc[8], const TexturePlan& tex, const Capabilities& caps, SamplerPlan& plan, std::vector<std::string>& notices) {
    const SamplerState s = DecodeTsc(tsc);
    plan = SamplerPlan{};
    VkSamplerCreateInfo& out = plan.info;
    // Depth comparison: a comparing sample (TEX.DC and the like) needs the sampler's DEPTH_COMPARE. One that does not
    // compare has no reference value: the sampler's DEPTH_COMPARE does nothing then (assumed). The TSC's
    // DEPTH_COMPARE_FUNC 0..7 (never, less, equal, lequal, greater, notequal, gequal, always) is VkCompareOp's order.
    if (tex.shadow && !s.depth_compare) return "a comparing sample with a sampler whose DEPTH_COMPARE is off";
    if (tex.shadow) {
        if (!tex.depth) return "depth comparison on a colour texture";
        out.compareEnable = VK_TRUE;
        out.compareOp = static_cast<VkCompareOp>(s.compare_func & 7);
    }
    if (s.reduction) { // REDUCTION_FILTER: 1 minimum, 2 maximum
        if (s.reduction == 3) return "sampler reduction filter 3";
        if (!caps.filter_minmax) notices.push_back("minimum and maximum filters average instead (the Vulkan device has no samplerFilterMinmax)");
        else if (!out.compareEnable) plan.reduction = s.reduction == 1 ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX; // (Vulkan has not both)
        else notices.push_back("a minimum or maximum filter of depth comparisons averages instead");
    }
    auto filter = [](u32 f, VkFilter& o) { if (f == 1) { o = VK_FILTER_NEAREST; return true; } if (f == 2 || f == 3) { o = VK_FILTER_LINEAR; return true; } return false; };
    if (s.mag_filter == 3 || s.mag_filter == 4 || !filter(s.mag_filter, out.magFilter)) return "magnification filter " + std::to_string(s.mag_filter);
    if (!filter(s.min_filter, out.minFilter)) return "minification filter " + std::to_string(s.min_filter);
    if (s.min_filter == 3 && s.max_anisotropy && !tex.integer) {
        static const float kAniso[8] = {1, 2, 4, 6, 8, 10, 12, 16};
        out.anisotropyEnable = caps.sampler_anisotropy; // (a device without it filters as it does otherwise)
        out.maxAnisotropy = kAniso[s.max_anisotropy];
    }
    // the user's choice: textures with mipmaps that are filtered anyway; not shadows, whose result would change
    if (caps.least_anisotropy && caps.sampler_anisotropy && !tex.integer && !out.compareEnable && plan.reduction == VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE &&
        out.magFilter == VK_FILTER_LINEAR && out.minFilter == VK_FILTER_LINEAR && s.mip_filter == 3 && !out.unnormalizedCoordinates) {
        out.maxAnisotropy = std::max(out.anisotropyEnable ? out.maxAnisotropy : 1.0f, static_cast<float>(caps.least_anisotropy));
        out.anisotropyEnable = VK_TRUE;
    }
    // Level of detail: 12-bit clamps and the 13-bit signed bias are taken as fixed point with
    // 8 fractional bits (assumed; open-gpu-doc gives the field widths only). The header has a bias and a lower clamp of
    // the same widths, which are taken to be in the same form and to add to the sampler's.
    const auto bias = [](u32 v) { return static_cast<float>(static_cast<i32>(v << 19) >> 19) / 256.0f; };
    out.minLod = std::max(s.min_lod_clamp, tex.header.min_lod_clamp) / 256.0f;
    out.maxLod = s.max_lod_clamp / 256.0f;
    out.mipLodBias = std::clamp(bias(s.mip_lod_bias) + bias(tex.header.mip_lod_bias), -caps.limits.max_lod_bias, caps.limits.max_lod_bias);
    if (s.min_lod_clamp_integer && s.mip_filter == 2) out.minLod = std::floor(out.minLod); // MIN_LOD_CLAMP_BEHAVIOR_FOR_NEAREST_MIP INTEGER_ONLY
    switch (s.mip_filter) {
    case 1: out.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; out.minLod = 0; out.maxLod = 0.25f; break; // no mipmapping: level 0 only
    case 2: out.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case 3: out.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    default: return "mip filter " + std::to_string(s.mip_filter);
    }
    out.maxLod = std::max(out.maxLod, out.minLod); // (the lower clamp is the last one applied: assumed)
    if (tex.integer) { // integers are not filtered, whatever the sampler says (programs mostly fetch them)
        out.magFilter = out.minFilter = VK_FILTER_NEAREST;
        out.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        plan.reduction = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
    }
    if (tex.depth && !tex.depth_linear && (out.magFilter == VK_FILTER_LINEAR || out.minFilter == VK_FILTER_LINEAR || out.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR)) {
        notices.push_back("depth textures are not filtered (the Vulkan device does not filter D32_SFLOAT)");
        out.magFilter = out.minFilter = VK_FILTER_NEAREST;
        out.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    }
    const bool linear = out.magFilter == VK_FILTER_LINEAR || out.minFilter == VK_FILTER_LINEAR;
    // Filtering across cube faces: of the header's CUBEMAP_INTERFACE_FILTERING modes, AUTO_SPAN_SEAM and AUTO_CROSS_SEAM
    // are taken to be seamless, as Vulkan is; USE_WRAP and OVERRIDE_WRAP stay on their face (nearest sampling always does).
    if (tex.cube && s.cube_interface < 2 && linear) {
        if (!caps.non_seamless_cube) notices.push_back("cube maps are filtered across their edges (the Vulkan device has no VK_EXT_non_seamless_cube_map)");
        else out.flags |= VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT;
    }
    // Address modes for the coordinates the texture has. OpenGL's old CLAMP (4) keeps the coordinate in 0..1 and then
    // filters with the border's texels: that is CLAMP_TO_BORDER for coordinates that already are, and CLAMP_TO_EDGE without
    // filtering. (A filtered one far outside gives the border alone here, half border and half edge on the console.)
    // MIRROR_ONCE_BORDER and MIRROR_ONCE_CLAMP_OGL are the same after the mirror; without filtering the second is
    // MIRROR_ONCE_CLAMP_TO_EDGE.
    const u32 dims = tex.image_type == VK_IMAGE_TYPE_1D ? 1 : tex.image_type == VK_IMAGE_TYPE_3D ? 3 : 2;
    const u32 modes[3] = {s.address_u, s.address_v, s.address_p};
    VkSamplerAddressMode* outs[3] = {&out.addressModeU, &out.addressModeV, &out.addressModeW};
    bool border = false;
    for (u32 i = 0; i < 3; ++i) {
        if (i >= dims) { *outs[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; continue; }
        const u32 mode = modes[i] == 4 ? (linear ? 3 : 2) : modes[i] == 7 && !linear ? 5 : modes[i];
        switch (mode) {
        case 0: *outs[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        case 1: *outs[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        case 2: *outs[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case 3: *outs[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; border = true; break;
        default: // 5 mirror once, then the edge; 6, 7 then the border, which Vulkan has not
            if (mode != 5) notices.push_back("a texture that is mirrored once shows its edge instead of the border colour outside");
            if (caps.mirror_clamp_to_edge) { *outs[i] = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; break; }
            notices.push_back("a texture that is mirrored once is mirrored on and on (the Vulkan device has no samplerMirrorClampToEdge)");
            *outs[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            break;
        }
    }
    if (border) {
        const float* b = s.border;
        u32 bits[4];
        std::memcpy(bits, b, 16);
        if (tex.integer || tex.stencil) { // (the border's words are integers then)
            const auto all = [&](u32 rgb, u32 a) { return bits[0] == rgb && bits[1] == rgb && bits[2] == rgb && bits[3] == a; };
            if (all(0, 0)) out.borderColor = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
            else if (all(0, 1)) out.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
            else if (all(1, 1)) out.borderColor = VK_BORDER_COLOR_INT_OPAQUE_WHITE;
            else { out.borderColor = VK_BORDER_COLOR_INT_CUSTOM_EXT; plan.custom_border = true; }
        } else {
            const auto all = [&](float rgb, float a) { return b[0] == rgb && b[1] == rgb && b[2] == rgb && b[3] == a; };
            if (all(0, 0)) out.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            else if (all(0, 1)) out.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
            else if (all(1, 1)) out.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            else { out.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT; plan.custom_border = true; }
        }
        if (plan.custom_border) {
            // SRGB_CONVERSION: the border is then taken from its own 8-bit fields; nobody has confirmed how
            if (s.srgb && tex.header.srgb) notices.push_back("the border colour of an sRGB texture is taken as it is written");
            std::memcpy(&plan.border, bits, 16);
            if (!caps.custom_border_color) { // the nearest of the three that every device has
                notices.push_back("texture borders are black, white or clear instead of the game's colour (the Vulkan device has no VK_EXT_custom_border_color)");
                plan.custom_border = false;
                const bool whole = tex.integer || tex.stencil;
                const bool opaque = whole ? bits[3] != 0 : b[3] >= 0.5f, bright = whole ? bits[0] != 0 : b[0] + b[1] + b[2] >= 1.5f;
                out.borderColor = whole ? (!opaque ? VK_BORDER_COLOR_INT_TRANSPARENT_BLACK : bright ? VK_BORDER_COLOR_INT_OPAQUE_WHITE : VK_BORDER_COLOR_INT_OPAQUE_BLACK)
                                        : (!opaque ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : bright ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
            }
        }
    }
    return {};
}

} // namespace nexus::gpu::vk
