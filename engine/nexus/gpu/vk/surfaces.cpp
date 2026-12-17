// SPDX-License-Identifier: GPL-3.0-or-later
// Render targets and their cache. Original NEXUS code; see surfaces.h.
//
// Registers (NVIDIA open-gpu-doc clb197.h, MIT): SET_COLOR_TARGET_A/B/WIDTH/HEIGHT/FORMAT/MEMORY
// (0x800 + 64 j), SET_CT_SELECT (0x121C), SET_CT_MRT_ENABLE (0xFAC), SET_ZT_A/B/FORMAT/BLOCK_SIZE
// (0xFE0..0xFEC), SET_ZT_SIZE_A/B/C (0x1228..0x1230), SET_ZT_SELECT (0x1538).
// Depth formats' bit order: NVIDIA's names list the highest bits first (S8Z24: stencil in 31:24,
// depth in 23:0), as envytools' rnndb names (lowest first) and nouveau's format table agree
// (docs/stage2/RENDERER.md, "Depth format bit order"); not verified on hardware by NEXUS.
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
bool HasStencil(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }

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
constexpr VkAccessFlags kColorAccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

// What a surface's image is in while it is a render target, and the matching access and stages.
VkImageLayout AttachmentLayout(const CachedSurface& s) { return s.is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; }
VkAccessFlags AttachmentAccess(const CachedSurface& s) { return s.is_depth ? kDepthAccess : kColorAccess; }
VkPipelineStageFlags AttachmentStages(const CachedSurface& s) { return s.is_depth ? kDepthStages : VkPipelineStageFlags(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT); }

// Bytes the packed (tightly packed rows) form takes in a staging buffer: colour, or depth then stencil.
VkDeviceSize PackedBytes(const CachedSurface& s) {
    const u64 px = u64{s.width} * s.height;
    if (!s.is_depth) return (px * s.color.bpp + 15) & ~u64{15};
    VkDeviceSize n = (px * DepthAspectBytes(s.format) + 15) & ~u64{15};
    if (HasStencil(s.format)) n += (px + 15) & ~u64{15};
    return n;
}
VkDeviceSize StencilOffset(const CachedSurface& s) { return (u64{s.width} * s.height * DepthAspectBytes(s.format) + 15) & ~u64{15}; }

// Guest layout <-> tightly packed rows. A block-linear row is contiguous in runs of 16 bytes inside
// a GOB (gpu/block_linear.h), so it is copied a run at a time.
template <bool kToGuest>
void CopyColor(const ColorSurface& t, u8* guest, u8* packed) {
    const u32 row = t.width * t.bpp;
    for (u32 y = 0; y < t.height; ++y) {
        u8* p = packed + u64{y} * row;
        if (t.pitch) {
            u8* g = guest + u64{y} * t.pitch_bytes;
            if (kToGuest) std::memcpy(g, p, row);
            else std::memcpy(p, g, row);
            continue;
        }
        for (u32 x = 0; x < row; x += 16) {
            u8* g = guest + t.bl.Offset(x, y);
            const u32 n = std::min(16u, row - x);
            if (kToGuest) std::memcpy(g, p + x, n);
            else std::memcpy(p + x, g, n);
        }
    }
}
// The guest address of depth pixel (x, y): per 16-byte run as for colour.
template <typename F>
void ForEachDepthPixel(const DepthSurface& z, F&& f) {
    for (u32 y = 0; y < z.height; ++y)
        for (u32 x = 0; x < z.width;) {
            const u32 xb = x * z.bpp;
            const u64 run = z.bl.Offset(xb, y);
            const u32 end = std::min(z.width, (xb / 16 + 1) * 16 / z.bpp);
            for (; x < end; ++x) f(x, y, run + (x * z.bpp - xb));
        }
}
void PackDepth(const DepthSurface& z, const u8* guest, u8* zo, u8* so) {
    ForEachDepthPixel(z, [&](u32 x, u32 y, u64 off) {
        const u8* p = guest + off;
        const u64 i = u64{y} * z.width + x;
        if (z.layout == DepthLayout::Z16) { std::memcpy(zo + i * 2, p, 2); return; }
        u32 w;
        std::memcpy(&w, p, 4);
        if (z.layout == DepthLayout::ZF32) { std::memcpy(zo + i * 4, &w, 4); return; }
        const u32 d24 = z.layout == DepthLayout::Z24S8 ? w >> 8 : w & 0xFFFFFF;
        const u8 s8 = z.layout == DepthLayout::Z24S8 ? u8(w) : u8(w >> 24);
        if (z.z24_as_float) { const float fz = d24 / 16777215.0f; std::memcpy(zo + i * 4, &fz, 4); }
        else std::memcpy(zo + i * 4, &d24, 4);
        if (z.stencil) so[i] = s8;
    });
}
void UnpackDepth(const DepthSurface& z, u8* guest, const u8* zi, const u8* si) {
    ForEachDepthPixel(z, [&](u32 x, u32 y, u64 off) {
        u8* p = guest + off;
        const u64 i = u64{y} * z.width + x;
        if (z.layout == DepthLayout::Z16) { std::memcpy(p, zi + i * 2, 2); return; }
        if (z.layout == DepthLayout::ZF32) { std::memcpy(p, zi + i * 4, 4); return; }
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
    });
}
void Pack(const CachedSurface& s, u8* out) {
    if (!s.is_depth) CopyColor<false>(s.color, const_cast<u8*>(s.shadow.data()), out);
    else PackDepth(s.depth, s.shadow.data(), out, out + StencilOffset(s));
}
void Unpack(CachedSurface& s, const u8* in) {
    if (!s.is_depth) CopyColor<true>(s.color, s.shadow.data(), const_cast<u8*>(in));
    else UnpackDepth(s.depth, s.shadow.data(), in, in + StencilOffset(s));
}
// Buffer <-> image copies of a surface: colour, or depth (and stencil).
u32 Regions(const CachedSurface& s, VkDeviceSize offset, VkBufferImageCopy (&c)[2]) {
    c[0] = VkBufferImageCopy{};
    c[0].bufferOffset = offset;
    c[0].imageSubresource = {s.is_depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
    c[0].imageExtent = {s.width, s.height, 1};
    if (!s.is_depth || !HasStencil(s.format)) return 1;
    c[1] = c[0];
    c[1].bufferOffset = offset + StencilOffset(s);
    c[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    return 2;
}

} // namespace

std::string SurfaceSet::Read(const u32* regs, bool all_colors, const std::vector<u32>& positions, bool want_depth) {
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
        width = std::min(width, z.width);
        height = std::min(height, z.height);
    }
    if (colors.empty() && !has_depth) return "no render targets";
    return {};
}


// ---- the cache -------------------------------------------------------------------------------

SurfaceCache::~SurfaceCache() {
    std::string why;
    dev_.Flush(why); // nothing recorded may still use the images
    for (auto& [key, s] : surfaces_) DestroySurface(*s);
    for (auto& [key, fb] : framebuffers_) dev_.fn().vkDestroyFramebuffer(dev_.device(), fb, nullptr);
}

SurfaceCache::Stats SurfaceCache::stats() const {
    Stats s = stats_;
    s.surfaces = surfaces_.size();
    s.image_bytes = image_bytes_;
    return s;
}

std::string SurfaceCache::Create(CachedSurface& s) {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = s.format;
    ii.extent = {s.width, s.height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = (s.is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &s.image); r) return std::string("vkCreateImage failed: ") + ResultName(r);
    VkMemoryRequirements req;
    f.vkGetImageMemoryRequirements(device, s.image, &req);
    u32 type = dev_.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == ~0u) type = dev_.MemoryType(req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (VkResult r = f.vkAllocateMemory(device, &ai, nullptr, &s.memory); r) return std::string("vkAllocateMemory failed: ") + ResultName(r);
    s.image_size = req.size;
    image_bytes_ += req.size;
    if (VkResult r = f.vkBindImageMemory(device, s.image, s.memory, 0); r) return std::string("vkBindImageMemory failed: ") + ResultName(r);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = s.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = s.format;
    vi.subresourceRange = {s.aspect, 0, 1, 0, 1};
    if (VkResult r = f.vkCreateImageView(device, &vi, nullptr, &s.view); r) return std::string("vkCreateImageView failed: ") + ResultName(r);
    return {};
}

void SurfaceCache::DestroySurface(CachedSurface& s) {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    for (auto it = framebuffers_.begin(); it != framebuffers_.end();) { // framebuffers over its view
        if (s.view && std::find(it->first.begin() + 1, it->first.end() - 2, reinterpret_cast<u64>(s.view)) != it->first.end() - 2) {
            dev_.Defer([&f, device, fb = it->second] { f.vkDestroyFramebuffer(device, fb, nullptr); }); // after the batch
            it = framebuffers_.erase(it);
        } else {
            ++it;
        }
    }
    dev_.Defer([&f, device, view = s.view, image = s.image, memory = s.memory] { // after the batch that uses it
        if (view) f.vkDestroyImageView(device, view, nullptr);
        if (image) f.vkDestroyImage(device, image, nullptr);
        if (memory) f.vkFreeMemory(device, memory, nullptr);
    });
    image_bytes_ -= s.image_size;
    if (s.dirty) --dirty_count_;
    s.view = VK_NULL_HANDLE;
    s.image = VK_NULL_HANDLE;
    s.memory = VK_NULL_HANDLE;
    s.image_size = 0;
    s.dirty = false;
}

std::string SurfaceCache::Get(u64 as_id, const ColorSurface& c, CachedSurface*& out) {
    const std::vector<u64> key{as_id, c.address, 0, c.nv_format, c.width, c.height, c.pitch, c.pitch_bytes, c.bl.block_height_log2, c.bl.block_depth_log2, u64(c.format)};
    auto& slot = surfaces_[key];
    if (slot && slot->image) {
        ++stats_.reused;
        slot->last_use = serial_;
        out = slot.get();
        return {};
    }
    slot = std::make_unique<CachedSurface>();
    CachedSurface& s = *slot;
    s.color = c;
    s.as_id = as_id;
    s.address = c.address;
    s.bytes = c.GuestBytes();
    s.format = c.format;
    s.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    s.width = c.width;
    s.height = c.height;
    s.last_use = serial_;
    if (std::string e = Create(s); !e.empty()) { DestroySurface(s); surfaces_.erase(key); return e; }
    ++stats_.created;
    out = &s;
    return {};
}

std::string SurfaceCache::Get(u64 as_id, const DepthSurface& z, CachedSurface*& out) {
    const std::vector<u64> key{as_id, z.address, 1, z.nv_format, z.width, z.height, 0, 0, z.bl.block_height_log2, z.bl.block_depth_log2, u64(z.format)};
    auto& slot = surfaces_[key];
    if (slot && slot->image) {
        ++stats_.reused;
        slot->last_use = serial_;
        out = slot.get();
        return {};
    }
    slot = std::make_unique<CachedSurface>();
    CachedSurface& s = *slot;
    s.is_depth = true;
    s.depth = z;
    s.as_id = as_id;
    s.address = z.address;
    s.bytes = z.GuestBytes();
    s.format = z.format;
    s.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(z.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    s.width = z.width;
    s.height = z.height;
    s.last_use = serial_;
    if (std::string e = Create(s); !e.empty()) { DestroySurface(s); surfaces_.erase(key); return e; }
    ++stats_.created;
    out = &s;
    return {};
}

std::string SurfaceCache::Framebuffer(VkRenderPass pass, const std::vector<CachedSurface*>& list, u32 w, u32 h, VkFramebuffer& out) {
    std::vector<u64> key{reinterpret_cast<u64>(pass)};
    std::vector<VkImageView> views;
    for (const CachedSurface* s : list) {
        key.push_back(reinterpret_cast<u64>(s->view));
        views.push_back(s->view);
    }
    key.push_back(w);
    key.push_back(h);
    if (auto it = framebuffers_.find(key); it != framebuffers_.end()) { out = it->second; return {}; }
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass;
    fi.attachmentCount = static_cast<u32>(views.size());
    fi.pAttachments = views.data();
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    if (VkResult r = dev_.fn().vkCreateFramebuffer(dev_.device(), &fi, nullptr, &out); r) return std::string("vkCreateFramebuffer failed: ") + ResultName(r);
    framebuffers_.emplace(key, out);
    return {};
}

std::string SurfaceCache::Flush(AddressSpace& as, u64 lo, u64 hi) {
    if (!dirty_count_ || flushing_) return {};
    std::vector<CachedSurface*> list;
    VkDeviceSize bytes = 0;
    for (auto& [key, s] : surfaces_)
        if (s->dirty && s->as_id == as.id() && s->address < hi && lo < s->address + s->bytes) {
            s->staging_offset = bytes;
            bytes += PackedBytes(*s);
            list.push_back(s.get());
        }
    if (list.empty()) return {};
    struct Guard {
        bool& b;
        explicit Guard(bool& x) : b(x) { b = true; }
        ~Guard() { b = false; }
    } guard(flushing_); // the write-back's own guest writes start no flushes
    Device::Buffer staging;
    std::string why;
    if (!dev_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, staging, why)) return "surface write-back: " + why;
    const Functions& f = dev_.fn();
    const bool ok = dev_.Submit([&](VkCommandBuffer cmd) {
        for (CachedSurface* s : list) {
            const VkImageLayout at = AttachmentLayout(*s);
            Barrier(f, cmd, s->image, s->aspect, at, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, AttachmentAccess(*s), VK_ACCESS_TRANSFER_READ_BIT,
                    AttachmentStages(*s), VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy c[2];
            const u32 n = Regions(*s, s->staging_offset, c);
            f.vkCmdCopyImageToBuffer(cmd, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, n, c);
            Barrier(f, cmd, s->image, s->aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, at, VK_ACCESS_TRANSFER_READ_BIT, AttachmentAccess(*s),
                    VK_PIPELINE_STAGE_TRANSFER_BIT, AttachmentStages(*s));
        }
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }, why);
    if (!ok) { dev_.DestroyBuffer(staging); return "surface write-back: " + why; }
    for (CachedSurface* s : list) {
        Unpack(*s, static_cast<const u8*>(staging.map) + s->staging_offset); // into the shadow: padding and unused bits kept
        if (!as.Write(s->address, s->shadow.data(), s->shadow.size())) {
            dev_.DestroyBuffer(staging);
            return "a render target at 0x" + Hex(static_cast<u32>(s->address >> 32)) + "_" + Hex(static_cast<u32>(s->address)) + " could not be written back";
        }
        s->dirty = false;
        --dirty_count_;
        ++stats_.write_backs;
    }
    ++stats_.flushes;
    dev_.DestroyBuffer(staging);
    return {};
}

void SurfaceCache::Forget(u64 as_id) {
    for (auto it = surfaces_.begin(); it != surfaces_.end();) {
        if (it->second->as_id != as_id) { ++it; continue; }
        DestroySurface(*it->second);
        it = surfaces_.erase(it);
    }
}

void SurfaceCache::Trim() {
    while (image_bytes_ > kBudget) {
        auto victim = surfaces_.end();
        for (auto it = surfaces_.begin(); it != surfaces_.end(); ++it)
            if (!it->second->dirty && it->second->last_use < serial_ && (victim == surfaces_.end() || it->second->last_use < victim->second->last_use)) victim = it;
        if (victim == surfaces_.end()) return; // only dirty or in-use surfaces left
        DestroySurface(*victim->second);
        surfaces_.erase(victim);
        ++stats_.evictions;
    }
}

// ---- one operation's targets ------------------------------------------------------------------

std::string SurfaceSet::Acquire(AddressSpace& as, u64 as_id, VkRenderPass render_pass) {
    cache_.BeginOperation();
    color_surfaces_.clear();
    for (const ColorSurface& c : colors) {
        CachedSurface* s = nullptr;
        if (std::string e = cache_.Get(as_id, c, s); !e.empty()) return e;
        color_surfaces_.push_back(s);
    }
    depth_surface_ = nullptr;
    if (has_depth)
        if (std::string e = cache_.Get(as_id, depth, depth_surface_); !e.empty()) return e;
    std::vector<CachedSurface*> all = color_surfaces_;
    if (depth_surface_) all.push_back(depth_surface_);
    // clean surfaces: compare with guest memory (reading it writes back any other dirty surface over it)
    VkDeviceSize bytes = 0;
    std::vector<u8> now;
    for (CachedSurface* s : all) {
        s->upload = false;
        if (s->dirty) continue; // the image is the newest copy
        now.resize(s->bytes);
        if (!as.Read(s->address, now.data(), now.size()))
            return s->is_depth ? std::string("the depth target is in unmapped GPU memory") : "colour target " + std::to_string(s->color.index) + " is in unmapped GPU memory";
        const bool changed = !s->known || now != s->shadow;
        cache_.CountCompare(changed);
        if (!changed) continue;
        s->shadow.swap(now);
        s->known = true;
        s->upload = true;
        s->staging_offset = bytes;
        bytes += PackedBytes(*s);
    }
    if (bytes) {
        std::string why;
        if (!dev_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, staging_, why)) return why;
        for (CachedSurface* s : all)
            if (s->upload) Pack(*s, static_cast<u8*>(staging_.map) + s->staging_offset);
        uploaded_bytes = bytes;
    }
    return cache_.Framebuffer(render_pass, all, width, height, framebuffer);
}

void SurfaceSet::RecordUpload(VkCommandBuffer cmd) {
    const Functions& f = dev_.fn();
    std::vector<CachedSurface*> all = color_surfaces_;
    if (depth_surface_) all.push_back(depth_surface_);
    for (CachedSurface* s : all) {
        const VkImageLayout at = AttachmentLayout(*s);
        if (s->upload) {
            Barrier(f, cmd, s->image, s->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy c[2];
            const u32 n = Regions(*s, s->staging_offset, c);
            f.vkCmdCopyBufferToImage(cmd, staging_.buffer, s->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, c);
            Barrier(f, cmd, s->image, s->aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, at, VK_ACCESS_TRANSFER_WRITE_BIT, AttachmentAccess(*s),
                    VK_PIPELINE_STAGE_TRANSFER_BIT, AttachmentStages(*s));
        } else { // kept from an earlier operation: its writes before this one's reads and writes
            Barrier(f, cmd, s->image, s->aspect, at, at, AttachmentAccess(*s), AttachmentAccess(*s), AttachmentStages(*s), AttachmentStages(*s));
        }
        s->layout = at;
    }
}

void SurfaceSet::Written() {
    for (CachedSurface* s : color_surfaces_) cache_.MarkDirty(s);
    if (depth_surface_) cache_.MarkDirty(depth_surface_);
}

void SurfaceSet::Destroy() { dev_.DestroyBuffer(staging_); }

} // namespace nexus::gpu::vk
