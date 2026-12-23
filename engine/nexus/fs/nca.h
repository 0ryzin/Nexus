// SPDX-License-Identifier: GPL-3.0-or-later
// NCA ("Nintendo Content Archive") version 3. Original NEXUS code; layout from
// https://switchbrew.org/wiki/NCA (cross-checked with hactool's nca.h):
//   * the first 0xC00 bytes are AES-128-XTS encrypted with header_key, 0x200-byte sectors,
//     Nintendo's big-endian sector tweak;
//   * header at 0x200: "NCA3", distribution, content type, key generation (old), key area key
//     index, content size, program id, content index, SDK version, key generation, signature key
//     generation, rights id (0x230), section table (0x240: start/end in 0x200-byte media units),
//     section header hashes (0x280), encrypted key area (0x300: 4 x 0x10);
//   * section headers at 0x400 + 0x200 * i: version, fs type (0 RomFS, 1 PartitionFs), hash type
//     (2 HierarchicalSha256, 3 HierarchicalIntegrity/IVFC; 5 and 6 the same with SHA3-256), encryption
//     type (1 none, 2 XTS, 3 CTR, 4 CTR-Ex/BKTR; 5 and 6 are 3 and 4 with the hash layers left plain),
//     hash data at 0x8, the section's upper CTR at 0x140, sparse info at 0x148.
//   * a sparse section (what the shop delivers when an update replaces most of the game) stores only the
//     parts that are still used; a range table says where they are, the rest reads as zeros.
// Key generation = max(old, new), master key index = generation - 1 (0 and 1 both mean 0). The key
// area is AES-ECB decrypted with key_area_key_{application,ocean,system}_<index>; key 2 is the CTR
// key. With a rights id, the section key is the title key decrypted with titlekek_<index> instead.
#pragma once
#include <array>
#include <string>

#include "fs/keys.h"
#include "fs/storage.h"

namespace nexus::fs {

enum class ContentType : u8 { Program = 0, Meta = 1, Control = 2, Manual = 3, Data = 4, PublicData = 5 };

struct NcaSection {
    bool present = false;
    u64 offset = 0, size = 0;          // in the NCA
    u8 fs_type = 0, hash_type = 0, encryption = 0;
    bool sparse = false;
    u64 fs_offset = 0, fs_size = 0;    // the file system (PFS0 / RomFS) inside the section
    std::array<u8, 8> upper_iv{};
};

class Nca {
public:
    // Decrypts the header and key area. "" or what is wrong (a missing key is named, never shown).
    std::string Open(StoragePtr file, const KeySet& keys);
    ContentType content_type() const { return content_type_; }
    u64 program_id() const { return program_id_; }
    u8 key_generation() const { return key_generation_; }
    bool has_rights_id() const { return has_rights_; }
    const RightsId& rights_id() const { return rights_id_; }
    const NcaSection& section(int i) const { return sections_[i]; }
    // The decrypted file system of section i (the PFS0 or RomFS image). "" or why not.
    // A section of a game update holds only what changed: it needs the original game's archive.
    std::string OpenFs(int i, StoragePtr& out, const Nca* original = nullptr) const;
    bool is_patch(int i) const { return sections_[i].present && IsPatch(sections_[i]); }
    // Only the parts an update still uses are there.
    bool is_sparse(int i) const { return sections_[i].present && sections_[i].sparse; }
    // Verifies a HierarchicalSha256 (PFS0) section completely: master hash over the hash table and
    // every data block. Returns "" if it is intact.
    std::string VerifyPfs0Section(int i) const;

private:
    static bool IsPatch(const NcaSection& s) { return s.encryption == 4 || s.encryption == 6; }
    std::string Decrypted(int i, StoragePtr& out) const;
    std::string Raw(int i, StoragePtr& out) const; // as stored, a sparse section filled up with zeros
    std::string Section(int i, const Nca* original, StoragePtr& out) const; // decrypted, an update's merged
    StoragePtr file_;
    ContentType content_type_ = ContentType::Program;
    u64 program_id_ = 0;
    u8 key_generation_ = 0;
    bool has_rights_ = false;
    RightsId rights_id_{};
    AesKey ctr_key_{};
    NcaSection sections_[4];
    std::array<u8, 0x200> fs_headers_[4];
};

} // namespace nexus::fs
