// SPDX-License-Identifier: GPL-3.0-or-later
// Textures whose handles are known only when a program runs: a game's programs take them from a table of materials in memory, by a
// number that comes with each instance (Ocarina of Time on the Switch 2 draws its world so). One descriptor set for all of them (set 1):
//   0  the images with their samplers, shader::ir::kPoolSlots of them
//   1  a table from handles and kinds of image to numbers there (shader::ir::PoolPlacesOf: each has two possible places)
//   2  where programs leave the handles that are not in the table
// So nothing has to be known about where a game keeps its handles, and only textures that something reads are taken in: they are there
// from the next batch or two on, and until then the program reads zeros. Original NEXUS code.
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "gpu/shader/ir.h"
#include "gpu/vk/device.h"
#include "gpu/vk/textures.h"

namespace nexus::gpu::vk {

class TexturePool {
public:
    TexturePool(Device& dev, TextureCache& textures, SurfaceCache& surfaces) : dev_(dev), textures_(textures), surfaces_(surfaces) {}
    ~TexturePool();
    TexturePool(const TexturePool&) = delete;
    TexturePool& operator=(const TexturePool&) = delete;

    // Before an operation (outside of a render pass) whose programs use the pool: what was asked for is taken in, what changed is
    // renewed. `regs`: the engine's registers, with the pools of headers and samplers. `problem` as Renderer::TextureProblem.
    std::string Prepare(AddressSpace& as, const u32* regs, int sampler_via_header, std::map<std::vector<u32>, VkSampler>& samplers,
                        const std::function<std::string(const u32*, const shader::ir::TexBinding&)>& problem);
    VkDescriptorSet set() const { return set_; }
    void Forget(); // everything (its address space goes)
    size_t size() const { return members_.size(); }
    u64 asked = 0, renewed = 0, full = 0; // handles that programs left; looks at all members; times that there was no room

private:
    struct Member { u32 slot = shader::ir::kPoolNone; VkImageView view = VK_NULL_HANDLE; VkSampler sampler = VK_NULL_HANDLE; };
    std::string Begin();
    std::string Renew(AddressSpace& as, const u32* regs, int sampler_via_header, std::map<std::vector<u32>, VkSampler>& samplers,
                      const std::function<std::string(const u32*, const shader::ir::TexBinding&)>& problem);
    bool Place(u32 handle, u32 kind, u32 slot); // into the table
    void Leave(u32 slot);                       // it is free again when recorded work is done
    Device& dev_;
    TextureCache& textures_;
    SurfaceCache& surfaces_;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSet set_ = VK_NULL_HANDLE;
    Device::Buffer table_, misses_;
    std::vector<u32> places_;       // what the table is to hold
    std::set<u32> changed_;         // places that the card does not have yet
    std::map<std::pair<u32, u32>, Member> members_; // by handle and kind
    std::shared_ptr<std::vector<u32>> free_; // slots
    const AddressSpace* as_ = nullptr;
    u64 heads_ = 0, heads_size_ = 0, batch_ = ~u64{0}, era_ = 0;
    AddressSpace::Stamp heads_stamp_;
    SurfaceCache::News seen_;
    bool fresh_ = false;            // members that were never looked at
};

} // namespace nexus::gpu::vk
