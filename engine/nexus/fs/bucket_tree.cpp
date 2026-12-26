// SPDX-License-Identifier: GPL-3.0-or-later
// Range tables and the storages behind them (bucket_tree.h). Original NEXUS code.
#include "fs/bucket_tree.h"

#include <algorithm>
#include <cstring>

#include "loader/lz4.h"

namespace nexus::fs {

namespace {
constexpr u64 kNode = 0x4000;
template <typename T> T Get(const u8* p) { T v; std::memcpy(&v, p, sizeof v); return v; }

// A storage made of ranges; Part reads within one of them.
class RangeStorage : public Storage {
public:
    u64 Size() const override { return end_; }
    bool Read(u64 off, void* dst, size_t n) const override {
        if (off > end_ || n > end_ - off) return false;
        auto* p = static_cast<u8*>(dst);
        size_t i = static_cast<size_t>(std::upper_bound(starts_.begin(), starts_.end(), off) - starts_.begin()) - 1;
        while (n) {
            const u64 stop = i + 1 < starts_.size() ? starts_[i + 1] : end_;
            const size_t k = static_cast<size_t>(std::min<u64>(n, stop - off));
            if (k && !Part(i, off, p, k)) return false;
            off += k; p += k; n -= k; ++i;
        }
        return true;
    }
    bool Ready(u64 off, size_t n) const override {
        if (off > end_ || n > end_ - off) return true; // (fails at once)
        size_t i = static_cast<size_t>(std::upper_bound(starts_.begin(), starts_.end(), off) - starts_.begin()) - 1;
        while (n) {
            const size_t k = static_cast<size_t>(std::min<u64>(n, (i + 1 < starts_.size() ? starts_[i + 1] : end_) - off));
            if (k && !PartReady(i, off, k)) return false;
            off += k; n -= k; ++i;
        }
        return true;
    }
    virtual bool Part(size_t i, u64 off, u8* dst, size_t n) const = 0;
    virtual bool PartReady(size_t i, u64 off, size_t n) const = 0;
    std::vector<u64> starts_;
    u64 end_ = 0;
};

class AesCtrEx final : public RangeStorage {
public:
    StoragePtr raw_;
    std::vector<std::shared_ptr<AesCtrStorage>> by_range_; // null: not encrypted
    bool Part(size_t i, u64 off, u8* dst, size_t n) const override { return by_range_[i] ? by_range_[i]->Read(off, dst, n) : raw_->Read(off, dst, n); }
    bool PartReady(size_t, u64 off, size_t n) const override { return raw_->Ready(off, n); }
};
class Indirect final : public RangeStorage {
public:
    StoragePtr from_[2];
    struct Source { u64 at; u32 storage; };
    std::vector<Source> source_;
    bool Part(size_t i, u64 off, u8* dst, size_t n) const override { return from_[source_[i].storage]->Read(source_[i].at + (off - starts_[i]), dst, n); }
    bool PartReady(size_t i, u64 off, size_t n) const override { return from_[source_[i].storage]->Ready(source_[i].at + (off - starts_[i]), n); }
};
class ZeroStorage final : public Storage {
public:
    explicit ZeroStorage(u64 size) : size_(size) {}
    u64 Size() const override { return size_; }
    bool Read(u64 off, void* dst, size_t n) const override {
        if (off > size_ || n > size_ - off) return false;
        std::memset(dst, 0, n);
        return true;
    }
private:
    u64 size_;
};
class Compressed final : public RangeStorage {
public:
    StoragePtr data_;
    struct Piece { u64 at; u32 size; u8 type; };
    std::vector<Piece> piece_;
    mutable std::mutex m_;
    struct Block { size_t index = ~size_t{0}; u64 used = 0; std::vector<u8> bytes; };
    mutable std::array<Block, 32> blocks_; // the pieces decompressed last
    mutable u64 clock_ = 0;
    bool PartReady(size_t i, u64, size_t) const override { return piece_[i].type == 1 || data_->Ready(piece_[i].at, piece_[i].size); }
    bool Part(size_t i, u64 off, u8* dst, size_t n) const override {
        const Piece& p = piece_[i];
        const u64 in = off - starts_[i];
        if (p.type == 0) return data_->Read(p.at + in, dst, n);
        if (p.type == 1) { std::memset(dst, 0, n); return true; }
        std::lock_guard<std::mutex> l(m_);
        Block* b = nullptr;
        for (Block& x : blocks_) if (x.index == i) b = &x;
        if (!b) {
            b = &*std::min_element(blocks_.begin(), blocks_.end(), [](const Block& x, const Block& y) { return x.used < y.used; });
            const u64 whole = (i + 1 < starts_.size() ? starts_[i + 1] : end_) - starts_[i];
            std::vector<u8> packed(p.size);
            b->index = ~size_t{0};
            b->bytes.assign(static_cast<size_t>(whole), 0);
            if (!data_->Read(p.at, packed.data(), packed.size()) || !loader::Lz4Decompress(packed, static_cast<size_t>(whole), b->bytes).empty()) return false;
            b->index = i;
        }
        b->used = ++clock_;
        std::memcpy(dst, b->bytes.data() + in, n);
        return true;
    }
};
template <typename T> void Starts(T& s, const std::vector<u8>& e, size_t size) { for (size_t at = 0; at < e.size(); at += size) s.starts_.push_back(Get<u64>(&e[at])); }
} // namespace

std::string BucketTable::Parse(const u8* p) {
    offset = Get<u64>(p);
    size = Get<u64>(p + 8);
    entries = 0;
    if (!size) return {};
    if (std::memcmp(p + 0x10, "BKTR", 4) || Get<u32>(p + 0x14) > 1) return "a range table without its mark";
    entries = Get<u32>(p + 0x18);
    return {};
}

std::string ReadBucketEntries(const Storage& table, u32 count, size_t entry_size, std::vector<u8>& out, u64& end) {
    // the first node (and, for very large tables, a second level) only helps to search: the entries follow
    // in order, as many to a node as fit
    const u64 per_node = (kNode - 0x10) / entry_size, offsets = (kNode - 0x10) / 8;
    const u64 sets = (u64{count} + per_node - 1) / per_node;
    u64 second = 0;
    if (sets > offsets) {
        const u64 l2 = (sets + offsets - 1) / offsets;
        second = (sets - (offsets - (l2 - 1)) + offsets - 1) / offsets;
    }
    if (!count || table.Size() < (1 + second + sets) * kNode) return "a range table smaller than its entries";
    u8 head[0x10];
    if (!table.Read(0, head, sizeof head)) return "a range table that cannot be read";
    end = Get<u64>(head + 8);
    out.clear();
    out.reserve(size_t{count} * entry_size);
    std::vector<u8> node(kNode);
    for (u64 s = 0; s < sets; ++s) {
        if (!table.Read((1 + second + s) * kNode, node.data(), node.size())) return "a range table that cannot be read";
        const u32 n = Get<u32>(&node[4]);
        if (Get<u32>(&node[0]) != s || n != std::min<u64>(per_node, count - s * per_node)) return "a range table whose nodes do not match its header";
        out.insert(out.end(), node.begin() + 0x10, node.begin() + 0x10 + static_cast<long>(n * entry_size));
    }
    for (size_t at = 0; at < out.size(); at += entry_size) {
        const u64 from = Get<u64>(&out[at]), to = at + entry_size < out.size() ? Get<u64>(&out[at + entry_size]) : end;
        if ((at == 0 && from != 0) || to <= from) return "a range table whose ranges are not in order";
    }
    return {};
}

std::string OpenAesCtrEx(StoragePtr raw, const Storage& table, u32 count, const AesKey& key, const std::array<u8, 8>& upper_iv, u64 base_offset, StoragePtr& out) {
    std::vector<u8> e; // {offset, u8 not encrypted, pad, generation}
    auto s = std::make_shared<AesCtrEx>();
    if (std::string w = ReadBucketEntries(table, count, 0x10, e, s->end_); !w.empty()) return w;
    if (s->end_ > raw->Size()) return "a range table that covers more than the update holds";
    Starts(*s, e, 0x10);
    s->raw_ = raw;
    for (size_t at = 0; at < e.size(); at += 0x10) {
        if (e[at + 8]) { s->by_range_.push_back(nullptr); continue; }
        std::array<u8, 8> up; // the counter's upper half: the archive's secure value, then this range's generation (big-endian)
        for (int k = 0; k < 8; ++k) up[static_cast<size_t>(7 - k)] = k < 4 ? e[at + 12 + static_cast<size_t>(k)] : upper_iv[static_cast<size_t>(k)];
        s->by_range_.push_back(std::make_shared<AesCtrStorage>(raw, key, up, base_offset));
    }
    out = s;
    return {};
}

StoragePtr Zeros(u64 size) { return std::make_shared<ZeroStorage>(size); }

std::string OpenIndirect(StoragePtr original, StoragePtr update, const Storage& table, u32 count, StoragePtr& out) {
    std::vector<u8> e; // {offset, offset in the source, source: 0 original, 1 update}, packed
    auto s = std::make_shared<Indirect>();
    if (std::string w = ReadBucketEntries(table, count, 0x14, e, s->end_); !w.empty()) return w;
    Starts(*s, e, 0x14);
    s->from_[0] = original;
    s->from_[1] = update;
    for (size_t at = 0, i = 0; at < e.size(); at += 0x14, ++i) {
        const u64 from = Get<u64>(&e[at + 8]), n = (i + 1 < s->starts_.size() ? s->starts_[i + 1] : s->end_) - s->starts_[i];
        const u32 which = Get<u32>(&e[at + 16]);
        if (which > 1) return "a range from an unknown source";
        if (from > s->from_[which]->Size() || n > s->from_[which]->Size() - from) return which ? "a range outside the update" : "a range outside the original game (is this the update of another version?)";
        s->source_.push_back({from, which});
    }
    out = s;
    return {};
}

std::string OpenCompressed(StoragePtr data, const Storage& table, u32 count, StoragePtr& out) {
    std::vector<u8> e; // {offset, offset in the data, u8 type, level, pad, u32 stored size}
    auto s = std::make_shared<Compressed>();
    if (std::string w = ReadBucketEntries(table, count, 0x18, e, s->end_); !w.empty()) return w;
    Starts(*s, e, 0x18);
    s->data_ = data;
    for (size_t at = 0; at < e.size(); at += 0x18) {
        const Compressed::Piece p{Get<u64>(&e[at + 8]), Get<u32>(&e[at + 0x14]), e[at + 0x10]};
        if (p.type != 0 && p.type != 1 && p.type != 3) return "compression type " + std::to_string(p.type);
        if (p.type == 3 && (p.at > data->Size() || p.size > data->Size() - p.at)) return "a compressed range outside the archive";
        s->piece_.push_back(p);
    }
    out = s;
    return {};
}

} // namespace nexus::fs
