// SPDX-License-Identifier: GPL-3.0-or-later
// Render targets read from and written back to guest memory. Original NEXUS code; see surfaces.h.
//
// Registers (NVIDIA open-gpu-doc clb197.h, MIT): SET_COLOR_TARGET_A/B/WIDTH/HEIGHT/FORMAT/MEMORY
// (0x800 + 64 j), SET_CT_SELECT (0x121C), SET_CT_MRT_ENABLE (0xFAC), SET_ZT_A/B/FORMAT/BLOCK_SIZE
// (0xFE0..0xFEC), SET_ZT_SIZE_A/B/C (0x1228..0x1230), SET_ZT_SELECT (0x1538).
// Depth formats' bit order is read from their names, highest component first, as for the colour
// formats (S8Z24: stencil in 31:24); this is assumed, not confirmed.
#include "gpu/vk/surfaces.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "gpu/formats.h"
#include "gpu/gpu.h"
#include "gpu/vk/formats.h"

namespace nexus::gpu::vk {

namespace {

std::string Hex(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", v);
    return b;
}

bool CanUse(const Device& dev, VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties fp{};
    dev.fn().vkGetPhysicalDeviceFormatProperties(dev.physical(), f, &fp);
    return (fp.optimalTilingFeatures & want) == want;
}

constexpr VkFormatFeatureFlags kDepthFeatures = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;

u32 DepthAspectBytes(VkFormat f) { return f == VK_FORMAT_D16_UNORM ? 2 : 4; }

} // namespace

std::string SurfaceSet::Read(const u32* regs, AddressSpace& as, bool all_colors, const std::vector<u32>& positions, bool want_depth) {
    auto reg = [regs](u32 m) { return regs[m / 4]; };
    const u32 ct = reg(0x121C);
    const u32 count = ct & 0xF;
    if (count > 8) return "SET_CT_SELECT target count " + std::to_string(count);
    std::vector<u32> pos = positions;
    if (all_colors && pos.empty())
        for (u32 k = 0; k < count; ++k) pos.push_back(k);
    if (pos.size() > 1 && !(reg(0x0FAC) & 1)) return "several colour targets with SET_CT_MRT_ENABLE false are not supported yet";
    width = ~0u;
    height = ~0u;
    for (u32 k : pos) {
        if (k >= count) return "colour target position " + std::to_string(k) + " past SET_CT_SELECT's count " + std::to_string(count);
        ColorSurface t;
        t.index = (ct >> (4 + 3 * k)) & 7;
        const u32 base = 0x0800 + t.index * 64;
        t.address = (u64{reg(base) & 0xFF} << 32) | reg(base + 4);
        const u32 w = reg(base + 8) & 0x0FFFFFFF, h = reg(base + 0xC) & 0x1FFFF;
        t.nv_format = reg(base + 0x10) & 0xFF;
        const u32 mem = reg(base + 0x14);
        const ColorFormatInfo info = ColorFormat(t.nv_format);
        t.format = ColorTargetFormat(t.nv_format);
        if (t.format == VK_FORMAT_UNDEFINED)
            return "colour target format " + Hex(t.nv_format) + (info.name ? std::string(" (") + info.name + ")" : std::string()) + " is not supported yet";
        if (!CanUse(dev_, t.format, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return std::string("the Vulkan device cannot render to colour format ") + info.name;
        t.integer = info.kind != NumKind::Float;
        t.bpp = info.bytes;
        t.pitch = (mem >> 12) & 1;
        if (t.pitch) { // WIDTH holds the pitch in bytes (assumed; see docs/stage2/RENDERER.md)
            if (w % t.bpp) return "pitch " + std::to_string(w) + " is not a whole number of pixels";
            t.pitch_bytes = w;
            t.width = w / t.bpp;
        } else {
            if (mem & 0xF) return "colour target block width other than one GOB";
            t.width = w;
            t.bl = BlockLinear{t.width * t.bpp, h, 1, (mem >> 4) & 0xF, (mem >> 8) & 0xF};
            if (t.bl.block_height_log2 > 5 || t.bl.block_depth_log2 > 5) return "colour target block size " + Hex(mem);
        }
        t.height = h;
        if (t.width == 0 || t.height == 0 || t.width > 16384 || t.height > 16384)
            return "colour target size " + std::to_string(t.width) + "x" + std::to_string(t.height);
        t.guest.resize(t.pitch ? u64{t.pitch_bytes} * t.height : t.bl.size());
        if (!as.Read(t.address, t.guest.data(), t.guest.size())) return "colour target " + std::to_string(t.index) + " is in unmapped GPU memory";
        width = std::min(width, t.width);
        height = std::min(height, t.height);
        colors.push_back(std::move(t));
    }
    has_depth = want_depth;
    if (want_depth) {
        DepthSurface& z = depth;
        z.address = (u64{reg(0x0FE0) & 0xFF} << 32) | reg(0x0FE4);
        z.nv_format = reg(0x0FE8) & 0x1F;
        const u32 block = reg(0x0FEC);
        z.width = reg(0x1228) & 0x0FFFFFFF;
        z.height = reg(0x122C) & 0x1FFFF;
        switch (z.nv_format) {
        case 0x13: z.layout = DepthLayout::Z16; z.format = VK_FORMAT_D16_UNORM; z.bpp = 2; break;
        case 0x0A: z.layout = DepthLayout::ZF32; z.format = VK_FORMAT_D32_SFLOAT; z.bpp = 4; break;
        case 0x16: case 0x14:
            z.layout = z.nv_format == 0x16 ? DepthLayout::S8Z24 : DepthLayout::Z24S8;
            z.bpp = 4;
            z.stencil = true;
            if (CanUse(dev_, VK_FORMAT_D24_UNORM_S8_UINT, kDepthFeatures)) z.format = VK_FORMAT_D24_UNORM_S8_UINT;
            else { z.format = VK_FORMAT_D32_SFLOAT_S8_UINT; z.z24_as_float = true; }
            break;
        case 0x15:
            z.layout = DepthLayout::X8Z24;
            z.bpp = 4;
            if (CanUse(dev_, VK_FORMAT_X8_D24_UNORM_PACK32, kDepthFeatures)) z.format = VK_FORMAT_X8_D24_UNORM_PACK32;
            else { z.format = VK_FORMAT_D32_SFLOAT; z.z24_as_float = true; }
            break;
        default: return "depth target format " + Hex(z.nv_format) + " is not supported yet";
        }
        if (!CanUse(dev_, z.format, kDepthFeatures)) return "the Vulkan device cannot render to depth format " + Hex(z.nv_format);
        if (block & 0xF) return "depth target block width other than one GOB";
        z.bl = BlockLinear{z.width * z.bpp, z.height, 1, (block >> 4) & 0xF, (block >> 8) & 0xF};
        if (z.bl.block_height_log2 > 5 || z.bl.block_depth_log2 > 5) return "depth target block size " + Hex(block);
        if (z.width == 0 || z.height == 0 || z.width > 16384 || z.height > 16384)
            return "depth target size " + std::to_string(z.width) + "x" + std::to_string(z.height);
        z.guest.resize(z.bl.size());
        if (!as.Read(z.address, z.guest.data(), z.guest.size())) return "the depth target is in unmapped GPU memory";
        width = std::min(width, z.width);
        height = std::min(height, z.height);
    }
    if (colors.empty() && !has_depth) return "no render targets";
    return {};
}

std::string SurfaceSet::MakeImage(VkFormat format, u32 w, u32 h, VkImageUsageFlags usage, VkImageAspectFlags aspect, Image& out) {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &out.image); r) return std::string("vkCreateImage failed: ") + ResultName(r);
    VkMemoryRequirements req;
    f.vkGetImageMemoryRequirements(device, out.image, &req);
    u32 type = dev_.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == ~0u) type = dev_.MemoryType(req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (VkResult r = f.vkAllocateMemory(device, &ai, nullptr, &out.memory); r) return std::string("vkAllocateMemory failed: ") + ResultName(r);
    if (VkResult r = f.vkBindImageMemory(device, out.image, out.memory, 0); r) return std::string("vkBindImageMemory failed: ") + ResultName(r);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {aspect, 0, 1, 0, 1};
    if (VkResult r = f.vkCreateImageView(device, &vi, nullptr, &out.view); r) return std::string("vkCreateImageView failed: ") + ResultName(r);
    return {};
}

std::string SurfaceSet::Create(VkRenderPass render_pass) {
    VkDeviceSize bytes = 0;
    color_images_.resize(colors.size());
    for (size_t i = 0; i < colors.size(); ++i) {
        const ColorSurface& t = colors[i];
        color_offset_.push_back(bytes);
        bytes += (u64{t.width} * t.height * t.bpp + 15) & ~u64{15};
        if (std::string e = MakeImage(t.format, t.width, t.height, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, color_images_[i]); !e.empty()) return e;
    }
    if (has_depth) {
        const DepthSurface& z = depth;
        depth_offset_ = bytes;
        bytes += (u64{z.width} * z.height * DepthAspectBytes(z.format) + 15) & ~u64{15};
        stencil_offset_ = bytes;
        if (z.format == VK_FORMAT_D24_UNORM_S8_UINT || z.format == VK_FORMAT_D32_SFLOAT_S8_UINT) bytes += (u64{z.width} * z.height + 15) & ~u64{15};
        const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (z.format == VK_FORMAT_D24_UNORM_S8_UINT || z.format == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (std::string e = MakeImage(z.format, z.width, z.height, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, aspect, depth_image_); !e.empty()) return e;
    }
    std::string why;
    if (!dev_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, staging_, why)) return why;
    u8* base = static_cast<u8*>(staging_.map);
    for (size_t i = 0; i < colors.size(); ++i) { // guest layout -> tightly packed rows
        const ColorSurface& t = colors[i];
        u8* out = base + color_offset_[i];
        for (u32 y = 0; y < t.height; ++y)
            for (u32 x = 0; x < t.width; ++x) std::memcpy(out + (u64{y} * t.width + x) * t.bpp, t.guest.data() + t.GuestOffset(x, y), t.bpp);
    }
    if (has_depth) {
        const DepthSurface& z = depth;
        u8* zo = base + depth_offset_;
        u8* so = base + stencil_offset_;
        for (u32 y = 0; y < z.height; ++y)
            for (u32 x = 0; x < z.width; ++x) {
                const u8* p = z.guest.data() + z.bl.Offset(x * z.bpp, y);
                const u64 i = u64{y} * z.width + x;
                if (z.layout == DepthLayout::Z16) { std::memcpy(zo + i * 2, p, 2); continue; }
                u32 w;
                std::memcpy(&w, p, 4);
                if (z.layout == DepthLayout::ZF32) { std::memcpy(zo + i * 4, &w, 4); continue; }
                const u32 d24 = z.layout == DepthLayout::Z24S8 ? w >> 8 : w & 0xFFFFFF;
                const u8 s8 = z.layout == DepthLayout::Z24S8 ? u8(w) : u8(w >> 24);
                if (z.z24_as_float) { const float fz = d24 / 16777215.0f; std::memcpy(zo + i * 4, &fz, 4); }
                else std::memcpy(zo + i * 4, &d24, 4);
                if (z.stencil) so[i] = s8;
            }
    }
    std::vector<VkImageView> views;
    for (const Image& im : color_images_) views.push_back(im.view);
    if (has_depth) views.push_back(depth_image_.view);
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = render_pass;
    fi.attachmentCount = static_cast<u32>(views.size());
    fi.pAttachments = views.data();
    fi.width = width;
    fi.height = height;
    fi.layers = 1;
    if (VkResult r = dev_.fn().vkCreateFramebuffer(dev_.device(), &fi, nullptr, &framebuffer); r) return std::string("vkCreateFramebuffer failed: ") + ResultName(r);
    return {};
}

namespace {
void Barrier(const Functions& f, VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
             VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags s0, VkPipelineStageFlags s1) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    f.vkCmdPipelineBarrier(cmd, s0, s1, 0, 0, nullptr, 0, nullptr, 1, &b);
}
constexpr VkPipelineStageFlags kDepthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
constexpr VkAccessFlags kDepthAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
} // namespace

void SurfaceSet::RecordUpload(VkCommandBuffer cmd) {
    const Functions& f = dev_.fn();
    for (size_t i = 0; i < colors.size(); ++i) {
        const ColorSurface& t = colors[i];
        const VkImage im = color_images_[i].image;
        Barrier(f, cmd, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy c{};
        c.bufferOffset = color_offset_[i];
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {t.width, t.height, 1};
        f.vkCmdCopyBufferToImage(cmd, staging_.buffer, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        Barrier(f, cmd, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }
    if (has_depth) {
        const bool st = depth.format == VK_FORMAT_D24_UNORM_S8_UINT || depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT;
        const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (st ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        const VkImage im = depth_image_.image;
        Barrier(f, cmd, im, aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy c[2]{};
        c[0].bufferOffset = depth_offset_;
        c[0].imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        c[0].imageExtent = {depth.width, depth.height, 1};
        c[1] = c[0];
        c[1].bufferOffset = stencil_offset_;
        c[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        f.vkCmdCopyBufferToImage(cmd, staging_.buffer, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, st ? 2 : 1, c);
        Barrier(f, cmd, im, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                kDepthAccess, VK_PIPELINE_STAGE_TRANSFER_BIT, kDepthStages);
    }
}

void SurfaceSet::RecordReadback(VkCommandBuffer cmd) {
    const Functions& f = dev_.fn();
    for (size_t i = 0; i < colors.size(); ++i) {
        const ColorSurface& t = colors[i];
        const VkImage im = color_images_[i].image;
        Barrier(f, cmd, im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy c{};
        c.bufferOffset = color_offset_[i];
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {t.width, t.height, 1};
        f.vkCmdCopyImageToBuffer(cmd, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging_.buffer, 1, &c);
    }
    if (has_depth) {
        const bool st = depth.format == VK_FORMAT_D24_UNORM_S8_UINT || depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT;
        const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (st ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        const VkImage im = depth_image_.image;
        Barrier(f, cmd, im, aspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, kDepthStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy c[2]{};
        c[0].bufferOffset = depth_offset_;
        c[0].imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        c[0].imageExtent = {depth.width, depth.height, 1};
        c[1] = c[0];
        c[1].bufferOffset = stencil_offset_;
        c[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        f.vkCmdCopyImageToBuffer(cmd, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging_.buffer, st ? 2 : 1, c);
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

std::string SurfaceSet::WriteBack(AddressSpace& as) {
    const u8* base = static_cast<const u8*>(staging_.map);
    for (size_t i = 0; i < colors.size(); ++i) {
        ColorSurface& t = colors[i];
        const u8* in = base + color_offset_[i];
        for (u32 y = 0; y < t.height; ++y)
            for (u32 x = 0; x < t.width; ++x) std::memcpy(t.guest.data() + t.GuestOffset(x, y), in + (u64{y} * t.width + x) * t.bpp, t.bpp);
        if (!as.Write(t.address, t.guest.data(), t.guest.size())) return "colour target " + std::to_string(t.index) + " could not be written back";
    }
    if (has_depth) {
        DepthSurface& z = depth;
        const u8* zi = base + depth_offset_;
        const u8* si = base + stencil_offset_;
        for (u32 y = 0; y < z.height; ++y)
            for (u32 x = 0; x < z.width; ++x) {
                u8* p = z.guest.data() + z.bl.Offset(x * z.bpp, y);
                const u64 i = u64{y} * z.width + x;
                if (z.layout == DepthLayout::Z16) { std::memcpy(p, zi + i * 2, 2); continue; }
                if (z.layout == DepthLayout::ZF32) { std::memcpy(p, zi + i * 4, 4); continue; }
                u32 d24;
                if (z.z24_as_float) {
                    float fz;
                    std::memcpy(&fz, zi + i * 4, 4);
                    d24 = static_cast<u32>(std::lround(std::clamp(fz, 0.0f, 1.0f) * 16777215.0f));
                } else {
                    std::memcpy(&d24, zi + i * 4, 4);
                    d24 &= 0xFFFFFF;
                }
                u32 w;
                std::memcpy(&w, p, 4);
                const u32 s8 = z.stencil ? si[i] : (z.layout == DepthLayout::Z24S8 ? (w & 0xFF) : (w >> 24));
                w = z.layout == DepthLayout::Z24S8 ? (d24 << 8) | s8 : (s8 << 24) | d24;
                std::memcpy(p, &w, 4);
            }
        if (!as.Write(z.address, z.guest.data(), z.guest.size())) return "the depth target could not be written back";
    }
    return {};
}

void SurfaceSet::Destroy() {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    auto kill = [&](Image& im) {
        if (im.view) f.vkDestroyImageView(device, im.view, nullptr);
        if (im.image) f.vkDestroyImage(device, im.image, nullptr);
        if (im.memory) f.vkFreeMemory(device, im.memory, nullptr);
        im = Image{};
    };
    for (Image& im : color_images_) kill(im);
    color_images_.clear();
    kill(depth_image_);
    if (framebuffer) f.vkDestroyFramebuffer(device, framebuffer, nullptr);
    framebuffer = VK_NULL_HANDLE;
    dev_.DestroyBuffer(staging_);
}

} // namespace nexus::gpu::vk
