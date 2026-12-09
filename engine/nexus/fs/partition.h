// SPDX-License-Identifier: GPL-3.0-or-later
// PFS0 ("PartitionFs", ExeFS and NSP) and HFS0 ("Sha256PartitionFs", XCI) archives. Original NEXUS
// code; layout from https://switchbrew.org/wiki/NCA#PFS0 and https://switchbrew.org/wiki/XCI
// (cross-checked with hactool's pfs0.h / hfs0.h): magic, file count, string table size, reserved;
// entries (PFS0: offset u64, size u64, name offset u32, reserved u32 = 0x18 bytes; HFS0: the same
// plus hashed region size u32, reserved u64, SHA-256 of the hashed region = 0x40 bytes); the
// string table; file data relative to the end of the header.
#pragma once
#include <array>
#include <string>
#include <vector>

#include "fs/storage.h"

namespace nexus::fs {

struct PartitionEntry {
    std::string name;
    u64 offset = 0, size = 0;          // offset relative to the start of the archive
    u32 hashed_size = 0;               // HFS0 only
    std::array<u8, 32> hash{};         // HFS0 only
};

class Partition {
public:
    // Parses a PFS0 or HFS0 at the start of `s`. "" or what is wrong.
    std::string Open(StoragePtr s);
    bool is_hfs0() const { return hfs0_; }
    const std::vector<PartitionEntry>& entries() const { return entries_; }
    const PartitionEntry* Find(const std::string& name) const;
    StoragePtr OpenFile(const PartitionEntry& e) const { return Sub(s_, e.offset, e.size); }
    // HFS0: checks a file's hashed region against its SHA-256.
    bool VerifyHfs0(const PartitionEntry& e) const;

private:
    StoragePtr s_;
    bool hfs0_ = false;
    std::vector<PartitionEntry> entries_;
};

} // namespace nexus::fs
