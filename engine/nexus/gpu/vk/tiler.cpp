// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/tiler.h"

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace nexus::gpu::vk {

namespace {
#include "gpu/vk/tiler_spv.inc" // tiler.comp
struct Push {
    u64 guest, packed;
    u32 row, height, blocks_x, slice_blocks, shifts, first_slice, mode, stencil;
};
static_assert(sizeof(Push) == 48);
} // namespace

bool Tiler::On() {
    static const bool on = [] { const char* e = std::getenv("NEXUS_VK_TILER"); return !(e && e[0] == '0'); }();
    return on;
}

Tiler::~Tiler() {
    const Functions& f = dev_.fn();
    if (pipeline_) f.vkDestroyPipeline(dev_.device(), pipeline_, nullptr);
    if (layout_) f.vkDestroyPipelineLayout(dev_.device(), layout_, nullptr);
    dev_.DestroyBuffer(scratch_);
    dev_.DestroyBuffer(near_);
}

std::string Tiler::Prepare() {
    const Functions& f = dev_.fn();
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (VkResult r = f.vkCreatePipelineLayout(dev_.device(), &pl, nullptr, &layout_); r) return ResultName(r);
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof kTilerSpv;
    mi.pCode = kTilerSpv;
    VkShaderModule m = VK_NULL_HANDLE;
    if (VkResult r = f.vkCreateShaderModule(dev_.device(), &mi, nullptr, &m); r) return ResultName(r);
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
    ci.layout = layout_;
    const VkResult r = f.vkCreateComputePipelines(dev_.device(), dev_.pipeline_cache(), 1, &ci, nullptr, &pipeline_);
    f.vkDestroyShaderModule(dev_.device(), m, nullptr);
    return r ? ResultName(r) : std::string();
}

bool Tiler::Ready() {
    if (failed_ || !On() || !dev_.caps().buffer_device_address || !dev_.caps().int64) return false;
    if (!pipeline_ && !Prepare().empty()) { failed_ = true; return false; }
    return true;
}

u64 Tiler::Address(AddressSpace& as, u64 gpu_addr, u64 size) {
    if (!view_.available() || !size || !Ready()) return 0;
    return view_.Reach(as, gpu_addr, size);
}

bool Tiler::Buffer(AddressSpace& as, u64 gpu_addr, u64 size, VkBuffer& buffer, VkDeviceSize& offset) {
    return On() && view_.available() && size && view_.Reach(as, gpu_addr, size, buffer, offset);
}

bool Tiler::Buffers(AddressSpace& as, u64 gpu_addr, u64 size, std::vector<GuestMemoryView::Piece>& out) {
    return On() && view_.available() && size && view_.Reach(as, gpu_addr, size, out);
}

bool Tiler::Scratch(VkDeviceSize bytes, VkBuffer& out, std::string& why) {
    if (!Room(scratch_, bytes, why)) return false;
    out = scratch_.buffer;
    return true;
}

bool Tiler::Room(Device::Buffer& b, VkDeviceSize bytes, std::string& why) {
    if (b.size < bytes) {
        dev_.DestroyBuffer(b); // (after the work that uses it)
        b = {};
        if (!dev_.CreateBuffer(std::bit_ceil(std::max<VkDeviceSize>(bytes, 4u << 20)), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, b, why)) {
            dev_.DestroyBuffer(b);
            b = {};
            return false;
        }
    }
    return true;
}

void Tiler::Record(VkCommandBuffer cmd, std::vector<Part> parts, bool to_guest) {
    const Functions& f = dev_.fn();
    auto barrier = [&](VkPipelineStageFlags from, VkAccessFlags src, VkPipelineStageFlags to, VkAccessFlags dst) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = src;
        mb.dstAccessMask = dst;
        f.vkCmdPipelineBarrier(cmd, from, to, 0, 1, &mb, 0, nullptr, 0, nullptr);
    };
    // the parts that are in guest memory: their bytes come along (when they are written too: what is between the rows stays)
    struct Far { VkBuffer buffer; VkBufferCopy c; };
    std::vector<Far> far;
    VkDeviceSize bytes = 0;
    std::vector<std::pair<Part*, VkDeviceSize>> moved_parts;
    for (Part& p : parts) {
        const u64 size = GuestBytes(p);
        if (!p.pieces.empty()) { // (whoever asks for this has seen to it that there is room)
            for (const auto& g : p.pieces) far.push_back({g.buffer, {g.offset, bytes + g.at, g.size}});
            moved_parts.push_back({&p, bytes});
            bytes += (size + 255) & ~u64{255};
            continue;
        }
        VkBuffer b = VK_NULL_HANDLE;
        VkDeviceSize at = 0;
        if (bytes + size > kMost || !view_.FindHost(p.guest, size, b, at)) continue;
        // (as far as four bytes align: copies take any, the program words)
        far.push_back({b, {at, bytes, size}});
        moved_parts.push_back({&p, bytes});
        bytes += (size + 255) & ~u64{255};
    }
    std::string why;
    if (bytes && Room(near_, bytes, why)) {
        for (auto& [p, at] : moved_parts) p->guest = near_.address + at;
        barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        for (const Far& x : far) f.vkCmdCopyBuffer(cmd, x.buffer, near_.buffer, 1, &x.c);
    } else {
        far.clear();
        std::erase_if(parts, [](const Part& p) { return !p.guest; });
    }
    // (the transfer to the scratch buffer, or what wrote the guest's memory; and what still reads the scratch buffer)
    barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    const bool desktop = desktop_gobs.load(std::memory_order_relaxed);
    for (const Part& p : parts) {
        const BlockLinear& b = p.bl;
        const Push c{p.guest, scratch_.address + p.packed, p.row, p.height, p.pitch ? p.pitch : b.blocks_x(), b.blocks_x() * (p.pitch ? 0 : b.blocks_y()),
                     b.block_height_log2 | b.block_depth_log2 << 8, p.first_slice, u32{to_guest} | u32{p.pitch != 0} << 1 | u32{desktop} << 2 | u32{p.what} << 8, p.stencil};
        f.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof c, &c);
        f.vkCmdDispatch(cmd, (p.row + 63) / 64, (p.height + 7) / 8, p.depth);
        ++moved;
    }
    if (to_guest && !far.empty()) {
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        for (const Far& x : far) {
            const VkBufferCopy back{x.c.dstOffset, x.c.srcOffset, x.c.size};
            f.vkCmdCopyBuffer(cmd, near_.buffer, x.buffer, 1, &back);
        }
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (to_guest) barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
    else barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
}

} // namespace nexus::gpu::vk
