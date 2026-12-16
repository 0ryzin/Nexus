// SPDX-License-Identifier: GPL-3.0-or-later
// The render targets of one draw or clear: colour targets (SET_COLOR_TARGET_*, chosen by
// SET_CT_SELECT) and the depth/stencil target (SET_ZT_*), read from guest memory into Vulkan
// images before the operation and written back to guest memory after it, in the guest's layout
// (pitch or block-linear) and format. Original NEXUS code; register sources in renderer.cpp.
#pragma once

#include <string>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/vk/device.h"

namespace nexus::gpu {
class AddressSpace;
}

namespace nexus::gpu::vk {

struct ColorSurface {
    u32 index = 0;           // colour target number (SET_COLOR_TARGET_*(index))
    u64 address = 0;
    u32 nv_format = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool integer = false;
    u32 bpp = 0, width = 0, height = 0;
    bool pitch = false;
    u32 pitch_bytes = 0;
    BlockLinear bl;
    std::vector<u8> guest;
    u64 GuestOffset(u32 x, u32 y) const { return pitch ? u64{y} * pitch_bytes + u64{x} * bpp : bl.Offset(x * bpp, y); }
};

// Depth formats: the guest packs depth and stencil in one word; Vulkan keeps them as two aspects.
enum class DepthLayout : u8 {
    Z16,      // 16-bit unorm depth
    ZF32,     // 32-bit float depth
    S8Z24,    // depth 23:0, stencil 31:24
    Z24S8,    // depth 31:8, stencil 7:0
    X8Z24,    // depth 23:0, bits 31:24 unused (kept)
};

struct DepthSurface {
    u64 address = 0;
    u32 nv_format = 0;
    DepthLayout layout = DepthLayout::Z16;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool stencil = false;    // the Vulkan format has a stencil aspect the guest format fills
    bool z24_as_float = false; // a 24-bit guest depth kept in a 32-bit float image (no D24 on the device)
    u32 bpp = 0, width = 0, height = 0;
    BlockLinear bl;
    std::vector<u8> guest;
};

class SurfaceSet {
public:
    explicit SurfaceSet(Device& dev) : dev_(dev) {}
    ~SurfaceSet() { Destroy(); }
    SurfaceSet(const SurfaceSet&) = delete;
    SurfaceSet& operator=(const SurfaceSet&) = delete;

    // Reads the targets the registers describe: colour targets at the CT_SELECT positions in
    // `positions` (all of them when empty and `all_colors`), and the depth target when `depth`.
    std::string Read(const u32* regs, AddressSpace& as, bool all_colors, const std::vector<u32>& positions, bool depth);
    // Creates the images, the staging buffer and the framebuffer for `render_pass`.
    std::string Create(VkRenderPass render_pass);
    void RecordUpload(VkCommandBuffer cmd);   // staging -> images, then attachment layouts
    void RecordReadback(VkCommandBuffer cmd); // images -> staging
    std::string WriteBack(AddressSpace& as);  // staging -> guest memory
    void Destroy();

    std::vector<ColorSurface> colors;
    bool has_depth = false;
    DepthSurface depth;
    u32 width = 0, height = 0;               // framebuffer: the smallest target
    VkFramebuffer framebuffer = VK_NULL_HANDLE;

private:
    struct Image { VkImage image = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
    std::string MakeImage(VkFormat format, u32 w, u32 h, VkImageUsageFlags usage, VkImageAspectFlags aspect, Image& out);
    Device& dev_;
    std::vector<Image> color_images_;
    Image depth_image_;
    Device::Buffer staging_;
    std::vector<VkDeviceSize> color_offset_;
    VkDeviceSize depth_offset_ = 0, stencil_offset_ = 0;
};

} // namespace nexus::gpu::vk
