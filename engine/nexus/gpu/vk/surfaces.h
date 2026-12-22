// SPDX-License-Identifier: GPL-3.0-or-later
// Render targets: colour targets (SET_COLOR_TARGET_*, chosen by SET_CT_SELECT) and the
// depth/stencil target (SET_ZT_*), kept as Vulkan images between operations. Original NEXUS code;
// register sources in surfaces.cpp.
//
// The surface cache (since 16 Dec 2026). A guest surface (address space, address, kind, format,
// size and layout) keeps one Vulkan image across draws and clears. What NEXUS knows of the guest
// bytes is kept as a shadow copy:
// - a surface that is not dirty is compared byte for byte with guest memory when it is used; it is
//   uploaded only when they differ (any writer, the CPU included, is noticed without being tracked);
// - after a draw or clear the surface is dirty: the image is newer than guest memory, and it is
//   written back only when something may look at guest memory: at the GPU's synchronisation points
//   (semaphore releases, syncpoint increments, the end of a submission's work), and before any
//   GPU engine or the renderer itself reads or writes guest memory overlapping it (the address
//   space's access hook, gpu/gpu.h). On the console, too, the CPU sees GPU results only after
//   synchronising with the GPU.
// - Two surfaces at overlapping addresses (another format or size) stay correct: using one reads
//   guest memory, which first writes back the other if it is dirty, and the comparison then sees
//   the change.
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/vk/device.h"
#include "gpu/vk/ms_copy.h"

namespace nexus::gpu {
class AddressSpace;
}

namespace nexus::gpu::vk {

// The layers of a target: an array (each layer a whole block-linear surface, `stride` bytes apart; the
// bytes between them, other mip levels for example, are not the target's), or the slices of a volume
// (one surface with depth).
struct SurfaceLayers {
    u32 count = 1;
    u64 stride = 0;
    bool volume = false;
    u32 first_slice = 0;
    u32 chunks() const { return volume ? 1 : count; } // separate guest ranges
};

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
    SurfaceLayers layers;
    u64 ChunkBytes() const { return pitch ? u64{pitch_bytes} * height : bl.size(); }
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
    SurfaceLayers layers;
    u64 ChunkBytes() const { return bl.size(); }
};

// One cached guest surface.
struct CachedSurface {
    bool is_depth = false;
    ColorSurface color;
    DepthSurface depth;
    u64 as_id = 0, address = 0;
    SurfaceLayers layers;
    u64 chunk_bytes = 0;     // of one guest range; there are layers.chunks() of them, layers.stride apart
    u64 bytes = 0;           // from the first byte to the last
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = 0;
    u32 width = 0, height = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::map<std::pair<u32, u32>, VkImageView> views; // attachment views by (first layer, layers)
    VkDeviceSize image_size = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    // Multisampled surfaces: `width` x `height` count the guest's texels (one per sample); the image
    // has width >> x_log2 pixels a row. `flat` is the single-sample image the buffer copies use, and
    // the samples move between the two (gpu/vk/ms_copy.h).
    SampleCell cell;
    SampleKind kind = SampleKind::Float;
    VkImage flat = VK_NULL_HANDLE;
    VkDeviceMemory flat_memory = VK_NULL_HANDLE;
    std::vector<SampleCopier::Side> ms_side, flat_side; // by layer
    std::vector<u8> shadow;  // the guest ranges, one after another, as NEXUS last uploaded or wrote back
    bool known = false;      // `shadow` holds them
    bool dirty = false;      // the image is newer than guest memory
    u64 last_use = 0;
    // during one operation
    bool upload = false;
    VkDeviceSize staging_offset = 0, stencil_offset = 0;
};

class SurfaceCache {
public:
    explicit SurfaceCache(Device& dev) : dev_(dev), copier_(dev) {}
    SampleCopier& copier() { return copier_; }
    ~SurfaceCache();
    SurfaceCache(const SurfaceCache&) = delete;
    SurfaceCache& operator=(const SurfaceCache&) = delete;

    // The cached surface for a description in address space `as_id`, created when new.
    std::string Get(u64 as_id, const ColorSurface& c, SampleCell cell, CachedSurface*& out);
    std::string Get(u64 as_id, const DepthSurface& z, SampleCell cell, CachedSurface*& out);
    // A framebuffer for `pass` over layers [first, first + count) of the surfaces (cached).
    std::string Framebuffer(VkRenderPass pass, const std::vector<CachedSurface*>& s, u32 w, u32 h, u32 first, u32 count, VkFramebuffer& out);
    // Writes back the dirty surfaces of `as` that overlap [lo, hi) (all of them by default).
    std::string Flush(AddressSpace& as, u64 lo = 0, u64 hi = ~u64{0});
    bool any_dirty() const { return dirty_count_ != 0; }
    bool flushing() const { return flushing_; }
    // Drops every surface of an address space that is going away (dirty ones are lost with it).
    void Forget(u64 as_id);
    // Starts an operation: surfaces used from here on are kept from eviction until the next one.
    void BeginOperation() { ++serial_; }
    // Evicts the least recently used clean surfaces while the images exceed the budget.
    void Trim();

    struct Stats {
        u64 created = 0, reused = 0;          // Get: new images, cache hits
        u64 uploads = 0, unchanged = 0;       // clean surfaces whose guest bytes differed / matched
        u64 write_backs = 0, flushes = 0;     // surfaces written back; Flush calls that wrote any
        u64 evictions = 0;
        size_t surfaces = 0;
        u64 image_bytes = 0;
    };
    Stats stats() const;
    void MarkDirty(CachedSurface* s) { if (!s->dirty) { s->dirty = true; ++dirty_count_; } }
    void CountCompare(bool changed) { changed ? ++stats_.uploads : ++stats_.unchanged; }

    static constexpr u64 kBudget = u64{1} << 30; // image memory kept for clean surfaces (1 GiB)

private:
    std::string Create(CachedSurface& s);
    std::string MakeView(VkImage image, VkFormat format, VkImageAspectFlags aspect, u32 first, u32 count, VkImageView& out);
    std::string Get(std::vector<u64> key, CachedSurface&& fresh, CachedSurface*& out);
    void DestroySurface(CachedSurface& s);
    Device& dev_;
    SampleCopier copier_;
    std::map<std::vector<u64>, std::unique_ptr<CachedSurface>> surfaces_;
    std::map<std::vector<u64>, VkFramebuffer> framebuffers_; // (pass, views..., w, h, layers)
    u64 serial_ = 0, dirty_count_ = 0, image_bytes_ = 0;
    bool flushing_ = false;
    Stats stats_;
};

// The render targets of one draw or clear.
class SurfaceSet {
public:
    SurfaceSet(Device& dev, SurfaceCache& cache) : dev_(dev), cache_(cache) {}
    ~SurfaceSet() { Destroy(); }
    SurfaceSet(const SurfaceSet&) = delete;
    SurfaceSet& operator=(const SurfaceSet&) = delete;

    // Reads the targets the registers describe: colour targets at the CT_SELECT positions in
    // `positions` (all of them when empty and `all_colors`), and the depth target when `depth`.
    std::string Read(const u32* regs, bool all_colors, const std::vector<u32>& positions, bool depth);
    // The layers the framebuffer covers (after Read, before Acquire; at first all of them).
    void SelectLayers(u32 first, u32 count) { first_layer = first; layer_count = count; }
    // Finds the cached images, compares clean ones with guest memory and stages the ones that
    // changed, and gets the framebuffer for `render_pass`.
    std::string Acquire(AddressSpace& as, u64 as_id, VkRenderPass render_pass);
    std::string RecordUpload(VkCommandBuffer cmd);   // changed surfaces uploaded; every surface ready to render to
    void Written();                           // after the operation: the targets are dirty
    void Destroy();

    std::vector<ColorSurface> colors;
    bool has_depth = false;
    DepthSurface depth;
    SampleCell cell;                         // SET_ANTI_ALIAS: samples per pixel of every target
    u32 width = 0, height = 0;               // framebuffer, in pixels: the smallest target
    u32 layers = 1;                          // of the target with the fewest
    u32 first_layer = 0, layer_count = 1;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    u64 uploaded_bytes = 0;                  // this operation's uploads

private:
    Device& dev_;
    SurfaceCache& cache_;
    std::vector<CachedSurface*> color_surfaces_;
    CachedSurface* depth_surface_ = nullptr;
    Device::Buffer staging_;
};

} // namespace nexus::gpu::vk
