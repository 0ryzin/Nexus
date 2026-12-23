// SPDX-License-Identifier: GPL-3.0-or-later
// One pixel of a colour format as four floats and back, for the 2D engine's copies on the CPU. The formats are
// those of gpu/formats.h whose values are floats to a shader; layouts as in gpu/vk/formats.cpp. Original NEXUS code.
#pragma once

#include "common/types.h"

namespace nexus::gpu {

struct PixelLayout {
    enum Kind : u8 { None, Unorm8, Snorm8, Unorm16, Snorm16, F16, F32, Packed565, Packed1555, Packed2101010, Packed111110 } kind = None;
    u8 comps = 0;
    bool bgra = false;     // the first and third components the other way round
    bool srgb = false;     // the first three components encoded
    bool no_alpha = false; // unused bits where alpha would be: read as 1, written as ones
};
PixelLayout PixelLayoutOf(u32 color_format); // kind None: integers and formats NEXUS does not know

void DecodePixel(const PixelLayout& l, const u8* in, float out[4]); // absent components: 0, alpha 1
void EncodePixel(const PixelLayout& l, const float in[4], u8* out); // limited to the format's range, rounded to nearest

float HalfToF32(u16 h);
u16 F32ToHalf(float f); // ties to even

} // namespace nexus::gpu
