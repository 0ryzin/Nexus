// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest memory manager. Original NEXUS code: not derived from yuzu, Eden or Lichii.
#include "memory/address_space.h"

#include <algorithm>
#include <cstring>
#include <shared_mutex>
#include <map>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#undef Yield
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace nexus::mem {

namespace {
constexpr unsigned kLevelBits = 9;
constexpr unsigned kFanout = 1u << kLevelBits;
thread_local FaultInfo g_last_fault;

u8 NeedBit(Access k) {
    switch (k) {
    case Access::Read: return PermR;
    case Access::Write: return PermW;
    default: return PermX;
    }
}
} // namespace

namespace {
// Every host allocation that backs blocks, for MeasureGuestRam.
struct Known {
    std::mutex lock;
    std::map<const u8*, u64> all;
    static Known& The() { static Known* const k = new Known; return *k; }
    void Add(const u8* p, u64 n) { std::lock_guard<std::mutex> g(lock); all[p] = n; }
    void Remove(const u8* p) { std::lock_guard<std::mutex> g(lock); all.erase(p); }
};
} // namespace

GuestRam MeasureGuestRam() {
    GuestRam r;
    Known& k = Known::The();
    std::lock_guard<std::mutex> g(k.lock); // (none goes meanwhile)
    constexpr size_t kBatch = 4096;
#ifdef _WIN32
    static std::vector<PSAPI_WORKING_SET_EX_INFORMATION> ask(kBatch);
#endif
    for (const auto& [p, size] : k.all) {
        r.size += size;
#ifdef _WIN32
        for (u64 at = 0; at < size;) {
            DWORD n = 0;
            for (; n < kBatch && at < size; ++n, at += kHostAllocationAlign) ask[n] = {const_cast<u8*>(p) + at, {}};
            if (!K32QueryWorkingSetEx(GetCurrentProcess(), ask.data(), n * sizeof ask[0])) return r;
            for (DWORD i = 0; i < n; ++i) r.resident += ask[i].VirtualAttributes.Valid ? kHostAllocationAlign : 0;
        }
#elif defined(__linux__)
        const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE)), step = std::max<size_t>(kHostAllocationAlign / page, 1);
        std::vector<unsigned char> there(kBatch * step);
        for (u64 at = 0; at < size; at += there.size() * page) {
            const u64 n = std::min<u64>(there.size() * page, size - at);
            if (mincore(const_cast<u8*>(p) + at, n, there.data())) return r;
            for (size_t i = 0; i < n / page; i += step) r.resident += there[i] & 1 ? kHostAllocationAlign : 0;
        }
#endif
    }
    return r;
}

struct HostChunk {
    HostChunk() { Known::The().Add(memory.get(), MemoryBlock::kChunk); }
    ~HostChunk() { Known::The().Remove(memory.get()); }
    static constexpr size_t kUnits = MemoryBlock::kChunk / kHostAllocationAlign;
    HostAllocation memory = AllocateHost(MemoryBlock::kChunk);
    std::vector<bool> taken = std::vector<bool>(kUnits), dirty = std::vector<bool>(kUnits); // (under Pool's lock)
    size_t next = 0; // where to look first
};
namespace {
struct Pool {
    std::mutex lock;
    std::vector<std::weak_ptr<HostChunk>> chunks;
};
Pool& ThePool() { static Pool* const p = new Pool; return *p; } // (blocks may go after static objects have)
bool Take(HostChunk& c, size_t n, size_t& at) {
    for (const size_t from : {c.next, size_t{0}})
        for (size_t i = from, run = 0; i < HostChunk::kUnits; ++i) {
            run = c.taken[i] ? 0 : run + 1;
            if (run == n) { at = i + 1 - n; c.next = i + 1; return true; }
        }
    return false;
}
} // namespace

MemoryBlock::MemoryBlock(u64 size) : size_((size + kPageMask) & ~kPageMask) {
    if (size_ > kShared) { own_ = AllocateHost(size_); data_ = own_.get(); Known::The().Add(data_, HostAllocationSize(size_)); return; }
    const size_t n = static_cast<size_t>(HostAllocationSize(size_ ? size_ : 1) / kHostAllocationAlign);
    size_t at = 0;
    std::vector<bool> used;
    {
        Pool& pool = ThePool();
        std::lock_guard<std::mutex> g(pool.lock);
        for (auto it = pool.chunks.begin(); it != pool.chunks.end() && !chunk_;) {
            auto c = it->lock();
            if (!c) { it = pool.chunks.erase(it); continue; }
            if (Take(*c, n, at)) chunk_ = std::move(c);
            ++it;
        }
        if (!chunk_) {
            chunk_ = std::make_shared<HostChunk>();
            pool.chunks.push_back(chunk_);
            Take(*chunk_, n, at);
        }
        for (size_t k = 0; k < n; ++k) { used.push_back(chunk_->dirty[at + k]); chunk_->taken[at + k] = chunk_->dirty[at + k] = true; }
    }
    data_ = chunk_->memory.get() + at * kHostAllocationAlign;
    for (size_t k = 0; k < n; ++k) if (used[k]) std::memset(data_ + k * kHostAllocationAlign, 0, kHostAllocationAlign); // new memory is empty
}
MemoryBlock::~MemoryBlock() {
    if (!chunk_) { Known::The().Remove(data_); return; }
    std::lock_guard<std::mutex> g(ThePool().lock);
    const size_t at = static_cast<size_t>(data_ - chunk_->memory.get()) / kHostAllocationAlign, n = static_cast<size_t>(HostAllocationSize(size_ ? size_ : 1) / kHostAllocationAlign);
    for (size_t k = 0; k < n; ++k) chunk_->taken[at + k] = false;
    chunk_->next = std::min(chunk_->next, at);
}
const u8* MemoryBlock::alloc() const { return chunk_ ? chunk_->memory.get() : data_; }
u64 MemoryBlock::alloc_size() const { return chunk_ ? kChunk : HostAllocationSize(size_); }

MemoryBlock::Track& MemoryBlock::MakeTrack() {
    std::lock_guard<std::mutex> g(track_lock_);
    if (!owned_track_) {
        const size_t n = size_ >> kPageShift;
        auto t = std::make_unique<Track>();
        t->watched = std::make_unique<std::atomic<u8>[]>(n);
        t->written = std::make_unique<std::atomic<u64>[]>(n);
        t->held = std::make_unique<std::atomic<u32>[]>(n);
        t->cells = std::make_unique<std::atomic<u64>[]>(n);
        t->beside = std::make_unique<std::atomic<u16>[]>(n);
        t->groups = std::make_unique<std::atomic<u64>[]>((n >> Track::kGroupShift) + 1);
        t->open = std::make_unique<std::atomic<u8>[]>((n >> Track::kGroupShift) + 1);
        owned_track_ = std::move(t);
        track_.store(owned_track_.get(), std::memory_order_release);
    }
    return *owned_track_;
}

namespace {
// Whether an access to this page must wait for its holder.
bool Held(const MemoryBlock::Track& t, u64 page) {
    return t.holds.load(std::memory_order_relaxed) && t.held[page].load(std::memory_order_relaxed) &&
           t.holder.load(std::memory_order_relaxed) != DeviceHolder::writing_back;
}
// The same for [from, to) of its bytes.
bool HeldAt(const MemoryBlock::Track& t, u64 page, u64 from, u64 to) {
    return Held(t, page) && (t.cells[page].load(std::memory_order_relaxed) & MemoryBlock::Track::Cells(from, to));
}
} // namespace

// A radix-tree node: inner nodes hold children, the last level holds pages. `used` counts the
// non-empty entries so that empty nodes can be freed and so the walkers can skip nothing cheaply.
struct AddressSpace::Node {
    std::vector<std::unique_ptr<Node>> kids;
    std::vector<Page> pages;
    unsigned used = 0;
    mutable std::atomic<u8> run{0};     // of a leaf: likewise, whether OneRun
    mutable std::atomic<u8> uniform{0}; // of a leaf: 0 not looked at since it changed, 1 all pages are alike, 2 they are not
};

AddressSpace::AddressSpace(unsigned address_bits) : bits_(address_bits) {
    if (bits_ <= kPageShift || bits_ > 48) throw std::invalid_argument("address_bits must be in 13..48");
    levels_ = (bits_ - kPageShift + kLevelBits - 1) / kLevelBits;
    root_ = std::make_unique<Node>();
    if (levels_ == 1) root_->pages.resize(kFanout); else root_->kids.resize(kFanout);
}
AddressSpace::~AddressSpace() = default;

AddressSpace::Page* AddressSpace::Lookup(u64 pn) const {
    Node* n = Leaf(pn);
    return n ? &n->pages[pn & (kFanout - 1)] : nullptr;
}

AddressSpace::Node* AddressSpace::Leaf(u64 pn) const {
    if (pn >> (bits_ - kPageShift)) return nullptr;
    Node* n = root_.get();
    for (unsigned l = 0; l + 1 < levels_; ++l) {
        const unsigned idx = (pn >> (kLevelBits * (levels_ - 1 - l))) & (kFanout - 1);
        n = n->kids[idx].get();
        if (!n) return nullptr;
    }
    return n;
}

void AddressSpace::Changed(u64 pn, u64 count) {
    for (u64 at = pn & ~u64{kFanout - 1}; at < pn + count; at += kFanout)
        if (Node* n = Leaf(at)) n->uniform.store(0, std::memory_order_relaxed);
}

bool AddressSpace::Uniform(const Node& n) {
    u8 u = n.uniform.load(std::memory_order_relaxed);
    if (!u) {
        u = 1;
        for (const Page& p : n.pages) if (!p.block || p.perm != n.pages[0].perm || p.tag != n.pages[0].tag) { u = 2; break; }
        n.uniform.store(u, std::memory_order_relaxed); // (several readers may find the same)
    }
    return u == 1;
}

bool AddressSpace::OneRun(const Node& n) {
    u8 u = n.run.load(std::memory_order_relaxed);
    if (!u) {
        u = n.pages.empty() || !n.pages[0].block ? 2 : 1;
        for (size_t k = 1; u == 1 && k < n.pages.size(); ++k) if (n.pages[k].block != n.pages[0].block || n.pages[k].offset != n.pages[0].offset + (u64{k} << kPageShift)) u = 2;
        n.run.store(u, std::memory_order_relaxed);
    }
    return u == 1;
}

void AddressSpace::SetPage(u64 pn, Page p) {
    Node* n = root_.get();
    for (unsigned l = 0; l + 1 < levels_; ++l) {
        const unsigned idx = (pn >> (kLevelBits * (levels_ - 1 - l))) & (kFanout - 1);
        auto& child = n->kids[idx];
        if (!child) {
            child = std::make_unique<Node>();
            if (l + 2 == levels_) child->pages.resize(kFanout); else child->kids.resize(kFanout);
            ++n->used;
        }
        n = child.get();
    }
    Page& slot = n->pages[pn & (kFanout - 1)];
    if (!slot.block) { ++n->used; ++mapped_pages_; }
    slot = std::move(p);
    n->uniform.store(0, std::memory_order_relaxed);
    n->run.store(0, std::memory_order_relaxed);
}

void AddressSpace::ClearPage(u64 pn) {
    Node* path[8];
    unsigned idxs[8];
    Node* n = root_.get();
    for (unsigned l = 0; l + 1 < levels_; ++l) {
        path[l] = n;
        idxs[l] = (pn >> (kLevelBits * (levels_ - 1 - l))) & (kFanout - 1);
        n = n->kids[idxs[l]].get();
        if (!n) return;
    }
    Page& slot = n->pages[pn & (kFanout - 1)];
    if (!slot.block) return;
    slot = Page{};
    n->uniform.store(0, std::memory_order_relaxed);
    n->run.store(0, std::memory_order_relaxed);
    --n->used;
    --mapped_pages_;
    // prune empty nodes bottom-up
    for (unsigned l = levels_ - 1; l > 0 && n->used == 0; --l) {
        Node* parent = path[l - 1];
        parent->kids[idxs[l - 1]].reset();
        --parent->used;
        n = parent;
    }
}

bool AddressSpace::RangeOk(u64 addr, u64 size) const {
    return size != 0 && addr < limit() && size <= limit() - addr;
}

void AddressSpace::MapsChanged(u64 addr, u64 size) {
    Work::Did(Work::Maps, 0, size);
    const u64 g = NextMapGeneration();
    changes_.Add(g, addr, size); // (first: who sees the new generation finds what it stands for)
    generation_.store(g, std::memory_order_release);
}

Result AddressSpace::Map(u64 addr, u64 size, BlockPtr block, u64 block_offset, u8 perm, u32 tag) {
    if ((addr | size | block_offset) & kPageMask || size == 0) return Result::Misaligned;
    if (!block || !RangeOk(addr, size)) return Result::OutOfRange;
    if (block_offset > block->size() || size > block->size() - block_offset) return Result::OutOfRange;
    std::unique_lock<RwLock> lk(lock_);
    const u64 first = addr >> kPageShift, count = size >> kPageShift;
    for (u64 i = 0; i < count; ++i) {
        const Page* p = Lookup(first + i);
        if (p && p->block) return Result::Overlap;
    }
    for (u64 i = 0; i < count; ++i)
        SetPage(first + i, Page{block, block_offset + (i << kPageShift), tag, static_cast<u8>(perm & 7)});
    MapsChanged(addr, size);
    return Result::Ok;
}

Result AddressSpace::MapNew(u64 addr, u64 size, u8 perm, u32 tag, BlockPtr* out_block) {
    if ((addr | size) & kPageMask || size == 0) return Result::Misaligned;
    if (!RangeOk(addr, size)) return Result::OutOfRange;
    auto block = std::make_shared<MemoryBlock>(size);
    const Result r = Map(addr, size, block, 0, perm, tag);
    if (r == Result::Ok && out_block) *out_block = std::move(block);
    return r;
}

Result AddressSpace::Alias(u64 dst, u64 src, u64 size, u8 perm, u32 tag) {
    if ((dst | src | size) & kPageMask || size == 0) return Result::Misaligned;
    if (!RangeOk(dst, size) || !RangeOk(src, size)) return Result::OutOfRange;
    std::unique_lock<RwLock> lk(lock_);
    const u64 s0 = src >> kPageShift, d0 = dst >> kPageShift, count = size >> kPageShift;
    std::vector<Page> pages;
    pages.reserve(count);
    for (u64 i = 0; i < count; ++i) {
        const Page* p = Lookup(s0 + i);
        if (!p || !p->block) return Result::NotMapped;
        pages.push_back(*p);
    }
    for (u64 i = 0; i < count; ++i) {
        const Page* p = Lookup(d0 + i);
        if (p && p->block) return Result::Overlap;
    }
    for (u64 i = 0; i < count; ++i)
        SetPage(d0 + i, Page{pages[i].block, pages[i].offset, tag, static_cast<u8>(perm & 7)});
    MapsChanged(dst, size);
    return Result::Ok;
}

Result AddressSpace::Unmap(u64 addr, u64 size) {
    if ((addr | size) & kPageMask || size == 0) return Result::Misaligned;
    if (!RangeOk(addr, size)) return Result::OutOfRange;
    Release(addr, size); // while the holder can still write its bytes through this mapping
    std::unique_lock<RwLock> lk(lock_);
    const u64 first = addr >> kPageShift, count = size >> kPageShift;
    for (u64 i = 0; i < count; ++i) {
        const Page* p = Lookup(first + i);
        if (!p || !p->block) return Result::NotMapped;
    }
    std::vector<BlockPtr> blocks; // kept until no core can write to them any more
    for (u64 i = 0; i < count; ++i) {
        const BlockPtr& b = Lookup(first + i)->block;
        if (blocks.empty() || blocks.back() != b) blocks.push_back(b);
        ClearPage(first + i);
    }
    MapsChanged(addr, size);
    lk.unlock();
    Settle(addr, size);
    NotifyWrite(addr, size); // the range's contents changed (for observers such as a code cache)
    return Result::Ok;
}

Result AddressSpace::Protect(u64 addr, u64 size, u8 perm) {
    if ((addr | size) & kPageMask || size == 0) return Result::Misaligned;
    if (!RangeOk(addr, size)) return Result::OutOfRange;
    std::unique_lock<RwLock> lk(lock_);
    const u64 first = addr >> kPageShift, count = size >> kPageShift;
    for (u64 i = 0; i < count; ++i) {
        const Page* p = Lookup(first + i);
        if (!p || !p->block) return Result::NotMapped;
    }
    for (u64 i = 0; i < count; ++i) Lookup(first + i)->perm = perm & 7;
    Changed(first, count);
    lk.unlock();
    Settle(addr, size);
    NotifyWrite(addr, size); // permissions changed: translated code from this range must be re-checked
    return Result::Ok;
}

Result AddressSpace::Retag(u64 addr, u64 size, u32 tag) {
    if ((addr | size) & kPageMask || size == 0) return Result::Misaligned;
    if (!RangeOk(addr, size)) return Result::OutOfRange;
    std::unique_lock<RwLock> lk(lock_);
    const u64 first = addr >> kPageShift, count = size >> kPageShift;
    for (u64 i = 0; i < count; ++i) {
        const Page* p = Lookup(first + i);
        if (!p || !p->block) return Result::NotMapped;
    }
    for (u64 i = 0; i < count; ++i) Lookup(first + i)->tag = tag;
    Changed(first, count);
    return Result::Ok;
}

bool AddressSpace::NextMappedIn(const Node* n, unsigned level, u64 base, u64 from, u64& out) const {
    const unsigned shift = kLevelBits * (levels_ - 1 - level);
    unsigned idx = from > base ? static_cast<unsigned>(std::min<u64>((from - base) >> shift, kFanout)) : 0;
    for (; idx < kFanout; ++idx) {
        const u64 cb = base + (u64{idx} << shift);
        if (level + 1 == levels_) {
            if (n->pages[idx].block && cb >= from) { out = cb; return true; }
        } else if (const Node* k = n->kids[idx].get()) {
            if (NextMappedIn(k, level + 1, cb, from, out)) return true;
        }
    }
    return false;
}

bool AddressSpace::PrevMappedIn(const Node* n, unsigned level, u64 base, u64 from, u64& out) const {
    if (from < base) return false;
    const unsigned shift = kLevelBits * (levels_ - 1 - level);
    int idx = static_cast<int>(std::min<u64>((from - base) >> shift, kFanout - 1));
    for (; idx >= 0; --idx) {
        const u64 cb = base + (u64{static_cast<unsigned>(idx)} << shift);
        if (level + 1 == levels_) {
            if (n->pages[idx].block && cb <= from) { out = cb; return true; }
        } else if (const Node* k = n->kids[idx].get()) {
            if (PrevMappedIn(k, level + 1, cb, from, out)) return true;
        }
    }
    return false;
}

bool AddressSpace::NextMapped(u64 from_pn, u64& out_pn) const {
    return NextMappedIn(root_.get(), 0, 0, from_pn, out_pn);
}
bool AddressSpace::PrevMapped(u64 from_pn, u64& out_pn) const {
    return PrevMappedIn(root_.get(), 0, 0, from_pn, out_pn);
}

RegionInfo AddressSpace::QueryRegion(u64 addr) const {
    std::shared_lock<RwLock> lk(lock_);
    RegionInfo r;
    if (addr >= limit()) { r.base = limit(); return r; }
    const u64 pn = addr >> kPageShift, total = limit() >> kPageShift;
    const Page* p = Lookup(pn);
    if (p && p->block) {
        const u8 perm = p->perm;
        const u32 tag = p->tag;
        auto same = [&](const Page& x) { return x.block && x.perm == perm && x.tag == tag; };
        u64 lo = pn, hi = pn + 1;
        for (;;) { // downwards, a leaf at a time (a game's heap has almost a million pages)
            if (!lo) break;
            const Node* n = Leaf(lo - 1);
            if (!n) break;
            const u64 first = (lo - 1) & ~u64{kFanout - 1};
            if (Uniform(*n)) { if (!same(n->pages[0])) break; lo = first; continue; }
            while (lo > first && same(n->pages[(lo - 1) & (kFanout - 1)])) --lo;
            if (lo != first) break;
        }
        while (hi < total) {
            const Node* n = Leaf(hi);
            if (!n) break;
            const u64 end = std::min(total, (hi & ~u64{kFanout - 1}) + kFanout);
            if (Uniform(*n)) { if (!same(n->pages[0])) break; hi = end; continue; }
            while (hi < end && same(n->pages[hi & (kFanout - 1)])) ++hi;
            if (hi != end) break;
        }
        r.base = lo << kPageShift; r.size = (hi - lo) << kPageShift;
        r.mapped = true; r.perm = perm; r.tag = tag;
        return r;
    }
    u64 prev = 0, next = 0;
    const u64 lo = PrevMapped(pn, prev) ? prev + 1 : 0;
    const u64 hi = NextMapped(pn, next) ? next : total;
    r.base = lo << kPageShift; r.size = (hi - lo) << kPageShift;
    return r;
}

bool AddressSpace::IsMapped(u64 addr, u64 size) const {
    std::shared_lock<RwLock> lk(lock_);
    if (!RangeOk(addr, size)) return false;
    for (u64 pn = addr >> kPageShift; pn <= (addr + size - 1) >> kPageShift; ++pn) {
        const Page* p = Lookup(pn);
        if (!p || !p->block) return false;
    }
    return true;
}

u64 AddressSpace::MappedPages() const {
    std::shared_lock<RwLock> lk(lock_);
    return mapped_pages_;
}

const FaultInfo& AddressSpace::LastFault() { return g_last_fault; }

void AddressSpace::Release(u64 addr, u64 size) {
    for (u64 at = addr & ~kPageMask; at < addr + size; at += kPageSize) {
        BlockPtr block;
        u64 off = 0;
        const u64 from = (std::max(addr, at) - at) & ~u64{63}, to = std::min<u64>((std::min(addr + size, at + kPageSize) - at + 63) & ~u64{63}, kPageSize);
        {
            std::shared_lock<RwLock> lk(lock_);
            const Page* p = Lookup(at >> kPageShift);
            if (!p || !p->block) continue;
            MemoryBlock::Track* t = p->block->track();
            if (!t || !HeldAt(*t, p->offset >> kPageShift, from, to)) continue;
            block = p->block;
            off = p->offset;
        }
        // without the lock: the holder writes through this address space
        if (DeviceHolder* h = block->track()->holder.load()) h->BeforeHeldAccess(block->data() + off + from, to - from);
    }
}

bool AddressSpace::Watch(u64 addr, u64 size) {
    bool all = true;
    u64 epoch = 0;
    {
    std::shared_lock<RwLock> lk(lock_);
    if (!RangeOk(addr, size)) return false;
    bool started = false;
    AccessChange ended{AccessChange::HostWrites, 0, {}};
    for (u64 pn = addr >> kPageShift; pn <= (addr + size - 1) >> kPageShift; ++pn) {
        const Page* p = Lookup(pn);
        if (!p || !p->block) { all = false; break; }
        MemoryBlock::Track& t = p->block->MakeTrack();
        const u64 page = p->offset >> kPageShift;
        if (t.watched[page].load()) continue;
        // it was not watched: for whoever watched it before, it may have been written since
        t.Note(page);
        t.watched[page].store(1);
        started = true;
        const u64 group = page >> MemoryBlock::Track::kGroupShift;
        if (t.open[group].load() && (pn == (addr + size - 1) >> kPageShift || (page + 1) >> MemoryBlock::Track::kGroupShift != group)) { // (its last page of ours)
            t.open[group].store(0);
            const u64 from = group << MemoryBlock::Track::kGroupShift, end = std::min(from + (u64{1} << MemoryBlock::Track::kGroupShift), p->block->size() >> kPageShift);
            for (u64 k = from; k < end; ++k) if (!t.watched[k].load()) { t.open[group].store(1); break; }
        }
        const u64 host = reinterpret_cast<u64>(p->block->data() + p->offset);
        if (ended.what != AccessChange::Everything) ended.Add(host, host + kPageSize);
    }
    if (started) epoch = AccessChanges::Raise(ended);
    }
    if (epoch) GuestCore::WaitForAll(epoch);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return all;
}

bool AddressSpace::Unwritten(u64 addr, u64 size, u64 serial) const {
    std::shared_lock<RwLock> lk(lock_);
    if (!RangeOk(addr, size)) return false;
    const u64 last = (addr + size - 1) >> kPageShift;
    for (u64 pn = addr >> kPageShift; pn <= last;) {
        const Node* const n = Leaf(pn);
        if (!n) return false;
        const u64 end = std::min(last, pn | (kFanout - 1)); // in this leaf
        const bool run = OneRun(*n);
        while (pn <= end) {
            const Page& p = n->pages[pn & (kFanout - 1)];
            const MemoryBlock::Track* const t = p.block ? p.block->track() : nullptr;
            if (!t) return false;
            const u64 page = p.offset >> kPageShift;
            constexpr u64 kGroup = u64{1} << MemoryBlock::Track::kGroupShift;
            if (run && !t->open[page / kGroup].load() && t->groups[page / kGroup].load() <= serial) { // nothing happened in all of them: those of ours are still watched
                pn += std::min(kGroup - page % kGroup, end - pn + 1);
                continue;
            }
            if (!t->watched[page].load() || t->written[page].load() > serial) return false;
            ++pn;
        }
    }
    return true;
}

bool AddressSpace::Hold(u64 addr, u64 size, DeviceHolder& holder, std::vector<HeldRange>& out) {
    u64 epoch = 0;
    {
    std::unique_lock<RwLock> lk(lock_); // (alone: an access that has just seen the page free finishes first)
    if (!RangeOk(addr, size)) return false;
    const u64 last = (addr + size - 1) >> kPageShift;
    bool some = false;
    for (u64 pn = addr >> kPageShift; pn <= last; ++pn) {
        const Page* p = Lookup(pn);
        if (!p || !p->block) continue; // (nobody can touch what is not there)
        some = true;
        DeviceHolder* none = nullptr;
        MemoryBlock::Track& t = p->block->MakeTrack();
        if (!t.holder.compare_exchange_strong(none, &holder) && none != &holder) {
            if (t.holds.load()) return false; // another device's
            t.holder.store(&holder);
        }
    }
    if (!some) return true;
    AccessChange ended{AccessChange::HostAll, 0, {}};
    for (u64 pn = addr >> kPageShift; pn <= last;) { // a run of consecutive pages of one block at a time
        const Page* p0 = Lookup(pn);
        if (!p0 || !p0->block) { ++pn; continue; }
        u64 n = 1;
        for (; pn + n <= last; ++n) {
            const Page* p = Lookup(pn + n);
            if (!p || p->block != p0->block || p->offset != p0->offset + (n << kPageShift)) break;
        }
        MemoryBlock::Track& t = *p0->block->track();
        const u64 first = p0->offset >> kPageShift;
        const u64 from = pn == addr >> kPageShift ? (addr & kPageMask) & ~u64{63} : 0, to = pn + n - 1 == last ? (((addr + size - 1) & kPageMask) | 63) + 1 : kPageSize;
        for (u64 k = 0; k < n; ++k) {
            const u64 cells = MemoryBlock::Track::Cells(k ? 0 : from, k + 1 == n ? to : kPageSize);
            if (t.held[first + k].fetch_add(1)) t.cells[first + k].fetch_or(cells);
            else { t.cells[first + k].store(cells); t.beside[first + k].store(0); }
        }
        t.holds.fetch_add(n);
        const u64 host = reinterpret_cast<u64>(p0->block->data() + p0->offset);
        if (ended.what != AccessChange::Everything) ended.Add(host, host + (n << kPageShift));
        out.push_back({p0->block->data() + p0->offset + from, ((n - 1) << kPageShift) + to - from, std::shared_ptr<void>(p0->block.get(), [block = p0->block, first, n](void*) {
            MemoryBlock::Track& bt = *block->track();
            for (u64 k = 0; k < n; ++k) bt.held[first + k].fetch_sub(1);
            bt.holds.fetch_sub(n);
        })});
        pn += n;
    }
    epoch = AccessChanges::Raise(ended);
    }
    GuestCore::WaitForAll(epoch);
    return true;
}

void AddressSpace::BeforeHostAccess(u64 addr, u64 size, bool write) {
    if (!size) return;
    Release(addr, size);
    if (!write) return;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    std::shared_lock<RwLock> lk(lock_);
    if (!RangeOk(addr, size)) return;
    for (u64 pn = addr >> kPageShift; pn <= (addr + size - 1) >> kPageShift; ++pn)
        if (const Page* p = Lookup(pn); p && p->block)
            if (MemoryBlock::Track* t = p->block->track()) MemoryBlock::Written(*t, p->offset >> kPageShift);
}

MemFault AddressSpace::Transfer(u64 addr, void* host, size_t n, Access kind, bool is_write, const void* expected, bool* stored) {
    if (n == 0) return MemFault::None;
    const u8 need = NeedBit(kind);
    std::shared_lock<RwLock> lk(lock_);
    u64 cur = addr;
    size_t left = n;
    u64 released = 0; // up to here nobody holds newer bytes, or did not a moment ago (what is held since then belongs to later work)
again:
    // pass 1: every page must be mapped with the permission; report the first failing address
    while (left) {
        MemFault f = MemFault::None;
        if (cur >= limit()) f = MemFault::Unmapped;
        else {
            const Page* p = Lookup(cur >> kPageShift);
            if (!p || !p->block) f = MemFault::Unmapped;
            else if (!(p->perm & need)) f = MemFault::Permission;
        }
        if (f != MemFault::None) { g_last_fault = {cur, kind, f}; return f; }
        const Page* p = Lookup(cur >> kPageShift);
        if (const MemoryBlock::Track* t = p->block->track()) {
            const u64 in = cur & kPageMask;
            if (cur >= released && HeldAt(*t, p->offset >> kPageShift, in, std::min<u64>(in + left, kPageSize))) { // a device has newer bytes: it writes them first
                lk.unlock();
                Release(cur, left);
                released = addr + n;
                lk.lock();
                cur = addr;
                left = n;
                goto again;
            }
        }
        const size_t chunk = std::min<u64>(left, kPageSize - (cur & kPageMask));
        cur += chunk; left -= chunk;
    }
    // pass 2: copy (the shared lock keeps the mappings stable between the passes)
    cur = addr; left = n;
    u8* h = static_cast<u8*>(host);
    while (left) {
        const Page* p = Lookup(cur >> kPageShift);
        const size_t chunk = std::min<u64>(left, kPageSize - (cur & kPageMask));
        u8* g = p->block->data() + p->offset + (cur & kPageMask);
        if (is_write) {
            if (expected) { // (aligned, so in one page)
                if (!(*stored = HostCas(g, expected, h, chunk))) return MemFault::None;
            } else HostStore(g, h, chunk);
            std::atomic_thread_fence(std::memory_order_seq_cst); // (MemoryBlock::Written)
            if (MemoryBlock::Track* t = p->block->track()) MemoryBlock::Written(*t, p->offset >> kPageShift);
        } else {
            HostLoad(h, g, chunk);
        }
        cur += chunk; h += chunk; left -= chunk;
    }
    return MemFault::None;
}

MemFault AddressSpace::Read(u64 addr, void* dst, size_t n, Access kind) {
    return Transfer(addr, dst, n, kind, false);
}

MemFault AddressSpace::Write(u64 addr, const void* src, size_t n) {
    const MemFault f = Transfer(addr, const_cast<void*>(src), n, Access::Write, true);
    if (f == MemFault::None && n) NotifyWrite(addr, n);
    return f;
}

MemFault AddressSpace::CompareExchange(u64 addr, const void* expected, const void* desired, size_t n, bool& stored) {
    stored = false;
    if (addr & (n - 1)) {
        const u64 at = addr & 15, whole = addr - at;
        if (!unaligned_atomics_ || at + n > 16) return MemFault::Alignment;
        for (;;) { // all 16 bytes in one step, whatever the host can do with the part itself
            u8 old[16], now[16];
            if (const MemFault f = Transfer(whole, old, 16, Access::Write, false); f != MemFault::None) return f;
            if (std::memcmp(old + at, expected, n)) return MemFault::None;
            std::memcpy(now, old, 16);
            std::memcpy(now + at, desired, n);
            if (const MemFault f = Transfer(whole, now, 16, Access::Write, true, old, &stored); f != MemFault::None) return f;
            if (stored) { NotifyWrite(addr, n); return MemFault::None; }
        } // (else something beside it changed, or the part itself: looked at again)
    }
    const MemFault f = Transfer(addr, const_cast<void*>(desired), n, Access::Write, true, expected, &stored);
    if (stored) NotifyWrite(addr, n);
    return f;
}

bool AddressSpace::HeldBeside(u64 page) {
    std::shared_lock<RwLock> lk(lock_);
    const Page* p = page < limit() ? Lookup(page >> kPageShift) : nullptr;
    if (!p || !p->block) return false;
    MemoryBlock::Track* t = p->block->track();
    const u64 at = p->offset >> kPageShift;
    return t && Held(*t, at) && t->beside[at].fetch_add(1, std::memory_order_relaxed) < 512; // (then the device writes what it has, once)
}

u8* AddressSpace::HostPage(u64 page, bool write) {
    BeforeHostAccess(page, kPageSize, write);
    const std::span<u8> s = HostSpan(page, kPageSize, write ? PermRW : PermR);
    return s.empty() ? nullptr : s.data();
}

std::span<u8> AddressSpace::HostSpan(u64 addr, u64 size, u8 need) {
    std::shared_lock<RwLock> lk(lock_);
    if (!RangeOk(addr, size)) return {};
    const u64 first = addr >> kPageShift, last = (addr + size - 1) >> kPageShift;
    const Page* p0 = Lookup(first);
    if (!p0 || !p0->block) return {};
    for (u64 pn = first; pn <= last; ++pn) {
        const Page* p = Lookup(pn);
        if (!p || !p->block || p->block != p0->block) return {};
        if (p->offset != p0->offset + ((pn - first) << kPageShift)) return {};
        if ((p->perm & need) != need) return {};
    }
    return {p0->block->data() + p0->offset + (addr & kPageMask), static_cast<size_t>(size)};
}

bool AddressSpace::HostRuns(u64 addr, u64 size, std::vector<HostRun>& out) {
    std::shared_lock<RwLock> lk(lock_);
    if (size == 0 || addr >= limit()) return true;
    const u64 end = size > limit() - addr ? limit() : addr + size;
    u64 pn = addr >> kPageShift;
    const u64 last = (end - 1) >> kPageShift;
    while (pn <= last) {
        u64 next = 0;
        if (!NextMapped(pn, next) || next > last) break; // holes are skipped a node at a time
        pn = next;
        const Page* p0 = Lookup(pn);
        u64 run_end = pn + 1;
        for (; run_end <= last; ++run_end) {
            if (!(run_end & (kFanout - 1)) || run_end == pn + 1) // a leaf whose pages follow each other: all of it at once
                if (const Node* const leaf = Leaf(run_end); leaf && OneRun(*leaf)) {
                    const Page& f = leaf->pages[run_end & (kFanout - 1)];
                    if (f.block != p0->block || f.offset != p0->offset + ((run_end - pn) << kPageShift)) break;
                    run_end = std::min(last, run_end | (kFanout - 1));
                    continue;
                }
            const Page* p = Lookup(run_end);
            if (!p || p->block != p0->block || p->offset != p0->offset + ((run_end - pn) << kPageShift)) break;
        }
        const u64 lo = std::max(addr, pn << kPageShift), hi = std::min(end, run_end << kPageShift);
        MemoryBlock& b = *p0->block;
        out.push_back({lo, hi - lo, b.data() + p0->offset + (lo - (pn << kPageShift)), const_cast<u8*>(b.alloc()), b.alloc_size(),
                       b.alloc_owner() ? b.alloc_owner() : std::shared_ptr<const void>(p0->block, b.data())});
        pn = run_end;
    }
    return true;
}

void AddressSpace::AddWriteObserver(WriteObserver* o) {
    std::lock_guard g(observer_lock_);
    observers_.push_back(o);
    observer_count_.store(static_cast<unsigned>(observers_.size()));
}
void AddressSpace::RemoveWriteObserver(WriteObserver* o) {
    std::lock_guard g(observer_lock_);
    observers_.erase(std::remove(observers_.begin(), observers_.end(), o), observers_.end());
    observer_count_.store(static_cast<unsigned>(observers_.size()));
}
void AddressSpace::NotifyWrite(u64 addr, size_t n) {
    const unsigned count = observer_count_.load();
    if (count == 0) return;
    if (count == 1) { // (the usual case, without a copy)
        WriteObserver* o = nullptr;
        { std::lock_guard g(observer_lock_); if (observers_.size() == 1) o = observers_[0]; }
        if (o) { o->OnGuestWrite(addr, n); return; }
    }
    std::vector<WriteObserver*> copy;
    { std::lock_guard g(observer_lock_); copy = observers_; }
    for (auto* o : copy) o->OnGuestWrite(addr, n);
}

} // namespace nexus::mem
