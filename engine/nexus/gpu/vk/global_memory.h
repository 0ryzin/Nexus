// SPDX-License-Identifier: GPL-3.0-or-later
// Guest global memory for shaders (LDG/STG/ATOM/RED): the buffers behind the programs' base
// pointers (traced at compile time to constant-buffer words, gpu/shader/global_bases.h), each made
// available from the pointer to the end of its GPU mapping, at most 64 MiB, with overlapping
// windows merged; host copies with device addresses, the translation table the shaders read
// ({ uvec4 header (x: count); u64 e[193] }: range k at e[3k..3k+2] = guest base, size, host
// address; e[192] a scratch area for addresses outside every range), and the write-back after
// programs that store. Shared by draws and compute launches. Original NEXUS code.
#pragma once

#include <string>
#include <vector>

#include "gpu/renderer.h"
#include "gpu/vk/device.h"

namespace nexus::gpu::vk {

class GlobalWindows {
public:
    explicit GlobalWindows(Device& dev) : dev_(dev) {}
    ~GlobalWindows() { Destroy(); }
    GlobalWindows(const GlobalWindows&) = delete;
    GlobalWindows& operator=(const GlobalWindows&) = delete;

    // Adds the base pointers of one program, read from its bound constant buffers.
    std::string Add(const shader::CompiledShader& sh, const ConstantBufferBinding* cbufs, AddressSpace& as);
    // Merges the windows, copies guest memory into host buffers and fills the table.
    std::string Create(AddressSpace& as);
    std::string WriteBack(AddressSpace& as) const; // when writes(): host copies back to guest memory
    void Destroy();

    bool empty() const { return !used_; }
    bool writes() const { return writes_; }
    VkDescriptorBufferInfo table() const { return {table_.buffer, 0, kTableBytes}; }
    static constexpr VkDeviceSize kTableBytes = 16 + 193 * 8;

private:
    struct Range { u64 base = 0, size = 0; Device::Buffer buf; };
    Device& dev_;
    std::vector<Range> ranges_;
    Device::Buffer table_, scratch_;
    bool used_ = false, writes_ = false;
};

} // namespace nexus::gpu::vk
