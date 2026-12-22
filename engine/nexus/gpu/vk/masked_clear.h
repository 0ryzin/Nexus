// SPDX-License-Identifier: GPL-3.0-or-later
// Clears that write only part of a pixel: some colour components, or some stencil bits. Vulkan's
// clears ignore write masks, so these are draws of a triangle over the area whose pipeline has the
// mask. Original NEXUS code.
#pragma once

#include <map>
#include <string>
#include <tuple>

#include "gpu/vk/device.h"
#include "gpu/vk/ms_copy.h"

namespace nexus::gpu::vk {

class MaskedClear {
public:
    explicit MaskedClear(Device& dev) : dev_(dev) {}
    ~MaskedClear();
    MaskedClear(const MaskedClear&) = delete;
    MaskedClear& operator=(const MaskedClear&) = delete;

    // The render pass's attachments: one colour target (or none) and/or a depth/stencil target.
    // color_mask: VkColorComponentFlags to write (0: no colour). stencil_mask: stencil bits to write.
    struct Request {
        VkRenderPass pass = VK_NULL_HANDLE;
        u32 colors = 0;                      // colour attachments in the pass (0 or 1)
        SampleKind kind = SampleKind::Float; // of the colour target
        u32 samples = 1;
        u32 color_mask = 0;
        u32 stencil_mask = 0;
        u32 color[4] = {};                   // the four words of the clear value
        u32 stencil = 0;
        VkRect2D area{};
    };
    std::string Prepare(const Request& r);                  // outside the render pass
    void Record(VkCommandBuffer cmd, const Request& r);     // inside it

private:
    using Key = std::tuple<VkRenderPass, u32, SampleKind, u32, u32, bool>;
    static Key KeyOf(const Request& r) { return {r.pass, r.colors, r.kind, r.samples, r.color_mask, r.stencil_mask != 0}; }
    Device& dev_;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    std::map<Key, VkPipeline> pipelines_;
};

} // namespace nexus::gpu::vk
