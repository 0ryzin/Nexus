// SPDX-License-Identifier: GPL-3.0-or-later
// NCA3 (see nca.h). Original NEXUS code.
#include "fs/nca.h"

#include <algorithm>
#include <cstring>

#include "common/sha256.h"
#include "fs/bucket_tree.h"

namespace nexus::fs {

namespace {
template <typename T> T Get(const u8* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
}

std::string Nca::Open(StoragePtr file, const KeySet& keys) {
    file_ = std::move(file);
    std::vector<u8> h(0xC00);
    if (!file_ || !file_->Read(0, h.data(), h.size())) return "NCA header unreadable";
    const auto hk = keys.Get("header_key");
    if (!hk || hk->size() != 32) return "the key \"header_key\" is missing from the keys file";
    AesKey k1, k2;
    std::memcpy(k1.data(), hk->data(), 16);
    std::memcpy(k2.data(), hk->data() + 16, 16);
    const Aes128 dk(k1), tk(k2);
    for (u64 s = 0; s < 6; ++s) XtsDecrypt(dk, tk, s, h.data() + 0x200 * s, 0x200);
    if (std::memcmp(h.data() + 0x200, "NCA3", 4) != 0) {
        if (!std::memcmp(h.data() + 0x200, "NCA2", 4) || !std::memcmp(h.data() + 0x200, "NCA0", 4))
            return "NCA2/NCA0 archives (pre-1.0 formats) are not implemented in NEXUS";
        return "not an NCA, or the header key does not match";
    }
    content_type_ = static_cast<ContentType>(h[0x205]);
    const u8 kaek_index = h[0x207];
    program_id_ = Get<u64>(&h[0x210]);
    key_generation_ = std::max(h[0x206], h[0x220]);
    const unsigned master = key_generation_ ? key_generation_ - 1u : 0u;
    std::memcpy(rights_id_.data(), &h[0x230], 16);
    has_rights_ = false;
    for (u8 b : rights_id_) has_rights_ |= b != 0;
    for (int i = 0; i < 4; ++i) {
        NcaSection& s = sections_[i];
        s = NcaSection{};
        const u32 start = Get<u32>(&h[0x240 + 0x10 * i]), end = Get<u32>(&h[0x244 + 0x10 * i]);
        std::memcpy(fs_headers_[i].data(), &h[0x400 + 0x200 * i], 0x200);
        if (!start && !end) continue;
        if (end < start) return "NCA section " + std::to_string(i) + " has a negative size";
        s.present = true;
        s.offset = u64{start} * 0x200;
        s.size = u64{end - start} * 0x200;
        if (s.offset > file_->Size() || s.size > file_->Size() - s.offset) return "NCA section " + std::to_string(i) + " lies outside the file";
        if (Sha256::Hash(fs_headers_[i]) != *reinterpret_cast<const std::array<u8, 32>*>(&h[0x280 + 0x20 * i]))
            return "NCA section " + std::to_string(i) + " header fails its SHA-256 check";
        const u8* fh = fs_headers_[i].data();
        s.fs_type = fh[2];
        s.hash_type = fh[3];
        s.encryption = fh[4];
        std::memcpy(s.upper_iv.data(), fh + 0x140, 8);
        if (s.hash_type == 2) { // HierarchicalSha256: master hash, block size, layer count, then (offset, size) of the hash table (0x28) and of the PFS0 (0x38)
            s.fs_offset = Get<u64>(fh + 0x8 + 0x38);
            s.fs_size = Get<u64>(fh + 0x8 + 0x40);
        } else if (s.hash_type == 3) { // IVFC: the last level (level 6 of 6) holds the data
            if (std::memcmp(fh + 0x8, "IVFC", 4) != 0) return "NCA section " + std::to_string(i) + ": IVFC header missing";
            const u32 levels = Get<u32>(fh + 0x8 + 0xC);
            if (levels == 0 || levels > 7) return "NCA section " + std::to_string(i) + ": bad IVFC level count";
            const u8* last = fh + 0x8 + 0x10 + 0x18 * (levels - 2); // level headers follow the 0x10-byte IVFC header (master hash level excluded)
            s.fs_offset = Get<u64>(last);
            s.fs_size = Get<u64>(last + 8);
        } else {
            return "NCA section " + std::to_string(i) + " hash type " + std::to_string(s.hash_type) + " is not implemented in NEXUS";
        }
        // (an update's file system lies in the merged section, which is larger than what it stores itself)
        if (s.encryption != 4 && (s.fs_offset > s.size || s.fs_size > s.size - s.fs_offset)) return "NCA section " + std::to_string(i) + ": file system outside the section";
    }
    // section key
    if (has_rights_) {
        const auto enc = keys.TitleKey(rights_id_);
        if (!enc) return "the title key for this NCA's rights id is not available (title.keys or the NSP's ticket)";
        const std::string kek_name = KeyName("titlekek", master);
        const auto kek = keys.Get128(kek_name);
        if (!kek) return "the key \"" + kek_name + "\" is missing from the keys file";
        Aes128(*kek).DecryptBlock(enc->data(), ctr_key_.data());
    } else {
        static const char* const kKak[3] = {"key_area_key_application", "key_area_key_ocean", "key_area_key_system"};
        if (kaek_index > 2) return "unknown key area key index " + std::to_string(kaek_index);
        const std::string name = KeyName(kKak[kaek_index], master);
        const auto kak = keys.Get128(name);
        if (!kak) return "the key \"" + name + "\" is missing from the keys file";
        u8 area[0x40];
        Aes128(*kak).EcbDecrypt({&h[0x300], 0x40}, area);
        std::memcpy(ctr_key_.data(), area + 0x20, 16);
    }
    return "";
}

StoragePtr Nca::Decrypted(int i) const {
    const NcaSection& s = sections_[i];
    StoragePtr raw = Sub(file_, s.offset, s.size);
    if (!raw) return nullptr;
    if (s.encryption == 1) return raw;
    if (s.encryption == 3) return std::make_shared<AesCtrStorage>(raw, ctr_key_, [&] {
        std::array<u8, 8> up;
        for (int k = 0; k < 8; ++k) up[k] = s.upper_iv[7 - k]; // stored little-endian, used big-endian
        return up;
    }(), s.offset);
    return nullptr;
}

std::string Nca::Section(int i, const Nca* original, StoragePtr& out) const {
    const NcaSection& s = sections_[i];
    const std::string name = "NCA section " + std::to_string(i);
    if (s.encryption != 1 && s.encryption != 3 && s.encryption != 4) return name + " encryption type " + std::to_string(s.encryption) + " is not implemented in NEXUS";
    if (Get<u64>(fs_headers_[i].data() + 0x148 + 8)) return name + " is sparse (part of its data is only in the online shop's version), which is not implemented in NEXUS";
    if (s.encryption != 4) {
        out = Decrypted(i);
        return out ? "" : name + " unreadable";
    }
    // an update: its own data with changing counters, then the ranges that say what comes from where
    StoragePtr raw = Sub(file_, s.offset, s.size);
    BucketTable indirect, counters;
    if (std::string e = indirect.Parse(fs_headers_[i].data() + 0x100); !e.empty()) return name + ": " + e;
    if (std::string e = counters.Parse(fs_headers_[i].data() + 0x120); !e.empty()) return name + ": " + e;
    std::array<u8, 8> up;
    for (size_t k = 0; k < 8; ++k) up[k] = s.upper_iv[7 - k];
    auto plain = std::make_shared<AesCtrStorage>(raw, ctr_key_, up, s.offset); // the tables themselves
    StoragePtr t1 = Sub(plain, counters.offset, counters.size), t2 = Sub(plain, indirect.offset, indirect.size), own;
    if (!raw || !t1 || !t2 || !counters.size || !indirect.size) return name + ": an update without its tables";
    if (std::string e = OpenAesCtrEx(raw, *t1, counters.entries, ctr_key_, s.upper_iv, s.offset, own); !e.empty()) return name + ": " + e;
    if (!original || !original->sections_[i].present) return name + " is a game update, which needs the original game";
    StoragePtr base;
    if (std::string e = original->Section(i, nullptr, base); !e.empty()) return "the original game's " + e;
    if (std::string e = OpenIndirect(base, own, *t2, indirect.entries, out); !e.empty()) return name + ": " + e;
    return "";
}

std::string Nca::OpenFs(int i, StoragePtr& out, const Nca* original) const {
    if (i < 0 || i > 3 || !sections_[i].present) return "NCA section " + std::to_string(i) + " is absent";
    const NcaSection& s = sections_[i];
    StoragePtr whole;
    if (std::string e = Section(i, original, whole); !e.empty()) return e;
    out = Sub(whole, s.fs_offset, s.fs_size);
    if (!out) return "NCA section " + std::to_string(i) + (s.encryption == 4 ? ": file system outside the section" : " unreadable");
    BucketTable compressed;
    if (std::string e = compressed.Parse(fs_headers_[i].data() + 0x178); !e.empty()) return "NCA section " + std::to_string(i) + ": " + e;
    if (compressed.size) {
        StoragePtr table = Sub(out, compressed.offset, compressed.size), data = out;
        if (!table) return "NCA section " + std::to_string(i) + ": its compression table is outside it";
        if (std::string e = OpenCompressed(data, *table, compressed.entries, out); !e.empty()) return "NCA section " + std::to_string(i) + ": " + e;
    }
    return "";
}

std::string Nca::VerifyPfs0Section(int i) const {
    const NcaSection& s = sections_[i];
    if (!s.present || s.hash_type != 2) return "not a HierarchicalSha256 section";
    StoragePtr d = Decrypted(i);
    if (!d) return "section unreadable";
    const u8* fh = fs_headers_[i].data() + 0x8;
    const u32 block = Get<u32>(fh + 0x20);
    const u64 table_off = Get<u64>(fh + 0x28), table_size = Get<u64>(fh + 0x30);
    if (!block || table_size > (64u << 20)) return "bad hash table";
    std::vector<u8> table(static_cast<size_t>(table_size));
    if (!d->Read(table_off, table.data(), table.size())) return "hash table unreadable";
    if (std::memcmp(Sha256::Hash(table).data(), fh, 32) != 0) return "hash table fails the master hash";
    std::vector<u8> buf;
    for (u64 off = 0, n = 0; off < s.fs_size; off += block, ++n) {
        const u64 len = std::min<u64>(block, s.fs_size - off);
        buf.resize(static_cast<size_t>(len));
        if (32 * (n + 1) > table.size() || !d->Read(s.fs_offset + off, buf.data(), buf.size())) return "data block unreadable";
        if (std::memcmp(Sha256::Hash(buf).data(), table.data() + 32 * n, 32) != 0) return "data block " + std::to_string(n) + " fails its hash";
    }
    return "";
}

} // namespace nexus::fs
