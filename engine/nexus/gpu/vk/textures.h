// SPDX-License-Identifier: GPL-3.0-or-later
// The textures and samplers of one draw or compute launch: each texture handle a compiled program
// uses is resolved to its header (TIC) and sampler (TSC), planned (gpu/vk/texture_plan.h), read
// from guest memory with all its levels and layers, uploaded, and bound as a combined image
// sampler at the program's binding. Samplers are cached by the renderer. Original NEXUS code.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "gpu/renderer.h"
#include "gpu/vk/device.h"
#include "gpu/vk/texture_plan.h"

namespace nexus::gpu::vk {

// The flat companion of a multisampled texture image, and the views the samples are copied through
// (gpu/vk/ms_copy.h), one pair for each layer.
struct MsTexture {
    VkImage flat = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::vector<SampleCopier::Side> ms, flats;
};

// Textures kept on the device between draws and launches. Each entry is one image for one piece
// of guest memory (address space, address, format, type, size, levels, layers) with a copy of the
// guest bytes it was made from. A draw reads the texture's guest memory as before (the read writes
// back render targets first, gpu/vk/surfaces.h) and compares it with that copy: the same bytes
// reuse the image, with no conversion, staging or upload; different bytes are uploaded again into
// the same image. So a change by the CPU, a copy, a compute shader or a render target is always
// seen, and nothing depends on tracking writes. Views (swizzle, levels, view type) are kept per
// entry. Least recently used entries go when the images pass `budget` bytes. Original NEXUS code.
class TextureCache {
public:
    struct Entry {
        std::vector<u64> key;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
        std::vector<u8> shadow;           // the guest bytes the image holds
        bool initialised = false;         // has been uploaded at least once (layout SHADER_READ_ONLY)
        std::map<std::vector<u64>, VkImageView> views;
        MsTexture ms;
        u64 last_use = 0;
    };
    explicit TextureCache(Device& dev, VkDeviceSize budget = VkDeviceSize{512} << 20) : dev_(dev), budget_(budget) {}
    ~TextureCache();
    TextureCache(const TextureCache&) = delete;
    TextureCache& operator=(const TextureCache&) = delete;

    static std::vector<u64> Key(u64 as_id, const TexturePlan& p);
    Entry* Find(const std::vector<u64>& key);
    // A new entry, after making room (entries used in operation `tick` are kept).
    Entry* Insert(std::vector<u64> key, u64 tick);
    void Erase(const std::vector<u64>& key);
    void Forget(u64 as_id);    // an address space has gone
    void Clear();
    u64 Tick() { return ++tick_; }

    u64 hits = 0, uploads = 0, creates = 0, evictions = 0;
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
};

class TextureSet {
public:
    // With a cache, images come from it and stay there (see TextureCache); without, they are made
    // for this operation and destroyed with it.
    TextureSet(Device& dev, SampleCopier& copier, TextureCache* cache = nullptr, u64 as_id = 0) : dev_(dev), copier_(copier), cache_(cache), as_id_(as_id) {}
    ~TextureSet() { Destroy(); }
    TextureSet(const TextureSet&) = delete;
    TextureSet& operator=(const TextureSet&) = delete;

    // Plans every texture `sh` uses. `regs` are the engine's registers (texture pools, bindless
    // slot); `sampler_via_header` as for ReadTextureDescriptors.
    std::string Add(const shader::CompiledShader& sh, VkShaderStageFlagBits stage, const u32* regs, const ConstantBufferBinding* cbufs,
                    AddressSpace& as, int sampler_via_header = -1);
    // Reads the textures from guest memory and creates the images, views and samplers.
    std::string Create(AddressSpace& as, std::map<std::vector<u32>, VkSampler>& samplers);
    // Upload commands; the images end in SHADER_READ_ONLY_OPTIMAL for `dst_stages`.
    std::string RecordUpload(VkCommandBuffer cmd, VkPipelineStageFlags dst_stages);
    void AddLayoutBindings(std::vector<VkDescriptorSetLayoutBinding>& out) const;
    // Descriptor writes into `set`; `infos` must stay alive until the writes are made.
    void AddWrites(VkDescriptorSet set, std::vector<VkDescriptorImageInfo>& infos, std::vector<VkWriteDescriptorSet>& writes) const;
    void Destroy();
    bool uploads() const; // RecordUpload has something to record
    size_t size() const { return texs_.size(); }
    u32 buffers() const; // how many are texel buffers (UNIFORM_TEXEL_BUFFER descriptors)

private:
    struct Tex {
        u32 binding = 0;
        VkShaderStageFlagBits stage = VK_SHADER_STAGE_VERTEX_BIT;
        TexturePlan plan;
        VkSamplerCreateInfo sci{};
        std::vector<u32> sampler_key;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkDeviceSize staging_offset = 0;
        bool upload = true;   // the image's contents are uploaded in RecordUpload
        bool cached = false;  // the image and view belong to the cache
        bool initialised = false; // a cached image already in SHADER_READ_ONLY_OPTIMAL
        std::vector<u8> guest;    // read in Create, for the upload
        MsTexture ms;             // multisampled: the cache entry's, or this operation's own
        Device::Buffer data;      // a texel buffer's bytes, and its view
        VkBufferView buffer_view = VK_NULL_HANDLE;
    };
    Device& dev_;
    SampleCopier& copier_;
    TextureCache* cache_;
    u64 as_id_;
    bool recorded_ = false;
    std::vector<Tex> texs_;
    Device::Buffer staging_;
};

} // namespace nexus::gpu::vk
