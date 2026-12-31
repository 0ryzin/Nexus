// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/rect_mover.h"

namespace nexus::gpu::vk {

namespace {
#include "gpu/vk/rects_spv.inc" // rects.comp
struct Side { u32 x, y, z, blocks_x, slice_blocks, shifts; };
struct Push {
    u64 from, to;
    Side a, b;
    u32 row, rows, desktop, unused;
};
static_assert(sizeof(Push) == 80);
Side Of(const RectSide& s) {
    if (s.pitch) return {s.x, s.y, 0, s.pitch_bytes, 0, 0x10000};
    return {s.x, s.y, s.z, s.bl.blocks_x(), s.bl.blocks_x() * s.bl.blocks_y(), s.bl.block_height_log2 | s.bl.block_depth_log2 << 8};
}
} // namespace

RectMover::~RectMover() {
    const Functions& f = dev_.fn();
    if (pipeline_) f.vkDestroyPipeline(dev_.device(), pipeline_, nullptr);
    if (layout_) f.vkDestroyPipelineLayout(dev_.device(), layout_, nullptr);
}

std::string RectMover::Prepare() {
    const Functions& f = dev_.fn();
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (VkResult r = f.vkCreatePipelineLayout(dev_.device(), &pl, nullptr, &layout_); r) return ResultName(r);
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof kRectsSpv;
    mi.pCode = kRectsSpv;
    VkShaderModule m = VK_NULL_HANDLE;
    if (VkResult r = f.vkCreateShaderModule(dev_.device(), &mi, nullptr, &m); r) return ResultName(r);
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
    ci.layout = layout_;
    const VkResult r = f.vkCreateComputePipelines(dev_.device(), dev_.pipeline_cache(), 1, &ci, nullptr, &pipeline_);
    f.vkDestroyShaderModule(dev_.device(), m, nullptr);
    return r ? ResultName(r) : std::string();
}

bool RectMover::Ready() {
    if (failed_ || !dev_.caps().buffer_device_address || !dev_.caps().int64) return false;
    if (!pipeline_ && !Prepare().empty()) { failed_ = true; return false; }
    return true;
}

bool RectMover::Fits(const RectCopy& r) {
    const auto side = [](const RectSide& s) { return !(s.x & 3) && !(s.address & 3) && !(s.pitch && s.pitch_bytes & 3); };
    return !(r.row_bytes & 3) && side(r.src) && side(r.dst);
}

void RectMover::Record(VkCommandBuffer cmd, const RectCopy& r, u64 from, u64 to) {
    const Functions& f = dev_.fn();
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    const Push p{from, to, Of(r.src), Of(r.dst), r.row_bytes, r.rows, desktop_gobs.load(std::memory_order_relaxed), 0};
    f.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    f.vkCmdDispatch(cmd, (r.row_bytes + 63) / 64, (r.rows + 7) / 8, 1);
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

} // namespace nexus::gpu::vk
