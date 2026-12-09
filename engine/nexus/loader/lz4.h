// SPDX-License-Identifier: GPL-3.0-or-later
// LZ4 block decompression (the raw block format, as NSO segments use it). Original NEXUS code
// written from the LZ4 Block Format description (github.com/lz4/lz4, doc/lz4_Block_format.md).
#pragma once
#include <span>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::loader {

// Decompresses `in` into exactly `out_size` bytes. Returns "" or what is wrong (malformed input,
// an offset before the start of the output, output larger or smaller than out_size).
std::string Lz4Decompress(std::span<const u8> in, size_t out_size, std::vector<u8>& out);

} // namespace nexus::loader
