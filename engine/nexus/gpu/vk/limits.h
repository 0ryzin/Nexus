// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: checks of guest work against the Vulkan device's limits, before it is submitted.
//
// The checks are pure functions over DeviceLimits (copied from VkPhysicalDeviceLimits), so tests
// can give them any limits. Work that exceeds a limit is either split (a compute grid larger than
// maxComputeWorkGroupCount runs as several vkCmdDispatchBase calls) or refused with a message that
// names the limit, the value asked for and the device's value. Nothing is submitted that the
// device does not allow.
#pragma once

#include <string>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "common/types.h"

namespace nexus::gpu::vk {

// A mappable, coherent kind of memory: one that the processor writes and the device reads, or (`read`) the other way round, which should be
// cached by the processor. The first that fits: Vulkan lists a kind before those with more properties. ~0: none.
inline u32 PickHostMemory(const VkPhysicalDeviceMemoryProperties& m, u32 bits, bool read) {
    constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    kNot = VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
    for (const VkMemoryPropertyFlags want : {read ? kHost | VK_MEMORY_PROPERTY_HOST_CACHED_BIT : kHost, kHost})
        for (u32 i = 0; i < m.memoryTypeCount; ++i)
            if ((bits >> i & 1) && (m.memoryTypes[i].propertyFlags & want) == want && !(m.memoryTypes[i].propertyFlags & kNot)) return i;
    return ~0u;
}

struct DeviceLimits {
    u32 workgroup_size[3] = {};      // maxComputeWorkGroupSize
    u32 workgroup_invocations = 0;   // maxComputeWorkGroupInvocations
    u32 workgroup_count[3] = {};     // maxComputeWorkGroupCount
    u32 shared_bytes = 0;            // maxComputeSharedMemorySize
    u32 stage_uniform_buffers = 0;   // maxPerStageDescriptorUniformBuffers
    u32 stage_storage_buffers = 0;   // maxPerStageDescriptorStorageBuffers
    u32 stage_samplers = 0;          // maxPerStageDescriptorSamplers
    u32 stage_sampled_images = 0;    // maxPerStageDescriptorSampledImages
    u32 stage_resources = 0;         // maxPerStageResources
    u32 set_uniform_buffers = 0;     // maxDescriptorSetUniformBuffers
    u32 set_storage_buffers = 0;     // maxDescriptorSetStorageBuffers
    u32 set_samplers = 0;            // maxDescriptorSetSamplers
    u32 set_sampled_images = 0;      // maxDescriptorSetSampledImages
    u32 framebuffer_width = 0, framebuffer_height = 0;
    u32 framebuffer_layers = 0;      // the smaller of maxFramebufferLayers and maxImageArrayLayers
    u32 texel_buffer_align = 256; // of an offset
    u32 texel_buffer_elements = 0;   // maxTexelBufferElements
    float max_lod_bias = 0;          // maxSamplerLodBias

    static DeviceLimits From(const VkPhysicalDeviceLimits& l);
};

// What one shader stage binds (one descriptor set holds every stage's resources).
struct StageResources {
    u32 uniform_buffers = 0;
    u32 storage_buffers = 0;
    u32 textures = 0;                // combined image samplers: one sampler and one sampled image each
};

// Refuses a stage, or a whole pipeline's set (the sum of its stages), the device cannot bind.
std::string CheckStageResources(const char* stage, const StageResources& r, const DeviceLimits& l);
std::string CheckSetResources(const StageResources& total, const DeviceLimits& l);

struct ComputeShape {
    u32 block[3] = {1, 1, 1};        // CTA_THREAD_DIMENSION0..2
    u32 shared_bytes = 0;            // the workgroup memory the program declares
};

// Refuses a block shape or shared memory size the device cannot run. A block with no threads is
// a guest error and is refused too. The grid is not checked here: SplitGrid handles it.
std::string CheckComputeShape(const ComputeShape& s, const DeviceLimits& l);

// One vkCmdDispatchBase: the first block and the number of blocks in each dimension.
struct DispatchPart {
    u32 base[3];
    u32 count[3];
};

// Splits a grid into dispatches of at most `max` blocks in each dimension (the program's
// WorkgroupId includes the base, so the blocks keep their indices). An empty grid, or a zero
// maximum, gives none.
std::vector<DispatchPart> SplitGrid(const u32 grid[3], const u32 max[3]);

} // namespace nexus::gpu::vk
