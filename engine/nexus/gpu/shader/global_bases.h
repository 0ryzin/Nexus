// SPDX-License-Identifier: GPL-3.0-or-later
// Where a program's global memory accesses point: each access's 64-bit address is traced back to
// a base pointer the program read from a constant buffer (low word at `offset`, high word at
// `offset + 4`), plus offsets computed from anything else (constants, indices). The renderer then
// knows which guest buffers to make available. Original NEXUS code.
#pragma once

#include <map>
#include <set>
#include <string>
#include <utility>

#include "gpu/shader/ir.h"

namespace nexus::gpu::shader {

struct GlobalBases {
    static constexpr u32 kDescriptor = 0x80;
    // slot + kTable: one of the pointers in that constant buffer, 16 bytes apart (address, size): an array of storage buffers with a
    // computed index. The offset is the first one's.
    static constexpr u32 kTable = 0x40;
    std::set<std::pair<u32, u32>> bases; // (constant buffer slot, byte offset of the low word); slot + kDescriptor: the two words are an Ampere constant buffer descriptor
    std::set<u32> images;                // storage image uses whose own memory is accessed
    std::set<std::pair<u32, u32>> written; // of `bases`: the ones stored through (atomics too)
    std::set<u32> written_images;        // of `images`
    bool stores_anywhere = false;        // a store could not be traced
    std::string unresolved;              // why an access could not be traced (empty: all traced)
};

// Follows the registers across blocks (a value is known at a block's entry when every
// predecessor leaves the same base in that register).
GlobalBases FindGlobalBases(const ir::Program& p);

// For each access of global memory a number below `most`: accesses that most likely reach the same buffer (one base
// pointer, or the words of one instruction) have the same one. A program looks a buffer up once and remembers it.
// `bases`: of each of these, the base pointer it goes through ({~0, 0}: none that was traced).
std::map<u32, u32> GroupGlobalAccesses(const ir::Program& p, u32 most, std::set<u32>* untraced = nullptr, std::vector<std::pair<u32, u32>>* bases = nullptr);

// What each of `values` is made of: constant-buffer words at fixed offsets, as they are or masked, shifted and combined
// with OR (values that are something else are left out).
std::map<u32, std::vector<ir::HandleExpr>> TraceCbufWords(const ir::Program& p, const std::set<u32>& values, std::map<u32, std::string>& others);

} // namespace nexus::gpu::shader
