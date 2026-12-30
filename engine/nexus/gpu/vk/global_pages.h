// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: the page table through which programs reach guest memory. Original NEXUS code.
//
// The storage buffer that a program reads (gpu/shader/spirv.cpp, PageOf): 16 bytes that nothing uses, then 64-bit words e[]:
//   e[0]                     the device's address of the scratch area, where accesses to nowhere go
//   e[1 + k], k < 65536      where in e[] the 4096 pages of the guest's addresses k * 16 MiB and up begin
//   e[65537]                 the same for addresses past the 40 bits that the console has: the part that has nothing
//   then parts of 4096 words, a device address for each 4 KiB; the first has nothing (the scratch area's address in each).
// Parts are kept for as long as they have pages. What changed since the last upload is known, so that a mapping more or
// less costs a few KiB and not the whole table.
#pragma once

#include <vector>

#include "common/types.h"

namespace nexus::gpu::vk {

class PageTable {
public:
    struct Run { u64 base, size, host; }; // guest memory of whole pages, in order, that is at `host` for the device
    void Set(u64 scratch, std::vector<Run> runs);

    const u8* data() const { return reinterpret_cast<const u8*>(words_.data()); }
    u64 bytes() const { return words_.size() * 8; }
    struct Part { u64 at, size; }; // bytes
    std::vector<Part> Changed(); // since the last call
    void AllChanged() { all_ = true; }

private:
    void Pages(u64 from, u64 to, const Run* run); // [from, to) is of `run` now, or of nothing
    std::vector<u64> words_;
    std::vector<u32> used_;  // of each part: its pages that are there
    std::vector<u8> dirty_;  // of each part
    std::vector<u32> free_;
    std::vector<Run> runs_;
    bool top_ = false, all_ = true;
};

} // namespace nexus::gpu::vk
