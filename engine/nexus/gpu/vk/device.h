// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan device: instance, physical device choice, the features NEXUS's shaders and renderer
// use (enabled where supported, recorded so that what is missing is reported, not assumed), one
// queue for graphics, compute and transfer, and small helpers for memory, buffers and one-time
// command buffers. Headless: presentation is added on top. Original NEXUS code.
#pragma once

#include <atomic>
#include <deque>
#include <mutex>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "gpu/shader/spirv.h"
#include "gpu/vk/image_memory.h"
#include "gpu/vk/limits.h"
#include "gpu/vk/recorder.h"
#include "gpu/vk/vk.h"

namespace nexus::gpu::vk {

struct Capabilities {
    std::string device_name, driver_name;
    u32 api_version = 0, vendor_id = 0, device_id = 0;
    VkPhysicalDeviceType type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    bool cpu = false;                     // a software rasteriser (lavapipe, SwiftShader): not GPU hardware
    // features (enabled when supported)
    bool geometry = false, tessellation = false, buffer_device_address = false, int64 = false, float64 = false;
    bool image_gather_extended = false, image_cube_array = false, independent_blend = false;
    VkShaderStageFlags lane_stages = 0, shuffle_stages = 0, quad_stages = 0; // subgroups whose masks can be read; shuffles; quad swaps
    VkShaderStageFlags vote_stages = 0; // stages whose programs may vote over a subgroup
    bool precise_occlusion = false, pipeline_statistics = false; // queries for the guest's counters
    bool transform_feedback = false;  // VK_EXT_transform_feedback
    bool mesh = false;                // VK_EXT_mesh_shader: task and mesh programs
    u32 mesh_shared = 0, mesh_payload = 0, mesh_vertices = 0, mesh_primitives = 0, mesh_components = 0, mesh_threads = 0; // its limits (bytes, numbers)
    bool vertex_layer = false;        // VK_EXT_shader_viewport_index_layer: layer and viewport from vertex and evaluation programs
    bool dual_source_blend = false, depth_bounds = false, depth_bias_clamp = false;
    bool provoking_vertex_last = false;   // VK_EXT_provoking_vertex, chosen for each pipeline
    bool depth_range_unrestricted = false; // VK_EXT_depth_range_unrestricted
    bool filter_minmax = false;           // samplerFilterMinmax (Vulkan 1.2)
    bool custom_border_color = false;     // VK_EXT_custom_border_color, without naming the format
    bool non_seamless_cube = false;       // VK_EXT_non_seamless_cube_map
    bool conservative_raster = false;     // VK_EXT_conservative_rasterization
    u32 max_discard_rectangles = 0;       // VK_EXT_discard_rectangles
    bool depth_clip_control = false;
    bool sample_rate_shading = false, alpha_to_one = false;
    // VK_EXT_sample_locations: the sample counts whose positions can be set
    bool sample_locations = false;
    VkSampleCountFlags sample_location_counts = 0;
    bool smooth_lines = false;        // VK_EXT_line_rasterization smoothLines  // VK_EXT_depth_clip_control (the -1..1 clip depth range)
    bool depth_clamp = false, multi_viewport = false, sampler_anisotropy = false, logic_op = false;
    bool odd_formats = true;              // small packed, 96-bit and 8-bit sRGB textures as they are where the device can (DeviceOptions)
    bool indirect = false;                // draws whose counts are in a buffer, with a first instance, and programs that can tell the first ones
    bool vertex_formats = true;           // read as the guest has them where the device can (DeviceOptions)
    u32 least_anisotropy = 0;             // DeviceOptions, as far as the device goes
    float line_widths[2] = {1.0f, 1.0f};  // with wide_lines: the narrowest and widest line
    bool fill_mode_non_solid = false, wide_lines = false, large_points = false, clip_distance = false;
    bool fragment_stores_and_atomics = false, vertex_stores_and_atomics = false;
    bool rounds_depth24 = true; // 24-bit depth is kept as such (AMD's own driver offers it on hardware that has none: Lichii)
    bool gather_nudge = false, wide_lanes = false, direct_images = false, texture_pool = false; // of shader::StageInterface
    bool robust_buffers = false; // what lies past a bound buffer's end reads as nothing
    bool recode = true; // DeviceOptions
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
    int index = -1;                       // the device with this number in the loader's list, if it can be used; -1: the best
    std::string prefer;        // a substring of the device name to choose (NEXUS_VK_DEVICE)
    bool validation = false;   // enable VK_LAYER_KHRONOS_validation when present
    u32 least_anisotropy = 0;  // for textures with mipmaps, whatever the game asks (0: as it asks)
    bool vertex_formats = true; // false: every vertex stream is widened (NEXUS_VK_VERTEX_FORMATS=0)
    bool bare = false;         // as a device without the features that NEXUS can do nearly without (NEXUS_VK_BARE=1; VulkanRenderer::notices)
    bool odd_formats = true;   // false: the texture formats that some devices lack are unpacked (NEXUS_VK_ODD_FORMATS=0)
    bool etc2 = true;          // the same for ETC2 (NEXUS_VK_ETC2=0)
    bool recode = true;        // textures that the device lacks are made into BC by it (gpu/vk/recoder.h); false: unpacked by the processor
    bool astc = true;          // use the device's ASTC support when present (NEXUS_VK_ASTC=0 turns it off: textures are unpacked)
    bool host_import = true;   // use VK_EXT_external_memory_host when present (NEXUS_VK_HOST_IMPORT=0 turns it off)
    // Presentation (gpu/vk/presenter.h): these instance extensions (VK_KHR_surface and the window
    // system's surface extension) and VK_KHR_swapchain. Creation fails if the driver lacks them.
    std::vector<const char*> instance_extensions;
    bool swapchain = false;
};

// A draw or a launch, as the report of a lost device names it.
struct DeviceMark {
    bool compute = false;
    u64 program[2]{}; // the guest addresses: vertex and pixel, or the compute program
    u32 count[3]{};   // vertices, instances; or thread blocks
    u64 key = 0;      // the pixel (else vertex) or compute shader (CompiledShader::cache_key)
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
    PFN_vkCmdDrawMeshTasksEXT draw_mesh() const { return draw_mesh_; } // (when caps().mesh)
    // For the report when the device is lost: what the driver says, and where it was by then (NVIDIA).
    std::string Fault(VkResult r);
    std::function<void(u64 key, const std::string& what)> on_suspect; // the shader that was at work when the device was lost
    void Mark(VkCommandBuffer cmd, const DeviceMark& m);
    // How long the device worked for each program, and for each kind of other work, the most first: where its time goes.
    std::string BusyMostFor() const;
    // The kind of what is recorded next (a string that stays), for BusyMostFor: of the next Record, or from here on in a command buffer.
    Device& As(const char* what) { next_ = what; return *this; }
    void From(VkCommandBuffer cmd, const char* what) { Time(cmd, Timed{2, reinterpret_cast<u64>(what)}); }
    // What a program is, for the same list: told once.
    bool Told(u64 program) const { return about_.count(program) != 0; }
    void Tell(u64 program, std::string what) { if (about_.size() < 65536) { std::lock_guard<std::mutex> g(times_lock_); about_.try_emplace(program, std::move(what)); } }
    PFN_vkCmdSetDiscardRectangleEXT set_discard_rectangles() const { return discard_rectangles_; } // (max_discard_rectangles > 0)
    VkDevice device() const { return device_; }
    VkInstance instance() const { return instance_; }
    VkPhysicalDevice physical() const { return phys_; }
    VkQueue queue() const { return queue_; }
    void HandedOver(u64 batch) { if (recorder_) recorder_->WaitFor(batch); }
    void HandedOver() { HandedOver(batches_); } // every batch is with the driver (before the queue is used outside this class)
    const Recorder* recorder() const { return recorder_.get(); }
    std::mutex& queue_lock() { return queue_lock_; } // for use of the queue outside this class
    u32 queue_family() const { return family_; }
    const Capabilities& caps() const { return caps_; }
    void DistrustDepthClipControl() { caps_.depth_clip_control = false; } // (VulkanRenderer::LookForLoss)
    // vkGetPhysicalDeviceFormatProperties, asked once: draws look at it for every attribute and texture.
    const VkFormatProperties& FormatProperties(VkFormat f) const;

    // Memory type with all of `want` among `bits`, or ~0u.
    u32 MemoryType(u32 bits, VkMemoryPropertyFlags want) const;
    u32 HostMemoryType(u32 bits, bool read) const { return PickHostMemory(memory_, bits, read); }

    // Binds memory to a new image: the device's own, or any other when that is full (slower, but the game goes on).
    VkResult BindImage(VkImage image, ImageMemory& out);
    void FreeImage(ImageMemory m) { images_.Free(m); }
    const ImageAllocator& image_memory() const { return images_; }
    // How much the caches of images may have together, by what the device has and what others use of it.
    VkDeviceSize ImageBudget() const;

    // A buffer with its own memory (host-visible and mapped when `host`).
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* map = nullptr;
        VkDeviceSize size = 0;
        VkDeviceAddress address = 0; // when created with a device address
        VkDeviceSize offset = 0;     // where the bytes start in `buffer` (Transient; 0 otherwise)
        bool transient = false;      // part of a shared buffer: freed with the batch
        bool kept = false;           // part of a block (Kept)
        std::atomic<u64>* counted = nullptr; // where its size counts (common/memory_use.h)
    };
    // `host`: mapped. `read`: the processor reads what the device writes there. That memory should be cached: the first mappable kind of
    // most graphics cards is write-combined, good to write to and very slow to read.
    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host, Buffer& out, std::string& why, bool read = false);
    // A view of texels in a buffer: made once and kept until the buffer goes (a game's draws name the same few hundred; each was made
    // and destroyed for every draw). Null, with the reason, when the driver refuses. Only the renderer's thread.
    VkBufferView TexelView(VkBuffer buffer, VkFormat format, VkDeviceSize offset, VkDeviceSize range, std::string& why);
    // A storage buffer with a device address over host memory, used in place (no copy): `host`
    // and `size` must be multiples of caps().host_import_align, and the memory must outlive the
    // buffer. Only host-coherent memory types are used. Needs caps().host_import.
    bool ImportHost(void* host, VkDeviceSize size, Buffer& out, std::string& why);
    static inline u64 keep_more = 48; // batches for which a buffer that programs reach by address stays after its last use
    void DestroyBuffer(Buffer& b, std::shared_ptr<const void> owner = {}); // owner: of the memory it was made over (ImportHost), which goes after it

    // Host-visible bytes for one operation (vertices, indices, constants, uploads: every read-only use),
    // cut from large shared buffers instead of allocated on their own: `map` points at them, `offset`
    // is their place in `buffer`, a multiple of `align` (a power of two, or three times one). They are
    // free again once the batch that the operation is recorded in has run.
    bool Transient(VkDeviceSize size, VkDeviceSize align, Buffer& out, std::string& why);
    // Host-visible bytes for vertices or indices that stay until DestroyBuffer: small ones share blocks, for a game has thousands and a
    // driver often allows 4096 allocations in all. `offset` is their place in `buffer`, a multiple of 256.
    bool Kept(VkDeviceSize size, Buffer& out, std::string& why);
    size_t kept_blocks() const { return kept_.size(); }
    // A descriptor set that lives as long.
    bool AllocateSet(VkDescriptorSetLayout layout, VkDescriptorSet& out, std::string& why);
    // An operation (a draw, a clear, a launch) starts: what it takes from here on survives a Flush
    // made before it is recorded.
    void BeginOperation();

    // The driver's pipeline cache: every pipeline is made with it. UsePipelineCache starts from data an
    // earlier run got (false with `why`: another device or driver, or not such data).
    VkPipelineCache pipeline_cache() const { return pipeline_cache_; }
    VkDescriptorSetLayout texture_pool_layout() const { return texture_pool_layout_; } // set 1 of programs that use the pool (null: caps().texture_pool is off)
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
            EndPass();
            if (!next_) From(cmd_, kOther);
            Serialise();
        }
        if (next_) From(cmd_, next_);
        next_ = nullptr;
        record(cmd_);
        if (++recorded_ >= kMaxBatch) return Flush(why);
        return true;
    }
    // Render passes stay open over consecutive draws to the same targets. InPass: the open pass is this
    // one and may go on. RecordPass begins one (`before` records what must come first: uploads, layout
    // changes) or, when InPass, goes on with it, `before` left out; then `draw`, inside the pass. The
    // next other work, Flush or EndPass ends it. A tile of work inside a pass is ordered by the
    // rasteriser; anything that needs a barrier must call EndPass first.
    struct Pass {
        VkRenderPass pass = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        u32 width = 0, height = 0;
        bool operator==(const Pass&) const = default;
    };
    bool InPass(const Pass& p) const { return open_ && in_pass_ && pass_ == p; }
    template <typename B, typename D> bool RecordPass(const Pass& p, bool go_on, B&& before, D&& draw, std::string& why) {
        if (!(go_on && InPass(p))) {
            if (!open_) {
                if (!BeginOneTime(why)) return false;
                open_ = true;
            } else {
                EndPass();
                Serialise();
            }
            before(cmd_);
            BeginPass(p);
        }
        draw(cmd_);
        if (++recorded_ >= kMaxBatch) return Flush(why);
        return true;
    }
    void EndPass();
    u64 passes() const { return passes_; } // render passes begun by RecordPass
    // Records, then submits everything recorded and waits.
    template <typename F> bool Submit(F&& record, std::string& why) { return Record(record, why) && Flush(why); }
    // Submits the batch (if any), waits for it and all before it, then runs the deferred work.
    bool Flush(std::string& why);
    // Submits the batch (if any) and goes on: the device works while the next batch is recorded. Its shared buffers and deferred
    // work wait until it has completed. As Flush when something waits for its results (DeferResult). A full memory barrier starts the next
    // batch, so what is recorded later still sees all of it.
    struct Semaphores { VkSemaphore wait = VK_NULL_HANDLE; VkPipelineStageFlags stage = 0; VkSemaphore signal = VK_NULL_HANDLE; };
    bool Kick(std::string& why) { return Kick(why, Semaphores{}); }
    bool Kick(std::string& why, const Semaphores& s);
    // The same when what looks for the results is put off as well (Defer): nothing is waited for.
    bool KickOn(std::string& why) { results_ = false; return Kick(why, Semaphores{}); }
    // Runs what was deferred until work that has completed by now; waits at most `ns` for the oldest batch. False: the device is lost.
    bool Poll(u64 ns, std::string& why);
    u64 completed() const { return flying_ ? slots_[(slot_ + kSlots - flying_) % kSlots].number - 1 : batches_; } // batches known to have
    // Runs `f` once everything submitted so far has completed (there must be no open batch).
    void AfterFlying(std::function<void()> f) { if (flying_ && !open_) slots_[(slot_ + kSlots - 1) % kSlots].deferred.push_back(std::move(f)); else Defer(std::move(f)); }
    // Runs `f` once the work so far has completed, or now when there is none: for what that work may still use.
    void Defer(std::function<void()> f);
    // The same for a result that others look for at the next synchronisation point (a report in guest memory).
    void DeferResult(std::function<void()> f) { results_ = results_ || busy(); Defer(std::move(f)); }
    bool results_wanted() const { return results_; }
    bool batch_open() const { return open_; }
    u32 flying() const { return flying_; } // batches on their way, as far as is known
    bool busy() const { return open_ || flying_; }   // work was recorded that may not have completed
    // Batches are numbered as they are submitted; waits until this one and those before it have completed.
    u64 submitted() const { return batches_; }
    bool WaitFor(u64 batch, std::string& why);
    u64 batches() const { return batches_; } // batches submitted
    u64 busy_ns() const { return busy_ns_.load(std::memory_order_relaxed); } // how long the device worked on the batches (0: it has no clock)
    u64 waits() const { return waits_.load(std::memory_order_relaxed); }
    u64 wait_ns() const { return wait_ns_.load(std::memory_order_relaxed); } // how long the renderer waited for the device
    struct VideoMemory { u64 used = 0, budget = 0, size = 0; }; // `budget`: what this process may have now
    VideoMemory GetVideoMemory() const;
    u64 VideoMemoryInUse() const { return GetVideoMemory().used; } // of this process, on the device's own heaps (VK_EXT_memory_budget; 0: not known)
    static constexpr u32 kMaxBatch = 2048;    // operations in one batch at most

private:
    ImageAllocator images_;
    std::vector<VkFormatProperties> formats_; // of the core formats, by number
    mutable std::mutex more_formats_lock_;
    mutable std::map<VkFormat, VkFormatProperties> more_formats_;
    Device() = default;
    using Timed = std::pair<u8, u64>; // 0: draws with a program, 1: launches of one, 2: other work, by its name
    static constexpr const char* kOther = "other work", *kPasses = "render passes begun and ended, and what comes before their first draw", *kFull = "what came after the last clock reading of a batch";
    const char* next_ = nullptr;
    std::unordered_map<u64, std::string> about_;
    // A batch on its way through the device.
    struct Slot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        u64 number = 0;                          // (0: free)
        std::vector<Timed> timed;                // what each clock reading of the batch began
        std::vector<Buffer> chunks;
        std::vector<VkDescriptorPool> pools;
        std::vector<std::function<void()>> deferred;
    };
    static constexpr u32 kSlots = 32, kMostFlying = kSlots - 1; // (a game may signal hundreds of times a picture, each time ending a batch)
    PFN_vkGetDeviceFaultInfoEXT fault_info_ = nullptr;
    PFN_vkCmdSetCheckpointNV set_checkpoint_ = nullptr;
    PFN_vkGetQueueCheckpointDataNV get_checkpoints_ = nullptr;
    std::vector<DeviceMark> marks_;
    u64 mark_ = 0;
    std::string fault_; // what Fault said
    std::string lost_; // why the device is of no use any more
    Slot slots_[kSlots];
    u32 slot_ = 0;                               // the one being recorded, or the next
    u32 flying_ = 0;                             // submitted, not known to have completed: the ones before slot_
    bool results_ = false;                       // of the open batch, or of one that flies
    bool Retire(bool wait, std::string& why);    // the oldest one; false when it has not completed (or failed: why)
    bool BeginOneTime(std::string& why);
    void Serialise();
    static constexpr u32 kTimed = 254;            // clock readings of a batch, besides its start and end
    void Time(VkCommandBuffer cmd, Timed what);
    struct TimeOf { u64 times = 0, ns = 0; };
    mutable std::mutex times_lock_;
    std::map<Timed, TimeOf> times_of_;
    void BeginPass(const Pass& p);
    void DestroyBufferNow(Buffer& b, std::shared_ptr<const void> owner = {});
    // Shared buffers and descriptor pools: `used` ones in the order they were filled, the last one being
    // filled; free ones wait for reuse. first_* is where the operation under way started.
    template <typename T> struct Pools {
        std::vector<T> used, free;
        size_t first = 0;                 // index in `used` of the pool the current operation started in
    };
    template <typename T> static void Recycle(Pools<T>& p, std::vector<T>& to) { // everything before the current operation goes with the batch
        to.insert(to.end(), p.used.begin(), p.used.begin() + static_cast<std::ptrdiff_t>(p.first));
        p.used.erase(p.used.begin(), p.used.begin() + static_cast<std::ptrdiff_t>(p.first));
        p.first = 0;
    }
    static constexpr VkDeviceSize kChunk = VkDeviceSize{8} << 20;
    Pools<Buffer> chunks_;
    size_t idle_chunks_ = SIZE_MAX;       // the fewest free ones since Trim last looked: so many were not needed
    u32 idle_batches_ = 0;
    // Buffers that programs reach by address, live ones and the last ones that went: for a fault, whose memory it was. One that goes
    // stays for some batches more: work that still wrote there took the whole card with it.
    struct Range { VkDeviceAddress at = 0; VkDeviceSize size = 0; bool host = false; u64 gone = 0; }; // gone: the batches submitted by then
    std::map<VkDeviceAddress, Range> ranges_;
    std::deque<Range> past_;
    struct Late { Buffer b; u64 batch; std::shared_ptr<const void> owner; };
    std::deque<Late> late_;
    VkDeviceSize late_bytes_ = 0;
    void EndLate(bool all);
    void Release(Buffer& b);
    std::string WhoseIs(VkDeviceAddress at) const;
    void TrimChunks();
    VkDeviceSize chunk_used_ = 0;         // bytes of the last used chunk
    Pools<VkDescriptorPool> set_pools_;
    struct ViewKey { u64 offset = 0, range = 0; u32 format = 0; bool operator==(const ViewKey&) const = default; };
    struct ViewMix { size_t operator()(const ViewKey& k) const { const u64 h = (k.offset ^ k.range << 29 ^ u64{k.format} << 52) * 0x9E3779B97F4A7C15ull; return h ^ h >> 31; } };
    std::unordered_map<u64, std::unordered_map<ViewKey, VkBufferView, ViewMix>> texel_views_; // by buffer
    void ForgetViews(VkBuffer b);
    u32 pool_sets_ = 0;                   // sets taken from the last used pool
    bool in_pass_ = false;
    Pass pass_;
    u64 passes_ = 0;
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout texture_pool_layout_ = VK_NULL_HANDLE;
    bool open_ = false;
    u32 recorded_ = 0;
    u64 batches_ = 0;
    std::atomic<u64> wait_ns_{0}, waits_{0}, busy_ns_{0};
    VkQueryPool times_ = VK_NULL_HANDLE; // the start and the end of each slot's batch
    double tick_ns_ = 0;
    u64 time_mask_ = 0, last_end_ = 0;
    bool budget_known_ = false;
    std::vector<std::function<void()>> deferred_;
    static constexpr VkDeviceSize kKeptBlock = VkDeviceSize{16} << 20;
    struct KeptBlock : FreeSpace { KeptBlock() : FreeSpace(kKeptBlock) {} Buffer buffer; };
    std::vector<std::unique_ptr<KeptBlock>> kept_;

    Functions f_;
    FeedbackFunctions feedback_;
    PFN_vkCmdDrawMeshTasksEXT draw_mesh_ = nullptr;
    PFN_vkCmdSetDiscardRectangleEXT discard_rectangles_ = nullptr;
    PFN_vkGetMemoryHostPointerPropertiesEXT host_pointer_props_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    std::mutex queue_lock_;
    VkQueue queue_ = VK_NULL_HANDLE;
    u32 family_ = 0;
    VkPhysicalDeviceMemoryProperties memory_{};
    Capabilities caps_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    std::unique_ptr<Recorder> recorder_; // null: the driver is asked at once
};

} // namespace nexus::gpu::vk
