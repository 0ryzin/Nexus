// SPDX-License-Identifier: GPL-3.0-or-later
// Guest formats as Vulkan formats. Original NEXUS code; see formats.h for the sources.
#include "gpu/vk/formats.h"

#include "gpu/pixel.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <cstdio>

namespace nexus::gpu::vk {

VkFormat ColorTargetFormat(u32 nv) {
    switch (nv) {
    case 0xC0: case 0xC3: return VK_FORMAT_R32G32B32A32_SFLOAT; // RF32_GF32_BF32_AF32
    case 0xC1: case 0xC4: return VK_FORMAT_R32G32B32A32_SINT;
    case 0xC2: case 0xC5: return VK_FORMAT_R32G32B32A32_UINT;
    case 0xC6: return VK_FORMAT_R16G16B16A16_UNORM;  // R16_G16_B16_A16
    case 0xC7: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0xC8: return VK_FORMAT_R16G16B16A16_SINT;
    case 0xC9: return VK_FORMAT_R16G16B16A16_UINT;
    case 0xCA: case 0xCE: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0xCB: return VK_FORMAT_R32G32_SFLOAT;
    case 0xCC: return VK_FORMAT_R32G32_SINT;
    case 0xCD: return VK_FORMAT_R32G32_UINT;
    case 0xCF: case 0xE6: case 0xFD: case 0xFE: return VK_FORMAT_B8G8R8A8_UNORM;      // A8R8G8B8: bytes B, G, R, A
    case 0xD0: case 0xE7: return VK_FORMAT_B8G8R8A8_SRGB;       // A8RL8GL8BL8
    case 0xD1: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0xD2: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0xD5: case 0xF9: return VK_FORMAT_R8G8B8A8_UNORM;      // A8B8G8R8: bytes R, G, B, A
    case 0xD6: case 0xFA: return VK_FORMAT_R8G8B8A8_SRGB;
    case 0xD7: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0xD8: return VK_FORMAT_R8G8B8A8_SINT;
    case 0xD9: return VK_FORMAT_R8G8B8A8_UINT;
    case 0xDA: return VK_FORMAT_R16G16_UNORM;
    case 0xDB: return VK_FORMAT_R16G16_SNORM;
    case 0xDC: return VK_FORMAT_R16G16_SINT;
    case 0xDD: return VK_FORMAT_R16G16_UINT;
    case 0xDE: return VK_FORMAT_R16G16_SFLOAT;
    case 0xDF: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case 0xE0: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0xE3: return VK_FORMAT_R32_SINT;
    case 0xE4: return VK_FORMAT_R32_UINT;
    case 0xE5: return VK_FORMAT_R32_SFLOAT;
    case 0xE8: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case 0xE9: case 0xF8: case 0xFB: case 0xFC: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 0xEA: return VK_FORMAT_R8G8_UNORM;          // G8R8: R in the low byte
    case 0xEB: return VK_FORMAT_R8G8_SNORM;
    case 0xEC: return VK_FORMAT_R8G8_SINT;
    case 0xED: return VK_FORMAT_R8G8_UINT;
    case 0xEE: return VK_FORMAT_R16_UNORM;
    case 0xEF: return VK_FORMAT_R16_SNORM;
    case 0xF0: return VK_FORMAT_R16_SINT;
    case 0xF1: return VK_FORMAT_R16_UINT;
    case 0xF2: return VK_FORMAT_R16_SFLOAT;
    case 0xF3: case 0xF7: return VK_FORMAT_R8_UNORM;     // R8, A8
    case 0xF4: return VK_FORMAT_R8_SNORM;
    case 0xF5: return VK_FORMAT_R8_SINT;
    case 0xF6: return VK_FORMAT_R8_UINT;
    // (Z8, O8, Z1 and O1, which have a constant there, leave the unused bits as they are, as X8 and X1.)
    default: return VK_FORMAT_UNDEFINED;
    }
}

VkFormat VertexAttributeFormat(u32 a) {
    const bool swapped = a >> 31; // SWAP_R_AND_B: the 4 x 8 and 10:10:10:2 layouts, which Vulkan has turned round too
    u32 widths = (a >> 21) & 0x3F;
    // the packed names (highest bits first) of layouts that are also there as bytes; X8 is read as it is (Lichii does the same)
    if (widths == 0x2F || widths == 0x33) widths = 0x0A;
    else if (widths == 0x32) widths = 0x18;
    else if (widths == 0x34) widths = 0x1D; // A8, as R8 (Lichii does the same; not confirmed on hardware)
    const u32 type = (a >> 27) & 7;
    // NUMERICAL_TYPE: 1 SNORM, 2 UNORM, 3 SINT, 4 UINT, 5 USCALED, 6 SSCALED, 7 FLOAT
    auto pick = [type](VkFormat snorm, VkFormat unorm, VkFormat sint, VkFormat uint, VkFormat uscaled,
                       VkFormat sscaled, VkFormat sfloat) {
        switch (type) {
        case 1: return snorm; case 2: return unorm; case 3: return sint; case 4: return uint;
        case 5: return uscaled; case 6: return sscaled; case 7: return sfloat;
        default: return VK_FORMAT_UNDEFINED;
        }
    };
    constexpr VkFormat U = VK_FORMAT_UNDEFINED;
    if (swapped && widths == 0x0A) return pick(VK_FORMAT_B8G8R8A8_SNORM, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SINT, VK_FORMAT_B8G8R8A8_UINT, VK_FORMAT_B8G8R8A8_USCALED, VK_FORMAT_B8G8R8A8_SSCALED, U);
    if (swapped && widths == 0x30) return pick(VK_FORMAT_A2R10G10B10_SNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_SINT_PACK32, VK_FORMAT_A2R10G10B10_UINT_PACK32, VK_FORMAT_A2R10G10B10_USCALED_PACK32, VK_FORMAT_A2R10G10B10_SSCALED_PACK32, U);
    if (swapped) return U;
    switch (widths) {
    case 0x01: return pick(U, U, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_UINT, U, U, VK_FORMAT_R32G32B32A32_SFLOAT);
    case 0x02: return pick(U, U, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32_UINT, U, U, VK_FORMAT_R32G32B32_SFLOAT);
    case 0x04: return pick(U, U, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_UINT, U, U, VK_FORMAT_R32G32_SFLOAT);
    case 0x12: return pick(U, U, VK_FORMAT_R32_SINT, VK_FORMAT_R32_UINT, U, U, VK_FORMAT_R32_SFLOAT);
    case 0x03: return pick(VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SINT,
                           VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_USCALED, VK_FORMAT_R16G16B16A16_SSCALED,
                           VK_FORMAT_R16G16B16A16_SFLOAT);
    case 0x05: return pick(VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16_SINT,
                           VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16_SSCALED,
                           VK_FORMAT_R16G16B16_SFLOAT);
    case 0x0F: return pick(VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_UINT,
                           VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16_SFLOAT);
    case 0x1B: return pick(VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SINT, VK_FORMAT_R16_UINT,
                           VK_FORMAT_R16_USCALED, VK_FORMAT_R16_SSCALED, VK_FORMAT_R16_SFLOAT);
    case 0x0A: return pick(VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_UINT,
                           VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_SSCALED, U);
    case 0x13: return pick(VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8_UINT,
                           VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8_SSCALED, U);
    case 0x18: return pick(VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8_UINT,
                           VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8_SSCALED, U);
    case 0x1D: return pick(VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SINT, VK_FORMAT_R8_UINT,
                           VK_FORMAT_R8_USCALED, VK_FORMAT_R8_SSCALED, U);
    case 0x30: return pick(VK_FORMAT_A2B10G10R10_SNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                           VK_FORMAT_A2B10G10R10_SINT_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32,
                           VK_FORMAT_A2B10G10R10_USCALED_PACK32, VK_FORMAT_A2B10G10R10_SSCALED_PACK32, U);
    case 0x31: return type == 7 ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : U;
    default: return U;
    }
}

VkFormat TextureFormat(const TextureHeader& h, bool& integer, std::string& why) {
    integer = false;
    const TextureStorage st = TextureComponents(h.components);
    const std::string name = st.name ? st.name : "COMPONENTS 0x" + [&] { char b[8]; std::snprintf(b, sizeof b, "%X", h.components); return std::string(b); }();
    // Components each format has (the data types of the others are not looked at)
    u32 n = 4;
    switch (h.components) {
    case 0x02: case 0x21: case 0x20: case 0x15: n = 3; break;
    case 0x04: case 0x0c: case 0x1e: case 0x18: case 0x28: case 0x1a: n = 2; break;
    case 0x0f: case 0x1b: case 0x1d: case 0x27: case 0x19: n = 1; break;
    default: break;
    }
    const u32 types[4] = {h.r_type, h.g_type, h.b_type, h.a_type};
    for (u32 i = 1; i < n; ++i)
        if (types[i] != types[0]) { why = "texture format " + name + " with mixed component data types"; return VK_FORMAT_UNDEFINED; }
    const u32 t = types[0]; // 1 SNORM, 2 UNORM, 3 SINT, 4 UINT, 7 FLOAT
    if (t == 5 || t == 6) { why = "texture data type *_FORCE_FP16"; return VK_FORMAT_UNDEFINED; }
    integer = t == 3 || t == 4;
    const bool srgb = h.srgb;
    constexpr VkFormat U = VK_FORMAT_UNDEFINED;
    auto pick = [&](VkFormat snorm, VkFormat unorm, VkFormat sint, VkFormat uint, VkFormat sfloat, VkFormat unorm_srgb = VK_FORMAT_UNDEFINED) {
        if (srgb && t != 2) return U;
        switch (t) {
        case 1: return snorm; case 2: return srgb ? unorm_srgb : unorm; case 3: return sint; case 4: return uint; case 7: return sfloat;
        default: return U;
        }
    };
    VkFormat f = U;
    switch (h.components) {
    case 0x01: f = pick(U, U, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SFLOAT); break;
    case 0x02: f = pick(U, U, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SFLOAT); break;
    case 0x03: f = pick(VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SFLOAT); break;
    case 0x04: f = pick(U, U, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SFLOAT); break;
    case 0x08: f = pick(VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_UINT, U, VK_FORMAT_R8G8B8A8_SRGB); break;
    case 0x09: f = pick(U, VK_FORMAT_A2B10G10R10_UNORM_PACK32, U, VK_FORMAT_A2B10G10R10_UINT_PACK32, U); break;
    case 0x0c: f = pick(VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SFLOAT); break;
    case 0x0f: f = pick(U, U, VK_FORMAT_R32_SINT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SFLOAT); break;
    case 0x15: f = pick(U, VK_FORMAT_B5G6R5_UNORM_PACK16, U, U, U); break;
    // The names list the highest bits first, as Vulkan's packed formats do; where Vulkan has the order only with R and B
    // (or the whole) turned round, TextureSwizzle puts them back.
    case 0x12: f = pick(U, VK_FORMAT_R4G4B4A4_UNORM_PACK16, U, U, U); break; // A 15:12 .. R 3:0: read as (A, B, G, R)
    case 0x13: f = pick(U, VK_FORMAT_R5G5B5A1_UNORM_PACK16, U, U, U); break; // A 15:11, B, G, R 0: read as (A, B, G, R)
    case 0x14: f = pick(U, VK_FORMAT_A1R5G5B5_UNORM_PACK16, U, U, U); break; // A 15, B 14:10, G, R 4:0: read as (B, G, R, A)
    case 0x1e: f = pick(U, VK_FORMAT_R4G4_UNORM_PACK8, U, U, U); break;      // G 7:4, R 3:0: read as (G, R)
    case 0x18: f = pick(VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8_UINT, U, VK_FORMAT_R8G8_SRGB); break;
    case 0x1b: f = pick(VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SINT, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SFLOAT); break;
    case 0x1d: f = pick(VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SINT, VK_FORMAT_R8_UINT, U, VK_FORMAT_R8_SRGB); break;
    case 0x20: f = pick(U, U, U, U, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32); break;
    case 0x21: f = pick(U, U, U, U, VK_FORMAT_B10G11R11_UFLOAT_PACK32); break;
    // DXT1 as BC1 with alpha (punch-through alpha reads 0): assumed, not confirmed
    case 0x24: f = pick(U, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, U, U, U, VK_FORMAT_BC1_RGBA_SRGB_BLOCK); break;
    case 0x25: f = pick(U, VK_FORMAT_BC2_UNORM_BLOCK, U, U, U, VK_FORMAT_BC2_SRGB_BLOCK); break;
    case 0x26: f = pick(U, VK_FORMAT_BC3_UNORM_BLOCK, U, U, U, VK_FORMAT_BC3_SRGB_BLOCK); break;
    case 0x27: f = pick(VK_FORMAT_BC4_SNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK, U, U, U); break;
    case 0x28: f = pick(VK_FORMAT_BC5_SNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK, U, U, U); break;
    case 0x10: f = srgb ? U : VK_FORMAT_BC6H_SFLOAT_BLOCK; break;
    case 0x11: f = srgb ? U : VK_FORMAT_BC6H_UFLOAT_BLOCK; break;
    case 0x17: f = pick(U, VK_FORMAT_BC7_UNORM_BLOCK, U, U, U, VK_FORMAT_BC7_SRGB_BLOCK); break;
    case 0x06: f = pick(U, VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, U, U, U, VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK); break;
    case 0x0a: f = pick(U, VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK, U, U, U, VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK); break;
    case 0x0b: f = pick(U, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, U, U, U, VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK); break;
    case 0x19: f = pick(VK_FORMAT_EAC_R11_SNORM_BLOCK, VK_FORMAT_EAC_R11_UNORM_BLOCK, U, U, U); break;
    case 0x1a: f = pick(VK_FORMAT_EAC_R11G11_SNORM_BLOCK, VK_FORMAT_EAC_R11G11_UNORM_BLOCK, U, U, U); break;
    default:
        if (st.name && h.components >= 0x40) { // ASTC 2D: the formats are in the same order in Vulkan as their block sizes
            static const struct { u32 c; VkFormat unorm, srgb; } kAstc[] = {
                {0x40, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_ASTC_4x4_SRGB_BLOCK}, {0x50, VK_FORMAT_ASTC_5x4_UNORM_BLOCK, VK_FORMAT_ASTC_5x4_SRGB_BLOCK},
                {0x41, VK_FORMAT_ASTC_5x5_UNORM_BLOCK, VK_FORMAT_ASTC_5x5_SRGB_BLOCK}, {0x51, VK_FORMAT_ASTC_6x5_UNORM_BLOCK, VK_FORMAT_ASTC_6x5_SRGB_BLOCK},
                {0x42, VK_FORMAT_ASTC_6x6_UNORM_BLOCK, VK_FORMAT_ASTC_6x6_SRGB_BLOCK}, {0x55, VK_FORMAT_ASTC_8x5_UNORM_BLOCK, VK_FORMAT_ASTC_8x5_SRGB_BLOCK},
                {0x52, VK_FORMAT_ASTC_8x6_UNORM_BLOCK, VK_FORMAT_ASTC_8x6_SRGB_BLOCK}, {0x44, VK_FORMAT_ASTC_8x8_UNORM_BLOCK, VK_FORMAT_ASTC_8x8_SRGB_BLOCK},
                {0x56, VK_FORMAT_ASTC_10x5_UNORM_BLOCK, VK_FORMAT_ASTC_10x5_SRGB_BLOCK}, {0x57, VK_FORMAT_ASTC_10x6_UNORM_BLOCK, VK_FORMAT_ASTC_10x6_SRGB_BLOCK},
                {0x53, VK_FORMAT_ASTC_10x8_UNORM_BLOCK, VK_FORMAT_ASTC_10x8_SRGB_BLOCK}, {0x45, VK_FORMAT_ASTC_10x10_UNORM_BLOCK, VK_FORMAT_ASTC_10x10_SRGB_BLOCK},
                {0x54, VK_FORMAT_ASTC_12x10_UNORM_BLOCK, VK_FORMAT_ASTC_12x10_SRGB_BLOCK}, {0x46, VK_FORMAT_ASTC_12x12_UNORM_BLOCK, VK_FORMAT_ASTC_12x12_SRGB_BLOCK},
            };
            for (const auto& a : kAstc)
                if (a.c == h.components) f = t == 2 ? (srgb ? a.srgb : a.unorm) : U;
        }
        break;
    }
    if (f == U) why = "texture format " + name + " with data type " + std::to_string(t) + (srgb ? " (sRGB)" : "") + " is not supported yet";
    return f;
}

bool TextureSwizzle(const TextureHeader& h, VkComponentMapping& out) {
    // where the header's R, G, B and A are in the Vulkan format (TextureFormat)
    constexpr VkComponentSwizzle R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G, B = VK_COMPONENT_SWIZZLE_B, A = VK_COMPONENT_SWIZZLE_A;
    static constexpr VkComponentSwizzle kPlain[4] = {R, G, B, A}, kReversed[4] = {A, B, G, R}, kSwapped[4] = {B, G, R, A}, kTwoSwapped[4] = {G, R, B, A};
    const VkComponentSwizzle* const at = h.components == 0x12 || h.components == 0x13 ? kReversed : h.components == 0x14 ? kSwapped : h.components == 0x1e ? kTwoSwapped : kPlain;
    VkComponentSwizzle s[4];
    for (int i = 0; i < 4; ++i) {
        switch (h.source[i]) {
        case 0: s[i] = VK_COMPONENT_SWIZZLE_ZERO; break;
        case 2: case 3: case 4: case 5: s[i] = at[h.source[i] - 2]; break;
        case 6: case 7: s[i] = VK_COMPONENT_SWIZZLE_ONE; break;
        default: return false;
        }
    }
    out = {s[0], s[1], s[2], s[3]};
    return true;
}

u32 VertexFormatBytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SFLOAT: return 12;
    case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SFLOAT: return 8;
    case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_USCALED: case VK_FORMAT_R16G16B16A16_SSCALED:
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    case VK_FORMAT_R16G16B16_SNORM: case VK_FORMAT_R16G16B16_UNORM: case VK_FORMAT_R16G16B16_SINT:
    case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_USCALED: case VK_FORMAT_R16G16B16_SSCALED:
    case VK_FORMAT_R16G16B16_SFLOAT: return 6;
    case VK_FORMAT_R8G8B8_SNORM: case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8_UINT:
    case VK_FORMAT_R8G8B8_USCALED: case VK_FORMAT_R8G8B8_SSCALED: return 3;
    case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_USCALED: case VK_FORMAT_R8G8_SSCALED: return 2;
    case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_USCALED: case VK_FORMAT_R8_SSCALED: return 1;
    case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SFLOAT: return 4;
    case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_USCALED: case VK_FORMAT_R16G16_SSCALED: case VK_FORMAT_R16G16_SFLOAT: return 4;
    case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_USCALED: case VK_FORMAT_R8G8B8A8_SSCALED: return 4;
    case VK_FORMAT_B8G8R8A8_SNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SINT: case VK_FORMAT_B8G8R8A8_UINT:
    case VK_FORMAT_B8G8R8A8_USCALED: case VK_FORMAT_B8G8R8A8_SSCALED:
    case VK_FORMAT_A2R10G10B10_SNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_SINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_USCALED_PACK32: case VK_FORMAT_A2R10G10B10_SSCALED_PACK32:
    case VK_FORMAT_A2B10G10R10_SNORM_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_USCALED_PACK32:
    case VK_FORMAT_A2B10G10R10_SSCALED_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return 4;
    case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_USCALED: case VK_FORMAT_R16_SSCALED: case VK_FORMAT_R16_SFLOAT: return 2;
    default: return 0;
    }
}

namespace {
// Vulkan numbers a layout's formats in this order (the specification fixes the numbers).
enum class VertexKind { Unorm, Snorm, Uscaled, Sscaled, Uint, Sint, Sfloat };
struct VertexLayout { u32 n = 0, bits = 0; VertexKind kind = VertexKind::Sfloat; bool swapped = false; };
VertexLayout LayoutOf(VkFormat f) {
    static constexpr struct { VkFormat first; u32 n, bits; bool swapped; } kFamilies[] = {
        {VK_FORMAT_R8_UNORM, 1, 8, false}, {VK_FORMAT_R8G8_UNORM, 2, 8, false}, {VK_FORMAT_R8G8B8_UNORM, 3, 8, false}, {VK_FORMAT_R8G8B8A8_UNORM, 4, 8, false},
        {VK_FORMAT_B8G8R8A8_UNORM, 4, 8, true}, {VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4, 10, true}, {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, 10, false},
        {VK_FORMAT_R16_UNORM, 1, 16, false}, {VK_FORMAT_R16G16_UNORM, 2, 16, false}, {VK_FORMAT_R16G16B16_UNORM, 3, 16, false}, {VK_FORMAT_R16G16B16A16_UNORM, 4, 16, false}};
    for (const auto& a : kFamilies)
        if (const int k = static_cast<int>(f) - static_cast<int>(a.first); k >= 0 && k < (a.bits == 16 ? 7 : 6)) return {a.n, a.bits, static_cast<VertexKind>(k), a.swapped};
    for (u32 n = 1; n <= 4; ++n) // (UINT, SINT, SFLOAT)
        if (const int k = static_cast<int>(f) - static_cast<int>(VK_FORMAT_R32_UINT) - 3 * static_cast<int>(n - 1); k >= 0 && k < 3) return {n, 32, static_cast<VertexKind>(static_cast<int>(VertexKind::Uint) + k), false};
    return {3, 11, VertexKind::Sfloat, false}; // B10G11R11_UFLOAT
}
} // namespace

VkFormat WideVertexFormat(VkFormat f) {
    const VertexKind k = LayoutOf(f).kind;
    return k == VertexKind::Uint ? VK_FORMAT_R32G32B32A32_UINT : k == VertexKind::Sint ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_SFLOAT;
}

void DecodeVertex(VkFormat f, const u8* in, u32 out[4]) {
    const VertexLayout l = LayoutOf(f);
    const auto word = [](float v) { return std::bit_cast<u32>(v); };
    out[0] = out[1] = out[2] = 0;
    out[3] = l.kind == VertexKind::Uint || l.kind == VertexKind::Sint ? 1 : word(1.0f);
    if (l.bits == 32) { std::memcpy(out, in, l.n * 4); return; }
    if (l.bits == 11) { // R 10:0, G 21:11, B 31:22: small floats without a sign
        u32 v;
        std::memcpy(&v, in, 4);
        out[0] = word(HalfToF32(static_cast<u16>((v & 0x7FF) << 4)));
        out[1] = word(HalfToF32(static_cast<u16>((v >> 11 & 0x7FF) << 4)));
        out[2] = word(HalfToF32(static_cast<u16>((v >> 22) << 5)));
        return;
    }
    u32 packed = 0;
    if (l.bits == 10) std::memcpy(&packed, in, 4);
    for (u32 i = 0; i < l.n; ++i) {
        const u32 bits = l.bits == 10 && i == 3 ? 2 : l.bits;
        u32 u = 0;
        if (l.bits == 10) u = packed >> (10 * i) & ((1u << bits) - 1);
        else std::memcpy(&u, in + i * (bits / 8), bits / 8);
        const i32 s = static_cast<i32>(u << (32 - bits)) >> (32 - bits);
        u32& to = out[l.swapped && i < 3 ? 2 - i : i];
        switch (l.kind) {
        case VertexKind::Unorm: to = word(static_cast<float>(u) / static_cast<float>((1u << bits) - 1)); break;
        case VertexKind::Snorm: to = word(std::max(static_cast<float>(s) / static_cast<float>((1u << (bits - 1)) - 1), -1.0f)); break;
        case VertexKind::Uscaled: to = word(static_cast<float>(u)); break;
        case VertexKind::Sscaled: to = word(static_cast<float>(s)); break;
        case VertexKind::Uint: to = u; break;
        case VertexKind::Sint: to = static_cast<u32>(s); break;
        case VertexKind::Sfloat: to = word(HalfToF32(static_cast<u16>(u))); break;
        }
    }
}

} // namespace nexus::gpu::vk
