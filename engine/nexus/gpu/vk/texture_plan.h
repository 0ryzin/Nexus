// SPDX-License-Identifier: GPL-3.0-or-later
// From a texture header (TIC) and sampler (TSC) to what the Vulkan renderer creates: the image
// (format, type, levels, layers, view, swizzle) and the sampler. What NEXUS does not carry out
// (or whose meaning is not confirmed) is refused with the reason, never approximated silently.
// Original NEXUS code; the descriptor sources are listed in gpu/texture.h.
#pragma once

#include <string>

#include "gpu/shader/ir.h"
#include "gpu/texture.h"
#include "gpu/vk/device.h"
#include "gpu/vk/ms_copy.h"

namespace nexus::gpu::vk {

struct TexturePlan {
    std::string left_out; // what the program does not get, for the user to know
    TextureHeader header;
    TextureStorage storage;
    TextureLayout layout;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkComponentMapping swizzle{};
    VkImageType image_type = VK_IMAGE_TYPE_2D;
    VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
    u32 view_layers = 1; // what the program sees of them
    u32 base_level = 0, level_count = 1;
    // Multisampled textures (header MULTI_SAMPLE_COUNT): the layout's level counts texels, one per
    // sample; the image has width >> cell.x_log2 pixels a row (gpu/vk/ms_copy.h).
    SampleCell cell;
    SampleKind sample_kind = SampleKind::Float;
    bool buffer = false;   // a texel buffer (TIC type ONE_D_BUFFER): `texels` elements from the header's address
    u64 texels = 0;
    bool cube = false;     // a cube map (six layers: +X, -X, +Y, -Y, +Z, -Z)
    // Depth textures (TIC Z16, Z24S8, X8Z24, S8Z24, ZF32, ZF32_X24S8): a VK_FORMAT_D32_SFLOAT image
    // with the depth converted on upload (DepthTexel), sampled through its depth aspect.
    bool depth = false;
    // Stencil texturing: a depth-stencil format whose header selects the stencil component (deko3d's
    // DkDsSource_Stencil swizzle). A VK_FORMAT_R8_UINT image with the stencil bytes (StencilTexel).
    bool stencil = false;
    // Compressed blocks that the device cannot sample are unpacked on upload (gpu/astc.h, gpu/etc2.h) to texels of
    // `unpacked` bytes (0: they are not).
    u32 unpacked = 0;
    // Or made into BC7, BC5 or BC4 by the graphics card (gpu/vk/recoder.h): `packed` is what bc7.comp makes, plus 1.
    u32 packed = 0;
    bool Pack(const Device& dev); // from then on so, when it is ASTC that the device lacks and worth it
    VkFormat odd = VK_FORMAT_UNDEFINED; // the uncompressed format that is unpacked, its components kept in their places
    void Unpack(const u8* blocks, u32 width, u32 height, u8* out) const;
    bool shadow = false;       // the shader samples it with a depth comparison
    bool depth_linear = false; // the device filters D32_SFLOAT linearly
    bool integer = false;      // an integer format: never filtered
};

// The depth of one texel of a depth texture (TIC components `c`) as a float, or false when the image cannot hold it:
// outside 0..1 without VK_EXT_depth_range_unrestricted (`any_range`), or not a number.
bool DepthTexel(u32 c, const u8* texel, float& out, bool any_range);
// The stencil of one texel of a depth-stencil texture (S8Z24 31:24, Z24S8 7:0, ZF32_X24S8 byte 4).
u8 StencilTexel(u32 c, const u8* texel);

// Plans the texture for a shader binding of type `use`. Returns an empty string, or why not.
// `kind` is how the compiled shader samples it (float, or a signed or unsigned integer type).
std::string PlanTexture(const u32 tic[8], const shader::ir::TexBinding& use, shader::AttrType kind, const Device& dev, TexturePlan& out);

struct SamplerPlan {
    VkSamplerCreateInfo info = [] { VkSamplerCreateInfo i{}; i.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO; return i; }();
    VkSamplerReductionMode reduction = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
    bool custom_border = false;
    VkClearColorValue border{};
    // Creates it (the structures `info` needs are chained here).
    VkResult Create(const Functions& f, VkDevice device, VkSampler& out) const;
};
// The sampler for `tsc`, used with a texture planned as `tex`. Returns an empty string, or why not.
// `notices`: what is done without.
std::string PlanSampler(const u32 tsc[8], const TexturePlan& tex, const Capabilities& caps, SamplerPlan& out, std::vector<std::string>& notices);

} // namespace nexus::gpu::vk
