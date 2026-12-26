// SPDX-License-Identifier: GPL-3.0-or-later
// Which parts of memory a list of ranges covers, coarsely: a counter for each 64 KiB, by its place modulo 4 GiB. "No" is
// certain, "maybe" is looked into. A game has hundreds of render targets that are newer than its memory and hundreds of pieces that
// programs write in place, while the graphics engines read some words at a time, tens of thousands in a frame: each of those
// reads must not go through the lists. Original NEXUS code.
#pragma once

#include <algorithm>
#include <memory>

#include "common/types.h"

namespace nexus::gpu {

class Footprint {
public:
    void Add(u64 lo, u64 hi) { Change(lo, hi, 1); }
    void Remove(u64 lo, u64 hi) { Change(lo, hi, static_cast<u16>(-1)); }
    bool Maybe(u64 lo, u64 hi) const {
        if (!some_ || hi <= lo) return false;
        const u64 a = lo >> kShift, n = std::min<u64>(((hi - 1) >> kShift) - a + 1, kSize);
        for (u64 k = 0; k < n; ++k) if (n_[(a + k) % kSize]) return true;
        return false;
    }
    bool empty() const { return !some_; }

private:
    static constexpr u32 kShift = 16;
    static constexpr u64 kSize = 1u << 16; // (65,535 ranges over one place at most: more than there can be)
    void Change(u64 lo, u64 hi, u16 by) {
        if (hi <= lo) return;
        const u64 a = lo >> kShift, n = std::min<u64>(((hi - 1) >> kShift) - a + 1, kSize);
        for (u64 k = 0; k < n; ++k) n_[(a + k) % kSize] = static_cast<u16>(n_[(a + k) % kSize] + by);
        some_ += by == 1 ? 1 : -1;
    }
    std::unique_ptr<u16[]> n_ = std::make_unique<u16[]>(kSize);
    i64 some_ = 0;
};

} // namespace nexus::gpu
