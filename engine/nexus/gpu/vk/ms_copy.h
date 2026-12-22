// SPDX-License-Identifier: GPL-3.0-or-later
// Multisampled surfaces. The guest stores one as an ordinary surface whose pixels are cells of
// samples_x x samples_y texels, one per sample ("flat" here): deko3d's dk_image.cpp gives the cell
// sizes (2x: 2x1, 4x: 2x2, 8x: 4x2) and its shader compiler UAM the sample at each texel of the
// cell (adjustCoordinatesMS's table 0x5050EE44: sample s is at x = (s & 1) + 2 * (s >> 2 & 1),
// y = s >> 1 & 1). Vulkan does not copy between buffers and multisampled images, so NEXUS keeps a
// flat single-sample image beside the multisampled one and moves the samples with full-screen
// draws: colour as it is (integers as integers), depth through the depth output, stencil one bit
// at a time through the stencil write mask (no shader stencil export needed). Original NEXUS code.
#pragma once

#include <map>
#include <string>
#include <tuple>

#include "gpu/vk/device.h"

namespace nexus::gpu::vk {

// SET_ANTI_ALIAS / the texture header's MULTI_SAMPLE_COUNT: the cell of a mode, as log2.
struct SampleCell {
    u32 x_log2 = 0, y_log2 = 0;
    u32 samples() const { return 1u << (x_log2 + y_log2); }
    bool operator==(const SampleCell&) const = default;
};
// False for the modes NEXUS does not have (4x4, and the coverage modes VC).
bool SampleCellOf(u32 mode, SampleCell& out);

// The format samples are copied in: sRGB as UNORM, so that the bytes stay as they are (the images
// are then created with MUTABLE_FORMAT).
VkFormat CopyFormat(VkFormat f);

enum class SampleKind : u8 { Float, Sint, Uint, Depth, DepthStencil };

class SampleCopier {
public:
    explicit SampleCopier(Device& dev) : dev_(dev) {}
    ~SampleCopier();
    SampleCopier(const SampleCopier&) = delete;
    SampleCopier& operator=(const SampleCopier&) = delete;

    struct Side {
        VkImageView attachment = VK_NULL_HANDLE;   // the whole image as an attachment
        VkImageView sampled = VK_NULL_HANDLE;      // colour, or the depth aspect
        VkImageView stencil = VK_NULL_HANDLE;      // the stencil aspect (DepthStencil)
    };
    // Records the copy of every sample. `to_ms`: from the flat image to the multisampled one, else
    // back. `width` x `height` are the multisampled image's pixels. The source must be in
    // SHADER_READ_ONLY_OPTIMAL (depth: DEPTH_STENCIL_READ_ONLY_OPTIMAL), the destination in its
    // attachment layout; both stay so. The caller has made the barriers. Prepare first.
    std::string Prepare(VkFormat format, SampleKind kind, SampleCell cell, bool to_ms);
    std::string Record(VkCommandBuffer cmd, VkFormat format, SampleKind kind, SampleCell cell, bool to_ms, const Side& src, const Side& dst, u32 width, u32 height);

private:
    struct Pass { VkRenderPass pass = VK_NULL_HANDLE; VkPipeline main = VK_NULL_HANDLE, stencil = VK_NULL_HANDLE; };
    using Key = std::tuple<VkFormat, SampleKind, u32, u32, bool>;
    std::string Layouts();
    std::string MakePipeline(const Key& k, bool stencil, VkRenderPass pass, VkPipeline& out);
    Device& dev_;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    std::map<Key, Pass> passes_;
};

} // namespace nexus::gpu::vk
