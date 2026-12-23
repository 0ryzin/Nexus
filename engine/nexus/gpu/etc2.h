// SPDX-License-Identifier: GPL-3.0-or-later
// ETC2 and EAC blocks (4x4) as plain texels, for Vulkan devices that cannot sample them (almost all desktop graphics
// cards; the console's GPU can). Written from the Khronos Data Format Specification 1.3, chapters "ETC2 Compressed
// Texture Image Formats" and before. Original NEXUS code.
#pragma once

#include "common/types.h"

namespace nexus::gpu {

enum class EtcKind { Rgb, RgbA1, Rgba, R11, R11Signed, Rg11, Rg11Signed };
// The block's bytes, and those of one unpacked texel: RGBA8, or 16-bit values (unsigned or signed) for R11 and RG11.
constexpr u32 EtcBlockBytes(EtcKind k) { return k == EtcKind::Rgba || k == EtcKind::Rg11 || k == EtcKind::Rg11Signed ? 16 : 8; }
constexpr u32 EtcTexelBytes(EtcKind k) { return k == EtcKind::R11 || k == EtcKind::R11Signed ? 2 : 4; }

// A whole image of tightly packed blocks, by several threads when it is large.
void DecodeEtc(const u8* blocks, u32 width, u32 height, EtcKind kind, u8* out);

} // namespace nexus::gpu
