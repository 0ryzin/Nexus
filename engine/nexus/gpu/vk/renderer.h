// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan renderer (GPU step E2): carries out the 3D engine's draws with the shaders NEXUS's
// compiler made. For each draw it reads the colour targets, vertex streams and constant buffers
// from guest GPU memory, draws with a pipeline built from the 3D engine's registers, and writes the
// colour targets back to guest memory, so the guest sees the pixels where the GPU would have put
// them. State this renderer does not carry out yet (textures, depth and stencil, blending, indexed
// and instanced draws, ...) stops the draw with a gap naming it; nothing is skipped silently.
//
// This first version is deliberately simple: every draw uploads and reads back its targets and
// waits for the GPU. Keeping surfaces on the GPU between draws comes with the texture cache (E3).
// Original NEXUS code.
#pragma once

#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include "gpu/renderer.h"
#include "gpu/gpu.h"
#include "gpu/vk/device.h"
#include "gpu/vk/global_memory.h"
#include "gpu/vk/surfaces.h"
#include "gpu/vk/counters.h"
#include "gpu/vk/masked_clear.h"
#include "gpu/vk/stream_cache.h"
#include "gpu/vk/textures.h"

namespace nexus::gpu::vk {

struct GuestFrame; // gpu/vk/presenter.h

class VulkanRenderer final : public Renderer, public AccessObserver {
public:
    explicit VulkanRenderer(Device& device) : dev_(device), view_(device), surfaces_(device), masked_clear_(device), textures_(device), streams_(device, surfaces_), counters_(device) {
        surfaces_.pending = [this](const AddressSpace& as, u64 lo, u64 hi) { return dev_.batch_open() && counters_.Pending(as, lo, hi); };
    }
    ~VulkanRenderer() override;
    std::string Draw(const DrawCall& draw, AddressSpace& as) override;
    std::string Clear(const ClearCall& clear, AddressSpace& as) override;
    bool Blit(const BlitCall& blit, AddressSpace& as, std::string& why) override;
    u64 blits() const { return blits_; }
    std::string Dispatch(const ComputeCall& call, AddressSpace& as) override;
    std::string Report(const ReportCall& r, AddressSpace& as) override;
    std::string ClearCounter(u32 report) override { return counters_.Clear(report); }
    std::string Flush(AddressSpace& as) override;
    void SetConcurrent(bool on) override { surfaces_.lock = &lock; surfaces_.concurrent = on; }
    // AccessObserver: render targets that overlap an engine's access are written back first
    bool BeforeAccess(AddressSpace& as, u64 gpu_addr, u64 size) override;
    void Destroyed(AddressSpace& as) override;
    const SurfaceCache& surface_cache() const { return surfaces_; }
    // The frame at this place in guest memory as an image, when a render target with exactly its layout is newer
    // than guest memory (gpu/vk/presenter.h): fills f's image fields. False: read guest memory.
    bool FindFrame(const GuestMemory& memory, u64 address, GuestFrame& f) const;
    TextureCache& texture_cache() { return textures_; }
    const StreamCache& stream_cache() const { return streams_; }
    // NEXUS_VK_TEXTURE_CACHE=0 turns the texture cache off (every operation uploads its textures)
    void set_texture_cache(bool on) { if (!on) textures_.Clear(); texture_cache_on_ = on; }
    const std::string& last_flush_error() const { return flush_error_; }
    u64 batches() const { return dev_.batches(); }

    u64 draws() const { return draws_; }
    u64 clears() const { return clears_; }
    u64 dispatches() const { return dispatches_; }
    size_t pipelines() const { return pipelines_.size(); }
    size_t samplers() const { return samplers_.size(); }
    // guest memory used in place by shaders (when the device can import host memory)
    const GuestMemoryView& guest_view() const { return view_; }

private:
    struct Pipeline {
        VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkRenderPass render_pass = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        std::vector<VkShaderModule> modules;
    };
    void Destroy(Pipeline& p);

    void Attach(AddressSpace& as);
    bool FlushBatch(std::string& why);
    // Before programs reach guest memory in place: render targets there are written back. After: what they
    // may have written is noted.
    std::string BeforeInPlace(const GlobalWindows& gw, const AddressSpace& as);
    void AfterInPlace(const GlobalWindows& gw, const AddressSpace& as);
    bool batch_in_place_ = false; // the open batch uses guest memory in place (global memory)
    Device& dev_;
    GuestMemoryView view_;
    SurfaceCache surfaces_;
    MaskedClear masked_clear_;
    TextureCache textures_; // sampled textures kept between operations (gpu/vk/textures.h)
    StreamCache streams_;   // vertex and index buffers kept between draws (gpu/vk/stream_cache.h)
    Counters counters_;
    bool texture_cache_on_ = TextureCacheDefault();
    static bool TextureCacheDefault();
    std::set<AddressSpace*> observed_;
    std::string flush_error_;
    std::map<std::vector<u64>, Pipeline> pipelines_;
    std::map<std::vector<u32>, VkSampler> samplers_; // by TSC words and image type
    std::map<std::vector<u32>, VkRenderPass> render_passes_; // by attachment formats
    VkRenderPass RenderPass(const SurfaceSet& s, std::string& why);
    // what keeps the shaders that a cached pipeline was built from alive (the key holds their addresses)
    std::vector<std::shared_ptr<const shader::CompiledShader>> keep_;
    int face_pass_ = 0; // a draw whose two sides are filled in different ways: 1 its front faces, 2 its back faces
    u64 blits_ = 0, draws_ = 0, clears_ = 0, dispatches_ = 0;
    std::map<const shader::CompiledShader*, Pipeline> compute_pipelines_;
};

} // namespace nexus::gpu::vk
