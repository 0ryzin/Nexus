// SPDX-License-Identifier: GPL-3.0-or-later
// Unpacking an image of compressed blocks row by row, by several threads when it is large. Original NEXUS code.
#pragma once
#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>

#include "common/types.h"

namespace nexus::gpu {

// row(y) for every row of blocks 0..ny-1, of nx blocks each.
template <typename F> void ForBlockRows(u32 nx, u32 ny, const F& row) {
    const u32 n = u64{nx} * ny < 2048 ? 1 : std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    if (n == 1) { for (u32 y = 0; y < ny; ++y) row(y); return; }
    std::atomic<u32> next{0};
    std::vector<std::thread> t;
    const auto work = [&] { for (u32 y; (y = next.fetch_add(1)) < ny;) row(y); };
    for (u32 k = 1; k < n; ++k) t.emplace_back(work);
    work();
    for (std::thread& x : t) x.join();
}

} // namespace nexus::gpu
