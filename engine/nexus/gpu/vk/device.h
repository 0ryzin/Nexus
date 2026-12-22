// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan device: instance, physical device choice, the features NEXUS's shaders and renderer
// use (enabled where supported, recorded so that what is missing is reported, not assumed), one
// queue for graphics, compute and transfer, and small helpers for memory, buffers and one-time
// command buffers. Headless: presentation is added on top. Original NEXUS code.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "gpu/shader/spirv.h"
#include "gpu/vk/limits.h"
#include "gpu/vk/vk.h"

namespace nexus::gpu::vk {

struct Capabilities {
    std::string device_name, driver_name;
    u32 api_version = 0, vendor_id = 0, device_id = 0;
    VkPhysicalDeviceType type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    bool cpu = false;                     // a software rasteriser (lavapipe, SwiftShader): not GPU hardware
    // features (enabled when supported)
    bool geometry = false, tessellation = false, buffer_device_address = false, int64 = false;
    bool image_gather_extended = false, image_cube_array = false, independent_blend = false;
    VkShaderStageFlags vote_stages = 0; // stages whose programs may vote over a subgroup
    bool precise_occlusion = false, pipeline_statistics = false; // queries for the guest's counters
    bool transform_feedback = false;  // VK_EXT_transform_feedback
    bool vertex_layer = false;        // VK_EXT_shader_viewport_index_layer: layer and viewport from vertex and evaluation programs
    bool depth_clip_control = false;
    bool sample_rate_shading = false, alpha_to_one = false;
    // VK_EXT_sample_locations: the sample counts whose positions can be set
    bool sample_locations = false;
    VkSampleCountFlags sample_location_counts = 0;
    bool smooth_lines = false;        // VK_EXT_line_rasterization smoothLines  // VK_EXT_depth_clip_control (the -1..1 clip depth range)
    bool depth_clamp = false, multi_viewport = false, sampler_anisotropy = false, logic_op = false;
    bool fill_mode_non_solid = false, wide_lines = false, large_points = false, clip_distance = false;
    bool fragment_stores_and_atomics = false, vertex_stores_and_atomics = false;
    bool texture_bc = false, texture_astc_ldr = false, texture_etc2 = false, mirror_clamp_to_edge = false;
    // float controls (Vulkan 1.2)
    bool denorm_preserve32 = false, denorm_flush32 = false, signed_zero_inf_nan32 = false;
    shader::DenormMode denorm_mode = shader::DenormMode::Unspecified; // what NEXUS's modules ask for
    DeviceLimits limits;                  // checked before guest work is submitted (gpu/vk/limits.h)
    // VK_EXT_external_memory_host: guest memory used in place (gpu/vk/guest_memory_view.h)
    bool host_import = false;
    u64 host_import_align = 0;            // minImportedHostPointerAlignment
    u64 max_allocation = 0;               // maxMemoryAllocationSize (Vulkan 1.1)
};

struct DeviceOptions {
    std::string prefer;        // a substring of the device name to choose (NEXUS_VK_DEVICE)
    bool validation = false;   // enable VK_LAYER_KHRONOS_validation when present
    bool host_import = true;   // use VK_EXT_external_memory_host when present (NEXUS_VK_HOST_IMPORT=0 turns it off)
    // Presentation (gpu/vk/presenter.h): these instance extensions (VK_KHR_surface and the window
    // system's surface extension) and VK_KHR_swapchain. Creation fails if the driver lacks them.
    std::vector<const char*> instance_extensions;
    bool swapchain = false;
};

class Device {
public:
    // Creates the instance and device. Returns null and sets `why` when Vulkan 1.2 is not available.
    static std::unique_ptr<Device> Create(const DeviceOptions& opt, std::string& why);
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    const Functions& fn() const { return f_; }
    // VK_EXT_transform_feedback's commands (when caps().transform_feedback)
    struct FeedbackFunctions {
        PFN_vkCmdBindTransformFeedbackBuffersEXT bind = nullptr;
        PFN_vkCmdBeginTransformFeedbackEXT begin = nullptr;
        PFN_vkCmdEndTransformFeedbackEXT end = nullptr;
    };
    const FeedbackFunctions& feedback() const { return feedback_; }
    VkDevice device() const { return device_; }
    VkInstance instance() const { return instance_; }
    VkPhysicalDevice physical() const { return phys_; }
    VkQueue queue() const { return queue_; }
    u32 queue_family() const { return family_; }
    const Capabilities& caps() const { return caps_; }

    // Memory type with all of `want` among `bits`, or ~0u.
    u32 MemoryType(u32 bits, VkMemoryPropertyFlags want) const;

    // A buffer with its own memory (host-visible and mapped when `host`).
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* map = nullptr;
        VkDeviceSize size = 0;
        VkDeviceAddress address = 0; // when created with a device address
    };
    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host, Buffer& out, std::string& why);
    // A storage buffer with a device address over host memory, used in place (no copy): `host`
    // and `size` must be multiples of caps().host_import_align, and the memory must outlive the
    // buffer. Only host-coherent memory types are used. Needs caps().host_import.
    bool ImportHost(void* host, VkDeviceSize size, Buffer& out, std::string& why);
    void DestroyBuffer(Buffer& b);

    // The driver's pipeline cache: every pipeline is made with it. UsePipelineCache starts from data an
    // earlier run got (false with `why`: another device or driver, or not such data).
    VkPipelineCache pipeline_cache() const { return pipeline_cache_; }
    bool UsePipelineCache(const std::vector<u8>& data, std::string& why);
    std::vector<u8> PipelineCacheData() const;

    // The batch: work is recorded into one command buffer that is submitted only by Flush (the
    // renderer's synchronisation points, or when the host needs results). Work recorded after other
    // work waits for all of it (a full memory barrier), as separate submissions did. While a batch
    // is open, DestroyBuffer and Defer hold their work until it has completed.
    template <typename F> bool Record(F&& record, std::string& why) {
        if (!open_) {
            if (!BeginOneTime(why)) return false;
            open_ = true;
        } else {
            Serialise();
        }
        record(cmd_);
        if (++recorded_ >= kMaxBatch) return Flush(why);
        return true;
    }
    // Records, then submits everything recorded and waits.
    template <typename F> bool Submit(F&& record, std::string& why) { return Record(record, why) && Flush(why); }
    // Submits the batch (if any), waits, then runs the deferred work.
    bool Flush(std::string& why);
    // Runs `f` once the open batch has completed, or now when none is open.
    void Defer(std::function<void()> f);
    bool batch_open() const { return open_; }
    u64 batches() const { return batches_; } // batches submitted
    static constexpr u32 kMaxBatch = 256;     // operations in one batch at most

private:
    Device() = default;
    bool BeginOneTime(std::string& why);
    bool EndOneTime(std::string& why);
    void Serialise();
    void DestroyBufferNow(Buffer& b);
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    bool open_ = false;
    u32 recorded_ = 0;
    u64 batches_ = 0;
    std::vector<std::function<void()>> deferred_;

    Functions f_;
    FeedbackFunctions feedback_;
    PFN_vkGetMemoryHostPointerPropertiesEXT host_pointer_props_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    u32 family_ = 0;
    VkPhysicalDeviceMemoryProperties memory_{};
    Capabilities caps_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
};

} // namespace nexus::gpu::vk
