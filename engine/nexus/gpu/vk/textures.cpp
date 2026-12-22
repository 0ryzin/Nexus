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
u64 UploadBytes(const TexturePlan& p, const TextureLevel& lv) {
    if (p.depth || p.stencil) return (u64{lv.width_el} * lv.height_el * lv.depth * (p.stencil ? 1 : 4) + 15) & ~u64{15};
    return LevelBytes(lv);
}
VkImageAspectFlags Aspect(const TexturePlan& p) { return p.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }
void DestroyMs(const Functions& f, VkDevice device, const MsTexture& m) {
    for (const auto* list : {&m.ms, &m.flats})
        for (const SampleCopier::Side& s : *list)
            for (VkImageView v : {s.attachment, s.sampled}) if (v) f.vkDestroyImageView(device, v, nullptr);
    if (m.flat) f.vkDestroyImage(device, m.flat, nullptr);
    if (m.memory) f.vkFreeMemory(device, m.memory, nullptr);
}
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
        if (t.plan.buffer) { texs_.push_back(std::move(t)); continue; } // no sampler: only fetched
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

// ---- the cache ----

std::vector<u64> TextureCache::Key(u64 as_id, const TexturePlan& p) {
    const TextureHeader& h = p.header;
    const TextureLayout& l = p.layout;
    std::vector<u64> k = {as_id, h.address, static_cast<u64>(p.format), static_cast<u64>(p.image_type), u64{p.cube}, u64{p.depth}, h.components,
                          h.pitch, h.block_width_log2, h.block_height_log2, h.block_depth_log2, h.tile_width_in_gobs, u64{h.gob3d},
                          l.levels, l.layers, l.layer_stride, l.total_bytes, u64{p.stencil}, p.cell.x_log2, p.cell.y_log2};
    for (u32 i = 0; i < l.levels; ++i) {
        const TextureLevel& lv = l.level[i];
        k.insert(k.end(), {lv.offset, lv.width, lv.height, lv.depth, u64{lv.block_linear}, lv.pitch, lv.element_bytes, lv.Offset(1, 1, lv.depth > 1 ? 1 : 0)});
    }
    return k;
}

TextureCache::Entry* TextureCache::Find(const std::vector<u64>& key) {
    auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : &it->second;
}

TextureCache::Entry* TextureCache::Insert(std::vector<u64> key, u64 tick) {
    while (bytes_ > budget_) { // the least recently used entry not in use by this operation
        auto victim = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
            if (it->second.last_use != tick && (victim == entries_.end() || it->second.last_use < victim->second.last_use)) victim = it;
        if (victim == entries_.end()) break;
        Release(victim->second);
        entries_.erase(victim);
        ++evictions;
    }
    Entry& e = entries_[key];
    e.key = std::move(key);
    e.last_use = tick;
    return &e;
}

void TextureCache::Release(Entry& e) {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    std::vector<VkImageView> views;
    for (auto& [k, v] : e.views) views.push_back(v);
    // after the batches that sample it (gpu/vk/device.h)
    dev_.Defer([&f, device, views, image = e.image, memory = e.memory, ms = e.ms] {
        DestroyMs(f, device, ms);
        for (VkImageView v : views) f.vkDestroyImageView(device, v, nullptr);
        if (image) f.vkDestroyImage(device, image, nullptr);
        if (memory) f.vkFreeMemory(device, memory, nullptr);
    });
    bytes_ -= e.bytes;
    e = Entry{};
}

void TextureCache::Erase(const std::vector<u64>& key) {
    auto it = entries_.find(key);
    if (it == entries_.end()) return;
    Release(it->second);
    entries_.erase(it);
}

void TextureCache::Forget(u64 as_id) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->first[0] == as_id) { Release(it->second); it = entries_.erase(it); }
        else ++it;
    }
}

void TextureCache::Clear() {
    for (auto& [k, e] : entries_) Release(e);
    entries_.clear();
}

TextureCache::~TextureCache() { Clear(); }

// ---- one operation's textures ----

namespace {
std::string OneImage(Device& dev, const TexturePlan& p, bool flat, VkImage& image, VkDeviceMemory& memory, VkDeviceSize& bytes) {
    const Functions& f = dev.fn();
    const VkDevice device = dev.device();
    auto failr = [](const char* what, VkResult r) { return std::string(what) + " failed: " + ResultName(r); };
    const TextureLayout& l = p.layout;
    const bool ms = p.cell.samples() > 1;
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
    if (ms) { // the samples are drawn into the image from its flat companion
        const VkImageUsageFlags attach = p.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (CopyFormat(p.format) != p.format) ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (!flat) {
            ii.extent = {l.level[0].width >> p.cell.x_log2, l.level[0].height >> p.cell.y_log2, 1};
            ii.samples = static_cast<VkSampleCountFlagBits>(p.cell.samples());
            ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | attach;
        }
        VkImageFormatProperties ip{};
        const VkResult r = f.vkGetPhysicalDeviceImageFormatProperties(dev.physical(), ii.format, ii.imageType, ii.tiling, ii.usage, ii.flags, &ip);
        if (r || !(ip.sampleCounts & ii.samples)) return "the Vulkan device has no " + std::to_string(ii.samples) + "-sample textures of format " + p.storage.name;
    }
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &image); r) return failr("vkCreateImage (texture)", r);
    VkMemoryRequirements req;
    f.vkGetImageMemoryRequirements(device, image, &req);
    u32 type = dev.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == ~0u) type = dev.MemoryType(req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (VkResult r = f.vkAllocateMemory(device, &ai, nullptr, &memory); r) return failr("vkAllocateMemory (texture)", r);
    bytes += req.size;
    if (VkResult r = f.vkBindImageMemory(device, image, memory, 0); r) return failr("vkBindImageMemory (texture)", r);
    return {};
}

std::string MakeImage(Device& dev, SampleCopier& copier, const TexturePlan& p, VkImage& image, VkDeviceMemory& memory, MsTexture& ms, VkDeviceSize& bytes) {
    bytes = 0;
    if (std::string e = OneImage(dev, p, false, image, memory, bytes); !e.empty()) return e;
    if (p.cell.samples() == 1) return {};
    if (std::string e = OneImage(dev, p, true, ms.flat, ms.memory, bytes); !e.empty()) return e;
    ms.ms.resize(p.layout.layers);
    ms.flats.resize(p.layout.layers);
    for (u32 k = 0; k < p.layout.layers; ++k)
        for (bool flat : {false, true}) {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = flat ? ms.flat : image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = CopyFormat(p.format);
            vi.subresourceRange = {Aspect(p), 0, 1, k, 1};
            VkImageView v = VK_NULL_HANDLE;
            if (VkResult r = dev.fn().vkCreateImageView(dev.device(), &vi, nullptr, &v); r) return std::string("vkCreateImageView (texture) failed: ") + ResultName(r);
            (flat ? ms.flats[k].sampled : ms.ms[k].attachment) = v; // samples only go from the flat image to the other
        }
    return copier.Prepare(CopyFormat(p.format), p.sample_kind, p.cell, true);
}

std::vector<u64> ViewKey(const TexturePlan& p) {
    return {static_cast<u64>(p.view_type), static_cast<u64>(p.format), static_cast<u64>(p.swizzle.r), static_cast<u64>(p.swizzle.g), static_cast<u64>(p.swizzle.b), static_cast<u64>(p.swizzle.a), p.base_level, p.level_count};
}

std::string MakeView(Device& dev, const TexturePlan& p, VkImage image, VkImageView& view) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = p.view_type;
    vi.format = p.format;
    vi.components = p.swizzle;
    vi.subresourceRange = {Aspect(p), p.base_level, p.level_count, 0, p.layout.layers};
    if (VkResult r = dev.fn().vkCreateImageView(dev.device(), &vi, nullptr, &view); r) return std::string("vkCreateImageView (texture) failed: ") + ResultName(r);
    return {};
}
} // namespace

std::string TextureSet::Create(AddressSpace& as, std::map<std::vector<u32>, VkSampler>& samplers) {
    if (texs_.empty()) return {};
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    const u64 tick = cache_ ? cache_->Tick() : 0;
    // 1: read each texture, and find or make its image
    for (Tex& t : texs_) {
        const TexturePlan& p = t.plan;
        if (p.buffer) { // the guest's bytes are the texels: copied into a buffer for this operation
            const u64 n = p.texels * p.storage.bytes;
            if (n > (u64{256} << 20)) return "a texture buffer of more than 256 MiB";
            std::string why;
            if (!dev_.Transient(n, 768, t.data, why)) return why; // (minTexelBufferOffsetAlignment is at most 256; a multiple of 12-byte texels too)
            if (!as.Read(p.header.address, t.data.map, n)) return "texture buffer at " + Hex(p.header.address) + " is in unmapped GPU memory";
            VkBufferViewCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
            bi.buffer = t.data.buffer;
            bi.format = p.format;
            bi.offset = t.data.offset;
            bi.range = n;
            if (VkResult r = f.vkCreateBufferView(device, &bi, nullptr, &t.buffer_view); r) return std::string("vkCreateBufferView failed: ") + ResultName(r);
            t.upload = false;
            continue;
        }
        t.guest.resize(p.layout.total_bytes);
        if (!as.Read(p.header.address, t.guest.data(), t.guest.size())) return "texture at " + Hex(p.header.address) + " is in unmapped GPU memory";
        if (!cache_) {
            VkDeviceSize b;
            if (std::string e = MakeImage(dev_, copier_, p, t.image, t.memory, t.ms, b); !e.empty()) return e;
            if (std::string e = MakeView(dev_, p, t.image, t.view); !e.empty()) return e;
            continue;
        }
        auto key = TextureCache::Key(as_id_, p);
        TextureCache::Entry* e = cache_->Find(key);
        if (!e) {
            e = cache_->Insert(std::move(key), tick);
            VkDeviceSize b = 0;
            if (std::string err = MakeImage(dev_, copier_, p, e->image, e->memory, e->ms, b); !err.empty()) { cache_->Erase(e->key); return err; }
            cache_->Account(*e, b);
            ++cache_->creates;
        }
        e->last_use = tick;
        t.cached = true;
        t.image = e->image;
        t.ms = e->ms;
        t.initialised = e->initialised;
        if (e->initialised && e->shadow == t.guest) {
            t.upload = false;
            ++cache_->hits;
        } else {
            // the cache holds what this operation uploads; an operation that fails before its upload
            // is recorded forgets it again (Destroy)
            e->shadow = t.guest;
            e->initialised = true;
            ++cache_->uploads;
        }
        auto vk = ViewKey(p);
        auto vit = e->views.find(vk);
        if (vit == e->views.end()) {
            VkImageView v;
            if (std::string err = MakeView(dev_, p, e->image, v); !err.empty()) return err;
            vit = e->views.emplace(std::move(vk), v).first;
        }
        t.view = vit->second;
    }
    // 2: staging for what is uploaded, converted from the guest bytes
    VkDeviceSize bytes = 0;
    for (Tex& t : texs_) {
        if (!t.upload) continue;
        t.staging_offset = bytes;
        const TextureLayout& l = t.plan.layout;
        for (u32 i = 0; i < l.levels; ++i) bytes += UploadBytes(t.plan, l.level[i]) * l.layers;
    }
    if (bytes > (512ull << 20)) return "more than 512 MiB of textures in one operation";
    std::string why;
    if (bytes && !dev_.Transient(bytes, 768, staging_, why)) return why; // offsets: multiples of every texel size
    for (Tex& t : texs_) {
        if (!t.upload) { t.guest = {}; continue; }
        const TexturePlan& p = t.plan;
        const TextureLayout& l = p.layout;
        u8* out = static_cast<u8*>(staging_.map) + t.staging_offset;
        for (u32 k = 0; k < l.layers; ++k)
            for (u32 i = 0; i < l.levels; ++i) {
                const TextureLevel& lv = l.level[i];
                const u8* in = t.guest.data() + u64{k} * l.layer_stride + lv.offset;
                u8* o = out;
                for (u32 z = 0; z < lv.depth; ++z)
                    for (u32 y = 0; y < lv.height_el; ++y)
                        for (u32 x = 0; x < lv.width_el; ++x) {
                            if (p.stencil) {
                                *o++ = StencilTexel(p.header.components, in + lv.Offset(x, y, z));
                            } else if (p.depth) { // to a 32-bit float (texture_plan.h)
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
        t.guest = {};
    }
    // 3: samplers
    for (Tex& t : texs_) {
        if (t.plan.buffer) continue;
        auto sit = samplers.find(t.sampler_key);
        if (sit == samplers.end()) {
            VkSampler smp;
            if (VkResult r = f.vkCreateSampler(device, &t.sci, nullptr, &smp); r) return std::string("vkCreateSampler failed: ") + ResultName(r);
            sit = samplers.emplace(t.sampler_key, smp).first;
        }
        t.sampler = sit->second;
    }
    return {};
}

std::string TextureSet::RecordUpload(VkCommandBuffer cmd, VkPipelineStageFlags dst_stages) {
    const Functions& f = dev_.fn();
    recorded_ = true;
    for (Tex& t : texs_) {
        if (!t.upload) continue;
        const TextureLayout& l = t.plan.layout;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        const bool ms = t.plan.cell.samples() > 1; // the upload goes to the flat image, its samples to the texture
        if (ms) t.initialised = false;             // (every texel of both is written: nothing is kept)
        // a cached image may still be read by earlier recorded work: wait for those reads
        b.srcAccessMask = t.initialised ? VK_ACCESS_SHADER_READ_BIT : 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = t.initialised ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ms ? t.ms.flat : t.image;
        b.subresourceRange = {Aspect(t.plan), 0, l.levels, 0, l.layers};
        f.vkCmdPipelineBarrier(cmd, t.initialised || ms ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                               nullptr, 0, nullptr, 1, &b);
        std::vector<VkBufferImageCopy> regions;
        VkDeviceSize off = staging_.offset + t.staging_offset;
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
        f.vkCmdCopyBufferToImage(cmd, staging_.buffer, b.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<u32>(regions.size()), regions.data());
        if (ms) {
            const VkImageLayout read = t.plan.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            const VkImageLayout at = t.plan.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            const VkAccessFlags write = t.plan.depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = read;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            b.image = t.image;
            b.srcAccessMask = 0;
            b.dstAccessMask = write | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = at;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            for (u32 k = 0; k < l.layers; ++k)
                if (std::string e = copier_.Record(cmd, CopyFormat(t.plan.format), t.plan.sample_kind, t.plan.cell, true, t.ms.flats[k], t.ms.ms[k],
                                                   l.level[0].width >> t.plan.cell.x_log2, l.level[0].height >> t.plan.cell.y_log2); !e.empty()) return e;
            b.srcAccessMask = write;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = at;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            continue;
        }
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        // later recorded work (this batch's next draws) samples it too
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stages | (t.cached ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : 0), 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    return {};
}

void TextureSet::AddLayoutBindings(std::vector<VkDescriptorSetLayoutBinding>& out) const {
    for (const Tex& t : texs_) out.push_back({t.binding, t.plan.buffer ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, static_cast<VkShaderStageFlags>(t.stage), nullptr});
}

bool TextureSet::uploads() const {
    for (const Tex& t : texs_) if (t.upload) return true;
    return false;
}

u32 TextureSet::buffers() const {
    u32 n = 0;
    for (const Tex& t : texs_) n += t.plan.buffer;
    return n;
}

void TextureSet::AddWrites(VkDescriptorSet set, std::vector<VkDescriptorImageInfo>& infos, std::vector<VkWriteDescriptorSet>& writes) const {
    infos.reserve(infos.size() + texs_.size()); // the writes point into it: no reallocation after this
    for (const Tex& t : texs_) {
        infos.push_back({t.sampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = t.binding;
        w.descriptorCount = 1;
        w.descriptorType = t.plan.buffer ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        if (t.plan.buffer) w.pTexelBufferView = &t.buffer_view; else w.pImageInfo = &infos.back();
        writes.push_back(w);
    }
}

void TextureSet::Destroy() {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    for (Tex& t : texs_) {
        if (t.plan.buffer) { // after the batch that reads it
            if (t.buffer_view) dev_.Defer([&f, device, view = t.buffer_view] { f.vkDestroyBufferView(device, view, nullptr); });
            t.buffer_view = VK_NULL_HANDLE;
            dev_.DestroyBuffer(t.data);
            continue;
        }
        if (t.cached) {
            if (t.upload && !recorded_ && cache_) // never uploaded: the cache must not believe it holds these bytes
                if (TextureCache::Entry* e = cache_->Find(TextureCache::Key(as_id_, t.plan))) { e->shadow.clear(); e->initialised = t.initialised; }
            t.view = VK_NULL_HANDLE; t.image = VK_NULL_HANDLE;
            continue;
        }
        // after the batch that samples it (gpu/vk/device.h)
        dev_.Defer([&f, device, view = t.view, image = t.image, memory = t.memory, ms = t.ms] {
            DestroyMs(f, device, ms);
            if (view) f.vkDestroyImageView(device, view, nullptr);
            if (image) f.vkDestroyImage(device, image, nullptr);
            if (memory) f.vkFreeMemory(device, memory, nullptr);
        });
        t.view = VK_NULL_HANDLE; t.image = VK_NULL_HANDLE; t.memory = VK_NULL_HANDLE;
    }
    texs_.clear();
    dev_.DestroyBuffer(staging_);
}

} // namespace nexus::gpu::vk
