// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS loader (Stage 2): NRO executables. Original NEXUS code.
// Layout from https://switchbrew.org/wiki/NRO (read 2026-12-09): a 0x10-byte RocrtHeader, then the
// "NRO0" header at 0x10 with the text/ro/data segment offsets and sizes (memory offsets, which equal
// file offsets in an NRO: the segments are stored uncompressed), the BSS size and the module id.
#pragma once
#include <array>
#include <span>
#include <string>

#include "common/types.h"

namespace nexus::loader {

struct NroInfo {
    u32 file_size = 0;
    u32 text_offset = 0, text_size = 0;
    u32 ro_offset = 0, ro_size = 0;
    u32 data_offset = 0, data_size = 0;
    u32 bss_size = 0;
    std::array<u8, 32> module_id{};
};

// Validates the header and the segment layout. Returns "" on success, otherwise what is wrong.
std::string ParseNro(std::span<const u8> file, NroInfo& out);

} // namespace nexus::loader
