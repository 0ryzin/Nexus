// SPDX-License-Identifier: GPL-3.0-or-later
// Pictures between their images and guest memory without the host in between. Programs that write a picture as a storage
// image leave it in guest memory, in the guest's layout (gpu/block_linear.h); the next draw samples it, and the one after
// draws over it. Where the device uses guest memory in place (gpu/vk/global_memory.h) a small compute program puts such a
// picture's rows in order, or back, as part of the recorded work: nothing is waited for, read back or uploaded.
// For texels that are the same bytes in the image and in guest memory, in rows of whole words. Original NEXUS code.
#pragma once

#include <string>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/vk/device.h"
#include "gpu/vk/global_memory.h"

namespace nexus::gpu::vk {

class Tiler {
public:
    Tiler(Device& dev, GuestMemoryView& view) : dev_(dev), view_(view) {}
    ~Tiler();
    Tiler(const Tiler&) = delete;
    Tiler& operator=(const Tiler&) = delete;

    bool Ready(); // the device can do it, wherever the guest's bytes are
    static bool On(); // NEXUS_VK_TILER=0: everything through the host
    static constexpr VkDeviceSize kMost = VkDeviceSize{256} << 20; // of one operation

    // The device's address of guest memory that is one piece for it; 0: it is not, or the device cannot do this.
    u64 Address(AddressSpace& as, u64 gpu_addr, u64 size);
    // The same as a place in a buffer, for a texel buffer.
    bool Buffer(AddressSpace& as, u64 gpu_addr, u64 size, VkBuffer& buffer, VkDeviceSize& offset);
    bool Buffers(AddressSpace& as, u64 gpu_addr, u64 size, std::vector<GuestMemoryView::Piece>& out);

    // One level of one layer (or slices of a volume). `packed`: where its rows go in the scratch buffer.
    struct Part {
        u64 guest = 0;                // from Address
        VkDeviceSize packed = 0;
        u32 row = 0, height = 0, depth = 1, first_slice = 0; // bytes, rows, slices
        BlockLinear bl;
        u32 pitch = 0;                // not zero: rows this many bytes apart, in place of `bl`
        enum What : u32 { Plain, S8Z24, Z24S8, X8Z24, ZF32X24S8, Low24, High24, Low16, FloatWide } what = Plain; // depth and stencil together there, one by one in the scratch buffer; from Low24 on: depths as floats, to there only
        u32 stencil = 0;              // with a stencil: how far behind `packed`
        std::vector<GuestMemoryView::Piece> pieces = {}; // or where it is, when that is not one piece (Buffers, of this part alone)
    };
    static u64 GuestBytes(const Part& p) { return p.pitch ? u64{p.pitch} * (p.height - 1) + p.row : p.bl.used(); }
    static bool Fits(u32 row, u32 pitch = 0) { return row && row % 4 == 0 && pitch % 4 == 0; }
    // The scratch buffer, at least that large (at the time of recording: it holds what one recorded operation moves).
    bool Scratch(VkDeviceSize bytes, VkBuffer& out, std::string& why);
    // Guest memory to the scratch buffer, for a transfer from there; or from it, after a transfer to it, to guest memory.
    // Guest memory is across the bus: it is copied as it is to or from a buffer in the card's memory, where the program works.
    void Record(VkCommandBuffer cmd, std::vector<Part> parts, bool to_guest);

    u64 moved = 0; // parts so far

private:
    std::string Prepare();
    Device& dev_;
    GuestMemoryView& view_;
    Device::Buffer scratch_, near_; // rows in order; guest memory's bytes as they are
    bool Room(Device::Buffer& b, VkDeviceSize bytes, std::string& why);
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    bool failed_ = false;
};

} // namespace nexus::gpu::vk
