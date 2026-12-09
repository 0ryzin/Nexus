// SPDX-License-Identifier: GPL-3.0-or-later
// PFS0 / HFS0 (see partition.h). Original NEXUS code.
#include "fs/partition.h"

#include <cstring>

#include "common/sha256.h"

namespace nexus::fs {

std::string Partition::Open(StoragePtr s) {
    s_ = std::move(s);
    entries_.clear();
    u8 h[16];
    if (!s_ || !s_->Read(0, h, 16)) return "archive header unreadable";
    if (!std::memcmp(h, "PFS0", 4)) hfs0_ = false;
    else if (!std::memcmp(h, "HFS0", 4)) hfs0_ = true;
    else return "not a PFS0/HFS0 archive";
    u32 count, strtab;
    std::memcpy(&count, h + 4, 4);
    std::memcpy(&strtab, h + 8, 4);
    const u64 esize = hfs0_ ? 0x40 : 0x18;
    if (count > 0x10000 || strtab > (16u << 20)) return "archive header out of range";
    const u64 header_size = 16 + esize * count + strtab;
    std::vector<u8> hdr(static_cast<size_t>(header_size));
    if (!s_->Read(0, hdr.data(), hdr.size())) return "archive header truncated";
    const char* names = reinterpret_cast<const char*>(hdr.data() + 16 + esize * count);
    for (u32 i = 0; i < count; ++i) {
        const u8* e = hdr.data() + 16 + esize * i;
        PartitionEntry pe;
        u32 name_off;
        std::memcpy(&pe.offset, e, 8);
        std::memcpy(&pe.size, e + 8, 8);
        std::memcpy(&name_off, e + 16, 4);
        if (name_off >= strtab) return "file name outside the string table";
        pe.name.assign(names + name_off, strnlen(names + name_off, strtab - name_off));
        if (hfs0_) {
            std::memcpy(&pe.hashed_size, e + 20, 4);
            std::memcpy(pe.hash.data(), e + 32, 32);
        }
        pe.offset += header_size;
        if (pe.offset > s_->Size() || pe.size > s_->Size() - pe.offset) return "file \"" + pe.name + "\" lies outside the archive";
        entries_.push_back(std::move(pe));
    }
    return "";
}

const PartitionEntry* Partition::Find(const std::string& name) const {
    for (const auto& e : entries_) if (e.name == name) return &e;
    return nullptr;
}

bool Partition::VerifyHfs0(const PartitionEntry& e) const {
    if (!hfs0_ || e.hashed_size > e.size) return false;
    std::vector<u8> d(e.hashed_size);
    if (!s_->Read(e.offset, d.data(), d.size())) return false;
    return Sha256::Hash(d) == e.hash;
}

} // namespace nexus::fs
