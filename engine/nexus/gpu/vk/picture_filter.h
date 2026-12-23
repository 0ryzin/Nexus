// SPDX-License-Identifier: GPL-3.0-or-later
// What NEXUS does to a game's finished picture before the window: smoothing of edges, and scaling with a better filter than
// the bilinear one that every device has built in. Original NEXUS code.
//
// Scaling is separable: each row and each column of the result is a weighted sum of some of the picture's. The weights
// are worked out here (ScaleWeights) and the shader only adds up, so all filters share it.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "gpu/vk/device.h"

namespace nexus::gpu::vk {

// Numbers of the application's setting "Renderer/scaling_filter".
enum class ScaleFilter : u32 { Nearest = 0, Bilinear = 1, Bicubic = 2, Gaussian = 3, Lanczos = 4, Area = 7 };
// The filter NEXUS uses for a number of that setting: those that this engine does not have (FSR, ScaleForce) are Lanczos.
ScaleFilter FilterFor(u32 setting);

// For each of `dst` places the first of `src` places it is made of, then `taps` weights that add up to 1 (as floats, one
// record after the other). `flip`: mirrored. Places outside the picture are the nearest inside: the shader's business.
std::vector<float> ScaleWeights(ScaleFilter filter, u32 src, u32 dst, bool flip, u32& taps);

class PictureFilter {
public:
    explicit PictureFilter(Device& dev) : dev_(dev) {}
    ~PictureFilter();
    PictureFilter(const PictureFilter&) = delete;
    PictureFilter& operator=(const PictureFilter&) = delete;

    struct Request {
        VkImage src = VK_NULL_HANDLE; // 8-bit colours, with sampled usage, in TRANSFER_SRC_OPTIMAL before and after
        VkFormat format = VK_FORMAT_UNDEFINED;
        u32 width = 0, height = 0, out_width = 0, out_height = 0;
        ScaleFilter filter = ScaleFilter::Lanczos;
        bool smooth_edges = false, flip_x = false, flip_y = false;
    };
    // Everything that recording needs. "" or what is wrong (the presenter then does without).
    std::string Prepare(const Request& r);
    // The result is image(), out_width x out_height, R8G8B8A8_UNORM in TRANSFER_SRC_OPTIMAL.
    void Record(VkCommandBuffer cmd);
    VkImage image() const { return out_.image; }

private:
    struct Target { VkImage image = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkFramebuffer frame = VK_NULL_HANDLE; u32 w = 0, h = 0; };
    std::string Setup();
    std::string MakePipeline(const std::vector<u32>& fragment, VkPipeline& out);
    std::string Make(Target& t, u32 w, u32 h);
    void Destroy(Target& t);
    std::string Bind(VkDescriptorSet set, VkImageView view);
    void Draw(VkCommandBuffer cmd, const Target& to, VkPipeline pipe, VkDescriptorSet set, const i32 (&push)[8]);
    Device& dev_;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkRenderPass pass_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSet sets_[2] = {}; // the edges' and the scaling's
    VkPipeline scale_ = VK_NULL_HANDLE, edges_ = VK_NULL_HANDLE;
    Target smooth_, out_;
    Request now_;
    VkImageView src_view_ = VK_NULL_HANDLE;
    Device::Buffer weights_;
    std::vector<float> table_;
    u32 taps_x_ = 0, taps_y_ = 0;
};

} // namespace nexus::gpu::vk
