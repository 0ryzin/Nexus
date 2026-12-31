// SPDX-License-Identifier: GPL-3.0-or-later
// Rectangles between two places in memory, each in rows or in the guest's blocks, copied by the graphics card where a copy of the game's
// goes from or over something that is in the card's hands: the processor would wait for all the work before it. Original NEXUS code.
#pragma once

#include <string>

#include "gpu/renderer.h"
#include "gpu/vk/device.h"

namespace nexus::gpu::vk {

class RectMover {
public:
    explicit RectMover(Device& dev) : dev_(dev) {}
    ~RectMover();
    RectMover(const RectMover&) = delete;
    RectMover& operator=(const RectMover&) = delete;

    bool Ready(); // the device can do it
    static bool Fits(const RectCopy& r); // it goes in whole words
    // `from`, `to`: the device's addresses of what is at each side's address.
    void Record(VkCommandBuffer cmd, const RectCopy& r, u64 from, u64 to);

private:
    std::string Prepare();
    Device& dev_;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    bool failed_ = false;
};

} // namespace nexus::gpu::vk
