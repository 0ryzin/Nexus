// SPDX-License-Identifier: GPL-3.0-or-later
// ASTC blocks (2D, LDR profile) as RGBA8 texels, for Vulkan devices that cannot sample them (most desktop graphics
// cards). Written from the Khronos Data Format Specification 1.3, chapter "ASTC Compressed Texture Image Formats".
// Original NEXUS code.
#pragma once

#include "common/types.h"

namespace nexus::gpu {

// One block of block_w x block_h texels (4..12) to `out`, rows `stride` bytes apart; texels at `w` and `h` and beyond
// are not written (the block hangs over the image's edge). srgb: the endpoints are expanded as for sRGB textures; the
// texels stay encoded. Blocks the LDR profile does not define give the error colour (magenta).
void DecodeAstcBlock(const u8 in[16], u32 block_w, u32 block_h, bool srgb, u8* out, u64 stride, u32 w, u32 h);

// A whole image of tightly packed blocks, by several threads when it is large.
void DecodeAstc(const u8* blocks, u32 width, u32 height, u32 block_w, u32 block_h, bool srgb, u8* out);

} // namespace nexus::gpu
