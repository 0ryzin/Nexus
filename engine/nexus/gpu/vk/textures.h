// SPDX-License-Identifier: GPL-3.0-or-later
// The textures and samplers of one draw or compute launch: each texture handle a compiled program
// uses is resolved to its header (TIC) and sampler (TSC), planned (gpu/vk/texture_plan.h), read
// from guest memory with all its levels and layers, uploaded, and bound as a combined image
// sampler at the program's binding. Samplers are cached by the renderer. Original NEXUS code.
#pragma once

#include <memory>
#include <unordered_map>
#include <array>
#include <map>
#include <string>
#include <vector>

#include "gpu/renderer.h"
#include "gpu/vk/device.h"
#include "gpu/vk/surfaces.h"
#include "gpu/vk/texture_plan.h"

namespace nexus::gpu::vk {

// The flat companion of a multisampled texture image, and the views the samples are copied through
// (gpu/vk/ms_copy.h), one pair for each layer.
struct MsTexture {
    VkImage flat = VK_NULL_HANDLE;
    ImageMemory memory;
    std::vector<SampleCopier::Side> ms, flats;
};

// Textures kept on the device between draws and launches. Each entry is one image for one piece
// of guest memory (address space, address, format, type, size, levels, layers) with a copy of the
// guest bytes it was made from. A draw reads the texture's guest memory (the read writes back render
// targets first, gpu/vk/surfaces.h) and compares it with that copy: the same bytes reuse the image,
// with no conversion, staging or upload; different bytes are uploaded again into the same image. So a
// change by the CPU, a copy, a compute shader or a render target is always seen. Where guest memory can
// be watched (GuestMemory::Watch) it is only read again after something was written there.
//
// Render targets that are newer than guest memory and match levels and layers of the texture exactly
// (place, tiling, element size) are copied from their image to the texture's on the device, and stay as
// they are: the usual frame draws into a target and then samples it, and no byte passes through guest
// memory. Anything else over the texture takes the way through guest memory.
//
// Views (swizzle, levels, view type) are kept per entry. Least recently used entries go when the
// images pass `budget` bytes. Original NEXUS code.
// Levels or layers of a texture that are a render target's image.
struct TextureSource {
    CachedSurface* surface = nullptr;
    u64 id = 0, writes = 0;           // of the surface when it was copied
    u32 level = 0, layer = 0, surface_layer = 0;
    bool SamePart(const TextureSource& o) const { return level == o.level && layer == o.layer; }
    bool operator==(const TextureSource& o) const { return SamePart(o) && id == o.id && writes == o.writes && surface_layer == o.surface_layer; }
};

struct KnownTexture;
class TextureCache {
public:
    struct Entry {
        std::vector<u64> key;
        VkImage image = VK_NULL_HANDLE;
        ImageMemory memory;
        VkDeviceSize bytes = 0;
        std::array<u64, 2> seen{};        // QuickHash::Of the guest bytes the image holds (zeros for `sources`)
        GuestStamp stamp;                 // of those bytes
        std::vector<TextureSource> sources; // the parts copied from render targets
        bool initialised = false;         // has been uploaded at least once (layout SHADER_READ_ONLY)
        std::map<std::vector<u64>, VkImageView> views;
        MsTexture ms;
        u64 last_use = 0;
    };
    explicit TextureCache(Device& dev, VkDeviceSize budget = VkDeviceSize{512} << 20) : dev_(dev), budget_(budget) {}
    ~TextureCache();
    TextureCache(const TextureCache&) = delete;
    TextureCache& operator=(const TextureCache&) = delete;

    // What a pair of descriptors (and the way a program reads them) came to, so that it is worked out once.
    using KnownKey = std::array<u32, 18>;
    std::shared_ptr<const KnownTexture> Known(const KnownKey& k) const;
    void Know(const KnownKey& k, std::shared_ptr<const KnownTexture> t);
    u64 era() const { return era_; } // changes when an entry goes: pointers to entries are good within one
    u64 sampler_era = 1;             // the same for the samplers (their owner counts it)

    static std::vector<u64> Key(u64 as_id, const TexturePlan& p);
    Entry* Find(const std::vector<u64>& key);
    // A new entry, after making room (entries used in operation `tick` are kept).
    Entry* Insert(std::vector<u64> key, u64 tick);
    void Erase(const std::vector<u64>& key);
    void Forget(u64 as_id);    // an address space has gone
    void Clear();
    u64 Tick() { return ++tick_; }

    u64 same_targets = 0; // of the looks: all of it copies of targets that are the same as before
    u64 hits = 0, watched = 0 /* of the hits: without reading guest memory */, uploads = 0, creates = 0, evictions = 0;
    size_t entries() const { return entries_.size(); }
    VkDeviceSize bytes() const { return bytes_; }
    void Account(Entry& e, VkDeviceSize b) { e.bytes = b; bytes_ += b; }
    VkDeviceSize budget() const { return budget_; }
    void set_budget(VkDeviceSize b) { budget_ = b; }

private:
    void Release(Entry& e);
    Device& dev_;
    VkDeviceSize budget_, bytes_ = 0;
    u64 tick_ = 0;
    std::map<std::vector<u64>, Entry> entries_;
    struct Mix { size_t operator()(const KnownKey& k) const { u64 h = 0x9E3779B97F4A7C15ull; for (size_t i = 0; i < k.size(); i += 2) h = (h ^ (u64{k[i]} | u64{k[i + 1]} << 32)) * 0xBF58476D1CE4E5B9ull, h ^= h >> 29; return h; } };
    std::unordered_map<KnownKey, std::shared_ptr<const KnownTexture>, Mix> known_;
    u64 era_ = 1;
};

struct KnownTexture {
    TexturePlan plan;
    SamplerPlan sampling;
    std::vector<u32> sampler_key;
    std::vector<std::string> notices;
    // Where it was found last (only the renderer's thread looks)
    mutable TextureCache::Entry* entry = nullptr; // good within `era`
    mutable u64 era = 0, sampler_era = 0, at_generation = 0;
    mutable VkImageView view = VK_NULL_HANDLE;
    mutable VkSampler sampler = VK_NULL_HANDLE;
    mutable AddressSpace::Place at; // in the address space's generation `at_generation`
    mutable std::vector<AddressSpace::Place> pieces; // the same, when it is in several
    mutable const GuestMemory* memory = nullptr;     // the one that all of it is in (none: several)
    mutable SurfaceCache::News seen;                 // when it was as it is last
    mutable u64 matched_at = 0;                      // the address space's generation when all of `entry` was matched with targets (0: not)
    mutable VkFormat format = VK_FORMAT_UNDEFINED;   // `entry`'s: a depth texture takes that of the target it is copied from
};

// Seven texels of a volume, as they are in memory, for a report.
std::string TextureTexels(AddressSpace& as, u64 address, const BlockLinear& bl, u32 texel_bytes, u32 depth);

class TextureSet {
public:
    // With a cache, images come from it and stay there (see TextureCache); without, they are made
    // for this operation and destroyed with it.
    TextureSet(Device& dev, SampleCopier& copier, TextureCache* cache = nullptr, SurfaceCache* surfaces = nullptr, u64 as_id = 0)
        : dev_(dev), copier_(copier), cache_(cache), surfaces_(surfaces), as_id_(as_id) {}
    std::vector<std::string> notices; // what was done without (Renderer::notices)
    static inline VkDeviceSize most_at_once = VkDeviceSize{256} << 20; // bytes that are uploaded in one go
    ~TextureSet() { Destroy(); }
    TextureSet(const TextureSet&) = delete;
    TextureSet& operator=(const TextureSet&) = delete;

    // Plans every texture `sh` uses. `regs` are the engine's registers (texture pools, bindless
    // slot); `sampler_via_header` as for ReadTextureDescriptors.
    std::string Add(const shader::CompiledShader& sh, VkShaderStageFlagBits stage, const u32* regs, const ConstantBufferBinding* cbufs,
                    AddressSpace& as, int sampler_via_header = -1, const ReadDescriptors* read = nullptr);
    // Reads the textures from guest memory and creates the images, views and samplers.
    std::string Create(AddressSpace& as, std::map<std::vector<u32>, VkSampler>& samplers);
    // One texture by itself, of floats (TexturePool): "" or why it cannot be. Each tells what Create made of them.
    std::string AddPooled(const TextureDescriptors& d, const shader::ir::TexBinding& use, u32 number);
    template <typename F> void Each(F&& f) const { for (const Item& t : items_) f(t.binding, t.view, t.sampler); }
    bool whole = false; // for a report: each texture is looked at for itself (Describe and the rest know only those)
    // Upload commands; the images end in SHADER_READ_ONLY_OPTIMAL for `dst_stages`.
    std::string RecordUpload(VkCommandBuffer cmd, VkPipelineStageFlags dst_stages);
    void AddLayoutBindings(std::vector<VkDescriptorSetLayoutBinding>& out) const;
    // Descriptor writes into `set`; `infos` must stay alive until the writes are made.
    void AddWrites(VkDescriptorSet set, std::vector<VkDescriptorImageInfo>& infos, std::vector<VkWriteDescriptorSet>& writes) const;
    void Destroy();
    std::string Contents(AddressSpace& as) const; // how much of what is in memory for each is not 0, and whether its image is that
    std::string Volumes(AddressSpace& as) const; // some texels, as they are in memory, of the volumes among them
    std::string Describe() const; // for SceneLog: where they are, their formats and sizes
    void Recorded(); // after the operation: buffers that its programs read in place are noted
    bool uploads() const; // RecordUpload has something to record
    size_t size() const { return items_.size(); }
    u32 buffers() const; // how many are texel buffers (UNIFORM_TEXEL_BUFFER descriptors)

private:
    // What is bound. Most are there as they were at the last draw (Quick): nothing more is needed for those.
    struct Item {
        u32 binding = 0;
        VkShaderStageFlagBits stage = VK_SHADER_STAGE_VERTEX_BIT;
        const KnownTexture* known = nullptr;
        bool buffer = false;
        VkImageView view = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkBufferView buffer_view = VK_NULL_HANDLE; // (the device keeps it)
    };
    struct Planned final : PlannedTextures { // (ReadDescriptors::planned)
        const TextureCache* cache = nullptr;
        u64 as_id = 0;
        const shader::CompiledShader* shader = nullptr;
        std::vector<Item> items;
        std::vector<std::shared_ptr<const KnownTexture>> known;
        std::vector<std::string> notices;
    };
    bool Quick(Item& t, AddressSpace& as, u64 tick);
    std::string BindBuffer(Item& t, AddressSpace& as);
    std::vector<Item> items_;
    std::vector<std::shared_ptr<const KnownTexture>> keep_;       // of the items
    std::vector<std::shared_ptr<PlannedTextures>> planned_;       // the same
    std::vector<AddressSpace::Place> read_;                       // texel buffers that are read where they are
    std::vector<Device::Buffer> data_;                            // others' bytes
    SurfaceCache::News news_;                                     // of the memory that the last one was in
    struct Tex {
        size_t item = 0;
        const KnownTexture* known = nullptr;
        std::unique_ptr<TexturePlan> own; // the plan, when it became another one here
        const TexturePlan& plan() const { return own ? *own : known->plan; }
        TexturePlan& Own() { if (!own) own = std::make_unique<TexturePlan>(known->plan); return *own; }
        bool quick = false;               // nothing to do but to bind it
        VkImage image = VK_NULL_HANDLE;
        ImageMemory memory;
        VkImageView view = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkDeviceSize staging_offset = 0, packed_at = 0; // (`packed_at`: in the recoder's buffer)
        std::vector<u64> parts; // with device_address: where each level of each layer is for the device
        u64 device_address = 0; // the upload comes from guest memory in place (Tiler::Address); staging_offset is in its scratch buffer
        AddressSpace::Place place;
        bool upload = true;   // the image's contents are uploaded in RecordUpload
        bool cached = false;  // the image and view belong to the cache
        bool initialised = false; // a cached image already in SHADER_READ_ONLY_OPTIMAL
        std::vector<u8> guest;    // read in Create, for the upload
        std::vector<TextureSource> copies; // to be copied from render targets in RecordUpload
        std::vector<u64> key;     // of the cache entry
        MsTexture ms;             // multisampled: the cache entry's, or this operation's own
    };
    std::string Find(std::shared_ptr<const KnownTexture>& t, const TextureDescriptors& d, const shader::ir::TexBinding& as_read, shader::AttrType kind, bool rect);
    void Put(u32 binding, VkShaderStageFlagBits stage, const KnownTexture& known) { Item i; i.binding = binding; i.stage = stage; i.known = &known; i.buffer = known.plan.buffer; items_.push_back(i); }
    // The dirty render targets `over` a texture as parts of it: false if one is not exactly some of its
    // levels and layers. For a depth texture the plan's format becomes the target's.
    std::string Plan(const u32 tic[8], const u32 tsc[8], const shader::ir::TexBinding& as_read, shader::AttrType kind, bool rect, KnownTexture& out);
    bool Match(Tex& t, const AddressSpace::Place& at, const std::vector<CachedSurface*>& over, std::vector<TextureSource>& out, const char*& why) const;
    bool SameSources(const AddressSpace::Place& at, const std::vector<TextureSource>& sources) const; // those targets are dirty over `at`, and no others
    Device& dev_;
    SampleCopier& copier_;
    TextureCache* cache_;
    SurfaceCache* surfaces_;
    u64 as_id_;
    bool recorded_ = false;
    std::vector<Tex> texs_;
    Device::Buffer staging_;
    VkDeviceSize scratch_bytes_ = 0;
};

} // namespace nexus::gpu::vk
