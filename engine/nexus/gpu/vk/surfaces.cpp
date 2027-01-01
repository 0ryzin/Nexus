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
#include <chrono>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "gpu/formats.h"
#include "gpu/gpu.h"
#include "gpu/vk/formats.h"
#include "gpu/vk/tiler.h"

namespace nexus::gpu::vk {

namespace {

std::string Hex(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", v);
    return b;
}

std::string At(u64 address) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(address));
    return b;
}
bool CanUse(const Device& dev, VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties fp{};
    fp = dev.FormatProperties(f);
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
    b.subresourceRange = {aspect, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    f.vkCmdPipelineBarrier(cmd, s0, s1, 0, 0, nullptr, 0, nullptr, 1, &b);
}
void GlobalBarrier(const Functions& f, VkCommandBuffer cmd, VkPipelineStageFlags s0, VkAccessFlags src, VkPipelineStageFlags s1, VkAccessFlags dst) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    f.vkCmdPipelineBarrier(cmd, s0, s1, 0, 1, &b, 0, nullptr, 0, nullptr);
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
    const u64 px = u64{s.width} * s.height * s.layers.count;
    if (!s.is_depth) return (px * s.color.bpp + 15) & ~u64{15};
    VkDeviceSize n = (px * DepthAspectBytes(s.format) + 15) & ~u64{15};
    if (HasStencil(s.format)) n += (px + 15) & ~u64{15};
    return n;
}
VkDeviceSize StencilOffset(const CachedSurface& s) { return (u64{s.width} * s.height * s.layers.count * DepthAspectBytes(s.format) + 15) & ~u64{15}; }

// Guest layout <-> tightly packed rows. A block-linear row is contiguous in runs of 16 bytes inside
// a GOB (gpu/block_linear.h), so it is copied a run at a time.
template <bool kToGuest>
void CopyColor(const ColorSurface& t, u8* guest, u8* packed, u32 z) {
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
            u8* g = guest + t.bl.Offset(x, y, z);
            const u32 n = std::min(16u, row - x);
            if (kToGuest) std::memcpy(g, p + x, n);
            else std::memcpy(p + x, g, n);
        }
    }
}
// The guest address of depth pixel (x, y): per 16-byte run as for colour.
template <typename F>
void ForEachDepthPixel(const DepthSurface& z, u32 slice, F&& f) {
    for (u32 y = 0; y < z.height; ++y)
        for (u32 x = 0; x < z.width;) {
            const u32 xb = x * z.bpp;
            const u64 run = z.bl.Offset(xb, y, slice);
            const u32 end = std::min(z.width, (xb / 16 + 1) * 16 / z.bpp);
            for (; x < end; ++x) f(x, y, run + (x * z.bpp - xb));
        }
}
void PackDepth(const DepthSurface& z, const u8* guest, u8* zo, u8* so, u32 slice) {
    ForEachDepthPixel(z, slice, [&](u32 x, u32 y, u64 off) {
        const u8* p = guest + off;
        const u64 i = u64{y} * z.width + x;
        if (z.layout == DepthLayout::Z16) { std::memcpy(zo + i * 2, p, 2); return; }
        if (z.layout == DepthLayout::S8) { std::memset(zo + i * 4, 0, 4); so[i] = *p; return; }
        u32 w;
        std::memcpy(&w, p, 4);
        if (z.layout == DepthLayout::ZF32) { std::memcpy(zo + i * 4, &w, 4); return; }
        if (z.layout == DepthLayout::ZF32X24S8) { std::memcpy(zo + i * 4, &w, 4); so[i] = p[4]; return; }
        const u32 d24 = z.layout == DepthLayout::Z24S8 ? w >> 8 : w & 0xFFFFFF;
        const u8 s8 = z.layout == DepthLayout::Z24S8 ? u8(w) : u8(w >> 24);
        if (z.z24_as_float) { const float fz = d24 / 16777215.0f; std::memcpy(zo + i * 4, &fz, 4); }
        else std::memcpy(zo + i * 4, &d24, 4);
        if (z.stencil) so[i] = s8;
    });
}
void UnpackDepth(const DepthSurface& z, u8* guest, const u8* zi, const u8* si, u32 slice) {
    ForEachDepthPixel(z, slice, [&](u32 x, u32 y, u64 off) {
        u8* p = guest + off;
        const u64 i = u64{y} * z.width + x;
        if (z.layout == DepthLayout::Z16) { std::memcpy(p, zi + i * 2, 2); return; }
        if (z.layout == DepthLayout::S8) { *p = si[i]; return; }
        if (z.layout == DepthLayout::ZF32) { std::memcpy(p, zi + i * 4, 4); return; }
        if (z.layout == DepthLayout::ZF32X24S8) { std::memcpy(p, zi + i * 4, 4); p[4] = si[i]; return; }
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
// Every layer: its place in the shadow and its slice there; the packed layers follow one another
// (all the depth ones, then all the stencil ones).
void Pack(const CachedSurface& s, u8* out) {
    const u64 px = u64{s.width} * s.height;
    for (u32 l = 0; l < s.layers.count; ++l) {
        u8* const guest = const_cast<u8*>(s.shadow.data()) + (s.layers.volume ? 0 : l * s.chunk_bytes);
        const u32 slice = s.layers.volume ? s.layers.first_slice + l : 0;
        if (!s.is_depth) CopyColor<false>(s.color, guest, out + l * px * s.color.bpp, slice);
        else PackDepth(s.depth, guest, out + l * px * DepthAspectBytes(s.format), out + StencilOffset(s) + l * px, slice);
    }
}
void Unpack(CachedSurface& s, const u8* in) {
    const u64 px = u64{s.width} * s.height;
    for (u32 l = 0; l < s.layers.count; ++l) {
        u8* const guest = s.shadow.data() + (s.layers.volume ? 0 : l * s.chunk_bytes);
        const u32 slice = s.layers.volume ? s.layers.first_slice + l : 0;
        if (!s.is_depth) CopyColor<true>(s.color, guest, const_cast<u8*>(in) + l * px * s.color.bpp, slice);
        else UnpackDepth(s.depth, guest, in + l * px * DepthAspectBytes(s.format), in + StencilOffset(s) + l * px, slice);
    }
}
// The guest ranges to or from the shadow, one after another.
bool ReadGuest(AddressSpace& as, const CachedSurface& s, std::vector<u8>& out) {
    out.resize(s.chunk_bytes * s.layers.chunks());
    bool all = true; // (what is not there is zeros)
    for (u32 k = 0; k < s.layers.chunks(); ++k)
        all &= as.ReadZeros(s.address + k * s.layers.stride, out.data() + k * s.chunk_bytes, s.chunk_bytes);
    return all;
}
bool WriteGuest(AddressSpace& as, const CachedSurface& s) {
    for (u32 k = 0; k < s.layers.chunks(); ++k)
        if (const u64 to = s.address + k * s.layers.stride; !as.Write(to, s.shadow.data() + k * s.chunk_bytes, s.chunk_bytes))
            for (u64 at = 0, n; at < s.chunk_bytes; at += n) as.Write(to + at, s.shadow.data() + k * s.chunk_bytes + at, n = std::min<u64>(4096 - ((to + at) & 4095), s.chunk_bytes - at)); // (as far as it is there)
    return true;
}
// SET_COLOR_TARGET_THIRD_DIMENSION / ARRAY_PITCH / LAYER and the depth target's: `layers` as an array
// `pitch` words apart or as slices, from layer `first` on (deko3d: the array pitch is in words).
std::string ReadLayers(const char* what, u32 count, bool volume, u32 pitch, u32 first, u32 max, u64& address, BlockLinear& bl, SurfaceLayers& out) {
    out.count = std::max(count, 1u);
    out.volume = volume;
    if (first >= out.count && first) out.count = 1; // LAYER OFFSET is taken to start past the array: one layer
    else out.count -= first;
    if (out.count > max) return std::string(what) + " with " + std::to_string(out.count) + " layers (the Vulkan device allows " + std::to_string(max) + ")";
    if (volume) {
        out.first_slice = first;
        bl.depth = first + out.count;
        return {};
    }
    out.stride = out.count > 1 ? u64{pitch} * 4 : 0;
    address += u64{first} * pitch * 4;
    if (out.count > 1 && out.stride < bl.size()) return std::string(what) + " whose layers overlap (array pitch " + Hex(pitch) + ")";
    return {};
}
// Buffer <-> image copies of a surface: colour, or depth (and stencil).
u32 Regions(const CachedSurface& s, VkDeviceSize offset, VkBufferImageCopy (&c)[2]) {
    c[0] = VkBufferImageCopy{};
    c[0].bufferOffset = offset;
    c[0].imageSubresource = {s.is_depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, s.layers.count};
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
    if (!SampleCellOf(reg(0x15D0) & 0xF, cell)) return "SET_ANTI_ALIAS mode " + Hex(reg(0x15D0)) + " (16 samples and coverage modes)";
    if (count > 8) return "SET_CT_SELECT target count " + std::to_string(count);
    std::vector<u32> pos = positions;
    if (all_colors && pos.empty())
        for (u32 k = 0; k < count; ++k) pos.push_back(k);
    locations = static_cast<u32>(pos.size());
    width = ~0u;
    height = ~0u;
    layers = ~0u;
    for (u32 at = 0; at < pos.size(); ++at) {
        const u32 k = pos[at];
        if (k >= count) return "colour target position " + std::to_string(k) + " past SET_CT_SELECT's count " + std::to_string(count);
        ColorSurface t;
        t.location = at;
        t.index = (ct >> (4 + 3 * k)) & 7;
        const u32 base = 0x0800 + t.index * 64;
        t.address = (u64{reg(base) & 0xFF} << 32) | reg(base + 4);
        const u32 w = reg(base + 8) & 0x0FFFFFFF, h = reg(base + 0xC) & 0x1FFFF;
        t.nv_format = reg(base + 0x10) & 0xFF;
        if (!t.nv_format) continue; // SET_COLOR_TARGET_FORMAT V_DISABLED: what is written there goes nowhere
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
            if (std::string e = ReadLayers("a colour target", reg(base + 0x18) & 0x0FFFFFFF, (mem >> 16) & 1, reg(base + 0x1C), reg(base + 0x20) & 0xFFFF,
                                           dev_.caps().limits.framebuffer_layers, t.address, t.bl, t.layers); !e.empty()) return e;
        }
        t.height = h;
        if (t.width == 0 || t.height == 0 || t.width > 16384 || t.height > 16384)
            return "colour target size " + std::to_string(t.width) + "x" + std::to_string(t.height);
        width = std::min(width, t.width >> cell.x_log2);
        height = std::min(height, t.height >> cell.y_log2);
        if (!width || !height) return "colour target smaller than one multisampled pixel";
        layers = std::min(layers, t.layers.count);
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
        case 0x19: z.layout = DepthLayout::ZF32X24S8; z.format = VK_FORMAT_D32_SFLOAT_S8_UINT; z.bpp = 8; z.stencil = true; break;
        case 0x17: // (a stencil-only image is optional in Vulkan, and shaders could not move its samples as they do the others')
            z.layout = DepthLayout::S8; z.bpp = 1; z.stencil = true;
            z.format = cell.samples() == 1 && CanUse(dev_, VK_FORMAT_D24_UNORM_S8_UINT, kDepthFeatures) ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
            break;
        case 0x16: case 0x14:
            z.layout = z.nv_format == 0x16 ? DepthLayout::S8Z24 : DepthLayout::Z24S8;
            z.bpp = 4;
            z.stencil = true;
            // (multisampled 24-bit depth is kept as floats: the samples are moved by shaders, whose way
            // through a D24 image is not exact; k / (2^24 - 1) as a 32-bit float is)
            if (cell.samples() == 1 && dev_.caps().rounds_depth24 && CanUse(dev_, VK_FORMAT_D24_UNORM_S8_UINT, kDepthFeatures)) z.format = VK_FORMAT_D24_UNORM_S8_UINT;
            else { z.format = VK_FORMAT_D32_SFLOAT_S8_UINT; z.z24_as_float = true; }
            break;
        case 0x15:
            z.layout = DepthLayout::X8Z24;
            z.bpp = 4;
            if (cell.samples() == 1 && dev_.caps().rounds_depth24 && CanUse(dev_, VK_FORMAT_X8_D24_UNORM_PACK32, kDepthFeatures)) z.format = VK_FORMAT_X8_D24_UNORM_PACK32;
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
        width = std::min(width, z.width >> cell.x_log2);
        height = std::min(height, z.height >> cell.y_log2);
        if (!width || !height) return "depth target smaller than one multisampled pixel";
        // SET_ZT_SIZE_C CONTROL ARRAY_SIZE_IS_ONE; SET_ZT_ARRAY_PITCH; SET_ZT_LAYER
        const u32 zc = reg(0x1230);
        if (std::string e = ReadLayers("a depth target", (zc >> 16) & 1 ? 1 : zc & 0xFFFF, false, reg(0x0FF0), reg(0x179C) & 0xFFFF, dev_.caps().limits.framebuffer_layers,
                                       z.address, z.bl, z.layers); !e.empty()) return e;
        layers = std::min(layers, z.layers.count);
    }
    if (colors.empty() && !has_depth) { // no targets: the programs run for the window (what they store, what is counted)
        const u32 h = reg(0x0FF4), v = reg(0x0FF8), most = std::min(dev_.caps().limits.framebuffer_width, dev_.caps().limits.framebuffer_height);
        width = std::clamp((h & 0xFFFF) + (h >> 16), 1u, most);
        height = std::clamp((v & 0xFFFF) + (v >> 16), 1u, most);
        layers = 1;
    }
    SelectLayers(0, layers);
    return {};
}


VkImageLayout SurfaceLayout(const CachedSurface& s) { return AttachmentLayout(s); }
VkAccessFlags SurfaceAccess(const CachedSurface& s) { return AttachmentAccess(s); }
VkPipelineStageFlags SurfaceStages(const CachedSurface& s) { return AttachmentStages(s); }

// ---- the cache -------------------------------------------------------------------------------

SurfaceCache::~SurfaceCache() {
    std::string why;
    dev_.Flush(why); // nothing recorded may still use the images
    if (readback_.buffer) dev_.DestroyBuffer(readback_);
    for (auto& [key, s] : surfaces_) DestroySurface(*s);
    for (auto& s : mirrors_) pool_.Give(s->mirror);
    dev_.Flush(why); // (what was put off until the work is done, before the pool goes)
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
    const bool ms = s.cell.samples() > 1;
    const VkFormat copy = CopyFormat(s.format);
    const VkImageUsageFlags attach = s.is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    auto image = [&](u32 w, u32 h, u32 samples, VkImageUsageFlags usage, VkImage& out, ImageMemory& memory) -> std::string {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = s.format;
        ii.extent = {w, h, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = s.layers.count;
        ii.samples = static_cast<VkSampleCountFlagBits>(samples);
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = attach | usage;
        if (copy != s.format) ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (samples > 1 && s.is_depth && dev_.caps().sample_locations) ii.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (ms) { // sample counts and sampling are optional per format; single-sample targets were checked in Read
            VkImageFormatProperties ip{};
            const VkResult r = f.vkGetPhysicalDeviceImageFormatProperties(dev_.physical(), ii.format, ii.imageType, ii.tiling, ii.usage, ii.flags, &ip);
            if (r || !(ip.sampleCounts & samples) || ip.maxArrayLayers < s.layers.count) return "the Vulkan device has no " + std::to_string(samples) + "-sample render targets of this format and layer count (VkFormat " + std::to_string(s.format) + ")";
        }
        if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &out); r) return std::string("vkCreateImage failed: ") + ResultName(r);
        if (VkResult r = dev_.BindImage(out, memory); r) return std::string("memory for a render target: ") + ResultName(r);
        s.image_size += memory.size;
        image_bytes_ += memory.size;
        return {};
    };
    if (!ms) {
        if (std::string e = image(s.width, s.height, 1, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, s.image, s.memory); !e.empty()) return e;
        return {};
    }
    if (s.is_depth) s.kind = HasStencil(s.format) ? SampleKind::DepthStencil : SampleKind::Depth;
    else if (s.color.integer) s.kind = ColorFormat(s.color.nv_format).kind == NumKind::Sint ? SampleKind::Sint : SampleKind::Uint;
    else s.kind = SampleKind::Float;
    if (std::string e = image(s.width >> s.cell.x_log2, s.height >> s.cell.y_log2, s.cell.samples(), VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, s.image, s.memory); !e.empty()) return e;
    if (std::string e = image(s.width, s.height, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, s.flat, s.flat_memory); !e.empty()) return e;
    for (auto [of, sides] : {std::pair{s.image, &s.ms_side}, std::pair{s.flat, &s.flat_side}}) {
        sides->resize(s.layers.count);
        for (u32 l = 0; l < s.layers.count; ++l) {
            SampleCopier::Side& side = (*sides)[l];
            if (std::string e = MakeView(of, copy, s.aspect, l, 1, side.attachment); !e.empty()) return e;
            if (std::string e = MakeView(of, copy, s.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, l, 1, side.sampled); !e.empty()) return e;
            if (s.kind == SampleKind::DepthStencil)
                if (std::string e = MakeView(of, copy, VK_IMAGE_ASPECT_STENCIL_BIT, l, 1, side.stencil); !e.empty()) return e;
        }
    }
    for (bool to_ms : {true, false})
        if (std::string e = copier_.Prepare(copy, s.kind, s.cell, to_ms); !e.empty()) return e;
    return {};
}

std::string SurfaceCache::MakeView(VkImage image, VkFormat format, VkImageAspectFlags aspect, u32 first, u32 count, VkImageView& out) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = count > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {aspect, 0, 1, first, count};
    if (VkResult r = dev_.fn().vkCreateImageView(dev_.device(), &vi, nullptr, &out); r) return std::string("vkCreateImageView failed: ") + ResultName(r);
    return {};
}

void SurfaceCache::DestroySurface(CachedSurface& s) {
    ++left_;
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    for (auto it = framebuffers_.begin(); it != framebuffers_.end();) { // framebuffers over its view
        bool over = false;
        for (auto [range, view] : s.views) over |= std::find(it->first.begin() + 1, it->first.end() - 3, reinterpret_cast<u64>(view)) != it->first.end() - 3;
        if (over) {
            dev_.Defer([&f, device, fb = it->second] { f.vkDestroyFramebuffer(device, fb, nullptr); }); // after the batch
            it = framebuffers_.erase(it);
        } else {
            ++it;
        }
    }
    std::vector<VkImageView> views;
    for (auto [range, view] : s.views) views.push_back(view);
    for (auto* sides : {&s.ms_side, &s.flat_side})
        for (const SampleCopier::Side& x : *sides) views.insert(views.end(), {x.attachment, x.sampled, x.stencil});
    dev_.Defer([&f, &dev = dev_, device, views, image = s.image, memory = s.memory, flat = s.flat, flat_memory = s.flat_memory] { // after the batch that uses it
        for (VkImageView v : views) if (v) f.vkDestroyImageView(device, v, nullptr);
        for (VkImage i : {image, flat}) if (i) f.vkDestroyImage(device, i, nullptr);
        for (const ImageMemory& m : {memory, flat_memory}) dev.FreeImage(m);
    });
    s.flat = VK_NULL_HANDLE;
    s.flat_memory = {};
    s.ms_side.clear();
    s.flat_side.clear();
    image_bytes_ -= s.image_size;
    Clean(&s);
    s.views.clear();
    s.image = VK_NULL_HANDLE;
    s.memory = {};
    s.image_size = 0;
}

std::string SurfaceCache::Get(std::vector<u64> key, CachedSurface&& fresh, CachedSurface*& out) {
    const SurfaceLayers& l = fresh.layers;
    for (u64 v : {u64{l.count}, l.stride, u64{l.volume}, u64{l.first_slice}}) key.push_back(v);
    auto& slot = surfaces_[key];
    if (slot && slot->image) {
        ++stats_.reused;
        slot->last_use = serial_;
        if (!slot->dirty) slot->Locate(*slot->as); // (its mapping can have changed)
        out = slot.get();
        return {};
    }
    slot = std::make_unique<CachedSurface>(std::move(fresh));
    CachedSurface& s = *slot;
    s.bytes = (s.layers.chunks() - 1) * s.layers.stride + s.chunk_bytes;
    s.id = ++next_id_;
    s.last_use = serial_;
    if (std::string e = Create(s); !e.empty()) { DestroySurface(s); surfaces_.erase(key); return e; }
    s.Locate(*s.as);
    ++stats_.created;
    out = &s;
    return {};
}

std::string SurfaceCache::Get(AddressSpace& as, const ColorSurface& c, SampleCell cell, CachedSurface*& out) {
    CachedSurface s;
    s.color = c;
    s.as_id = as.id();
    s.as = &as;
    s.address = c.address;
    s.layers = c.layers;
    s.chunk_bytes = c.ChunkBytes();
    s.format = c.format;
    s.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    s.width = c.width;
    s.height = c.height;
    s.cell = cell;
    return Get({as.id(), c.address, 0, c.nv_format, c.width, c.height, c.pitch, c.pitch_bytes, c.bl.block_height_log2, c.bl.block_depth_log2, u64(c.format), cell.x_log2, cell.y_log2},
               std::move(s), out);
}

std::string SurfaceCache::Get(AddressSpace& as, const DepthSurface& z, SampleCell cell, CachedSurface*& out) {
    CachedSurface s;
    s.is_depth = true;
    s.depth = z;
    s.as_id = as.id();
    s.as = &as;
    s.address = z.address;
    s.layers = z.layers;
    s.chunk_bytes = z.ChunkBytes();
    s.format = z.format;
    s.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(z.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    s.width = z.width;
    s.height = z.height;
    s.cell = cell;
    return Get({as.id(), z.address, 1, z.nv_format, z.width, z.height, 0, 0, z.bl.block_height_log2, z.bl.block_depth_log2, u64(z.format), cell.x_log2, cell.y_log2},
               std::move(s), out);
}

bool SurfaceCache::SliceOf(const AddressSpace& as, ColorSurface& c, u32& slice) {
    if (c.pitch || c.layers.volume || c.layers.count != 1 || !c.bl.block_depth_log2 || c.bl.depth != 1) return false;
    const u64 step = u64{kGobBytes} << c.bl.block_height_log2, all = c.bl.block_slices();
    const u64 kind = u64{c.nv_format} << 16 | c.bl.block_height_log2 << 8 | c.bl.block_depth_log2, size = u64{c.width} << 32 | c.height;
    Volume* v = nullptr;
    for (Volume& x : volumes_) {
        if (x.as != as.id() || x.kind != kind || x.size != size) continue;
        const u64 apart = c.address > x.address ? c.address - x.address : x.address - c.address;
        if (apart % step || apart / step >= all) continue;
        if (c.address < x.address) x.address = c.address; // (it was not the first slice that was drawn first)
        v = &x;
        break;
    }
    if (!v) {
        if (volumes_.size() < 64) v = &volumes_.emplace_back();
        else v = &*std::min_element(volumes_.begin(), volumes_.end(), [](const Volume& a, const Volume& b) { return a.used < b.used; });
        *v = {as.id(), c.address, kind, size, 0};
    }
    v->used = serial_;
    slice = static_cast<u32>((c.address - v->address) / step);
    c.address = v->address;
    c.layers = {static_cast<u32>(all), 0, true, 0};
    c.bl.depth = static_cast<u32>(all);
    return true;
}

std::string SurfaceCache::Framebuffer(VkRenderPass pass, const std::vector<CachedSurface*>& list, u32 w, u32 h, u32 first, u32 count, VkFramebuffer& out) {
    std::vector<u64> key{reinterpret_cast<u64>(pass)};
    std::vector<VkImageView> views;
    for (CachedSurface* s : list) {
        VkImageView& v = s->views[{first, count}];
        if (!v)
            if (std::string e = MakeView(s->image, s->format, s->aspect, first, count, v); !e.empty()) return e;
        key.push_back(reinterpret_cast<u64>(v));
        views.push_back(v);
    }
    key.push_back(w);
    key.push_back(h);
    key.push_back(count);
    if (auto it = framebuffers_.find(key); it != framebuffers_.end()) { out = it->second; return {}; }
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass;
    fi.attachmentCount = static_cast<u32>(views.size());
    fi.pAttachments = views.data();
    fi.width = w;
    fi.height = h;
    fi.layers = count;
    if (VkResult r = dev_.fn().vkCreateFramebuffer(dev_.device(), &fi, nullptr, &out); r) return std::string("vkCreateFramebuffer failed: ") + ResultName(r);
    framebuffers_.emplace(key, out);
    return {};
}

std::vector<AddressSpace::Place> FewPlaces(const AddressSpace& in, u64 address, u64 size) {
    std::vector<AddressSpace::Place> pieces = in.Places(address, size);
    if (pieces.size() <= kPieces) return pieces;
    // the widest gaps stay
    std::sort(pieces.begin(), pieces.end(), [](const auto& a, const auto& b) { return std::tie(a.memory, a.lo) < std::tie(b.memory, b.lo); });
    std::vector<u64> gaps;
    const auto gap = [&](size_t k) { return pieces[k].memory != pieces[k - 1].memory ? ~u64{0} : pieces[k].lo > pieces[k - 1].hi ? pieces[k].lo - pieces[k - 1].hi : 0; };
    for (size_t k = 1; k < pieces.size(); ++k) gaps.push_back(gap(k));
    std::nth_element(gaps.begin(), gaps.begin() + (kPieces - 1), gaps.end(), std::greater<u64>());
    const u64 least = gaps[kPieces - 1];
    std::vector<AddressSpace::Place> out{pieces[0]};
    for (size_t k = 1; k < pieces.size(); ++k) {
        if (gap(k) > least || pieces[k].memory != out.back().memory) out.push_back(pieces[k]);
        else out.back().hi = std::max(out.back().hi, pieces[k].hi);
    }
    return out;
}
void CachedSurface::Locate(const AddressSpace& in) {
    if (placed_at == in.generation()) return;
    placed_at = in.generation();
    place = in.Resolve(address, bytes);
    pieces = place ? std::vector<AddressSpace::Place>{} : FewPlaces(in, address, bytes);
}
void SurfaceCache::MarkDirty(CachedSurface* s) {
    ++s->writes;
    s->written_at = ++written_;
    if (s->dirty) return;
    s->dirty = true;
    if (on_dirty) on_dirty();
    dirty_.push_back(s);
    dirty_spans_.push_back({s->address, s->address + s->bytes, s->as_id, s});
    ++became_dirty_;
    dirty_places_.push_back({s->place, s});
    dirty_at_.Add(s->address, s->address + s->bytes);
    if (!s->place && s->pieces.empty()) ++placeless_; else s->AnyPlace([&](const AddressSpace::Place& p) { dirty_in_.Add(p.lo, p.hi); return false; });
    for (u32 k = 0; k < s->layers.chunks(); ++k)
        if (!s->as->Hold(s->address + k * s->layers.stride, s->chunk_bytes, *this, s->held)) { s->held.clear(); return; } // written back at the next synchronisation point
    ++stats_.holds;
}

bool SurfaceCache::Untouched(const AddressSpace::Place& p, u64 gpu_addr, const u8* host, u64 size) const {
    if (MaybeDirty(p) || (!dirty_.empty() && dirty_at_.Maybe(gpu_addr, gpu_addr + size))) return false;
    for (const Leaving& h : leaving_) for (const HeldRange& r : *h.held) if (r.host < host + size && host < r.host + r.size) return false;
    return true;
}
void SurfaceCache::Clean(CachedSurface* s) {
    s->held.clear();
    if (!s->dirty) return;
    s->dirty = false;
    ++left_;
    std::erase(dirty_, s);
    std::erase_if(dirty_spans_, [s](const Span& d) { return d.s == s; });
    std::erase_if(dirty_places_, [s](const auto& d) { return d.second == s; });
    dirty_at_.Remove(s->address, s->address + s->bytes);
    if (!s->place && s->pieces.empty()) --placeless_; else s->AnyPlace([&](const AddressSpace::Place& p) { dirty_in_.Remove(p.lo, p.hi); return false; });
}

CachedSurface* SurfaceCache::Under(const AddressSpace& as, u64 address, u64 row_bytes, u32 rows) const {
    if (flushing_ || !dirty_at_.Maybe(address, address + 1)) return nullptr;
    for (CachedSurface* s : dirty_)
        if (s->address == address && s->as_id == as.id() && !s->raw && !s->is_depth && s->layers.count == 1 && s->cell.samples() == 1 && u64{s->width} * s->color.bpp == row_bytes && s->height <= rows) return s;
    return nullptr;
}
void SurfaceCache::Overwritten(const AddressSpace& as, u64 address, u64 row_bytes, u32 rows) {
    CachedSurface* const s = Under(as, address, row_bytes, rows);
    if (!s) return;
    Clean(s);
    s->known = false;
    s->shadow.clear();
    ++overwritten;
}

std::vector<CachedSurface*> SurfaceCache::DirtyOver(const AddressSpace::Place& p, const CachedSurface* except) const {
    std::vector<CachedSurface*> list;
    if (!MaybeDirty(p)) return list;
    for (const auto& [at, s] : dirty_places_) // (a surface's place stays while it is dirty)
        if (s != except && (at && p ? at.Overlaps(p) : s->Over(p))) list.push_back(s);
    return list;
}

bool SurfaceCache::Unchanged(AddressSpace& as, u64 address, u64 size, const AddressSpace::Place& p, GuestStamp& stamp, bool blocks) const {
    if (!p || !stamp.cpu.valid || in_place.Over(p, stamp.in_place, blocks)) return false;
    stamp.in_place = in_place.now(); // (the next look need not go through those writes again)
    return !(pending && pending(as, address, address + size)) && as.Unchanged(address, size, stamp.cpu);
}
void SurfaceCache::Stamp(AddressSpace& as, u64 address, u64 size, GuestStamp& stamp) const {
    as.Watch(address, size, stamp.cpu);
    stamp.in_place = in_place.now();
}

CachedSurface* SurfaceCache::FindDirty(const AddressSpace& as, const BlitSurface& b, u32& layer) const {
    for (CachedSurface* s : dirty_) {
        const ColorSurface& c = s->color;
        if (s->raw || s->is_depth || s->as_id != as.id() || s->layers.volume || c.bpp != b.bpp || c.pitch != b.pitch || b.address < s->address) continue;
        if (c.pitch ? c.pitch_bytes != b.pitch_bytes || b.width > c.width || b.height > c.height
                    : c.width != b.width || c.height != b.height || c.bl.block_height_log2 != b.bl.block_height_log2 || c.bl.block_depth_log2 != b.bl.block_depth_log2) continue;
        const u64 off = b.address - s->address;
        if (off && (!s->layers.stride || off % s->layers.stride || off / s->layers.stride >= s->layers.count)) continue;
        layer = off ? static_cast<u32>(off / s->layers.stride) : 0;
        return s;
    }
    return nullptr;
}

CachedSurface* SurfaceCache::FindDirty(const AddressSpace& as, const RectSide& r, u32 row_bytes, u32 rows, u32& slice) const {
    if (r.pitch) return nullptr;
    for (CachedSurface* s : dirty_) {
        const ColorSurface& c = s->color;
        if (s->raw || s->is_depth || s->as_id != as.id() || c.pitch || !c.bpp || s->cell.samples() != 1 || r.address < s->address) continue;
        if (c.bl.blocks_x() != r.bl.blocks_x() || c.bl.block_height_log2 != r.bl.block_height_log2 || c.bl.block_depth_log2 != r.bl.block_depth_log2) continue;
        const u64 off = r.address - s->address;
        if (s->layers.volume) {
            if (off || r.z < s->layers.first_slice || r.z - s->layers.first_slice >= s->layers.count || r.bl.blocks_y() != c.bl.blocks_y()) continue;
            slice = r.z - s->layers.first_slice;
        } else {
            if (r.z || (off && (!s->layers.stride || off % s->layers.stride || off / s->layers.stride >= s->layers.count))) continue;
            slice = off ? static_cast<u32>(off / s->layers.stride) : 0;
        }
        if (r.x % c.bpp || row_bytes % c.bpp || (u64{r.x} + row_bytes) / c.bpp > c.width || u64{r.y} + rows > c.height) continue;
        return s;
    }
    return nullptr;
}

CachedSurface* SurfaceCache::FindDepth(const AddressSpace& as, const BlitSurface& b) const {
    CachedSurface* found = nullptr;
    if (!b.pitch) for (const auto& [key, s] : surfaces_)
        if (s->is_depth && s->address == b.address && s->as_id == as.id() && s->layers.count == 1 && s->cell.samples() == 1 && s->depth.bpp == b.bpp && s->width == b.width && s->height == b.height &&
            s->depth.bl.block_height_log2 == b.bl.block_height_log2 && s->depth.bl.block_depth_log2 == b.bl.block_depth_log2 && (!found || s->written_at > found->written_at)) found = s.get();
    return found;
}

bool SurfaceCache::Latest(const AddressSpace& as, BlitSurface& b, u64 other_than) const {
    const CachedSurface* best = nullptr;
    for (const auto& [key, s] : surfaces_) {
        if (s->is_depth || s->as_id != as.id() || s->address == other_than || !s->written_at || s->color.nv_format != b.format || s->height != b.height ||
            s->width < b.width || (s->width != b.width && s->width != (b.width + 15) / 16 * 16) || // (a target is as wide as its blocks: 864 for a picture of 854)
            s->layers.count != 1 || s->cell.samples() > 1) continue;
        if (!best || s->written_at > best->written_at) best = s.get();
    }
    if (!best) return false;
    const ColorSurface& c = best->color;
    b.address = best->address;
    b.x1 = static_cast<i32>(b.width);
    b.y1 = static_cast<i32>(b.height);
    b.width = best->width;
    b.bpp = c.bpp;
    b.pitch = c.pitch;
    b.pitch_bytes = c.pitch_bytes;
    b.bl = c.bl;
    return true;
}

std::string SurfaceCache::Sizes(const AddressSpace& as, u32 format) const {
    std::vector<const CachedSurface*> all;
    for (const auto& [key, s] : surfaces_) if (!s->is_depth && s->as_id == as.id() && s->written_at && s->color.nv_format == format && s->width >= 256) all.push_back(s.get());
    std::sort(all.begin(), all.end(), [](const CachedSurface* x, const CachedSurface* y) { return x->written_at > y->written_at; });
    std::string told;
    for (size_t i = 0; i < all.size() && i < 12; ++i) told += (i ? ", " : "") + std::to_string(all[i]->width) + "x" + std::to_string(all[i]->height) + (all[i]->raw ? " (by a program)" : "");
    return told.empty() ? "none" : told;
}

std::string SurfaceCache::Flush(AddressSpace& as, u64 lo, u64 hi) {
    if (dirty_.empty() || flushing_ || !dirty_at_.Maybe(lo, hi)) return {};
    std::vector<CachedSurface*> list;
    for (const Span& d : dirty_spans_)
        if (d.lo < hi && lo < d.hi && d.as_id == as.id()) list.push_back(d.s);
    return WriteBack(list);
}
std::string SurfaceCache::Synchronise(AddressSpace& as) {
    if (dirty_.empty() || flushing_) return {};
    std::vector<CachedSurface*> list;
    for (CachedSurface* s : dirty_) if (s->as_id == as.id() && s->held.empty()) list.push_back(s);
    return WriteBack(list);
}
std::string SurfaceCache::FlushPlace(const AddressSpace::Place& p, AddressSpace* as, bool rows) {
    if (dirty_.empty() || flushing_) return {};
    if (!MaybeDirty(p)) return {};
    std::vector<CachedSurface*> list = DirtyOver(p);
    if (rows) std::erase_if(list, [](const CachedSurface* s) { return !s->buffer && (s->is_depth || !s->color.pitch); });
    if (as && tiler)
        if (std::string e = WriteInPlace(*as, list); !e.empty()) return e;
    return WriteBack(list);
}
bool SurfaceCache::Tiled(const CachedSurface& s) const {
    if (s.is_depth && (s.depth.z24_as_float || s.depth.layout == DepthLayout::S8 || s.width % 4 || s.layers.volume)) return false; // (floats made of 24 bits are rounded by the processor)
    if (s.is_depth) return tiler && s.cell.samples() == 1 && (s.place || !s.pieces.empty()) && PackedBytes(s) <= Tiler::kMost && Tiler::Fits(s.width * s.depth.bpp) && tiler->Ready();
    return tiler && !s.raw && s.cell.samples() == 1 && (s.place || !s.pieces.empty()) && PackedBytes(s) <= Tiler::kMost && Tiler::Fits(s.width * s.color.bpp, s.color.pitch ? s.color.pitch_bytes : 0) && tiler->Ready();
}
u64 SurfaceCache::TileAddress(AddressSpace& as, const CachedSurface& s) {
    if (s.as != &as || !s.place || !Tiled(s)) return 0;
    return tiler->Address(as, s.address, s.bytes);
}
namespace {
void TileParts(const CachedSurface& s, u64 guest, VkDeviceSize packed, std::vector<Tiler::Part>& out) {
    Tiler::Part p;
    if (s.is_depth) {
        p.row = s.width * s.depth.bpp;
        p.height = s.height;
        p.bl = s.depth.bl;
        p.what = s.depth.layout == DepthLayout::S8Z24 ? Tiler::Part::S8Z24 : s.depth.layout == DepthLayout::Z24S8 ? Tiler::Part::Z24S8 : s.depth.layout == DepthLayout::X8Z24 ? Tiler::Part::X8Z24
               : s.depth.layout == DepthLayout::ZF32X24S8 ? Tiler::Part::ZF32X24S8 : Tiler::Part::Plain;
        const u64 px = u64{s.width} * s.height, bytes = DepthAspectBytes(s.format);
        for (u32 l = 0; l < s.layers.count; ++l) {
            p.guest = guest + l * s.layers.stride;
            p.packed = packed + l * px * bytes;
            p.stencil = static_cast<u32>(StencilOffset(s) + l * px - l * px * bytes);
            out.push_back(p);
        }
        return;
    }
    p.row = s.width * s.color.bpp;
    p.height = s.height;
    p.bl = s.color.bl;
    p.pitch = s.color.pitch ? s.color.pitch_bytes : 0;
    if (s.layers.volume && !p.pitch) { p.guest = guest; p.packed = packed; p.depth = s.layers.count; p.first_slice = s.layers.first_slice; out.push_back(p); return; }
    for (u32 l = 0; l < s.layers.count; ++l) {
        p.guest = guest + l * s.layers.stride;
        p.packed = packed + u64{l} * p.row * p.height;
        out.push_back(p);
    }
}
} // namespace
std::string SurfaceCache::SendAhead(AddressSpace& as) {
    ++turn_;
    if (dirty_.empty() || flushing_ || !tiler) return {};
    std::vector<CachedSurface*> list;
    for (CachedSurface* s : dirty_) {
        if (!s->raw || s->as != &as || (!s->place && s->pieces.empty()) || s->held.empty()) continue;
        // A small one is sent from the first time on: the copy costs next to nothing, and a reader that comes for it would wait for all
        // work before it. (Final Fantasy Resonance looks at seven such results in each picture, at ever new addresses.)
        const bool small = s->bytes <= kSmall;
        auto it = wanted_.find(s->address);
        if (it == wanted_.end() && small && wanted_.size() < 4096) {
            it = wanted_.try_emplace(s->address).first;
            it->second = {3, kSendBefore - kGuesses, turn_};
        }
        if (it == wanted_.end() || it->second.nobody || it->second.times < 3 || (!small && turn_ - it->second.turn >= 4096)) continue;
        // Nobody can tell whether what was sent was looked at. So now and then one is not sent: if it is wanted all the same, the
        // reader waits once and says so (WriteBack); if nobody comes for it, it stays on the card from then on.
        Wanted& w = it->second;
        if (w.kept_since) {
            if (turn_ - w.kept_since > kKeepToSee) { if (small) w.nobody = true; else wanted_.erase(it); ++no_longer_sent; }
            continue;
        }
        if (++w.sent > kSendBefore) { w.kept_since = turn_; continue; }
        list.push_back(s);
    }
    if (list.empty()) return {};
    sent_ahead += list.size();
    return WriteInPlace(as, list, true);
}
std::string SurfaceCache::WriteInPlace(AddressSpace& as, std::vector<CachedSurface*>& list, bool ahead) {
    std::vector<CachedSurface*> mine;
    std::vector<Tiler::Part> parts;
    VkDeviceSize bytes = 0;
    std::vector<std::tuple<VkBuffer, VkBuffer, VkBufferCopy>> copies; // of mirrors, as they are
    u64 near_bytes = 0;
    std::erase_if(list, [&](CachedSurface* s) {
        // Its pages are not held: nothing would make the processor wait for the card, and it would find the old bytes. Through the host
        // then. (In one piece that only happens with memory that cannot be held at all; whoever uses such waits by himself.)
        s->refused = nullptr;
        const auto no = [s](const char* why) { s->refused = why; return false; };
        if (s->held.empty() && ++unheld && !s->place) return no("its pages are not held");
        if (s->raw) {
            std::vector<GuestMemoryView::Piece> to; // (its memory can be mapped, and taken in, in several pieces)
            if (s->as != &as || (!s->place && s->pieces.empty())) return no(s->as != &as ? "of another address space" : "nowhere in the game's memory");
            if (!tiler->Buffers(as, s->address, s->bytes, to)) return no("the card does not reach all of its memory");
            for (const GuestMemoryView::Piece& p : to) copies.push_back({s->mirror.buffer, p.buffer, {s->mirror.offset + p.at, p.offset, p.size}});
            mine.push_back(s);
            return true;
        }
        if (bytes + PackedBytes(*s) > Tiler::kMost) return no("too much at once");
        const u64 at = TileAddress(as, *s);
        if (!at && (s->as != &as || !Tiled(*s))) return no(s->cell.samples() > 1 ? "it has samples" : "its layout");
        const size_t before = parts.size();
        TileParts(*s, at, bytes, parts);
        if (!at) { // in several pieces of the game's memory: its bytes go through a buffer of the card, which takes them in any
            u64 all = 0;
            for (size_t k = before; k < parts.size(); ++k) {
                Tiler::Part& p = parts[k];
                all += (Tiler::GuestBytes(p) + 255) & ~u64{255};
                if (near_bytes + all > Tiler::kMost || !tiler->Buffers(as, s->address + p.guest, Tiler::GuestBytes(p), p.pieces)) { parts.resize(before); return no("the card does not reach all of its memory"); }
                p.guest = 0;
            }
            near_bytes += all;
        }
        s->staging_offset = bytes;
        bytes += PackedBytes(*s);
        mine.push_back(s);
        return true;
    });
    if (mine.empty()) return {};
    std::string why;
    VkBuffer scratch;
    if (bytes && !tiler->Scratch(bytes, scratch, why)) { list.insert(list.end(), mine.begin(), mine.end()); return {}; } // (through the host)
    const Functions& f = dev_.fn();
    if (!dev_.As("targets and images written to memory by the card").Record([&](VkCommandBuffer cmd) {
            if (!copies.empty()) {
                GlobalBarrier(f, cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
                for (const auto& [from, to, c] : copies) f.vkCmdCopyBuffer(cmd, from, to, 1, &c);
                GlobalBarrier(f, cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
            }
            if (parts.empty()) return;
            // (the scratch buffer may still be read by the copy into a texture just before)
            GlobalBarrier(f, cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            for (CachedSurface* s : mine) {
                if (s->raw) continue;
                const VkImageLayout at = AttachmentLayout(*s);
                Barrier(f, cmd, s->image, s->aspect, at, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, AttachmentAccess(*s), VK_ACCESS_TRANSFER_READ_BIT, AttachmentStages(*s), VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy c[2];
                const u32 n = Regions(*s, s->staging_offset, c);
                f.vkCmdCopyImageToBuffer(cmd, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scratch, n, c);
                Barrier(f, cmd, s->image, s->aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, at, VK_ACCESS_TRANSFER_READ_BIT, AttachmentAccess(*s), VK_PIPELINE_STAGE_TRANSFER_BIT, AttachmentStages(*s));
            }
            tiler->Record(cmd, parts, true);
        }, why)) return "surface write-back: " + why;
    std::erase_if(leaving_, [](const Leaving& h) { return h.held->empty(); });
    for (CachedSurface* s : mine) {
        // who touches the pages before the work is done still waits for it (BeforeHeldAccess)
        if (!s->held.empty()) {
            leaving_.push_back({std::make_shared<std::vector<HeldRange>>(std::move(s->held)), dev_.batches() + 1});
            dev_.Defer([h = leaving_.back().held] { h->clear(); });
        }
        Clean(s);
        s->shadow.clear(); // (not known here; the image is what guest memory will hold)
        s->known = true;
        s->AnyPlace([&](const AddressSpace::Place& p) { in_place.Add(p); return false; });
        if (used_in_place && !ahead) s->AnyPlace([&](const AddressSpace::Place& p) { used_in_place(p, true); return false; }); // (ahead: the pages are held, which is enough; signals need not wait for it)
        Stamp(*s->as, s->address, s->bytes, s->stamp);
        ++stats_.write_backs;
    }
    ++stats_.flushes;
    return {};
}
void SurfaceCache::BeforeHeldAccess(const u8* host, u64 size) {
    struct Hold { WorkLock* l; ~Hold() { if (l) l->Give(); } } hold{concurrent ? lock : nullptr};
    if (hold.l) hold.l->Take();
    const auto over = [&](const HeldRange& r) { return r.host < host + size && host < r.host + r.size; };
    u64 batch = 0;
    for (const Leaving& h : leaving_) if (std::any_of(h.held->begin(), h.held->end(), over)) batch = std::max(batch, h.batch);
    if (batch) {
        std::string why;
        if (!(batch > dev_.batches() || dev_.results_wanted() ? dev_.Flush(why) : dev_.WaitFor(batch, why)) && late_error_.empty()) late_error_ = why;
        std::erase_if(leaving_, [&](const Leaving& h) { return h.held->empty() || h.batch <= batch; });
    }
    std::vector<CachedSurface*> list;
    for (CachedSurface* s : dirty_)
        for (const HeldRange& r : s->held)
            if (r.host < host + size && host < r.host + r.size) { list.push_back(s); break; }
    const Because why_now(*this, "what the game's own code touches", 1);
    if (std::string e = WriteBack(list); !e.empty()) {
        if (late_error_.empty()) late_error_ = e;
        for (CachedSurface* s : list) s->held.clear(); // the access goes on: it must not wait for ever
    }
}

std::string SurfaceCache::WriteBack(const std::vector<CachedSurface*>& list) {
    if (list.empty()) return {};
    Work::Timer timer(Work::BackToMemory);
    const auto began = std::chrono::steady_clock::now();
    VkDeviceSize bytes = 0;
    for (CachedSurface* s : list) {
        timer.bytes += s->bytes;
        s->staging_offset = bytes;
        bytes += s->raw ? (s->bytes + 15) & ~u64{15} : PackedBytes(*s);
    }
    struct Guard { // the write-back's own guest writes start no flushes
        bool& b;
        const DeviceHolder* before = DeviceHolder::writing_back;
        Guard(bool& x, const DeviceHolder* h) : b(x) { b = true; DeviceHolder::writing_back = h; }
        ~Guard() { b = false; DeviceHolder::writing_back = before; }
    } guard(flushing_, this);
    // one buffer for all, made larger when it must be; a very large one is not kept
    constexpr VkDeviceSize kKept = 64u << 20;
    std::string why;
    if (readback_.size < bytes) {
        if (readback_.buffer) dev_.DestroyBuffer(readback_);
        readback_ = Device::Buffer{};
        const VkDeviceSize size = bytes > kKept ? bytes : std::bit_ceil(std::max<VkDeviceSize>(bytes, 1u << 20));
        if (!dev_.CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, readback_, why, true)) {
            if (readback_.buffer) dev_.DestroyBuffer(readback_);
            readback_ = Device::Buffer{};
            return "surface write-back: " + why;
        }
        ++stats_.readback_buffers;
    }
    const Device::Buffer staging = readback_;
    struct Large { SurfaceCache& c; ~Large() { if (c.readback_.size > kKept) { c.dev_.DestroyBuffer(c.readback_); c.readback_ = Device::Buffer{}; } } } large{*this};
    const Functions& f = dev_.fn();
    std::string failed;
    const bool ok = dev_.Submit([&](VkCommandBuffer cmd) {
        for (CachedSurface* s : list) {
            if (s->raw) {
                GlobalBarrier(f, cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                const VkBufferCopy c{s->mirror.offset, s->staging_offset, s->bytes};
                f.vkCmdCopyBuffer(cmd, s->mirror.buffer, staging.buffer, 1, &c);
                continue;
            }
            const VkImageLayout at = AttachmentLayout(*s);
            if (s->cell.samples() > 1) { // the samples to the flat image, and that one to the buffer
                const VkImageLayout read = s->is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                Barrier(f, cmd, s->image, s->aspect, at, read, AttachmentAccess(*s), VK_ACCESS_SHADER_READ_BIT, AttachmentStages(*s), VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
                Barrier(f, cmd, s->flat, s->aspect, VK_IMAGE_LAYOUT_UNDEFINED, at, 0, AttachmentAccess(*s), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, AttachmentStages(*s));
                for (u32 l = 0; l < s->layers.count; ++l)
                    if (std::string e = copier_.Record(cmd, CopyFormat(s->format), s->kind, s->cell, false, s->ms_side[l], s->flat_side[l], s->width >> s->cell.x_log2,
                                                   s->height >> s->cell.y_log2); !e.empty()) failed = e;
                Barrier(f, cmd, s->flat, s->aspect, at, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, AttachmentAccess(*s), VK_ACCESS_TRANSFER_READ_BIT,
                        AttachmentStages(*s), VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy c[2];
                const u32 n = Regions(*s, s->staging_offset, c);
                f.vkCmdCopyImageToBuffer(cmd, s->flat, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, n, c);
                Barrier(f, cmd, s->image, s->aspect, read, at, VK_ACCESS_SHADER_READ_BIT, AttachmentAccess(*s), VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, AttachmentStages(*s));
                continue;
            }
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
    if (!ok || !failed.empty()) return "surface write-back: " + (ok ? failed : why);
    for (CachedSurface* s : list) {
        if (s->raw) {
            const u8* const from = static_cast<const u8*>(staging.map) + s->staging_offset;
            if (!s->as->Write(s->address, from, s->bytes)) // (parts of it can be gone: page by page then)
                for (u64 at = 0; at < s->bytes; at += 4096 - ((s->address + at) & 4095)) s->as->Write(s->address + at, from + at, std::min<u64>(4096 - ((s->address + at) & 4095), s->bytes - at));
            Clean(s);
            Stamp(*s->as, s->address, s->bytes, s->stamp);
            if (concurrent) s->known = false; // (a core can have written there before the stamp)
            ++stats_.write_backs, ++stats_.through_host;
            continue;
        }
        if (s->shadow.empty()) ReadGuest(*s->as, *s, s->shadow); // (the device moved it before: the padding is only there)
        Unpack(*s, static_cast<const u8*>(staging.map) + s->staging_offset); // into the shadow: padding and unused bits kept
        if (!WriteGuest(*s->as, *s)) {
            return "a render target at " + At(s->address) + " could not be written back";
        }
        Clean(s);
        Stamp(*s->as, s->address, s->bytes, s->stamp); // `shadow` is what guest memory holds
        if (concurrent) { // unless a core wrote there before the stamp
            std::vector<u8> now;
            if (!ReadGuest(*s->as, *s, now) || now != s->shadow) s->known = false;
        }
        ++stats_.write_backs, ++stats_.through_host;
    }
    ++stats_.flushes;
    const u64 took = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
    std::lock_guard<std::mutex> l(backs_lock_);
    for (const CachedSurface* s : list) {
        if (s->buffer && processor_ && looked_at.size() < 64) looked_at.push_back({s->address, s->bytes});
        if (s->raw && processor_ == 1) {
            if (wanted_.size() > 4096) wanted_.clear();
            Wanted& w = wanted_[s->address];
            if (w.kept_since) w.kept_since = 0, w.sent = 0; // (it was kept to see this)
            w.nobody = false;
            w.times = turn_ - w.turn < 4096 ? w.times + 1 : 1;
            if (s->bytes <= kSmall) w.times = std::max(w.times, 3u);
            w.turn = turn_;
        }
        const std::pair key{std::string(processor_ == 1 ? "the processor, to read " : processor_ == 2 ? "the processor, to write over " : "") + (because_ ? because_ : "something else") + (s->refused ? std::string(" (") + s->refused + ")" : ""), s->buffer ? "a buffer" : s->raw ? "an image" : s->is_depth ? "a depth target" : "a colour target"};
        if (backs_.size() > 128 && !backs_.count(key)) continue;
        Back& b = backs_[key];
        if (!b.times++) {
            char t[200];
            const auto w = wanted_.find(s->address);
            std::snprintf(t, sizeof t, "; the first: 0x%llx, %llu bytes, %u x %u%s, wanted %u times, sent %u", static_cast<unsigned long long>(s->address), static_cast<unsigned long long>(s->bytes), s->width, s->height,
                          s->place ? "" : ", in several places", w == wanted_.end() ? 0 : w->second.times, w == wanted_.end() ? 0 : w->second.sent);
            b.first = t;
        }
        b.bytes += s->bytes;
        b.ns += took / list.size();
    }
    return {};
}
std::string SurfaceCache::FilledMost() const {
    std::lock_guard<std::mutex> l(backs_lock_);
    std::vector<std::pair<u64, std::string>> most;
    for (const auto& [address, n] : filled_) {
        char t[160];
        std::snprintf(t, sizeof t, "%u (%.1f MiB) %s at 0x%llx, %.1f KiB%s", n.times, static_cast<double>(n.bytes) / 1048576, n.buffer ? "a buffer" : "an image", static_cast<unsigned long long>(address), static_cast<double>(n.bytes) / n.times / 1024, n.near ? ", written by programs where it is" : "");
        most.emplace_back(n.bytes, t);
    }
    std::sort(most.rbegin(), most.rend());
    std::string out;
    for (size_t k = 0; k < most.size() && k < 12; ++k) out += "\n    " + most[k].second;
    return out;
}
std::string SurfaceCache::BackMostFor() const {
    std::lock_guard<std::mutex> l(backs_lock_);
    std::vector<std::pair<u64, std::string>> most;
    for (const auto& [why, b] : backs_) {
        char t[260];
        std::snprintf(t, sizeof t, "%llu (%.0f ms, %.1f MiB) of %s for %s", static_cast<unsigned long long>(b.times), static_cast<double>(b.ns) / 1e6, static_cast<double>(b.bytes) / 1048576, why.second, why.first.c_str());
        most.emplace_back(b.ns, t + b.first);
    }
    std::sort(most.rbegin(), most.rend());
    std::string s;
    for (size_t k = 0; k < most.size() && k < 12; ++k) s += "\n    " + most[k].second;
    return s;
}

CachedSurface* SurfaceCache::NewestMirror(const AddressSpace& as, u64 address, u64 size) const {
    CachedSurface* found = nullptr;
    if (!dirty_at_.Maybe(address, address + size)) return found;
    const u64 end = address + size, id = as.id();
    for (const Span& d : dirty_spans_) {
        if (d.lo >= end || address >= d.hi || d.as_id != id) continue;
        CachedSurface* const s = d.s;
        if (found || !s->raw || address < s->address || address + size > s->address + s->bytes) return nullptr;
        found = s;
    }
    if (!found) return found;
    // (or something reached through another address)
    if (!found->place) {
        for (const CachedSurface* s : dirty_)
            if (s != found && found->AnyPlace([s](const AddressSpace::Place& p) { return s->Over(p); })) return nullptr;
        return found;
    }
    const AddressSpace::Place p{found->place.memory, found->place.lo + (address - found->address), found->place.lo + (address - found->address) + size};
    return EachDirtyOver(p, [found](const CachedSurface* s) { return s == found; }) ? found : nullptr;
}

void SurfaceCache::DropMirror(CachedSurface* s) {
    Clean(s);
    pool_.Give(s->mirror);
    std::erase_if(mirrors_, [s](const auto& m) { return m.get() == s; });
}

std::string SurfaceCache::Mirror(AddressSpace& as, u64 address, u64 size, CachedSurface*& out, bool by_device) {
    out = nullptr;
    ++mirrored;
    for (const auto& m : mirrors_)
        if (m->as_id == as.id() && address >= m->address && address + size <= m->address + m->bytes && (!out || m->dirty)) { out = m.get(); if (m->dirty) break; }
    if (!out) {
        // room: the ones that were not used for the longest time
        const VkDeviceSize most = std::max<VkDeviceSize>(budget_ / 4, u64{128} << 20);
        while (pool_.reserved() + size > most) {
            CachedSurface* old = nullptr;
            for (const auto& m : mirrors_) if (m->last_use + 1 < serial_ && (!old || m->last_use < old->last_use)) old = m.get();
            if (!old) break;
            if (old->dirty) if (std::string e = WriteBack({old}); !e.empty()) return e;
            DropMirror(old);
            if (mirrors_.empty()) break;
        }
        auto s = std::make_unique<CachedSurface>();
        s->raw = true;
        s->as = &as;
        s->as_id = as.id();
        s->address = address;
        s->bytes = s->chunk_bytes = size;
        s->id = ++next_id_;
        std::string why;
        if (!pool_.Take(size, s->mirror, why)) return "a storage image in the graphics card's memory: " + why;
        out = s.get();
        mirrors_.push_back(std::move(s));
    }
    CachedSurface& s = *out;
    s.last_use = serial_;
    s.buffer |= by_device;
    if (s.dirty) return {};
    s.Locate(as);
    if (s.known && s.place && DirtyOver(s.place).empty() && Unchanged(as, s.address, s.bytes, s.place, s.stamp)) return {};
    if (s.known && !s.place && !s.pieces.empty() && std::all_of(s.pieces.begin(), s.pieces.end(), [&](const auto& p) { return DirtyOver(p).empty(); }) && Quiet(as, s.address, s.bytes, s.pieces, s.stamp)) return {};
    // its bytes: on the device where it has just written them, else through the host
    ++mirror_uploads;
    Work::Did(Work::Buffers, 0, s.bytes);
    if (const std::lock_guard<std::mutex> l(backs_lock_); filled_.size() < 2048 || filled_.count(s.address)) { Filled& n = filled_[s.address]; ++n.times; n.bytes += s.bytes; n.buffer = by_device; n.near = s.AnyPlace([&](const AddressSpace::Place& p) { return in_place.Near(p); }); }
    Device::Buffer staging;
    std::string why;
    // (a large one: the card fetches it from the game's memory itself, not the processor)
    const bool near = (s.place || !s.pieces.empty()) && (by_device || s.bytes >= u64{256} << 10 || s.AnyPlace([&](const AddressSpace::Place& p) { return in_place.Near(p) || !DirtyOver(p).empty(); }));
    const Because why_now(*this, "what a program reads or writes there");
    std::string failed;
    if (near && s.AnyPlace([&](const AddressSpace::Place& p) { return !(failed = FlushPlace(p, &as)).empty(); })) return failed;
    std::vector<GuestMemoryView::Piece> pieces;
    const bool there = near && tiler && tiler->Buffers(as, s.address, s.bytes, pieces);
    Stamp(as, s.address, s.bytes, s.stamp); // first: a write from now on makes it look again
    if (!there) {
        if (!dev_.Transient(s.bytes, 16, staging, why)) return why;
        as.ReadZeros(s.address, staging.map, s.bytes); // (what is not mapped is zeros)
        pieces.push_back({staging.buffer, staging.offset, s.bytes, 0});
    }
    const Functions& f = dev_.fn();
    if (!dev_.As("memory brought into the card's own for programs").Record([&](VkCommandBuffer cmd) {
            GlobalBarrier(f, cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            VkDeviceSize all = 0;
            for (const GuestMemoryView::Piece& p : pieces) all += p.size;
            if (all < s.bytes) { // (what is not mapped is zeros)
                f.vkCmdFillBuffer(cmd, s.mirror.buffer, s.mirror.offset, (s.bytes + 3) & ~u64{3}, 0);
                GlobalBarrier(f, cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            }
            for (const GuestMemoryView::Piece& p : pieces) {
                const VkBufferCopy c{p.offset, s.mirror.offset + p.at, p.size};
                f.vkCmdCopyBuffer(cmd, p.buffer, s.mirror.buffer, 1, &c);
            }
            GlobalBarrier(f, cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        }, why)) { dev_.DestroyBuffer(staging); return "a storage image in the graphics card's memory: " + why; }
    if (there && used_in_place) s.AnyPlace([&](const AddressSpace::Place& p) { used_in_place(p, false); return false; });
    dev_.DestroyBuffer(staging);
    s.known = true;
    return {};
}

void SurfaceCache::WroteMirror(CachedSurface* s) {
    s->shape = !s->dirty || s->shape == s->writes_shape ? s->writes_shape : CachedSurface::kMixed;
    MarkDirty(s);
    s->AnyPlace([&](const AddressSpace::Place& p) { in_place.Add(p); return false; }); // (copies made of it are older now)
}

// Whether the image of a surface has all that its memory can hold: a volume of which only some slices are the target, or layers with other
// levels between them, leave bytes that are nobody's but the memory's. `rows`: and nothing beside the ends of its rows and below them.
static bool HasAll(const CachedSurface& s, bool rows) {
    const BlockLinear& b = s.is_depth ? s.depth.bl : s.color.bl;
    if (s.layers.volume && (s.layers.first_slice || s.layers.count < b.depth)) return false;
    if (s.layers.chunks() > 1 && s.layers.stride != s.chunk_bytes) return false;
    if (!rows) return true;
    if (!s.is_depth && s.color.pitch) return s.width * s.color.bpp == s.color.pitch_bytes;
    return b.width_bytes == u64{b.blocks_x()} * 64 && b.height == b.blocks_y() << (3 + b.block_height_log2) && (!s.layers.volume || !(b.depth % b.block_slices()));
}

std::string SurfaceCache::Supersede(AddressSpace& as, const CachedSurface& by) {
    const AddressSpace::Place& p = by.place;
    std::vector<CachedSurface*> others;
    for (CachedSurface* s : DirtyOver(p)) {
        if (!s->raw) continue;
        const bool inside = p && s->place && s->place.memory == p.memory && s->place.lo >= p.lo && s->place.hi <= p.hi;
        const bool same = s->address == by.address && s->shape == CachedSurface::Shape(by.is_depth ? by.depth.bl : by.color.bl);
        if (inside && HasAll(by, !same)) { Clean(s); s->known = false; }
        else others.push_back(s);
    }
    if (others.empty()) return {};
    if (tiler) if (std::string e = WriteInPlace(as, others); !e.empty()) return e;
    return WriteBack(others);
}

void SurfaceCache::Forget(u64 as_id) {
    for (size_t k = mirrors_.size(); k--;) if (mirrors_[k]->as_id == as_id) DropMirror(mirrors_[k].get());
    for (auto it = surfaces_.begin(); it != surfaces_.end();) {
        if (it->second->as_id != as_id) { ++it; continue; }
        DestroySurface(*it->second);
        it = surfaces_.erase(it);
    }
}

void SurfaceCache::Trim() {
    while (image_bytes_ > budget_) {
        auto victim = surfaces_.end();
        for (auto it = surfaces_.begin(); it != surfaces_.end(); ++it)
            if (it->second->last_use < serial_ && (victim == surfaces_.end() || it->second->last_use < victim->second->last_use)) victim = it;
        if (victim == surfaces_.end()) return; // only surfaces in use left
        if (victim->second->dirty)
            if (std::string e = WriteBack({victim->second.get()}); !e.empty()) { late_error_ = e; return; }
        DestroySurface(*victim->second);
        surfaces_.erase(victim);
        ++stats_.evictions;
    }
}

// ---- one operation's targets ------------------------------------------------------------------

std::string SurfaceSet::Acquire(AddressSpace& as, VkRenderPass render_pass) {
    cache_.BeginOperation();
    color_surfaces_.clear();
    if (const SurfaceCache::Last& l = cache_.last; cache_.StillThere(l) && l.pass == render_pass && l.as_id == as.id() && l.has_depth == has_depth && l.cell == cell && l.width == width && l.height == height &&
        l.layers == layers && l.selected == first_layer && l.count == layer_count && l.colors == colors && (!has_depth || l.depth == depth)) {
        color_surfaces_ = l.color_surfaces;
        depth_surface_ = l.depth_surface;
        for (CachedSurface* s : color_surfaces_) { s->upload = false; s->device_address = 0; cache_.UsedAgain(s); }
        if (depth_surface_) { depth_surface_->upload = false; depth_surface_->device_address = 0; cache_.UsedAgain(depth_surface_); }
        first_layer = l.first_layer;
        framebuffer = l.framebuffer;
        return {};
    }
    const u32 selected = first_layer;
    std::vector<ColorSurface> whole = colors;
    if (!has_depth && layers == 1 && !colors.empty() && cell.samples() == 1) { // slices of volumes: the same one of each
        std::vector<u32> slice(whole.size(), ~0u);
        for (size_t k = 0; k < whole.size() && (!k || slice[k - 1] != ~0u); ++k) cache_.SliceOf(as, whole[k], slice[k]);
        if (std::all_of(slice.begin(), slice.end(), [&](u32 z) { return z == slice[0] && z != ~0u; })) first_layer = slice[0];
        else whole = colors;
    }
    for (const ColorSurface& c : whole) {
        CachedSurface* s = nullptr;
        if (std::string e = cache_.Get(as, c, cell, s); !e.empty()) return e;
        color_surfaces_.push_back(s);
    }
    depth_surface_ = nullptr;
    if (has_depth)
        if (std::string e = cache_.Get(as, depth, cell, depth_surface_); !e.empty()) return e;
    std::vector<CachedSurface*> all = color_surfaces_;
    if (depth_surface_) all.push_back(depth_surface_);
    // clean surfaces: compare with guest memory (reading it writes back any other dirty surface over it)
    VkDeviceSize bytes = 0;
    std::vector<u8> now;
    for (CachedSurface* s : all) {
        s->upload = false;
        s->device_address = 0;
        if (s->dirty) continue; // the image is the newest copy
        if (s->known && s->Nowhere()) continue; // (nothing else can hold it, and nobody can look)
        if (s->known && cache_.DirtyOver(s->place).empty() && cache_.Unchanged(as, s->address, s->bytes, s->place, s->stamp, s->is_depth || !s->color.pitch)) { cache_.CountWatched(); continue; }
        if (const CachedSurface* m = cache_.NewestMirror(as, s->address, s->bytes); m && cache_.Tiled(*s) && scratch_bytes_ + PackedBytes(*s) <= Tiler::kMost) { // a program wrote it, into the graphics card's memory
            s->device_address = m->mirror.address + (s->address - m->address);
            if (std::string e = cache_.Supersede(as, *s); !e.empty()) return e;
            cache_.Stamp(as, s->address, s->bytes, s->stamp);
            cache_.CountCompare(true);
            s->shadow.clear();
            s->known = s->upload = true;
            s->staging_offset = scratch_bytes_;
            scratch_bytes_ += PackedBytes(*s);
            continue;
        }
        if (s->place && (cache_.in_place.Near(s->place) || !cache_.DirtyOver(s->place).empty()) && scratch_bytes_ + PackedBytes(*s) <= Tiler::kMost) { // a program wrote it: from there, on the device
            const SurfaceCache::Because why_now(cache_, "another target there");
            if (std::string e = cache_.FlushPlace(s->place, &as); !e.empty()) return e;
            if ((s->device_address = cache_.TileAddress(as, *s))) {
                cache_.Stamp(as, s->address, s->bytes, s->stamp);
                cache_.CountCompare(true);
                s->shadow.clear();
                s->known = s->upload = true;
                s->staging_offset = scratch_bytes_;
                scratch_bytes_ += PackedBytes(*s);
                continue;
            }
        }
        cache_.Stamp(as, s->address, s->bytes, s->stamp); // first: a write from now on makes it look again
        // Where no memory is, the graphics card reads zeros, and what is drawn there is nowhere afterwards; the draw's other targets get
        // theirs. (Ocarina of Time does so. Refusing the draw lost all of them.)
        if (!ReadGuest(as, *s, now) && notices.size() < 8)
            notices.push_back((s->is_depth ? std::string("the depth target") : "colour target " + std::to_string(s->color.index)) + " at " + At(s->address) + ", " +
                              std::to_string(s->width) + "x" + std::to_string(s->height) + (s->Nowhere() ? ", has no memory" : ", is partly without memory") + ": it reads as zeros, and what is drawn there is dropped");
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
        if (!dev_.Transient(bytes, 768, staging_, why)) return why;
        for (CachedSurface* s : all)
            if (s->upload && !s->device_address) Pack(*s, static_cast<u8*>(staging_.map) + s->staging_offset);
        uploaded_bytes = bytes;
    }
    uploaded_bytes += scratch_bytes_;
    if (std::string e = cache_.Framebuffer(render_pass, all, width, height, first_layer, layer_count, framebuffer); !e.empty()) return e;
    if (std::all_of(all.begin(), all.end(), [](const CachedSurface* s) { return s->dirty; }))
        cache_.Remember({as.id(), 0, render_pass, colors, depth, has_depth, cell, width, height, layers, selected, layer_count, color_surfaces_, depth_surface_, first_layer, framebuffer});
    return {};
}

std::string SurfaceSet::RecordUpload(VkCommandBuffer cmd) {
    recorded_ = true;
    const Functions& f = dev_.fn();
    std::vector<CachedSurface*> all = color_surfaces_;
    if (depth_surface_) all.push_back(depth_surface_);
    if (uploaded_bytes) dev_.From(cmd, "targets brought from memory");
    VkBuffer scratch = VK_NULL_HANDLE;
    if (scratch_bytes_) {
        std::string why;
        if (!cache_.tiler->Scratch(scratch_bytes_, scratch, why)) return why;
        std::vector<Tiler::Part> parts;
        for (CachedSurface* s : all) {
            if (!s->upload || !s->device_address) continue;
            TileParts(*s, s->device_address, s->staging_offset, parts);
            if (cache_.used_in_place) cache_.used_in_place(s->place, false);
        }
        cache_.tiler->Record(cmd, parts, false);
    }
    for (CachedSurface* s : all) {
        const VkImageLayout at = AttachmentLayout(*s);
        if (s->upload && s->cell.samples() > 1) { // the buffer to the flat image, and its samples to the image
            const VkImageLayout read = s->is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            Barrier(f, cmd, s->flat, s->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy c[2];
            const u32 n = Regions(*s, staging_.offset + s->staging_offset, c);
            f.vkCmdCopyBufferToImage(cmd, staging_.buffer, s->flat, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, c);
            Barrier(f, cmd, s->flat, s->aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, read, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            Barrier(f, cmd, s->image, s->aspect, VK_IMAGE_LAYOUT_UNDEFINED, at, 0, AttachmentAccess(*s), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, AttachmentStages(*s));
            for (u32 l = 0; l < s->layers.count; ++l)
                if (std::string e = cache_.copier().Record(cmd, CopyFormat(s->format), s->kind, s->cell, true, s->flat_side[l], s->ms_side[l], s->width >> s->cell.x_log2,
                                                       s->height >> s->cell.y_log2); !e.empty()) return e;
            Barrier(f, cmd, s->image, s->aspect, at, at, AttachmentAccess(*s), AttachmentAccess(*s), AttachmentStages(*s), AttachmentStages(*s));
        } else if (s->upload) {
            Barrier(f, cmd, s->image, s->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy c[2];
            const u32 n = Regions(*s, (s->device_address ? 0 : staging_.offset) + s->staging_offset, c);
            f.vkCmdCopyBufferToImage(cmd, s->device_address ? scratch : staging_.buffer, s->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, c);
            Barrier(f, cmd, s->image, s->aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, at, VK_ACCESS_TRANSFER_WRITE_BIT, AttachmentAccess(*s),
                    VK_PIPELINE_STAGE_TRANSFER_BIT, AttachmentStages(*s));
        } else { // kept from an earlier operation: its writes before this one's reads and writes
            Barrier(f, cmd, s->image, s->aspect, at, at, AttachmentAccess(*s), AttachmentAccess(*s), AttachmentStages(*s), AttachmentStages(*s));
        }
        s->layout = at;
    }
    return {};
}

void SurfaceSet::Written() {
    const auto wrote = [this](CachedSurface* s) { if (!s->Nowhere()) cache_.MarkDirty(s); };
    for (CachedSurface* s : color_surfaces_) wrote(s);
    if (depth_surface_) wrote(depth_surface_);
}

void SurfaceSet::Destroy() {
    if (!recorded_ && uploaded_bytes) { // the operation failed before its uploads were recorded: the images do not hold those bytes
        for (CachedSurface* s : color_surfaces_) if (s->upload) s->known = s->upload = false;
        if (depth_surface_ && depth_surface_->upload) depth_surface_->known = depth_surface_->upload = false;
        uploaded_bytes = 0;
    }
    dev_.DestroyBuffer(staging_);
}

} // namespace nexus::gpu::vk
