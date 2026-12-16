// SPDX-License-Identifier: GPL-3.0-or-later
// Guest global memory for shaders. Original NEXUS code; see global_memory.h.
#include "gpu/vk/global_memory.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "gpu/gpu.h"

namespace nexus::gpu::vk {

namespace {
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llX", static_cast<unsigned long long>(v));
    return b;
}
} // namespace

std::string GlobalWindows::Add(const shader::CompiledShader& sh, const ConstantBufferBinding* cbufs, AddressSpace& as) {
    if (!sh.uses_global) return {};
    used_ = true;
    writes_ |= sh.global_writes;
    for (auto [slot, off] : sh.global_bases) {
        const ConstantBufferBinding& cb = cbufs[slot];
        if (!cb.valid || u64{off} + 8 > cb.size) return "a global memory base pointer outside its constant buffer (c[" + std::to_string(slot) + "][" + Hex(off) + "])";
        u64 addr = 0;
        if (!as.Read(cb.address + off, &addr, 8)) return "the constant buffer holding a global memory base pointer is in unmapped GPU memory";
        u64 mbase = 0;
        const AddressSpace::Mapping* m = as.Find(addr, &mbase);
        if (!m) return "a global memory base pointer (" + Hex(addr) + ") into unmapped GPU memory";
        ranges_.push_back({addr, std::min<u64>(mbase + m->size - addr, 64ull << 20), {}});
    }
    return {};
}

std::string GlobalWindows::Create(AddressSpace& as) {
    if (!used_) return {};
    std::sort(ranges_.begin(), ranges_.end(), [](const Range& a, const Range& b) { return a.base < b.base; });
    std::vector<Range> merged;
    for (const Range& r : ranges_) {
        if (!merged.empty() && r.base < merged.back().base + merged.back().size)
            merged.back().size = std::max(merged.back().size, r.base + r.size - merged.back().base);
        else merged.push_back(r);
    }
    ranges_.swap(merged);
    if (ranges_.size() > 64) return "more than 64 global memory buffers in one operation";
    std::string why;
    if (!dev_.CreateBuffer(kTableBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, table_, why)) return why;
    if (!dev_.CreateBuffer(64 * 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, scratch_, why)) return why;
    std::memset(table_.map, 0, kTableBytes);
    std::memset(scratch_.map, 0, scratch_.size);
    const u32 header[4] = {static_cast<u32>(ranges_.size()), 0, 0, 0};
    std::memcpy(table_.map, header, 16);
    u64* e = reinterpret_cast<u64*>(static_cast<u8*>(table_.map) + 16);
    for (size_t k = 0; k < ranges_.size(); ++k) {
        Range& r = ranges_[k];
        if (!dev_.CreateBuffer(r.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, r.buf, why)) return why;
        if (!as.Read(r.base, r.buf.map, r.size)) return "a global memory buffer is in unmapped GPU memory";
        e[3 * k] = r.base;
        e[3 * k + 1] = r.size;
        e[3 * k + 2] = r.buf.address;
    }
    e[192] = scratch_.address;
    return {};
}

std::string GlobalWindows::WriteBack(AddressSpace& as) const {
    if (!writes_) return {};
    for (const Range& r : ranges_)
        if (!as.Write(r.base, r.buf.map, r.size)) return "a global memory buffer could not be written back";
    return {};
}

void GlobalWindows::Destroy() {
    dev_.DestroyBuffer(table_);
    dev_.DestroyBuffer(scratch_);
    for (Range& r : ranges_) dev_.DestroyBuffer(r.buf);
    ranges_.clear();
}

} // namespace nexus::gpu::vk
