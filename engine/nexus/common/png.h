// SPDX-License-Identifier: GPL-3.0-or-later
// Writes pictures as PNG files (screenshots). Original NEXUS code, from the PNG specification (W3C) and
// RFC 1950/1951.
#pragma once
#include <span>
#include <vector>

#include "common/types.h"

namespace nexus {

// An opaque 24-bit PNG of width x height RGBA8 pixels, row by row (alpha is dropped).
std::vector<u8> EncodePng(std::span<const u8> rgba, u32 width, u32 height);
// The zlib stream of some bytes (deflate with fixed codes).
std::vector<u8> Deflate(std::span<const u8> data);

} // namespace nexus
