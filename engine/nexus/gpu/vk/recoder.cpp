// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/recoder.h"

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace nexus::gpu::vk {

namespace {
#include "gpu/vk/astc_spv.inc" // astc.comp
#include "gpu/vk/bc7_spv.inc"  // bc7.comp
struct Push { u64 from, to; u32 width, height, a, b; }; // (a, b: a block's size and sRGB; what is made)
static_assert(sizeof(Push) == 32);
constexpr VkDeviceSize kTexels = VkDeviceSize{64} << 20; // unpacked at once, if no single level has more
} // namespace

bool Recoder::On(const Device& dev) {
    static const bool off = [] { const char* const e = std::getenv("NEXUS_VK_RECODE"); return e && e[0] == '0'; }();
    return !off && dev.caps().recode && dev.caps().texture_bc && dev.caps().buffer_device_address && dev.caps().int64;
}

Recoder::~Recoder() {
    const Functions& f = dev_.fn();
    dev_.DestroyBuffer(texels_);
    dev_.DestroyBuffer(out_);
    for (VkPipeline p : {unpack_, pack_}) if (p) f.vkDestroyPipeline(dev_.device(), p, nullptr);
    if (layout_) f.vkDestroyPipelineLayout(dev_.device(), layout_, nullptr);
}

std::string Recoder::Prepare() {
    const Functions& f = dev_.fn();
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (VkResult r = f.vkCreatePipelineLayout(dev_.device(), &pl, nullptr, &layout_); r) return ResultName(r);
    const auto make = [&](const u32* code, size_t bytes, VkPipeline& out) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = bytes;
        mi.pCode = code;
        VkShaderModule m = VK_NULL_HANDLE;
        if (const VkResult r = f.vkCreateShaderModule(dev_.device(), &mi, nullptr, &m); r) return r;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
        ci.layout = layout_;
        const VkResult r = f.vkCreateComputePipelines(dev_.device(), dev_.pipeline_cache(), 1, &ci, nullptr, &out);
        f.vkDestroyShaderModule(dev_.device(), m, nullptr);
        return r;
    };
    VkResult r = make(kAstcSpv, sizeof kAstcSpv, unpack_);
    if (!r) r = make(kBc7Spv, sizeof kBc7Spv, pack_);
    return r ? ResultName(r) : std::string();
}

bool Recoder::Ready() {
    if (failed_ || !On(dev_)) return false;
    if (!pack_ && !Prepare().empty()) { failed_ = true; return false; }
    return true;
}

bool Recoder::Room(Device::Buffer& b, VkDeviceSize bytes, std::string& why) {
    if (b.size >= bytes) return true;
    dev_.DestroyBuffer(b); // (after the work that uses it)
    b = {};
    if (dev_.CreateBuffer(std::bit_ceil(std::max<VkDeviceSize>(bytes, 4u << 20)), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, b, why)) return true;
    dev_.DestroyBuffer(b);
    b = {};
    return false;
}

std::string Recoder::Record(VkCommandBuffer cmd, const std::vector<Part>& parts, VkDeviceSize bytes, VkBuffer& out) {
    const Functions& f = dev_.fn();
    std::string why;
    const auto texels = [](const Part& p) { return p.texels ? 0 : (VkDeviceSize{p.width} * p.height * 4 + 15) & ~VkDeviceSize{15}; };
    VkDeviceSize most = 0, all = 0;
    for (const Part& p : parts) { most = std::max(most, texels(p)); all += texels(p); }
    if (!Room(out_, bytes, why) || !Room(texels_, std::max({most, std::min(all, kTexels), VkDeviceSize{16}}), why)) return why;
    out = out_.buffer;
    const u64 to = out_.address, middle = texels_.address;
    if (!to || !middle) return "a buffer without an address";
    const auto barrier = [&](VkPipelineStageFlags a, VkPipelineStageFlags b, VkAccessFlags from, VkAccessFlags after) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = from;
        mb.dstAccessMask = after;
        f.vkCmdPipelineBarrier(cmd, a, b, 0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    constexpr VkPipelineStageFlags kCompute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, kTransfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const auto run = [&](const Push& p, u32 w, u32 h) {
        f.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
        f.vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
    };
    barrier(kCompute | kTransfer | VK_PIPELINE_STAGE_HOST_BIT, kCompute, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT); // what an earlier one left in the same buffers has been used
    for (size_t k = 0; k < parts.size();) {
        size_t end = k;
        VkDeviceSize used = 0;
        f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, unpack_);
        for (; end < parts.size() && used + texels(parts[end]) <= texels_.size; ++end) {
            const Part& p = parts[end];
            run({p.from, p.texels ? to + p.to : middle + used, p.width, p.height, p.block_w | p.block_h << 8, p.srgb ? 1u : 0u}, (p.width + p.block_w - 1) / p.block_w, (p.height + p.block_h - 1) / p.block_h);
            used += texels(p);
        }
        barrier(kCompute, kCompute, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pack_);
        used = 0;
        for (size_t i = k; i < end; ++i) {
            const Part& p = parts[i];
            if (p.texels) continue;
            run({middle + used, to + p.to, p.width, p.height, p.what, 0}, (p.width + 3) / 4, (p.height + 3) / 4);
            used += texels(p);
        }
        k = end;
        barrier(kCompute, k < parts.size() ? kCompute : kTransfer, k < parts.size() ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_SHADER_WRITE_BIT, k < parts.size() ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT);
    }
    recoded += parts.size();
    return {};
}

} // namespace nexus::gpu::vk
