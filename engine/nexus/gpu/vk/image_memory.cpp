// SPDX-FileCopyrightText: 2026 NEXUS Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/image_memory.h"

#include <algorithm>
#include <iterator>

namespace nexus::gpu::vk {

bool ImageAllocator::Block::Take(VkDeviceSize size, VkDeviceSize align, VkDeviceSize& at) {
    auto best = free.end();
    for (auto it = free.begin(); it != free.end(); ++it) { // the smallest hole that is large enough
        const VkDeviceSize start = (it->first + align - 1) / align * align;
        if (start + size <= it->first + it->second && (best == free.end() || it->second < best->second)) best = it;
    }
    if (best == free.end()) return false;
    const auto [from, n] = *best;
    at = (from + align - 1) / align * align;
    free.erase(best);
    if (at > from) free[from] = at - from;
    if (at + size < from + n) free[at + size] = from + n - (at + size);
    return true;
}
void ImageAllocator::Block::Give(VkDeviceSize at, VkDeviceSize size) {
    auto next = free.lower_bound(at);
    if (next != free.end() && next->first == at + size) { size += next->second; next = free.erase(next); }
    if (next != free.begin()) {
        auto before = std::prev(next);
        if (before->first + before->second == at) { before->second += size; return; }
    }
    free[at] = size;
}

VkResult ImageAllocator::Allocate(VkDeviceSize size, VkDeviceSize align, u32 type, ImageMemory& out) {
    out = {};
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.memoryTypeIndex = type;
    if (size <= kLargest) {
        const auto take = [&](Block& b) {
            VkDeviceSize at;
            if (b.type != type || !b.Take(size, align, at)) return false;
            out = {b.memory, at, size, type, true};
            return true;
        };
        for (auto& b : blocks_) if (take(*b)) return VK_SUCCESS;
        ai.allocationSize = kBlock;
        VkDeviceMemory m = VK_NULL_HANDLE;
        if (f_->vkAllocateMemory(device_, &ai, nullptr, &m) == VK_SUCCESS) {
            auto b = std::make_unique<Block>();
            b->memory = m;
            b->type = type;
            b->free[0] = kBlock;
            reserved_ += kBlock;
            blocks_.push_back(std::move(b));
            if (take(*blocks_.back())) return VK_SUCCESS;
        } // (no room for a whole block: for the image alone, perhaps)
    }
    ai.allocationSize = size;
    const VkResult r = f_->vkAllocateMemory(device_, &ai, nullptr, &out.memory);
    if (r != VK_SUCCESS) { out = {}; return r; }
    out.size = size;
    out.type = type;
    ++own_;
    reserved_ += size;
    return VK_SUCCESS;
}

void ImageAllocator::Free(ImageMemory& m) {
    if (!m) return;
    if (!m.shared) {
        f_->vkFreeMemory(device_, m.memory, nullptr);
        --own_;
        reserved_ -= m.size;
    } else {
        const auto it = std::find_if(blocks_.begin(), blocks_.end(), [&](const auto& b) { return b->memory == m.memory; });
        if (it != blocks_.end()) {
            (*it)->Give(m.offset, m.size);
            // an empty block goes back to the driver, unless it is the only empty one of its kind
            if ((*it)->empty() && std::count_if(blocks_.begin(), blocks_.end(), [&](const auto& b) { return b->type == m.type && b->empty(); }) > 1) {
                f_->vkFreeMemory(device_, m.memory, nullptr);
                reserved_ -= kBlock;
                blocks_.erase(it);
            }
        }
    }
    m = {};
}

void ImageAllocator::Clear() {
    for (auto& b : blocks_) f_->vkFreeMemory(device_, b->memory, nullptr);
    blocks_.clear();
}

} // namespace nexus::gpu::vk
