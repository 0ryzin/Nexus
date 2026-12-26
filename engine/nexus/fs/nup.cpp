// SPDX-License-Identifier: GPL-3.0-or-later
// NUP containers (nup.h). Original NEXUS code.
#include "fs/nup.h"

#include <algorithm>
#include <cstring>
#include <list>

#include "common/host_stats.h"
#include "common/sha256.h"
#include "common/zstd.h"

namespace nexus::fs {

namespace {
template <typename T> T Get(const u8* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
constexpr u32 kNone = 0xFFFFFFFFu;
const char* const kDamaged = "the NUP package is damaged";

// The unpacked small files that were read last, shared by a container's files.
struct Kept {
    const u64 most = [] { const u64 ram = HostStats::Installed() >> 30; return u64{ram && ram < 20 ? 128u : 256u} << 20; }();
    std::mutex m;
    std::list<std::pair<const void*, std::shared_ptr<const ZstdStorage>>> files; // the newest first
    u64 bytes = 0;
};

// A small file, unpacked in memory (by a thread of its own: others are read meanwhile) and forgotten when others were read since.
class PackedFile final : public Storage {
public:
    PackedFile(StoragePtr src, u64 size, std::shared_ptr<Kept> kept) : src_(std::move(src)), size_(size), kept_(std::move(kept)) {}
    u64 Size() const override { return size_; }
    bool Read(u64 off, void* dst, size_t n) const override { return off <= size_ && n <= size_ - off && Data(true)->Read(off, dst, n); }
    bool Ready(u64 off, size_t n) const override { const auto d = Data(false); return d && d->Ready(off, n); }

private:
    std::shared_ptr<const ZstdStorage> Data(bool make) const {
        std::vector<std::shared_ptr<const ZstdStorage>> gone; // (their threads end outside of the lock)
        std::lock_guard<std::mutex> l(kept_->m);
        for (auto it = kept_->files.begin(); it != kept_->files.end(); ++it)
            if (it->first == this) { kept_->files.splice(kept_->files.begin(), kept_->files, it); return it->second; }
        if (!make) return nullptr;
        Unpack how;
        how.in_memory = true;
        auto d = std::make_shared<const ZstdStorage>(src_, size_, std::move(how));
        kept_->files.emplace_front(this, d);
        kept_->bytes += size_;
        while (kept_->bytes > kept_->most && kept_->files.size() > 1) { kept_->bytes -= kept_->files.back().second->Size(); gone.push_back(std::move(kept_->files.back().second)); kept_->files.pop_back(); }
        return d;
    }
    StoragePtr src_;
    u64 size_;
    std::shared_ptr<Kept> kept_;
};

constexpr u64 kSmall = 64u << 20; // larger files are unpacked as they are read (ZstdStorage)
} // namespace

bool IsNup(const Storage& f) {
    u8 m[4];
    return f.Read(0, m, 4) && !std::memcmp(m, "NUP\x01", 4);
}

std::string OpenNup(StoragePtr file, const Unpack& unpack, std::vector<NupPackage>& out) {
    u8 h[0x80];
    if (!file || !file->Read(0, h, sizeof h) || std::memcmp(h, "NUP\x01", 4)) return "not a NUP package";
    const u64 toc_at = Get<u64>(h + 8), toc_size = Get<u64>(h + 0x10), total = Get<u64>(h + 0x40);
    if (total != file->Size()) return "the NUP package is incomplete (its size is not the one it names)";
    if (Get<u16>(h + 4) < 0x80 || Get<u32>(h + 0x4C) || toc_size < 0x30 || toc_size > 1u << 30 || toc_at > total || toc_size > total - toc_at) return kDamaged;
    std::vector<u8> toc(static_cast<size_t>(toc_size));
    if (!file->Read(toc_at, toc.data(), toc.size())) return kDamaged;
    if (const auto sum = Sha256::Hash(toc); std::memcmp(sum.data(), h + 0x18, 32)) return "the NUP package is damaged (its table does not match its checksum)";
    const u64 packages = Get<u32>(&toc[4]), dirs = Get<u64>(&toc[8]), files = Get<u64>(&toc[0x10]), names = Get<u64>(&toc[0x18]), names_size = Get<u64>(&toc[0x20]);
    if (std::memcmp(toc.data(), "TOC\x01", 4) || packages != Get<u32>(h + 0x48) || dirs > toc_size || files > toc_size) return kDamaged;
    const u64 dirs_at = 0x30 + packages * 0x40, files_at = dirs_at + dirs * 0x18, children_at = files_at + files * 0x50;
    if (children_at > names || names > toc_size || names_size > toc_size - names) return kDamaged;
    const u64 children = (names - children_at) / 4;
    auto name = [&](const u8* rec, std::string& s) {
        const u64 at = Get<u32>(rec), n = Get<u32>(rec + 4);
        if (at + n > names_size) return false;
        s.assign(reinterpret_cast<const char*>(&toc[0]) + names + at, static_cast<size_t>(n));
        return n && s.find('/') == std::string::npos && s.find('\0') == std::string::npos;
    };
    const auto kept = std::make_shared<Kept>();
    auto open = [&](const u8* rec) -> StoragePtr {
        const u64 size = Get<u64>(rec + 8), at = Get<u64>(rec + 0x10), stored = Get<u64>(rec + 0x18);
        if (!size) return std::make_shared<MemoryStorage>(std::vector<u8>{});
        StoragePtr s = Sub(file, at, stored);
        if (!s || rec[0x41] || rec[0x40] > 1 || size > u64{1} << 48) return nullptr;
        if (rec[0x40] == 0) return stored == size ? s : nullptr;
        if (size <= kSmall) return std::make_shared<PackedFile>(s, size, kept);
        return std::make_shared<ZstdStorage>(s, size, unpack);
    };
    u64 seen = 0; // (a damaged table can name a folder many times)
    auto walk = [&](auto&& self, u64 dir, const std::string& path, int depth, std::map<std::string, StoragePtr>& list) -> bool {
        const u8* d = &toc[static_cast<size_t>(dirs_at + dir * 0x18)];
        const u64 first = Get<u32>(d + 8), count = Get<u32>(d + 12);
        if (depth > 64 || first + count > children) return false;
        for (u64 k = 0; k < count; ++k) {
            const u64 c = Get<u32>(&toc[static_cast<size_t>(children_at + 4 * (first + k))]);
            if (c >= dirs + files || ++seen > 4 * (dirs + files) + 1000) return false;
            const u8* rec = &toc[static_cast<size_t>(c < dirs ? dirs_at + c * 0x18 : files_at + (c - dirs) * 0x50)];
            std::string n;
            if (!name(rec, n)) return false;
            if (c < dirs) { if (!self(self, c, path + n + "/", depth + 1, list)) return false; continue; }
            if (!(list[path + n] = open(rec))) return false;
        }
        return true;
    };
    for (u64 k = 0; k < packages; ++k) {
        const u8* r = &toc[static_cast<size_t>(0x30 + k * 0x40)];
        const u32 exefs = Get<u32>(r + 12), romfs = Get<u32>(r + 16);
        if (r[0x18] > 2 || (exefs != kNone && exefs >= dirs) || (romfs != kNone && romfs >= dirs)) return kDamaged;
        NupPackage p;
        p.title_id = Get<u64>(r);
        p.version = Get<u32>(r + 0x14);
        p.kind = static_cast<NupPackage::Kind>(r[0x18]);
        p.complete = r[0x19] & 1;
        p.has_romfs = romfs != kNone;
        seen = 0;
        if (exefs != kNone && !walk(walk, exefs, "", 0, p.exefs)) return kDamaged;
        if (romfs != kNone && !walk(walk, romfs, "/", 0, p.romfs)) return kDamaged;
        const u64 meta_at = Get<u64>(r + 0x20), meta_size = Get<u32>(r + 0x28);
        std::vector<u8> meta(meta_at && meta_at <= total && meta_size <= total - meta_at ? static_cast<size_t>(meta_size) : 0);
        if (!meta.empty() && !file->Read(meta_at, meta.data(), meta.size())) return kDamaged;
        for (size_t at = 0; at + 8 <= meta.size();) {
            const u16 type = Get<u16>(&meta[at]);
            const size_t n = Get<u32>(&meta[at + 4]);
            at += 8;
            if (n > meta.size() - at) return kDamaged;
            const auto v = std::span<const u8>(meta).subspan(at, n);
            if (type <= 1 && n >= 0x80 && !std::memcmp(v.data(), "META", 4)) p.npdm.assign(v.begin(), v.end());
            else if ((type == 1 || type == 2) && n == 0x4000 && v[0] != 0xFF && v[0] != 0x89) p.nacp.assign(v.begin(), v.end());
            at += n;
        }
        out.push_back(std::move(p));
    }
    return "";
}

} // namespace nexus::fs
