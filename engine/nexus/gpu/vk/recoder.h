// SPDX-License-Identifier: GPL-3.0-or-later
// Textures in ASTC, which few desktop graphics cards can sample, made into BC7 (or BC5, BC4) by the graphics card itself: unpacked to
// four bytes a texel first (astc.comp, as gpu/astc.cpp does it), and packed again (bc7.comp). Unpacked by the processor they took a
// game's whole graphics thread while a place loads, and four to nine times the memory that the game has for them. Original NEXUS code.
#pragma once

#include <string>
#include <vector>

#include "gpu/vk/device.h"

namespace nexus::gpu::vk {

class Recoder {
public:
    explicit Recoder(Device& dev) : dev_(dev) {}
    ~Recoder();
    Recoder(const Recoder&) = delete;
    Recoder& operator=(const Recoder&) = delete;

    static bool On(const Device& dev); // the device can do it, and it is wanted (NEXUS_VK_RECODE=0: it is not)
    bool Ready();

    struct Part { // one level of one layer
        u64 from = 0;           // the device's address of the ASTC blocks, in rows
        VkDeviceSize to = 0;    // in the buffer that Record gives: the new blocks, in rows
        u32 width = 0, height = 0, block_w = 4, block_h = 4;
        bool srgb = false;
        u32 what = 0;           // bc7.comp
        bool texels = false;    // stop at the texels of four bytes (for the tests)
    };
    static VkDeviceSize Bytes(const Part& p) { return p.texels ? VkDeviceSize{p.width} * p.height * 4 : VkDeviceSize{(p.width + 3) / 4} * ((p.height + 3) / 4) * (p.what && !(p.what >> 8) ? 8 : 16); }
    // Records all of them; `bytes` in `out`, ready for a transfer from there.
    std::string Record(VkCommandBuffer cmd, const std::vector<Part>& parts, VkDeviceSize bytes, VkBuffer& out);
    u64 recoded = 0; // parts so far

private:
    std::string Prepare();
    bool Room(Device::Buffer& b, VkDeviceSize bytes, std::string& why);
    Device& dev_;
    Device::Buffer texels_, out_;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline unpack_ = VK_NULL_HANDLE, pack_ = VK_NULL_HANDLE;
    bool failed_ = false;
};

} // namespace nexus::gpu::vk
