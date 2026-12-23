// SPDX-License-Identifier: GPL-3.0-or-later
// Vertex and index data kept between draws (see stream_cache.h). Original NEXUS code.
#include "gpu/vk/stream_cache.h"

#include <algorithm>
#include <cstring>

namespace nexus::gpu::vk {

void StreamCache::Drop(Entry& e) {
    if (e.has) held_ -= e.kept.buffer.size;
    if (e.kept.buffer.buffer) dropped_.push_back(e.kept.buffer);
    e.kept = Indices{};
    e.has = false;
}

void StreamCache::BeginOperation() {
    if (tick_ / 4096 != trimmed_) { trimmed_ = tick_ / 4096; Trim(); }
    for (Device::Buffer& b : dropped_) dev_.DestroyBuffer(b); // (after the batch that uses it)
    dropped_.clear();
}

StreamCache::Entry& StreamCache::Look(AddressSpace& as, const Key& key, u64 address, u64 bytes, bool& unchanged) {
    ++tick_;
    Entry& e = entries_[key];
    e.last_use = tick_;
    unchanged = e.ready = false;
    if (tick_ < e.quiet_until) return e;
    if (e.stamp.cpu.valid) {
        if (bytes <= e.bytes && surfaces_.DirtyOver(e.place).empty() && surfaces_.Unchanged(as, address, e.bytes, e.place, e.stamp)) {
            unchanged = e.ready = true;
            if (e.changes && tick_ % 64 == 0) --e.changes;
            return e;
        }
        if (bytes <= e.bytes && ++e.changes > 8) { // a buffer that is written again and again
            Drop(e);
            e.stamp = {};
            e.changes = 4;
            e.quiet_until = tick_ + 2048;
            return e;
        }
    }
    Drop(e);
    e.bytes = std::max(bytes, e.bytes);
    e.place = as.Resolve(address, e.bytes);
    if (!e.place && e.bytes != bytes) { e.bytes = bytes; e.place = as.Resolve(address, bytes); }
    e.stamp = {};
    if (e.place) surfaces_.Stamp(as, address, e.bytes, e.stamp); // unwritten until the next use: then it is kept
    return e;
}

const Device::Buffer* StreamCache::Vertices(AddressSpace& as, u64 address, u64 bytes, u64 layout, const Make& make) {
    if (bytes < kSmallest) return nullptr;
    bool unchanged = false;
    Entry& e = Look(as, Key{as.id(), address, layout ? kWide : 0, layout}, address, bytes, unchanged);
    if (!unchanged) return nullptr;
    if (!e.has) {
        std::string why;
        std::vector<u8> wide;
        if (layout) {
            std::vector<u8> guest(e.bytes);
            if (!as.Read(address, guest.data(), guest.size())) return nullptr;
            wide = make(guest);
        }
        const bool made = dev_.CreateBuffer(layout ? wide.size() : e.bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, true, e.kept.buffer, why);
        if (made && layout) std::memcpy(e.kept.buffer.map, wide.data(), wide.size());
        if (!made || (!layout && !as.Read(address, e.kept.buffer.map, e.bytes))) {
            if (e.kept.buffer.buffer) dev_.DestroyBuffer(e.kept.buffer);
            e.kept.buffer = Device::Buffer{};
            return nullptr;
        }
        e.has = true;
        held_ += e.kept.buffer.size;
        ++copies;
    }
    ++reuses;
    return &e.kept.buffer;
}

const StreamCache::Indices* StreamCache::Find(AddressSpace& as, u64 address, u64 bytes, u32 index_size, bool restart) {
    if (bytes < kSmallest / 4) return nullptr;
    bool unchanged = false;
    Entry& e = Look(as, Key{as.id(), address, bytes, index_size | u32{restart} << 8}, address, bytes, unchanged);
    if (!unchanged || !e.has) return nullptr;
    ++reuses;
    return &e.kept;
}

void StreamCache::Keep(AddressSpace& as, u64 address, u64 bytes, u32 index_size, bool restart, const std::vector<u8>& made, i64 lo, i64 hi) {
    const auto it = entries_.find(Key{as.id(), address, bytes, index_size | u32{restart} << 8});
    if (it == entries_.end() || !it->second.ready || it->second.has || made.empty()) return; // (kept at the second use without a write)
    Entry& e = it->second;
    std::string why;
    if (!dev_.CreateBuffer(made.size(), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, true, e.kept.buffer, why)) {
        if (e.kept.buffer.buffer) dev_.DestroyBuffer(e.kept.buffer);
        e.kept = Indices{};
        return;
    }
    std::memcpy(e.kept.buffer.map, made.data(), made.size());
    e.kept.lo = lo;
    e.kept.hi = hi;
    e.has = true;
    held_ += e.kept.buffer.size;
    ++copies;
}

void StreamCache::Forget(u64 as_id) {
    for (auto it = entries_.begin(); it != entries_.end();)
        if (std::get<0>(it->first) == as_id) { Drop(it->second); it = entries_.erase(it); } else ++it;
}
void StreamCache::Clear() {
    for (auto& [key, e] : entries_) Drop(e);
    entries_.clear();
    for (Device::Buffer& b : dropped_) dev_.DestroyBuffer(b);
    dropped_.clear();
}
// Entries that were not used for long, then the least recently used ones past the budget.
void StreamCache::Trim() {
    for (auto it = entries_.begin(); it != entries_.end();)
        if (it->second.last_use + (u64{1} << 17) < tick_) { Drop(it->second); it = entries_.erase(it); } else ++it;
    while (held_ > kBudget) {
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
            if (it->second.has && (oldest == entries_.end() || it->second.last_use < oldest->second.last_use)) oldest = it;
        if (oldest == entries_.end()) return;
        Drop(oldest->second);
        entries_.erase(oldest);
    }
}

} // namespace nexus::gpu::vk
