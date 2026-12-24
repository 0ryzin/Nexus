// SPDX-License-Identifier: GPL-3.0-or-later
// Rectangles of guest surfaces to and from rows in host memory, by as few accesses to guest memory as their
// layout allows: a block-linear surface is walked in the order of its memory, and neighbouring runs become one
// access. For the copy engines (texture uploads). Original NEXUS code.
#pragma once

#include <algorithm>
#include <cstring>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/gpu.h"

namespace nexus::gpu {

struct SurfaceRect {
    u32 x = 0, y = 0, z = 0;      // origin: bytes, rows, slice
    u32 bytes = 0, rows = 0;      // of a row; how many
};

// Calls f(offset in the surface, column in bytes and row within the rectangle, bytes) for runs of at most 16
// bytes, in the order of their offsets; whole GOBs as one: g(offset, column, row).
template <typename F, typename G>
void ForEachRun(const BlockLinear& bl, const SurfaceRect& r, F&& f, G&& whole) {
    if (!r.bytes || !r.rows) return;
    const u32 rows = bl.block_rows(), x1 = r.x + r.bytes, y1 = r.y + r.rows;
    const bool desktop = desktop_gobs.load(std::memory_order_relaxed);
    for (u32 by = r.y / rows; by <= (y1 - 1) / rows; ++by)
        for (u32 bx = r.x / kGobWidth; bx <= (x1 - 1) / kGobWidth; ++bx) {
            const u64 block = bl.Offset(bx * kGobWidth, by * rows, r.z);
            const u32 left = bx * kGobWidth;
            for (u32 g = 0; g < rows / kGobHeight; ++g) {
                const u32 top = by * rows + g * kGobHeight;
                if (top + kGobHeight <= r.y || top >= y1) continue;
                if (left >= r.x && left + kGobWidth <= x1 && top >= r.y && top + kGobHeight <= y1) {
                    whole(block + u64{g} * kGobBytes, left - r.x, top - r.y);
                    continue;
                }
                for (u32 cell = 0; cell < 32; ++cell) {
                    const GobCell at = CellOf(cell, desktop);
                    const u32 x = left + at.x, y = top + at.y;
                    if (y < r.y || y >= y1) continue;
                    const u32 a = std::max(x, r.x), b = std::min(x + 16, x1);
                    if (a < b) f(block + u64{g} * kGobBytes + cell * 16 + (a - x), a - r.x, y - r.y, b - a);
                }
            }
        }
}

// One GOB from or to rows `stride` bytes apart.
template <bool kToRows>
inline void CopyGob(u8* gob, u8* rows, u64 stride) {
    const auto each = [&](bool desktop) {
        for (u32 cell = 0; cell < 32; ++cell) {
            const GobCell at = CellOf(cell, desktop);
            u8* p = rows + at.y * stride + at.x;
            if constexpr (kToRows) std::memcpy(p, gob + cell * 16, 16);
            else std::memcpy(gob + cell * 16, p, 16);
        }
    };
    if (desktop_gobs.load(std::memory_order_relaxed)) each(true); else each(false); // (each its own loop)
}

// The first `bytes` of the first `rows` rows of slice z of a surface that is in host memory, tightly packed.
inline void UnpackSlice(const u8* mem, const BlockLinear& bl, u32 z, u32 bytes, u32 rows, u8* out) {
    ForEachRun(bl, {0, 0, z, bytes, rows}, [&](u64 at, u32 x, u32 y, u32 n) { std::memcpy(out + u64{y} * bytes + x, mem + at, n); },
               [&](u64 at, u32 x, u32 y) { CopyGob<true>(const_cast<u8*>(mem) + at, out + u64{y} * bytes + x, bytes); });
}

// The rectangle as tightly packed rows (`out`: bytes * rows). False: unmapped memory. (Space: a GPU address space, or
// anything else with its Read and Write.)
template <typename Space>
bool ReadRect(Space& as, u64 base, const BlockLinear& bl, const SurfaceRect& r, u8* out) {
    // a stretch of runs with at most a GOB between them is read whole
    struct Run { u64 at; u32 x, y, n; }; // n 0: a GOB
    std::vector<Run> runs;
    std::vector<u8> mem;
    bool ok = true;
    u64 end = 0;
    const auto flush = [&] {
        if (runs.empty() || !ok) return;
        const u64 lo = runs.front().at;
        if (mem.size() < end - lo) mem.resize(end - lo);
        ok = as.Read(base + lo, mem.data(), end - lo);
        if (ok)
            for (const Run& k : runs) {
                u8* o = out + u64{k.y} * r.bytes + k.x;
                if (k.n) std::memcpy(o, &mem[k.at - lo], k.n);
                else CopyGob<true>(&mem[k.at - lo], o, r.bytes);
            }
        runs.clear();
    };
    const auto add = [&](u64 at, u32 x, u32 y, u32 n) {
        if (!runs.empty() && (at > end + kGobBytes || at - runs.front().at > (1u << 18))) flush();
        runs.push_back({at, x, y, n});
        end = at + (n ? n : kGobBytes);
    };
    ForEachRun(bl, r, add, [&](u64 at, u32 x, u32 y) { add(at, x, y, 0); });
    flush();
    return ok;
}

// Tightly packed rows to the rectangle; nothing outside it is written.
template <typename Space>
bool WriteRect(Space& as, u64 base, const BlockLinear& bl, const SurfaceRect& r, const u8* in) {
    constexpr u32 kChunk = 1u << 18;
    std::vector<u8> mem(std::min<u64>(kChunk, u64{r.bytes} * r.rows + kGobBytes) + kGobBytes);
    u64 lo = 0, n = 0;
    bool ok = true;
    const auto place = [&](u64 at, u32 bytes) { // where the next bytes go: after the last ones when they follow them
        if (at != lo + n || n + bytes > mem.size()) {
            if (n && ok) ok = as.Write(base + lo, mem.data(), n);
            lo = at;
            n = 0;
        }
        u8* p = mem.data() + n;
        n += bytes;
        return p;
    };
    ForEachRun(bl, r, [&](u64 at, u32 x, u32 y, u32 k) { std::memcpy(place(at, k), in + u64{y} * r.bytes + x, k); },
               [&](u64 at, u32 x, u32 y) { CopyGob<false>(place(at, kGobBytes), const_cast<u8*>(in) + u64{y} * r.bytes + x, r.bytes); });
    if (n && ok) ok = as.Write(base + lo, mem.data(), n);
    return ok;
}

} // namespace nexus::gpu
