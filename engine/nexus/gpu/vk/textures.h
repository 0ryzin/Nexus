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

class TextureSet {
public:
    explicit TextureSet(Device& dev) : dev_(dev) {}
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
    void RecordUpload(VkCommandBuffer cmd, VkPipelineStageFlags dst_stages);
    void AddLayoutBindings(std::vector<VkDescriptorSetLayoutBinding>& out) const;
    // Descriptor writes into `set`; `infos` must stay alive until the writes are made.
    void AddWrites(VkDescriptorSet set, std::vector<VkDescriptorImageInfo>& infos, std::vector<VkWriteDescriptorSet>& writes) const;
    void Destroy();
    size_t size() const { return texs_.size(); }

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
    };
    Device& dev_;
    std::vector<Tex> texs_;
    Device::Buffer staging_;
};

} // namespace nexus::gpu::vk
