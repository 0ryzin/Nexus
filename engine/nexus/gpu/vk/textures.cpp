// SPDX-License-Identifier: GPL-3.0-or-later
// Textures and samplers of one draw or launch. Original NEXUS code; see textures.h. (Moved out of
// renderer.cpp so that draws and compute launches share it.)
#include "gpu/vk/textures.h"

#include <cstdio>
#include <cstring>

#include "gpu/gpu.h"
#include "gpu/texture.h"

namespace nexus::gpu::vk {

namespace {
u64 LevelBytes(const TextureLevel& lv) { return (u64{lv.width_el} * lv.height_el * lv.depth * lv.element_bytes + 15) & ~u64{15}; }
// What one level takes in the staging buffer: the guest's elements, or 32-bit floats for depth.
u64 UploadBytes(const TexturePlan& p, const TextureLevel& lv) { return p.depth ? (u64{lv.width_el} * lv.height_el * lv.depth * 4 + 15) & ~u64{15} : LevelBytes(lv); }
VkImageAspectFlags Aspect(const TexturePlan& p) { return p.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llX", static_cast<unsigned long long>(v));
    return b;
}
} // namespace

std::string TextureSet::Add(const shader::CompiledShader& sh, VkShaderStageFlagBits stage, const u32* regs, const ConstantBufferBinding* cbufs,
                            AddressSpace& as, int sampler_via_header) {
    const Functions& f = dev_.fn();
    for (u32 r = 0; r < sh.textures.size(); ++r) {
        if (r >= 32) return "more than 32 textures in one stage";
        const auto& [handle, use] = sh.textures[r];
        TextureDescriptors desc;
        std::string why;
        if (!ReadTextureDescriptors(regs, cbufs, as, handle, desc, why, sampler_via_header)) return why;
        const auto kind_it = sh.iface.texture_kind.find(handle);
        const shader::AttrType kind = kind_it == sh.iface.texture_kind.end() ? shader::AttrType::Float : kind_it->second;
        Tex t;
        t.binding = sh.iface.texture_binding_base + r;
        t.stage = stage;
        if (std::string e = PlanTexture(desc.tic, use, kind, dev_, t.plan); !e.empty())
            return "texture " + std::to_string(desc.tic_index) + " (handle " + std::to_string(handle) + "): " + e;
        if (std::string e = PlanSampler(desc.tsc, t.plan, dev_.caps(), t.sci); !e.empty())
            return "sampler " + std::to_string(desc.tsc_index) + " (handle " + std::to_string(handle) + "): " + e;
        if (t.sci.maxLod < t.sci.minLod) return "sampler " + std::to_string(desc.tsc_index) + " with a maximum level below its minimum";
        if (t.sci.minFilter == VK_FILTER_LINEAR || t.sci.magFilter == VK_FILTER_LINEAR || t.sci.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR) {
            VkFormatProperties fp{};
            f.vkGetPhysicalDeviceFormatProperties(dev_.physical(), t.plan.format, &fp);
            if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                return std::string("the Vulkan device cannot filter texture format ") + t.plan.storage.name + " linearly";
        }
        t.sampler_key.assign(desc.tsc, desc.tsc + 8);
        t.sampler_key.push_back(t.plan.image_type);
        texs_.push_back(std::move(t));
    }
    return {};
}

std::string TextureSet::Create(AddressSpace& as, std::map<std::vector<u32>, VkSampler>& samplers) {
    if (texs_.empty()) return {};
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    auto failr = [](const char* what, VkResult r) { return std::string(what) + " failed: " + ResultName(r); };
    VkDeviceSize bytes = 0;
    for (Tex& t : texs_) {
        t.staging_offset = bytes;
        const TextureLayout& l = t.plan.layout;
        for (u32 i = 0; i < l.levels; ++i) bytes += UploadBytes(t.plan, l.level[i]) * l.layers;
    }
    if (bytes > (512ull << 20)) return "more than 512 MiB of textures in one operation";
    std::string why;
    if (!dev_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, staging_, why)) return why;
    for (Tex& t : texs_) {
        const TexturePlan& p = t.plan;
        const TextureLayout& l = p.layout;
        std::vector<u8> guest(l.total_bytes);
        if (!as.Read(p.header.address, guest.data(), guest.size())) return "texture at " + Hex(p.header.address) + " is in unmapped GPU memory";
        u8* out = static_cast<u8*>(staging_.map) + t.staging_offset;
        for (u32 k = 0; k < l.layers; ++k)
            for (u32 i = 0; i < l.levels; ++i) {
                const TextureLevel& lv = l.level[i];
                const u8* in = guest.data() + u64{k} * l.layer_stride + lv.offset;
                u8* o = out;
                for (u32 z = 0; z < lv.depth; ++z)
                    for (u32 y = 0; y < lv.height_el; ++y)
                        for (u32 x = 0; x < lv.width_el; ++x) {
                            if (p.depth) { // to a 32-bit float (texture_plan.h)
                                float d;
                                if (!DepthTexel(p.header.components, in + lv.Offset(x, y, z), d))
                                    return "a 32-bit float depth texture at " + Hex(p.header.address) + " with a value outside 0..1 or not a number (cannot be uploaded to D32_SFLOAT)";
                                std::memcpy(o, &d, 4);
                                o += 4;
                            } else {
                                std::memcpy(o, in + lv.Offset(x, y, z), lv.element_bytes);
                                o += lv.element_bytes;
                            }
                        }
                out += UploadBytes(p, lv);
            }
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = p.image_type;
        ii.format = p.format;
        if (p.cube) ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ii.extent = {l.level[0].width, l.level[0].height, l.level[0].depth};
        ii.mipLevels = l.levels;
        ii.arrayLayers = l.layers;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &t.image); r) return failr("vkCreateImage (texture)", r);
        VkMemoryRequirements req;
        f.vkGetImageMemoryRequirements(device, t.image, &req);
        u32 type = dev_.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == ~0u) type = dev_.MemoryType(req.memoryTypeBits, 0);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (VkResult r = f.vkAllocateMemory(device, &ai, nullptr, &t.memory); r) return failr("vkAllocateMemory (texture)", r);
        if (VkResult r = f.vkBindImageMemory(device, t.image, t.memory, 0); r) return failr("vkBindImageMemory (texture)", r);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t.image;
        vi.viewType = p.view_type;
        vi.format = p.format;
        vi.components = p.swizzle;
        vi.subresourceRange = {Aspect(p), p.base_level, p.level_count, 0, l.layers};
        if (VkResult r = f.vkCreateImageView(device, &vi, nullptr, &t.view); r) return failr("vkCreateImageView (texture)", r);
        auto sit = samplers.find(t.sampler_key);
        if (sit == samplers.end()) {
            VkSampler smp;
            if (VkResult r = f.vkCreateSampler(device, &t.sci, nullptr, &smp); r) return failr("vkCreateSampler", r);
            sit = samplers.emplace(t.sampler_key, smp).first;
        }
        t.sampler = sit->second;
    }
    return {};
}

void TextureSet::RecordUpload(VkCommandBuffer cmd, VkPipelineStageFlags dst_stages) {
    const Functions& f = dev_.fn();
    for (Tex& t : texs_) {
        const TextureLayout& l = t.plan.layout;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t.image;
        b.subresourceRange = {Aspect(t.plan), 0, l.levels, 0, l.layers};
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        std::vector<VkBufferImageCopy> regions;
        VkDeviceSize off = t.staging_offset;
        for (u32 k = 0; k < l.layers; ++k)
            for (u32 i = 0; i < l.levels; ++i) {
                const TextureLevel& lv = l.level[i];
                VkBufferImageCopy c{};
                c.bufferOffset = off;
                c.imageSubresource = {Aspect(t.plan), i, k, 1};
                c.imageExtent = {lv.width, lv.height, lv.depth};
                regions.push_back(c);
                off += UploadBytes(t.plan, lv);
            }
        f.vkCmdCopyBufferToImage(cmd, staging_.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<u32>(regions.size()), regions.data());
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stages, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
}

void TextureSet::AddLayoutBindings(std::vector<VkDescriptorSetLayoutBinding>& out) const {
    for (const Tex& t : texs_) out.push_back({t.binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, static_cast<VkShaderStageFlags>(t.stage), nullptr});
}

void TextureSet::AddWrites(VkDescriptorSet set, std::vector<VkDescriptorImageInfo>& infos, std::vector<VkWriteDescriptorSet>& writes) const {
    infos.reserve(infos.size() + texs_.size()); // the writes point into it: no reallocation after this
    for (const Tex& t : texs_) {
        infos.push_back({t.sampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = t.binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &infos.back();
        writes.push_back(w);
    }
}

void TextureSet::Destroy() {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    for (Tex& t : texs_) {
        // after the batch that samples it (gpu/vk/device.h)
        dev_.Defer([&f, device, view = t.view, image = t.image, memory = t.memory] {
            if (view) f.vkDestroyImageView(device, view, nullptr);
            if (image) f.vkDestroyImage(device, image, nullptr);
            if (memory) f.vkFreeMemory(device, memory, nullptr);
        });
        t.view = VK_NULL_HANDLE; t.image = VK_NULL_HANDLE; t.memory = VK_NULL_HANDLE;
    }
    dev_.DestroyBuffer(staging_);
}

} // namespace nexus::gpu::vk
