// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU (Stage 2): syncpoints, GPU address spaces, channel submission. Original NEXUS code.
#include "gpu/gpu.h"

#include <algorithm>
#include <cstdio>
#include <iterator>

namespace nexus::gpu {

// ---------------- syncpoints ----------------
u32 Syncpoints::Allocate() {
    for (u32 i = 1; i < kSyncpointCount; ++i)
        if (!used_[i]) { used_[i] = true; return i; }
    return 0;
}
void Syncpoints::Free(u32 id) { if (Valid(id)) used_[id] = false; }
void Syncpoints::Increment(u32 id) {
    if (!Valid(id)) return;
    ++value_[id];
    if (!ValueReached(max_[id], value_[id])) max_[id] = value_[id]; // a CPU-side increment raises the max too
    if (on_increment) on_increment(id, value_[id]);
}

// ---------------- address space ----------------
namespace {
constexpr u32 kSmallPage = 0x1000;
constexpr u64 kVaLimit = u64{1} << 40; // GM20B: 40-bit GPU virtual addresses
bool Aligned(u64 v, u64 a) { return a && (v % a) == 0; }
u64 AlignUp(u64 v, u64 a) { return (v + a - 1) / a * a; }
} // namespace

// Default layout (NEXUS choice; the console's is not documented on switchbrew): small pages from
// 64 MiB to 16 GiB, big pages (128 KiB, the big_page_size GetCharacteristics reports) from 16 GiB
// to the 40-bit limit. Address 0 stays unmapped so a null GPU pointer faults.
AddressSpace::AddressSpace() { Configure(0x20000, 0x0400'0000, 0x4'0000'0000, kVaLimit); initialized_ = false; }

bool AddressSpace::Configure(u32 big_page_size, u64 va_start, u64 va_split, u64 va_end) {
    if (big_page_size != 0x10000 && big_page_size != 0x20000) return false; // available_big_page_sizes 0x30000
    if (!(va_start < va_split && va_split < va_end && va_end <= kVaLimit)) return false;
    if (!Aligned(va_start, kSmallPage) || !Aligned(va_split, big_page_size) || !Aligned(va_end, big_page_size)) return false;
    if (!reservations_.empty() || !mappings_.empty()) return false;
    small_ = {va_start, va_split - va_start, kSmallPage};
    big_ = {va_split, va_end - va_split, big_page_size};
    initialized_ = true;
    return true;
}

bool AddressSpace::Free(u64 addr, u64 size) const {
    auto it = reservations_.upper_bound(addr);
    if (it != reservations_.end() && it->first < addr + size) return false;
    if (it != reservations_.begin()) {
        --it;
        if (it->first + it->second.size > addr) return false;
    }
    return true;
}

bool AddressSpace::InsideReservation(u64 addr, u64 size) const {
    auto it = reservations_.upper_bound(addr);
    if (it == reservations_.begin()) return false;
    --it;
    return addr >= it->first && addr + size <= it->first + it->second.size;
}

u64 AddressSpace::Reserve(u64 size, u32 page_size, u64 align, bool fixed, u64 addr) {
    const Region* r = page_size == small_.page_size ? &small_ : page_size == big_.page_size ? &big_ : nullptr;
    if (!r || size == 0 || !Aligned(size, page_size)) return 0;
    if (fixed) {
        if (!Aligned(addr, page_size) || addr < small_.base || addr + size > big_.base + big_.size || addr + size < addr) return 0;
        if (!Free(addr, size)) return 0;
        reservations_[addr] = {size, page_size, false};
        return addr;
    }
    align = std::max<u64>(align, page_size);
    if (!Aligned(align, page_size)) return 0;
    u64 at = AlignUp(r->base, align);
    while (at + size <= r->base + r->size) {
        auto it = reservations_.upper_bound(at);
        if (it != reservations_.begin()) {
            auto prev = std::prev(it);
            if (prev->first + prev->second.size > at) { at = AlignUp(prev->first + prev->second.size, align); continue; }
        }
        if (it != reservations_.end() && it->first < at + size) { at = AlignUp(it->first + it->second.size, align); continue; }
        reservations_[at] = {size, page_size, false};
        return at;
    }
    return 0;
}

bool AddressSpace::Unreserve(u64 addr, u64 size) {
    auto it = reservations_.find(addr);
    if (it == reservations_.end() || it->second.size != size) return false;
    // mappings inside the reservation go with it (the Linux nvgpu driver unmaps them too)
    for (auto m = mappings_.lower_bound(addr); m != mappings_.end() && m->first < addr + size;) m = mappings_.erase(m);
    reservations_.erase(it);
    return true;
}

u64 AddressSpace::Map(std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u64 size, u32 page_size, u32 kind, bool fixed, u64 gpu_addr) {
    if (!memory || size == 0) return 0;
    if (fixed) {
        if (!Aligned(gpu_addr, kSmallPage) || !InsideReservation(gpu_addr, size)) return 0;
        auto it = mappings_.upper_bound(gpu_addr);
        if (it != mappings_.end() && it->first < gpu_addr + size) return 0;
        if (it != mappings_.begin() && std::prev(it)->first + std::prev(it)->second.size > gpu_addr) return 0;
    } else {
        const u64 padded = AlignUp(size, page_size);
        gpu_addr = Reserve(padded, page_size, page_size, false, 0);
        if (!gpu_addr) return 0;
        reservations_[gpu_addr].auto_for_map = true;
    }
    mappings_[gpu_addr] = {size, std::move(memory), cpu_addr, kind};
    return gpu_addr;
}

bool AddressSpace::Unmap(u64 gpu_addr) {
    auto it = mappings_.find(gpu_addr);
    if (it == mappings_.end()) return false;
    mappings_.erase(it);
    auto r = reservations_.find(gpu_addr);
    if (r != reservations_.end() && r->second.auto_for_map) reservations_.erase(r);
    return true;
}

const AddressSpace::Mapping* AddressSpace::Find(u64 gpu_addr, u64* base) const {
    auto it = mappings_.upper_bound(gpu_addr);
    if (it == mappings_.begin()) return nullptr;
    --it;
    if (gpu_addr >= it->first + it->second.size) return nullptr;
    if (base) *base = it->first;
    return &it->second;
}

bool AddressSpace::Read(u64 gpu_addr, void* dst, size_t n) const {
    u8* out = static_cast<u8*>(dst);
    while (n) {
        u64 base = 0;
        const Mapping* m = Find(gpu_addr, &base);
        if (!m) return false;
        const size_t chunk = static_cast<size_t>(std::min<u64>(n, base + m->size - gpu_addr));
        if (m->memory->Read(m->cpu_addr + (gpu_addr - base), out, chunk) != MemFault::None) return false;
        out += chunk; gpu_addr += chunk; n -= chunk;
    }
    return true;
}

bool AddressSpace::Write(u64 gpu_addr, const void* src, size_t n) const {
    const u8* in = static_cast<const u8*>(src);
    while (n) {
        u64 base = 0;
        const Mapping* m = Find(gpu_addr, &base);
        if (!m) return false;
        const size_t chunk = static_cast<size_t>(std::min<u64>(n, base + m->size - gpu_addr));
        if (m->memory->Write(m->cpu_addr + (gpu_addr - base), in, chunk) != MemFault::None) return false;
        in += chunk; gpu_addr += chunk; n -= chunk;
    }
    return true;
}

// ---------------- submission ----------------
bool Gpu::Submit(Channel& ch, const std::vector<GpfifoEntry>& entries, std::string& gap) {
    (void)ch;
    if (entries.empty()) return true;
    gap = "GPU command processing (" + std::to_string(entries.size()) + " GPFIFO entr" + (entries.size() == 1 ? "y" : "ies") +
          ", first at GPU address 0x" + [&] { char b[24]; std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(entries[0].address())); return std::string(b); }() +
          ") is not implemented in NEXUS yet";
    return false;
}

} // namespace nexus::gpu
