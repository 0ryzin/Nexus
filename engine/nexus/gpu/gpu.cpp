// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU (Stage 2): syncpoints, GPU address spaces, channel submission. Original NEXUS code.
#include "gpu/gpu.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>

#include "common/host_atomic.h"
#include "common/thread_block.h"
#include "common/work.h"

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
    const u32 value = value_[id].fetch_add(1) + 1;
    for (u32 max = max_[id].load(); !ValueReached(max, value) && !max_[id].compare_exchange_weak(max, value);) {} // a CPU-side increment raises the max too
    if (on_increment) on_increment(id, value);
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
AddressSpace::~AddressSpace() {
    if (observer_) observer_->Destroyed(*this);
}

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

u64 AddressSpace::Reserve(u64 size, u32 page_size, u64 align, bool fixed, u64 addr, bool sparse) {
    const Region* r = page_size == small_.page_size ? &small_ : page_size == big_.page_size ? &big_ : nullptr;
    if (!r || size == 0 || !Aligned(size, page_size)) return 0;
    if (fixed) {
        if (!Aligned(addr, page_size) || addr < small_.base || addr + size > big_.base + big_.size || addr + size < addr) return 0;
        if (!Free(addr, size)) return 0;
        reservations_[addr] = {size, page_size, false, sparse};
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
        reservations_[at] = {size, page_size, false, sparse};
        return at;
    }
    return 0;
}

bool AddressSpace::Unreserve(u64 addr, u64 size) {
    auto it = reservations_.find(addr);
    if (it == reservations_.end() || it->second.size != size) return false;
    // mappings inside the reservation go with it (the Linux nvgpu driver unmaps them too)
    if (observer_) observer_->BeforeAccess(*this, addr, size, AccessObserver::Kind::Map);
    MapsChanged(addr, size);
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
    mappings_[gpu_addr] = {size, std::move(memory), cpu_addr, kind, size};
    MapsChanged(gpu_addr, size);
    return gpu_addr;
}

void AddressSpace::MapsChanged(u64 at, u64 size) {
    Work::Did(Work::Maps, 0, size);
    const u64 g = NextMapGeneration();
    changes_.Add(g, at, size);
    generation_ = g;
}

void AddressSpace::Split(u64 at) {
    auto m = mappings_.upper_bound(at);
    if (m == mappings_.begin()) return;
    --m;
    const u64 front = at - m->first;
    if (!front || front >= m->second.size) return;
    Mapping rest = m->second;
    rest.whole = 0;
    rest.cpu_addr += front;
    rest.size -= front;
    m->second.size = front;
    mappings_.emplace(at, std::move(rest));
}

void AddressSpace::MapOver(u64 gpu_addr, u64 size, std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u32 kind) {
    if (!size) return;
    if (observer_) observer_->BeforeAccess(*this, gpu_addr, size, AccessObserver::Kind::Map);
    Split(gpu_addr);
    Split(gpu_addr + size);
    mappings_.erase(mappings_.lower_bound(gpu_addr), mappings_.lower_bound(gpu_addr + size));
    if (memory) mappings_[gpu_addr] = {size, std::move(memory), cpu_addr, kind, size};
    MapsChanged(gpu_addr, size);
}

void AddressSpace::SetSparse(u64 gpu_addr, u64 size, bool on) {
    if (on) sparse_[gpu_addr] = size; else sparse_.erase(gpu_addr);
    MapsChanged(gpu_addr, size);
}

void AddressSpace::CopyTo(AddressSpace& o) const {
    for (const auto& [at, m] : mappings_) o.MapOver(at, m.size, m.memory, m.cpu_addr, m.kind);
    for (const auto& [at, n] : sparse_) o.SetSparse(at, n, true);
}

namespace {
struct MapTimer {
    std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
    ~MapTimer() { Work::Took(Work::Maps, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count())); }
};
} // namespace
void Gpu::MapUnified(u64 gpu_addr, u64 size, std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u32 kind) {
    Do([this, gpu_addr, size, memory = std::move(memory), cpu_addr, kind] {
        const MapTimer timer;
        if (memory) for (u64 k = cpu_addr >> kPlaceStep; k <= (cpu_addr + size - 1) >> kPlaceStep; ++k) places_.insert({memory.get(), k, gpu_addr, size});
        unified_->MapOver(gpu_addr, size, memory, cpu_addr, kind);
        for (const auto& w : unified_spaces_) if (const auto as = w.lock()) as->MapOver(gpu_addr, size, memory, cpu_addr, kind);
    });
}
void Gpu::UnmapUnified(std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u64 size) {
    Do([this, memory = std::move(memory), cpu_addr, size] {
        const MapTimer timer;
        if (!size) return;
        // Where this memory has been mapped (looking through all mappings each time took longer than all else, with thousands of
        // them): what is there now is looked at again, since the place can have got other memory since.
        std::set<std::pair<u64, u64>> gone;
        for (u64 k = cpu_addr >> kPlaceStep; k <= (cpu_addr + size - 1) >> kPlaceStep; ++k)
            for (auto p = places_.lower_bound({memory.get(), k, 0, 0}); p != places_.end() && std::get<0>(*p) == memory.get() && std::get<1>(*p) == k;) {
                const u64 lo = std::get<2>(*p), n = std::get<3>(*p);
                bool there = false; // some of it is still this memory's
                const auto& maps = unified_->mappings();
                auto m = maps.upper_bound(lo);
                if (m != maps.begin()) --m;
                for (; m != maps.end() && m->first < lo + n; ++m) {
                    const AddressSpace::Mapping& x = m->second;
                    if (m->first + x.size <= lo || x.memory != memory) continue;
                    const u64 from = std::max(x.cpu_addr, cpu_addr), to = std::min(x.cpu_addr + x.size, cpu_addr + size);
                    if (from < to) gone.emplace(m->first + (from - x.cpu_addr), to - from);
                    there |= x.cpu_addr < cpu_addr || x.cpu_addr + x.size > cpu_addr + size;
                }
                p = there ? std::next(p) : places_.erase(p);
            }
        for (const auto& [at, n] : gone) {
            unified_->MapOver(at, n, nullptr, 0, 0);
            for (const auto& w : unified_spaces_) if (const auto as = w.lock()) as->MapOver(at, n, nullptr, 0, 0);
        }
    });
}
void Gpu::SparseUnified(u64 gpu_addr, u64 size, bool on) {
    Do([this, gpu_addr, size, on] {
        unified_->SetSparse(gpu_addr, size, on);
        for (const auto& w : unified_spaces_) if (const auto as = w.lock()) as->SetSparse(gpu_addr, size, on);
    });
}
void Gpu::AddUnifiedSpace(const std::shared_ptr<AddressSpace>& as) {
    Do([this, as] {
        std::erase_if(unified_spaces_, [](const auto& w) { return w.expired(); });
        unified_->CopyTo(*as);
        unified_spaces_.push_back(as);
    });
}

u64 AddressSpace::HoleEnd(u64 gpu_addr) const {
    if (auto s = sparse_.upper_bound(gpu_addr); s != sparse_.begin() && gpu_addr - (--s)->first < s->second) {
        u64 end = s->first + s->second;
        if (const auto m = mappings_.upper_bound(gpu_addr); m != mappings_.end()) end = std::min(end, m->first);
        return end;
    }
    auto r = reservations_.upper_bound(gpu_addr);
    if (r == reservations_.begin()) return 0;
    --r;
    u64 end = r->first + r->second.size;
    if (!r->second.sparse || gpu_addr >= end) return 0;
    const auto m = mappings_.upper_bound(gpu_addr);
    if (m != mappings_.end()) end = std::min(end, m->first);
    return end;
}

bool AddressSpace::Remap(u64 gpu_addr, u64 size, std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u32 kind) {
    if (!size || !Aligned(gpu_addr | size, kSmallPage) || gpu_addr + size < gpu_addr) return false;
    const auto r = reservations_.upper_bound(gpu_addr);
    if (r == reservations_.begin() || !InsideReservation(gpu_addr, size) || !std::prev(r)->second.sparse) return false;
    if (observer_) observer_->BeforeAccess(*this, gpu_addr, size, AccessObserver::Kind::Map);
    Split(gpu_addr);
    Split(gpu_addr + size);
    mappings_.erase(mappings_.lower_bound(gpu_addr), mappings_.lower_bound(gpu_addr + size));
    if (memory) mappings_[gpu_addr] = {size, std::move(memory), cpu_addr, kind, size};
    MapsChanged(gpu_addr, size);
    return true;
}

bool AddressSpace::SetKind(u64 gpu_addr, u64 offset, u64 size, u32 kind) {
    const auto it = mappings_.find(gpu_addr);
    if (it == mappings_.end() || !size || !Aligned(offset | size, kSmallPage) || offset > it->second.whole || size > it->second.whole - offset) return false;
    if (observer_) observer_->BeforeAccess(*this, gpu_addr + offset, size, AccessObserver::Kind::Map);
    Split(gpu_addr + offset);
    Split(gpu_addr + offset + size);
    for (auto m = mappings_.find(gpu_addr + offset); m != mappings_.end() && m->first < gpu_addr + offset + size; ++m) m->second.kind = kind;
    MapsChanged(gpu_addr + offset, size);
    return true;
}

bool AddressSpace::Unmap(u64 gpu_addr) {
    auto it = mappings_.find(gpu_addr);
    if (it == mappings_.end() || !it->second.whole) return false;
    const u64 whole = it->second.whole;
    if (observer_) observer_->BeforeAccess(*this, gpu_addr, whole, AccessObserver::Kind::Map); // what the renderer still has for it is written through it
    mappings_.erase(it, mappings_.lower_bound(gpu_addr + whole));
    MapsChanged(gpu_addr, whole);
    auto r = reservations_.find(gpu_addr);
    if (r != reservations_.end() && r->second.auto_for_map) reservations_.erase(r);
    return true;
}

const AddressSpace::Mapping* AddressSpace::Find(u64 gpu_addr, u64* base) const {
    // What was found lately, by thread: the same few mappings are asked for all the time. (A generation belongs to one address
    // space, and is another one after every change.)
    ThreadBlock::Found& f = MyThread().found[(gpu_addr >> 16 ^ gpu_addr >> 24) & 63];
    if (f.generation == generation_ && gpu_addr >= f.lo && gpu_addr < f.hi) {
        if (base) *base = f.lo;
        return static_cast<const Mapping*>(f.what);
    }
    auto it = mappings_.upper_bound(gpu_addr);
    if (it == mappings_.begin()) return nullptr;
    --it;
    if (gpu_addr >= it->first + it->second.size) return nullptr;
    if (base) *base = it->first;
    f = {generation_, it->first, it->first + it->second.size, &it->second};
    return &it->second;
}

template <typename F> bool AddressSpace::Pieces(u64 gpu_addr, u64 size, bool holes, F&& fn) const {
    while (size) {
        u64 base = 0;
        const Mapping* m = Find(gpu_addr, &base);
        if (!m) {
            if (!holes) return false;
            u64 end = HoleEnd(gpu_addr);
            if (!end) { // (nothing was ever mapped there: up to what is)
                const auto next = mappings_.upper_bound(gpu_addr);
                end = next == mappings_.end() ? gpu_addr + size : next->first;
            }
            const u64 n = std::min(size, end - gpu_addr);
            gpu_addr += n;
            size -= n;
            continue;
        }
        const u64 n = std::min(size, base + m->size - gpu_addr);
        if (!fn(*m->memory, m->cpu_addr + (gpu_addr - base), n)) return false;
        gpu_addr += n;
        size -= n;
    }
    return true;
}

bool AddressSpace::Watch(u64 gpu_addr, u64 size, Stamp& out) const {
    out = Stamp{};
    if (!Pieces(gpu_addr, size, true, [](GuestMemory& m, u64 a, u64 n) { return m.Watch(a, n); })) return false;
    out = {true, GuestWriteSerial().load(), GuestWriteSerial().load(), NextMapGeneration()};
    return true;
}

bool AddressSpace::Unchanged(u64 gpu_addr, u64 size, Stamp& stamp) const {
    if (!stamp.valid) return false;
    const u64 now = GuestWriteSerial().load();
    const bool quiet = now == stamp.looked; // no watched page anywhere was written: only the mappings are looked at
    bool moved = generation_ >= stamp.maps;  // something was mapped or unmapped: here?
    const u64 before = MapGenerations().load();
    if (moved && changes_.Over(gpu_addr, size, stamp.maps)) return false;
    if (!Pieces(gpu_addr, size, true, [&](GuestMemory& m, u64 a, u64 n) {
            if (m.MapGeneration() >= stamp.maps) { moved = true; if (m.MappedSince(a, n, stamp.maps)) return false; }
            return quiet || m.Unwritten(a, n, stamp.serial);
        })) return false;
    stamp.looked = now;
    if (moved) stamp.maps = before; // (the changes so far are none of ours)
    return true;
}

AddressSpace::Place AddressSpace::Resolve(u64 gpu_addr, u64 size) const {
    Place r;
    if (!Pieces(gpu_addr, size, false, [&r](GuestMemory& m, u64 a, u64 n) {
            if (r.memory && (r.memory != &m || r.hi != a)) return false;
            if (!r.memory) { r.memory = &m; r.lo = a; }
            r.hi = a + n;
            return true;
        })) return {};
    return r;
}

std::vector<AddressSpace::Place> AddressSpace::Places(u64 gpu_addr, u64 size) const {
    std::vector<Place> out;
    if (!Pieces(gpu_addr, size, true, [&out](GuestMemory& m, u64 a, u64 n) {
            if (!out.empty() && out.back().memory == &m && out.back().hi == a) out.back().hi = a + n;
            else out.push_back({&m, a, a + n});
            return true;
        })) return {};
    return out;
}

bool AddressSpace::Hold(u64 gpu_addr, u64 size, DeviceHolder& holder, std::vector<HeldRange>& out) const {
    std::vector<HeldRange> got;
    if (!Pieces(gpu_addr, size, true, [&](GuestMemory& m, u64 a, u64 n) { return m.Hold(a, n, holder, got); }) || got.empty()) return false; // (what is not mapped nobody can touch)
    out.insert(out.end(), std::make_move_iterator(got.begin()), std::make_move_iterator(got.end()));
    return true;
}

// Descriptors and constants are read a few bytes at a time, again and again from the same pages: each read looked for work of the
// graphics card that has to come first, for the mapping and for the memory, which was half of what a draw cost. A page where
// nothing was in the way is read directly until something changes.
void AddressSpace::Focus(ThreadBlock::Lens& l, u64 page) const {
    if (l.page == page && !l.host && l.generation == generation_ && l.again && --l.again) return;
    l.page = page;
    l.generation = generation_;
    l.changes = observer_->changes;
    l.host = nullptr;
    l.owner.reset();
    l.again = 8;
    u64 base = 0;
    const Mapping* const m = Find(page << 12, &base);
    if (!m || base + m->size < (page + 1) << 12 || m->memory->Registers()) return;
    l.memory = m->memory.get();
    l.cpu = m->cpu_addr + ((page << 12) - base);
    l.memory_generation = m->memory->MapGeneration();
    std::vector<HostRun> run;
    if (!m->memory->HostRuns(l.cpu, 4096, run) || run.size() != 1 || run[0].addr != l.cpu || run[0].size != 4096 || !run[0].host) return;
    if (!observer_->Untouched(*this, page << 12, 4096, run[0].host)) return;
    l.owner = run[0].owner;
    l.host = run[0].host;
}

const u8* AddressSpace::Lying(u64 page) const {
    if (!observer_) return nullptr;
    const ThreadBlock::Lens& l = MyThread().lenses[page & 63];
    return l.page == page && l.host && l.generation == generation_ && l.changes == observer_->changes && static_cast<const GuestMemory*>(l.memory)->MapGeneration() == l.memory_generation ? l.host : nullptr;
}

bool AddressSpace::Read(u64 gpu_addr, void* dst, size_t n) const {
    if (observer_ && n - 1 < 1024 && (gpu_addr & 4095) + n <= 4096) {
        const u64 page = gpu_addr >> 12;
        ThreadBlock::Lens& l = MyThread().lenses[page & 63];
        if (l.page == page && l.host && l.generation == generation_ && l.changes == observer_->changes) {
            const GuestMemory& m = *static_cast<const GuestMemory*>(l.memory); // (as long as the generation is the same, it is there)
            const u64 now = m.MapGeneration();
            if (now != l.memory_generation && !m.MappedSince(l.cpu, 4096, l.memory_generation + 1)) l.memory_generation = now;
            static const bool check = std::getenv("NEXUS_CHECK_LENS") != nullptr; // tests: whether that is so
            if (check && now == l.memory_generation && !observer_->Untouched(*this, gpu_addr & ~u64{4095}, 4096, l.host)) { std::fprintf(stderr, "a page is read directly although work is in the way\n"); std::abort(); }
            if (now == l.memory_generation) { HostLoad(dst, l.host + (gpu_addr & 4095), n); return true; }
        }
        if (!observer_->BeforeAccess(const_cast<AddressSpace&>(*this), gpu_addr, n, AccessObserver::Kind::Read)) return false;
        Focus(l, page);
    } else
    if (observer_ && n && !observer_->BeforeAccess(const_cast<AddressSpace&>(*this), gpu_addr, n, AccessObserver::Kind::Read)) return false;
    u8* out = static_cast<u8*>(dst);
    while (n) {
        u64 base = 0;
        const Mapping* m = Find(gpu_addr, &base);
        if (!m) {
            const u64 end = HoleEnd(gpu_addr);
            if (!end) return false;
            const size_t zeros = static_cast<size_t>(std::min<u64>(n, end - gpu_addr));
            std::memset(out, 0, zeros);
            out += zeros; gpu_addr += zeros; n -= zeros;
            continue;
        }
        const size_t chunk = static_cast<size_t>(std::min<u64>(n, base + m->size - gpu_addr));
        if (m->memory->Read(m->cpu_addr + (gpu_addr - base), out, chunk) != MemFault::None) return false;
        out += chunk; gpu_addr += chunk; n -= chunk;
    }
    return true;
}

bool AddressSpace::ReadZeros(u64 gpu_addr, void* dst, size_t n) const {
    if (Read(gpu_addr, dst, n)) return true;
    bool all = true;
    u8* out = static_cast<u8*>(dst);
    while (n) { // page by page, as far as it goes
        const size_t k = static_cast<size_t>(std::min<u64>(n, kSmallPage - gpu_addr % kSmallPage));
        if (!Read(gpu_addr, out, k)) { std::memset(out, 0, k); all = false; }
        out += k; gpu_addr += k; n -= k;
    }
    return all;
}

bool AddressSpace::Write(u64 gpu_addr, const void* src, size_t n) const {
    ++writes_;
    if (observer_ && n && !observer_->BeforeAccess(const_cast<AddressSpace&>(*this), gpu_addr, n, AccessObserver::Kind::Write)) return false;
    const u8* in = static_cast<const u8*>(src);
    while (n) {
        u64 base = 0;
        const Mapping* m = Find(gpu_addr, &base);
        if (!m) {
            const u64 end = HoleEnd(gpu_addr);
            if (!end) return false;
            const size_t lost = static_cast<size_t>(std::min<u64>(n, end - gpu_addr));
            in += lost; gpu_addr += lost; n -= lost;
            continue;
        }
        const size_t chunk = static_cast<size_t>(std::min<u64>(n, base + m->size - gpu_addr));
        if (m->memory->Write(m->cpu_addr + (gpu_addr - base), in, chunk) != MemFault::None) return false;
        in += chunk; gpu_addr += chunk; n -= chunk;
    }
    return true;
}

} // namespace nexus::gpu
