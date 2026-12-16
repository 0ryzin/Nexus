// SPDX-License-Identifier: GPL-3.0-or-later
// Guest formats as Vulkan formats. Original NEXUS code; see formats.h for the sources.
#include "gpu/vk/formats.h"

namespace nexus::gpu::vk {

VkFormat ColorTargetFormat(u32 nv) {
    switch (nv) {
    case 0xC0: return VK_FORMAT_R32G32B32A32_SFLOAT; // RF32_GF32_BF32_AF32
    case 0xC1: return VK_FORMAT_R32G32B32A32_SINT;
    case 0xC2: return VK_FORMAT_R32G32B32A32_UINT;
    case 0xC6: return VK_FORMAT_R16G16B16A16_UNORM;  // R16_G16_B16_A16
    case 0xC7: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0xC8: return VK_FORMAT_R16G16B16A16_SINT;
    case 0xC9: return VK_FORMAT_R16G16B16A16_UINT;
    case 0xCA: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0xCB: return VK_FORMAT_R32G32_SFLOAT;
    case 0xCC: return VK_FORMAT_R32G32_SINT;
    case 0xCD: return VK_FORMAT_R32G32_UINT;
    case 0xCF: return VK_FORMAT_B8G8R8A8_UNORM;      // A8R8G8B8: bytes B, G, R, A
    case 0xD0: return VK_FORMAT_B8G8R8A8_SRGB;       // A8RL8GL8BL8
    case 0xD1: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0xD2: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0xD5: return VK_FORMAT_R8G8B8A8_UNORM;      // A8B8G8R8: bytes R, G, B, A
    case 0xD6: return VK_FORMAT_R8G8B8A8_SRGB;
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
    case 0xE9: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 0xEA: return VK_FORMAT_R8G8_UNORM;          // G8R8: R in the low byte
    case 0xEB: return VK_FORMAT_R8G8_SNORM;
    case 0xEC: return VK_FORMAT_R8G8_SINT;
    case 0xED: return VK_FORMAT_R8G8_UINT;
    case 0xEE: return VK_FORMAT_R16_UNORM;
    case 0xEF: return VK_FORMAT_R16_SNORM;
    case 0xF0: return VK_FORMAT_R16_SINT;
    case 0xF1: return VK_FORMAT_R16_UINT;
    case 0xF2: return VK_FORMAT_R16_SFLOAT;
    case 0xF3: return VK_FORMAT_R8_UNORM;
    case 0xF4: return VK_FORMAT_R8_SNORM;
    case 0xF5: return VK_FORMAT_R8_SINT;
    case 0xF6: return VK_FORMAT_R8_UINT;
    // Not mapped: the X formats (what the GPU writes to the unused bits is not confirmed) and the
    // rest of the list (Z formats, 64-bit and compressed layouts).
    default: return VK_FORMAT_UNDEFINED;
    }
}

VkFormat VertexAttributeFormat(u32 a) {
    if (a >> 31) return VK_FORMAT_UNDEFINED; // SWAP_R_AND_B: not mapped yet
    const u32 widths = (a >> 21) & 0x3F, type = (a >> 27) & 7;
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
    // Not mapped: A8B8G8R8 0x2F, G8R8 0x32, X8B8G8R8 0x33, A8 0x34 (component order not confirmed).
    default: return U;
    }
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
    case VK_FORMAT_A2B10G10R10_SNORM_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_USCALED_PACK32:
    case VK_FORMAT_A2B10G10R10_SSCALED_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return 4;
    case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_USCALED: case VK_FORMAT_R16_SSCALED: case VK_FORMAT_R16_SFLOAT: return 2;
    default: return 0;
    }
}

} // namespace nexus::gpu::vk
