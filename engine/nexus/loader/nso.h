// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS loader: NSO executables (ExeFS modules). Original NEXUS code.
// Layout from https://switchbrew.org/wiki/NSO (read 2026-12-09): "NSO0" header with flags (bits
// 0-2: .text/.rodata/.data LZ4-compressed, bits 3-5: check the segment's SHA-256, bit 7 [22.0.0+]:
// zstd instead of LZ4), per segment file offset / memory offset / decompressed size, the
// compressed file sizes at 0x60, BSS size at 0x3C, ModuleId at 0x40, the SHA-256 of each
// decompressed segment at 0xA0/0xC0/0xE0.
#pragma once
#include <array>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::loader {

struct NsoSegment {
    u32 memory_offset = 0;
    std::vector<u8> data; // decompressed
};

struct NsoImage {
    NsoSegment text, ro, data;
    u32 bss_size = 0;
    std::array<u8, 32> module_id{};
    // Size of the image in memory: the end of .data + BSS, rounded up to a page.
    u64 ImageSize() const;
};

// Parses, decompresses and (where the flags ask for it) hash-checks an NSO. Returns "" or what is
// wrong; zstd-compressed segments are reported as not implemented.
std::string LoadNso(std::span<const u8> file, NsoImage& out);

} // namespace nexus::loader
