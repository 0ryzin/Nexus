// SPDX-License-Identifier: GPL-3.0-or-later
// The interface between the NEXUS CPU and guest memory. The CPU never sees host pointers: every
// access goes through GuestMemory, so the memory manager (page tables, permissions, the Horizon
// kernel's address-space rules) can be developed and tested independently of the CPU.
#pragma once
#include <thread>
#include <mutex>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

#include "common/work.h"
#include "common/host_alloc.h"
#include "common/host_atomic.h"
#include "common/types.h"

namespace nexus {

enum class Access : u8 { Read, Write, Execute };

// Why an access failed. The CPU turns these into the architectural data/instruction abort that the
// kernel layer handles; the memory implementation only reports what happened.
enum class MemFault : u8 { None, Unmapped, Permission, Alignment }; // Alignment: raised by the CPU, not by memory

// A guest range backed by one contiguous piece of one host allocation (HostRuns). Devices that use
// guest memory in place (the Vulkan renderer, through VK_EXT_external_memory_host) identify the
// allocation by `alloc` and import it whole or in aligned pieces; `owner`, when set, keeps the
// allocation alive while it is held.
struct HostRun {
    u64 addr = 0, size = 0;            // the guest range
    u8* host = nullptr;                // the host address of `addr`
    u8* alloc = nullptr;               // the allocation's start (kHostAllocationAlign aligned)
    u64 alloc_size = 0;                // its size (a multiple of kHostAllocationAlign)
    std::shared_ptr<const void> owner; // null: the GuestMemory object itself owns the allocation
};

// A new map generation, never given out before in this process (for GuestMemory::MapGeneration and
// the GPU address spaces). Values are unique across objects, so a cache keyed by an object's address
// and its generation cannot mistake a new object at a freed one's address for the old one.
inline std::atomic<u64>& MapGenerations() { // the next one
    static std::atomic<u64> next{1};
    return next;
}
inline u64 NextMapGeneration() { return MapGenerations().fetch_add(1); }

// The ranges of an address space whose mappings changed last, by generation. Games map and unmap something all the time (threads'
// stacks, buffers for services, streamed textures): what is known of all other memory stays good.
class ChangedRanges {
public:
    void Add(u64 generation, u64 at, u64 size) {
        std::lock_guard<std::mutex> g(m_);
        Range& r = last_[n_++ % kKept];
        lost_ = std::max(lost_, r.generation);
        r = {generation, at, at + size < at ? ~u64{0} : at + size};
    }
    // Whether something in [at, at + size) changed at or after `since`; also when that is too long ago to say.
    bool Over(u64 at, u64 size, u64 since) const {
        std::lock_guard<std::mutex> g(m_);
        if (lost_ >= since) return true;
        for (const Range& r : last_) if (r.generation >= since && r.lo < at + size && at < r.hi) return true;
        return false;
    }

    // All of them; false: too long ago to say.
    bool Since(u64 since, std::vector<std::pair<u64, u64>>& out) const {
        std::lock_guard<std::mutex> g(m_);
        if (lost_ >= since) return false;
        for (const Range& r : last_) if (r.generation >= since) out.push_back({r.lo, r.hi});
        return true;
    }

private:
    static constexpr size_t kKept = 512;
    struct Range { u64 generation = 0, lo = 0, hi = 0; };
    mutable std::mutex m_;
    std::array<Range, kKept> last_{};
    u64 n_ = 0, lost_ = 0;
};

// Counts the first write to each watched page (GuestMemory::Watch): while it stands still, nothing that
// is watched has changed.
inline std::atomic<u64>& GuestWriteSerial() {
    static std::atomic<u64> n{1};
    return n;
}
// Changes when a page starts to be watched or held: host pointers from HostPage must be asked for again.
inline std::atomic<u64>& GuestAccessEpoch() {
    static std::atomic<u64> n{1};
    return n;
}
// Which pointers an epoch ended. A game's frame has hundreds of epochs, each about a few pages: a core that forgot all it knows each
// time would look everything up again each time.
struct AccessChange {
    enum What : u8 {
        Everything,  // (or too much to list)
        GuestRange,  // those to [lo, hi) in guest addresses (range 0)
        HostWrites,  // those for writing to these host addresses
        HostAll,     // those to these host addresses
        Nothing      // none (another reason to have the cores come out)
    } what = Everything;
    u32 n = 0;
    struct Range { u64 lo = 0, hi = 0; } range[4];
    void Add(u64 lo, u64 hi) { // (of host addresses, page by page or more)
        if (n && range[n - 1].hi == lo) { range[n - 1].hi = hi; return; }
        if (n == 4) { what = Everything; return; }
        range[n++] = {lo, hi};
    }
};
class AccessChanges {
public:
    // A new epoch, and what it ended; the epoch.
    static u64 Raise(const AccessChange& c) {
        std::lock_guard<std::mutex> g(Lock());
        const u64 e = GuestAccessEpoch().load(std::memory_order_relaxed) + 1;
        Kept& k = Ring()[e % kKept];
        k.epoch.store(0); // (being written)
        for (u32 i = 0; i < 4; ++i) { k.lo[i].store(c.range[i].lo, std::memory_order_relaxed); k.hi[i].store(c.range[i].hi, std::memory_order_relaxed); }
        k.what.store(static_cast<u32>(c.what) << 8 | c.n, std::memory_order_relaxed);
        k.epoch.store(e);
        GuestAccessEpoch().store(e);
        return e;
    }
    // What epoch `e` ended. False: too long ago to say.
    static bool Get(u64 e, AccessChange& c) {
        const Kept& k = Ring()[e % kKept];
        if (k.epoch.load() != e) return false;
        for (u32 i = 0; i < 4; ++i) c.range[i] = {k.lo[i].load(std::memory_order_relaxed), k.hi[i].load(std::memory_order_relaxed)};
        const u32 w = k.what.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (k.epoch.load(std::memory_order_relaxed) != e) return false;
        c.what = static_cast<AccessChange::What>(w >> 8);
        c.n = w & 0xFF;
        return true;
    }

private:
    static constexpr size_t kKept = 1024;
    struct Kept { std::atomic<u64> epoch{0}, lo[4]{}, hi[4]{}; std::atomic<u32> what{0}; };
    static std::mutex& Lock() { static std::mutex m; return m; }
    static std::array<Kept, kKept>& Ring() { static std::array<Kept, kKept> r; return r; }
};

// An emulated core that keeps host pointers from HostPage while it runs generated code. Whoever starts to
// watch or hold pages raises GuestAccessEpoch and then waits (WaitForAll) until every core has asked again or
// is outside: from then on no access passes by. A core inside Enter/Leave is never waited for by its own thread.
class GuestCore {
public:
    GuestCore() { std::lock_guard<std::mutex> g(Lock()); All().push_back(this); }
    ~GuestCore() { std::lock_guard<std::mutex> g(Lock()); std::erase(All(), this); }
    GuestCore(const GuestCore&) = delete;
    GuestCore& operator=(const GuestCore&) = delete;
    // Into generated code: `forget(from, to)` drops the pointers that the epochs after `from`, up to `to`, ended.
    template <typename F> void Enter(u64& good_for, F&& forget) {
        for (;;) {
            const u64 e = GuestAccessEpoch().load();
            seen_.store(e); // (sequentially consistent, like the epoch's increment and WaitForAll's look)
            if (e != good_for) { forget(good_for, e); good_for = e; }
            if (GuestAccessEpoch().load() == e) return;
        }
    }
    void Leave() { seen_.store(kOutside, std::memory_order_release); }
    static void WaitForAll(u64 epoch) {
        const Work::Timer t(Work::CoreWaits);
        std::lock_guard<std::mutex> g(Lock());
        for (const GuestCore* c : All())
            for (unsigned n = 0; c->seen_.load() < epoch; ++n) if (n > 64) std::this_thread::yield();
    }

private:
    static constexpr u64 kOutside = ~u64{0};
    static std::mutex& Lock() { static std::mutex m; return m; }
    static std::vector<GuestCore*>& All() { static std::vector<GuestCore*> v; return v; }
    std::atomic<u64> seen_{kOutside};
};

// A device whose own copy of some guest memory is newer (GuestMemory::Hold).
class DeviceHolder {
public:
    virtual ~DeviceHolder() = default;
    // Something is about to read or write host bytes [host, host + size) of held pages: the device must
    // write its newer bytes there and let go of the pages before it returns.
    virtual void BeforeHeldAccess(const u8* host, u64 size) = 0;
    // While this is set on the calling thread, that holder's own pages are not reported to it (it is
    // writing its bytes back).
    static inline thread_local const DeviceHolder* writing_back = nullptr;
};
// Some held host bytes. They are held for as long as `token` lives (it also keeps the memory alive).
struct HeldRange {
    const u8* host = nullptr;
    u64 size = 0;
    std::shared_ptr<void> token;
};

class GuestMemory {
public:
    virtual ~GuestMemory() = default;
    // Copy n bytes between guest address addr and host buffer. All-or-nothing: on failure nothing is
    // written to the guest and `fault` says why.
    virtual MemFault Read(u64 addr, void* dst, size_t n, Access kind = Access::Read) = 0;
    virtual MemFault Write(u64 addr, const void* src, size_t n) = 0;
    // A store-exclusive: stores `desired` if the n bytes (1, 2, 4, 8 or 16, aligned; else an Alignment fault)
    // still are `expected`, in one step for every emulated core, and says so in `stored`. Needs write permission.
    // This default is for memory that only one thread uses.
    virtual MemFault CompareExchange(u64 addr, const void* expected, const void* desired, size_t n, bool& stored) {
        u8 now[16];
        stored = false;
        if (addr & (n - 1)) return MemFault::Alignment;
        if (const MemFault f = Read(addr, now, n); f != MemFault::None) return f;
        if (std::memcmp(now, expected, n)) return MemFault::None;
        stored = true;
        return Write(addr, desired, n);
    }
    // Optional fast path for a recompiler: the host address of the 4 KiB guest page at `page` (page
    // aligned) if it is mapped with read (and, if `write`, write) permission and backed by one host
    // allocation, else nullptr. The pointer stays valid until the page is unmapped or reprotected;
    // implementations that can remap report that through their own notification mechanism. It must be
    // asked for again when GuestAccessEpoch changes.
    // Whether a device has newer bytes of this page beside those that were just read or written: then a pointer to all of it
    // (HostPage) would make it wait for them. False again when that happens often.
    virtual bool HeldBeside(u64 page) { (void)page; return false; }
    virtual u8* HostPage(u64 page, bool write) { (void)page; (void)write; return nullptr; }
    // Optional, for devices that use guest memory in place: appends the host-backed runs of
    // [addr, addr+size) in address order (unmapped pages are left out; permissions are not
    // checked, as a device's own mappings decide its access). False if not supported.
    virtual bool HostRuns(u64 addr, u64 size, std::vector<HostRun>& out) { (void)addr; (void)size; (void)out; return false; }
    // No memory but registers of a device: a program on the graphics card that uses guest memory in place does not see them.
    virtual bool Registers() const { return false; }
    // Changes whenever HostRuns could give a different answer (a mapping was added or removed);
    // a value from NextMapGeneration.
    virtual u64 MapGeneration() const { return 0; }
    // Whether the mappings of [addr, addr+size) may have changed since the generation was `generation` (or at it).
    virtual bool MappedSince(u64 addr, u64 size, u64 generation) const { (void)addr; (void)size; return MapGeneration() >= generation; }
    // Where, since the generation was `generation` (or at it): ranges from..to. False: anywhere.
    virtual bool ChangedMaps(u64 generation, std::vector<std::pair<u64, u64>>& out) const { (void)generation; (void)out; return false; }
    // A device wrote [addr, addr+n) in place (through HostRuns): observers such as a code cache are told.
    virtual void NotifyDeviceWrite(u64 addr, u64 n) { (void)addr; (void)n; }

    // ---- for devices that keep copies of guest memory (the renderer's textures and render targets) ----
    // Optional. Starts to watch [addr, addr+size): from now on Unwritten can tell. False if not supported.
    virtual bool Watch(u64 addr, u64 size) { (void)addr; (void)size; return false; }
    // Whether no byte of the pages of [addr, addr+size) was written since GuestWriteSerial() was `serial`.
    // (Not writes a device makes in place, and only while MapGeneration stays the same.)
    virtual bool Unwritten(u64 addr, u64 size, u64 serial) const { (void)addr; (void)size; (void)serial; return false; }
    // Optional. Until the tokens go, `holder` is told before anything reads or writes the pages of
    // [addr, addr+size), through any mapping of them. (Watch and Hold: a stamp taken, and bytes read, after they
    // return miss no write of a guest core.) False (and nothing held) if not supported.
    virtual bool Hold(u64 addr, u64 size, DeviceHolder& holder, std::vector<HeldRange>& out) { (void)addr; (void)size; (void)holder; (void)out; return false; }
    // To be called before host code uses [addr, addr+size) through HostRuns, and again after it wrote there.
    virtual void BeforeHostAccess(u64 addr, u64 size, bool write) { (void)addr; (void)size; (void)write; }

    template <typename T>
    MemFault ReadValue(u64 addr, T& out, Access kind = Access::Read) {
        return Read(addr, &out, sizeof(T), kind);
    }
    template <typename T>
    MemFault WriteValue(u64 addr, T v) {
        return Write(addr, &v, sizeof(T));
    }
};

// One contiguous readable/writable/executable region at a base address. Used by the CPU tests and
// as the simplest possible memory for tools; the real memory manager implements GuestMemory too.
class FlatMemory final : public GuestMemory {
public:
    FlatMemory(u64 base, size_t size) : base_(base), size_(size), bytes_(AllocateHost(size)) {}
    MemFault Read(u64 addr, void* dst, size_t n, Access) override {
        if (!InRange(addr, n)) return MemFault::Unmapped;
        HostLoad(dst, bytes_.get() + (addr - base_), n);
        return MemFault::None;
    }
    u8* HostPage(u64 page, bool) override { return InRange(page, 0x1000) ? bytes_.get() + (page - base_) : nullptr; }
    MemFault Write(u64 addr, const void* src, size_t n) override {
        if (!InRange(addr, n)) return MemFault::Unmapped;
        HostStore(bytes_.get() + (addr - base_), src, n);
        return MemFault::None;
    }
    MemFault CompareExchange(u64 addr, const void* expected, const void* desired, size_t n, bool& stored) override {
        stored = false;
        if (addr & (n - 1)) return MemFault::Alignment;
        if (!InRange(addr, n)) return MemFault::Unmapped;
        stored = HostCas(bytes_.get() + (addr - base_), expected, desired, n);
        return MemFault::None;
    }
    bool HostRuns(u64 addr, u64 size, std::vector<HostRun>& out) override {
        const u64 lo = addr > base_ ? addr : base_, end = base_ + size_;
        const u64 hi = addr + size < end && addr + size >= addr ? addr + size : end;
        if (lo < hi) out.push_back({lo, hi - lo, bytes_.get() + (lo - base_), bytes_.get(), HostAllocationSize(size_ ? size_ : 1), nullptr});
        return true;
    }
    u64 MapGeneration() const override { return generation_; }
    u64 Base() const { return base_; }
    size_t Size() const { return size_; }

private:
    bool InRange(u64 addr, size_t n) const {
        return addr >= base_ && n <= size_ && addr - base_ <= size_ - n;
    }
    u64 base_;
    size_t size_;
    HostAllocation bytes_;
    u64 generation_ = NextMapGeneration(); // the one range never changes
};

} // namespace nexus
