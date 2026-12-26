// SPDX-License-Identifier: GPL-3.0-or-later
// RomFS images from files (romfs_build.h). Original NEXUS code; layout, name hash and the size of the hash
// tables from https://switchbrew.org/wiki/RomFS.
#include "fs/romfs_build.h"

#include <algorithm>
#include <cstring>

namespace nexus::fs {

namespace {
constexpr u32 kNone = 0xFFFFFFFFu;

// Pieces one after another, zeros between them.
class Pieces final : public Storage {
public:
    struct Piece { u64 at; StoragePtr data; };
    std::vector<Piece> pieces;
    u64 size = 0;
    u64 Size() const override { return size; }
    bool Read(u64 off, void* dst, size_t n) const override {
        if (off > size || n > size - off) return false;
        auto* d = static_cast<u8*>(dst);
        const u64 end = off + n;
        auto p = std::upper_bound(pieces.begin(), pieces.end(), off, [](u64 v, const Piece& x) { return v < x.at + x.data->Size(); });
        while (off < end) {
            const u64 from = p == pieces.end() ? end : std::min(end, std::max(off, p->at));
            std::memset(d, 0, static_cast<size_t>(from - off));
            d += from - off;
            off = from;
            if (off == end) break;
            const size_t k = static_cast<size_t>(std::min(end, p->at + p->data->Size()) - off);
            if (!p->data->Read(off - p->at, d, k)) return false;
            d += k; off += k; ++p;
        }
        return true;
    }
    bool Ready(u64 off, size_t n) const override {
        const u64 end = off + n;
        for (auto p = std::upper_bound(pieces.begin(), pieces.end(), off, [](u64 v, const Piece& x) { return v < x.at + x.data->Size(); }); p != pieces.end() && p->at < end; ++p) {
            const u64 from = std::max(off, p->at), to = std::min(end, p->at + p->data->Size());
            if (from < to && !p->data->Ready(from - p->at, static_cast<size_t>(to - from))) return false;
        }
        return true;
    }
};

u32 HashOf(u32 parent, const std::string& name) {
    u32 h = parent ^ 123456789u;
    for (char c : name) h = (h >> 5 | h << 27) ^ static_cast<u8>(c);
    return h;
}
size_t Buckets(size_t n) {
    if (n < 3) return 3;
    if (n < 19) return n | 1;
    while (n % 2 == 0 || n % 3 == 0 || n % 5 == 0 || n % 7 == 0 || n % 11 == 0 || n % 13 == 0 || n % 17 == 0) ++n;
    return n;
}
void Put32(std::vector<u8>& v, size_t at, u32 x) { std::memcpy(v.data() + at, &x, 4); }
void Put64(std::vector<u8>& v, size_t at, u64 x) { std::memcpy(v.data() + at, &x, 8); }

struct Dir { std::map<std::string, Dir> dirs; std::map<std::string, StoragePtr> files; };
} // namespace

StoragePtr BuildRomFs(const std::map<std::string, StoragePtr>& files) {
    Dir root;
    size_t dir_count = 1;
    for (const auto& [path, data] : files) {
        Dir* d = &root;
        size_t at = 1;
        for (size_t slash; (slash = path.find('/', at)) != std::string::npos; at = slash + 1) {
            const auto [it, fresh] = d->dirs.try_emplace(path.substr(at, slash - at));
            dir_count += fresh;
            d = &it->second;
        }
        if (!data) return nullptr;
        d->files[path.substr(at)] = data;
    }
    auto image = std::make_shared<Pieces>();
    std::vector<u8> dirs, names; // the two entry tables
    std::vector<u32> dir_hash(Buckets(dir_count), kNone), file_hash(Buckets(files.size()), kNone);
    u64 data_end = 0;
    // An entry: `fields` bytes and the name, chained into its hash bucket (the link is at `link`).
    auto entry = [](std::vector<u8>& t, std::vector<u32>& hash, u32 parent, const std::string& name, size_t fields, size_t link) {
        const u32 at = static_cast<u32>(t.size());
        t.resize(at + fields + ((name.size() + 3) & ~size_t{3}));
        u32& bucket = hash[HashOf(parent, name) % hash.size()];
        Put32(t, at + link, bucket);
        bucket = at;
        Put32(t, at + fields - 4, static_cast<u32>(name.size()));
        std::memcpy(t.data() + at + fields, name.data(), name.size());
        return at;
    };
    auto add = [&](auto&& self, const Dir& d, u32 parent, const std::string& name) -> u32 {
        const u32 me = entry(dirs, dir_hash, parent, name, 0x18, 0x10);
        Put32(dirs, me, parent);
        for (size_t k = 4; k < 0x10; k += 4) Put32(dirs, me + k, kNone);
        u32 last = kNone;
        for (const auto& [n, data] : d.files) {
            const u32 f = entry(names, file_hash, me, n, 0x20, 0x18);
            Put32(names, f, me);
            Put32(names, f + 4, kNone);
            Put64(names, f + 8, data_end);
            Put64(names, f + 16, data->Size());
            if (data->Size()) image->pieces.push_back({data_end, data});
            data_end = (data_end + data->Size() + 15) & ~u64{15};
            if (last == kNone) Put32(dirs, me + 12, f); else Put32(names, last + 4, f);
            last = f;
        }
        last = kNone;
        for (const auto& [n, sub] : d.dirs) {
            const u32 c = self(self, sub, me, n);
            if (last == kNone) Put32(dirs, me + 8, c); else Put32(dirs, last + 4, c);
            last = c;
        }
        return me;
    };
    add(add, root, 0, "");
    if (dirs.size() > (64u << 20) || names.size() > (256u << 20)) return nullptr;
    // the header and the tables, then the data
    const u64 parts[4] = {dir_hash.size() * 4, dirs.size(), file_hash.size() * 4, names.size()};
    const void* const from[4] = {dir_hash.data(), dirs.data(), file_hash.data(), names.data()};
    std::vector<u8> head(0x50);
    Put64(head, 0, 0x50);
    for (size_t k = 0; k < 4; ++k) {
        const size_t at = head.size();
        Put64(head, 8 + 16 * k, at);
        Put64(head, 16 + 16 * k, parts[k]);
        head.resize(at + static_cast<size_t>(parts[k]));
        if (parts[k]) std::memcpy(head.data() + at, from[k], static_cast<size_t>(parts[k]));
    }
    head.resize((head.size() + 0x1FF) & ~size_t{0x1FF});
    Put64(head, 0x48, head.size());
    for (auto& p : image->pieces) p.at += head.size();
    image->size = head.size() + data_end;
    image->pieces.insert(image->pieces.begin(), {0, std::make_shared<MemoryStorage>(std::move(head))});
    return image;
}

} // namespace nexus::fs
