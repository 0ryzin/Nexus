// SPDX-License-Identifier: GPL-3.0-or-later
// The storages behind a table of ranges ("bucket tree"), as game updates and newer archives use them:
//  * AesCtrExStorage: AES-CTR whose counter changes from range to range (an update's own data);
//  * IndirectStorage: each range comes from the original game or from the update;
//  * CompressedStorage: each range is stored plain, as zeros, or LZ4 compressed.
// Layout of the tables (0x4000-byte nodes: index, count, end offset, then offsets or entries) from
// switchbrew's NCA page ("BKTR", "CompressionInfo"). Original NEXUS code.
#pragma once
#include <mutex>
#include <string>
#include <vector>

#include "fs/storage.h"

namespace nexus::fs {

// Where a table is and how many entries it has (the 0x10-byte "BKTR" header of the NCA's section header).
struct BucketTable {
    u64 offset = 0, size = 0;
    u32 entries = 0;
    // Parses {offset, size, "BKTR", version, count, 0} at p. "" or what is wrong; size 0: no table.
    std::string Parse(const u8* p);
};
// Reads the table's entries of entry_size bytes, checked to be in order from offset 0, and the end of the
// space they cover. "" or what is wrong.
std::string ReadBucketEntries(const Storage& table, u32 count, size_t entry_size, std::vector<u8>& out, u64& end);

std::string OpenAesCtrEx(StoragePtr raw, const Storage& table, u32 count, const AesKey& key, const std::array<u8, 8>& upper_iv, u64 base_offset, StoragePtr& out);
// A storage of zeros.
StoragePtr Zeros(u64 size);
std::string OpenIndirect(StoragePtr original, StoragePtr update, const Storage& table, u32 count, StoragePtr& out);
std::string OpenCompressed(StoragePtr data, const Storage& table, u32 count, StoragePtr& out);

} // namespace nexus::fs
