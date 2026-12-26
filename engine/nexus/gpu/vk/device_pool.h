// SPDX-License-Identifier: GPL-3.0-or-later
// Pieces of the graphics card's own memory as parts of large buffers: programs reach them by address, and they can be copied
// and read as texel buffers. A driver allows few allocations, and each takes it long. Original NEXUS code.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "gpu/vk/device.h"
#include "gpu/vk/image_memory.h"

namespace nexus::gpu::vk {

class DevicePool { // (used by the renderer's thread only)
public:
    static constexpr VkDeviceSize kBlock = VkDeviceSize{32} << 20;
    struct Piece {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0, size = 0;
        u64 address = 0; // the device's, of its first byte
        explicit operator bool() const { return buffer != VK_NULL_HANDLE; }
    };
    explicit DevicePool(Device& dev) : dev_(dev) {}
    ~DevicePool();
    DevicePool(const DevicePool&) = delete;
    DevicePool& operator=(const DevicePool&) = delete;
    bool Take(VkDeviceSize size, Piece& out, std::string& why);
    void Give(Piece& p); // once the recorded work has run
    VkDeviceSize reserved() const { return reserved_; }

private:
    struct Block : FreeSpace {
        explicit Block(VkDeviceSize size) : FreeSpace(size) {}
        Device::Buffer buf;
    };
    void GiveNow(const Piece& p);
    Device& dev_;
    std::vector<std::unique_ptr<Block>> blocks_;
    VkDeviceSize reserved_ = 0;
};

} // namespace nexus::gpu::vk
