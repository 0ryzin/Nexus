// SPDX-License-Identifier: GPL-3.0-or-later
// Original NEXUS code.
#include "gpu/vk/device_pool.h"

#include <algorithm>

namespace nexus::gpu::vk {

DevicePool::~DevicePool() { // (the device has finished: its owner sees to it)
    for (auto& b : blocks_) dev_.DestroyBuffer(b->buf);
}

bool DevicePool::Take(VkDeviceSize size, Piece& out, std::string& why) {
    constexpr VkDeviceSize kAlign = 256;
    const VkDeviceSize n = (std::max<VkDeviceSize>(size, 1) + kAlign - 1) / kAlign * kAlign;
    const auto take = [&](Block& b) {
        VkDeviceSize at = 0;
        if (!b.Take(n, kAlign, at)) return false;
        out = {b.buf.buffer, at, n, b.buf.address + at};
        return true;
    };
    if (n <= kBlock / 2) for (auto& b : blocks_) if (b->whole == kBlock && take(*b)) return true;
    auto b = std::make_unique<Block>(n <= kBlock / 2 ? kBlock : n);
    if (!dev_.CreateBuffer(b->whole, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                           VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false, b->buf, why)) {
        dev_.DestroyBuffer(b->buf);
        return false;
    }
    reserved_ += b->whole;
    blocks_.push_back(std::move(b));
    return take(*blocks_.back());
}

void DevicePool::Give(Piece& p) {
    if (p) dev_.Defer([this, p] { GiveNow(p); });
    p = {};
}
void DevicePool::GiveNow(const Piece& p) {
    const auto it = std::find_if(blocks_.begin(), blocks_.end(), [&](const auto& b) { return b->buf.buffer == p.buffer; });
    if (it == blocks_.end()) return;
    (*it)->Give(p.offset, p.size);
    // an empty block goes back, unless it is the only empty one
    if ((*it)->empty() && ((*it)->whole != kBlock || std::count_if(blocks_.begin(), blocks_.end(), [](const auto& b) { return b->whole == kBlock && b->empty(); }) > 1)) {
        reserved_ -= (*it)->whole;
        dev_.DestroyBuffer((*it)->buf);
        blocks_.erase(it);
    }
}

} // namespace nexus::gpu::vk
