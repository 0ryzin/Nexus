// SPDX-License-Identifier: GPL-3.0-or-later
// The Tegra X1 GPU's block-linear surface layout. Original NEXUS code.
//
// Sources:
//  * envytools, docs/hw/memory/g80-surface.rst (MIT): a surface is cut into blocks of
//    (1 << block_width) x (1 << block_height) x (1 << block_depth) GOBs, blocks are stored x-major
//    then y then z, GOBs inside a block likewise.
//  * GOB size on Fermi and later, and so the Tegra X1: 64 bytes x 8 rows (512 bytes).
//  * Byte order inside a GOB, as the CPU sees it on Tegra (no VRAM storage types to hide it): the
//    NVIDIA Tegra X1 Technical Reference Manual's block-linear section gives
//      offset = (x % 64 / 32) * 256 + (y % 8 / 2) * 64 + (x % 32 / 16) * 32 + (y % 2) * 16 + x % 16
//    for byte column x and row y. tests/test_gpu.cpp checks this against the independent pixel-index
//    form in ChromiumOS minigbm's tegra.c (BSD).
//  * The Switch 2's GPU has the order of desktop cards and of Tegras since Xavier (Linux, drm_fourcc.h, sector layout 1; MIT):
//    the bits of the 16-byte column and of the second row change places (Lichii's texture decoder has the same).
#pragma once
#include <atomic>

#include "common/types.h"

namespace nexus::gpu {

constexpr u32 kGobWidth = 64, kGobHeight = 8, kGobBytes = 512;

// Which of the two orders surfaces have: that of the console whose program runs (set with its first GPU channel).
inline std::atomic<bool> desktop_gobs{false};

inline u32 GobOffset(u32 x_bytes, u32 y) {
    if (desktop_gobs.load(std::memory_order_relaxed)) return (x_bytes % 64 / 32) * 256 + (y % 8 / 4) * 128 + (x_bytes % 32 / 16) * 64 + (y % 4 / 2) * 32 + (y % 2) * 16 + x_bytes % 16;
    return (x_bytes % 64 / 32) * 256 + (y % 8 / 2) * 64 + (x_bytes % 32 / 16) * 32 + (y % 2) * 16 + x_bytes % 16;
}
// The 32 pieces of 16 bytes of a GOB in the order of memory: column (bytes) and row.
struct GobCell { u32 x, y; };
inline GobCell CellOf(u32 cell, bool desktop) {
    return desktop ? GobCell{(cell >> 4) * 32 + (cell >> 2 & 1) * 16, (cell >> 3 & 1) * 4 + (cell & 3)} : GobCell{(cell >> 4) * 32 + (cell >> 1 & 1) * 16, (cell >> 2 & 3) * 2 + (cell & 1)};
}

// A block-linear surface: width in bytes of one row (width * bytes per element), height and depth
// in rows and slices, block size as log2 of GOBs per block in each direction. Block width other
// than 0 (one GOB) is not used by Maxwell surfaces.
struct BlockLinear {
    u32 width_bytes = 0, height = 0, depth = 1;
    u32 block_height_log2 = 0, block_depth_log2 = 0;

    bool operator==(const BlockLinear&) const = default;
    u32 block_rows() const { return kGobHeight << block_height_log2; }
    u32 block_slices() const { return 1u << block_depth_log2; }
    u32 blocks_x() const { return (width_bytes + kGobWidth - 1) / kGobWidth; }
    u32 blocks_y() const { return (height + block_rows() - 1) / block_rows(); }
    u64 block_bytes() const { return u64{kGobBytes} << (block_height_log2 + block_depth_log2); }
    // Bytes from the start of the surface to the start of slice z's block row 0 (one layer).
    u64 size() const { return block_bytes() * blocks_x() * blocks_y() * ((depth + block_slices() - 1) / block_slices()); }

    // The same without the room for the slices of the last blocks that the surface does not have. A slice of a volume that is drawn
    // by itself has an address inside its blocks: as many bytes as those take, from there, end past the volume.
    u64 used() const { return size() - ((u64{block_slices()} - depth % block_slices()) % block_slices()) * (u64{kGobBytes} << block_height_log2); }

    u64 depth_offset(u32 z) const { return z ? Offset(0, 0, z) : 0; } // where slice z begins

    // Byte offset of byte column x (in bytes), row y, slice z.
    u64 Offset(u32 x, u32 y, u32 z = 0) const {
        const u64 block = (u64{z} / block_slices() * blocks_y() + y / block_rows()) * blocks_x() + x / kGobWidth;
        const u32 y_in_block = y % block_rows();
        const u32 z_in_block = z % block_slices();
        const u64 gob = (u64{z_in_block} << block_height_log2) + y_in_block / kGobHeight; // GOBs ordered y then z
        return block * block_bytes() + gob * kGobBytes + GobOffset(x % kGobWidth, y_in_block % kGobHeight);
    }
};

} // namespace nexus::gpu
