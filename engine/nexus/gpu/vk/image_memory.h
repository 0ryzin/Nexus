// SPDX-FileCopyrightText: 2026 NEXUS Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Memory for images. Vulkan lets a program have a limited number of allocations (maxMemoryAllocationCount, often 4096),
// and each takes the driver long; a game has thousands of textures. So small images share blocks of 64 MiB. Original NEXUS code.
#pragma once
#include <map>
#include <memory>
#include <vector>

#include "common/types.h"
#include "gpu/vk/vk.h"

namespace nexus::gpu::vk {

struct ImageMemory {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, size = 0;
    u32 type = 0;
    bool shared = false; // a part of a block
    explicit operator bool() const { return memory != VK_NULL_HANDLE; }
};

// What is free in a block of memory.
struct FreeSpace {
    explicit FreeSpace(VkDeviceSize size) : whole(size) { free[0] = size; }
    bool Take(VkDeviceSize size, VkDeviceSize align, VkDeviceSize& at);
    void Give(VkDeviceSize at, VkDeviceSize size);
    bool empty() const { return free.size() == 1 && free.begin()->second == whole; }
    std::map<VkDeviceSize, VkDeviceSize> free; // offset, size; neighbours are always joined
    VkDeviceSize whole;
};

class ImageAllocator { // (used by the renderer's thread only)
public:
    static constexpr VkDeviceSize kBlock = VkDeviceSize{64} << 20, kLargest = kBlock / 4; // larger ones have an allocation of their own
    void Init(const Functions* f, VkDevice device) { f_ = f; device_ = device; }
    ~ImageAllocator() { Clear(); }
    void Clear();
    VkResult Allocate(VkDeviceSize size, VkDeviceSize align, u32 type, ImageMemory& out);
    void Free(ImageMemory& m);
    size_t allocations() const { return own_ + blocks_.size(); }
    VkDeviceSize reserved() const { return reserved_; } // what the driver has given for images

private:
    struct Block : FreeSpace {
        Block() : FreeSpace(kBlock) {}
        VkDeviceMemory memory = VK_NULL_HANDLE;
        u32 type = 0;
    };
    const Functions* f_ = nullptr;
    VkDevice device_ = VK_NULL_HANDLE;
    std::vector<std::unique_ptr<Block>> blocks_;
    size_t own_ = 0;
    VkDeviceSize reserved_ = 0;
};

} // namespace nexus::gpu::vk
