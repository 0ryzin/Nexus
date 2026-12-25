// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/limits.h"

#include <algorithm>

namespace nexus::gpu::vk {

DeviceLimits DeviceLimits::From(const VkPhysicalDeviceLimits& l) {
    DeviceLimits d;
    for (int k = 0; k < 3; ++k) {
        d.workgroup_size[k] = l.maxComputeWorkGroupSize[k];
        d.workgroup_count[k] = l.maxComputeWorkGroupCount[k];
    }
    d.workgroup_invocations = l.maxComputeWorkGroupInvocations;
    d.shared_bytes = l.maxComputeSharedMemorySize;
    d.stage_uniform_buffers = l.maxPerStageDescriptorUniformBuffers;
    d.stage_storage_buffers = l.maxPerStageDescriptorStorageBuffers;
    d.stage_samplers = l.maxPerStageDescriptorSamplers;
    d.stage_sampled_images = l.maxPerStageDescriptorSampledImages;
    d.stage_resources = l.maxPerStageResources;
    d.set_uniform_buffers = l.maxDescriptorSetUniformBuffers;
    d.set_storage_buffers = l.maxDescriptorSetStorageBuffers;
    d.set_samplers = l.maxDescriptorSetSamplers;
    d.set_sampled_images = l.maxDescriptorSetSampledImages;
    d.framebuffer_width = l.maxFramebufferWidth;
    d.framebuffer_height = l.maxFramebufferHeight;
    d.framebuffer_layers = std::min(l.maxFramebufferLayers, l.maxImageArrayLayers);
    d.texel_buffer_align = static_cast<u32>(std::max<VkDeviceSize>(l.minTexelBufferOffsetAlignment, 1));
    d.texel_buffer_elements = l.maxTexelBufferElements;
    d.max_lod_bias = l.maxSamplerLodBias;
    return d;
}

namespace {
std::string Over(const std::string& what, u64 asked, const char* limit, u64 device) {
    return what + " " + std::to_string(asked) + " is more than the device's " + limit + " (" + std::to_string(device) + ")";
}
} // namespace

std::string CheckStageResources(const char* stage, const StageResources& r, const DeviceLimits& l) {
    const std::string s = std::string(stage) + ": ";
    if (r.uniform_buffers > l.stage_uniform_buffers) return Over(s + "constant buffers", r.uniform_buffers, "maxPerStageDescriptorUniformBuffers", l.stage_uniform_buffers);
    if (r.storage_buffers > l.stage_storage_buffers) return Over(s + "storage buffers", r.storage_buffers, "maxPerStageDescriptorStorageBuffers", l.stage_storage_buffers);
    if (r.textures > l.stage_samplers) return Over(s + "textures", r.textures, "maxPerStageDescriptorSamplers", l.stage_samplers);
    if (r.textures > l.stage_sampled_images) return Over(s + "textures", r.textures, "maxPerStageDescriptorSampledImages", l.stage_sampled_images);
    const u64 all = u64{r.uniform_buffers} + r.storage_buffers + r.textures;
    if (all > l.stage_resources) return Over(s + "resources", all, "maxPerStageResources", l.stage_resources);
    return {};
}

std::string CheckSetResources(const StageResources& t, const DeviceLimits& l) {
    if (t.uniform_buffers > l.set_uniform_buffers) return Over("constant buffers in the pipeline", t.uniform_buffers, "maxDescriptorSetUniformBuffers", l.set_uniform_buffers);
    if (t.storage_buffers > l.set_storage_buffers) return Over("storage buffers in the pipeline", t.storage_buffers, "maxDescriptorSetStorageBuffers", l.set_storage_buffers);
    if (t.textures > l.set_samplers) return Over("textures in the pipeline", t.textures, "maxDescriptorSetSamplers", l.set_samplers);
    if (t.textures > l.set_sampled_images) return Over("textures in the pipeline", t.textures, "maxDescriptorSetSampledImages", l.set_sampled_images);
    return {};
}

std::string CheckComputeShape(const ComputeShape& s, const DeviceLimits& l) {
    static const char* const kDim[3] = {"x", "y", "z"};
    for (int k = 0; k < 3; ++k)
        if (!s.block[k]) return std::string("a compute block with no threads in ") + kDim[k] + " (guest error)";
    for (int k = 0; k < 3; ++k)
        if (s.block[k] > l.workgroup_size[k])
            return Over(std::string("compute block size in ") + kDim[k], s.block[k], "maxComputeWorkGroupSize", l.workgroup_size[k]);
    const u64 threads = u64{s.block[0]} * s.block[1] * s.block[2];
    if (threads > l.workgroup_invocations) return Over("compute block of threads", threads, "maxComputeWorkGroupInvocations", l.workgroup_invocations);
    if (s.shared_bytes > l.shared_bytes) return Over("compute shared memory of bytes", s.shared_bytes, "maxComputeSharedMemorySize", l.shared_bytes);
    return {};
}

std::vector<DispatchPart> SplitGrid(const u32 grid[3], const u32 max[3]) {
    std::vector<DispatchPart> parts;
    if (!grid[0] || !grid[1] || !grid[2] || !max[0] || !max[1] || !max[2]) return parts;
    for (u32 z = 0; z < grid[2]; z += std::min(grid[2] - z, max[2]))
        for (u32 y = 0; y < grid[1]; y += std::min(grid[1] - y, max[1]))
            for (u32 x = 0; x < grid[0]; x += std::min(grid[0] - x, max[0]))
                parts.push_back({{x, y, z}, {std::min(grid[0] - x, max[0]), std::min(grid[1] - y, max[1]), std::min(grid[2] - z, max[2])}});
    return parts;
}

} // namespace nexus::gpu::vk
