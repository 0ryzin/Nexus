// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest memory manager (Stage 2). Original NEXUS code: not derived from yuzu, Eden or Lichii.
//
// An AddressSpace is a guest virtual address space: a sparse, page-granular map from guest
// addresses to host-backed MemoryBlocks, with per-page permissions and a user tag. It implements
// the GuestMemory interface the CPU uses, and it is meant to be shared with the future kernel
// (svc memory calls), the GPU (DMA through host spans), and services (process memory access).
//
//  * Blocks are separate from mappings, so the same bytes can be mapped at several addresses
//    (shared memory, mirrored code, alias mappings) and outlive any one mapping.
//  * Map/Unmap/Protect are all-or-nothing: a failed call changes nothing.
//  * Accesses are all-or-nothing too: if any byte would fault, nothing is transferred, and the
//    first faulting address, the reason and the access kind are available from LastFault().
//  * Thread safety: accesses take a shared lock, mapping changes an exclusive lock, so several
//    guest cores may run while the kernel remaps. Write observers run after the access, outside
//    the lock, on the writing thread.
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <span>
#include <vector>

#include "common/thread_block.h"
#include "common/guest_memory.h"

namespace nexus::mem {

constexpr u64 kPageShift = 12;
constexpr u64 kPageSize = u64{1} << kPageShift;
constexpr u64 kPageMask = kPageSize - 1;

enum Perm : u8 { PermNone = 0, PermR = 1, PermW = 2, PermX = 4, PermRW = 3, PermRX = 5, PermRWX = 7 };

// Host-backed storage that can be mapped (fully or partly, once or many times) into address spaces.
// Zero-filled on creation. Size is a whole number of pages.
// Host memory that small blocks share. A device imports it in one piece: a game can have tens of thousands of blocks, and a
// driver often allows 4096 allocations in all (vkAllocateMemory then says that there is no memory).
struct HostChunk;

class MemoryBlock {
public:
    explicit MemoryBlock(u64 size);
    ~MemoryBlock();
    MemoryBlock(const MemoryBlock&) = delete;
    MemoryBlock& operator=(const MemoryBlock&) = delete;
    u64 size() const { return size_; }
    u8* data() { return data_; }
    const u8* data() const { return data_; }
    // The host allocation it is in: kHostAllocationAlign aligned and padded (common/host_alloc.h), and what keeps it (null:
    // the block does).
    const u8* alloc() const;
    u64 alloc_size() const;
    std::shared_ptr<const void> alloc_owner() const { return chunk_; }
    static constexpr u64 kChunk = u64{32} << 20, kShared = u64{8} << 20; // blocks up to kShared share chunks

    // What devices asked to know about each page (GuestMemory::Watch and Hold). Kept with the block, so
    // that every mapping of a page sees it. Made on first use; null: nothing was ever asked.
    struct Track {
        std::unique_ptr<std::atomic<u8>[]> watched;  // the next write is counted
        std::unique_ptr<std::atomic<u64>[]> written; // GuestWriteSerial() of the last counted write, or of the start of the watch
        std::unique_ptr<std::atomic<u32>[]> held;    // how many holds
        // Which bytes of a held page they are about, a bit for 64 of them: what lies beside a small buffer that a program wrote is
        // no reason to wait for the device. Set under the address space's lock; a bit can stay until nobody holds the page.
        std::unique_ptr<std::atomic<u64>[]> cells;
        std::unique_ptr<std::atomic<u16>[]> beside; // accesses beside them since then (HeldBeside)
        static u64 Cells(u64 from, u64 to) { // [from, to) within a page
            const u64 a = from >> 6, n = ((to + 63) >> 6) - a;
            return (n >= 64 ? ~u64{0} : (u64{1} << n) - 1) << a;
        }
        // The newest of `written` in every 64 pages: a device asks about whole textures, thousands of times in a frame.
        std::unique_ptr<std::atomic<u64>[]> groups;
        std::unique_ptr<std::atomic<u8>[]> open; // of a group: a page of it went out of being watched since all of them were
        static constexpr unsigned kGroupShift = 6;
        void Note(u64 page) {
            const u64 now = GuestWriteSerial().fetch_add(1) + 1;
            written[page].store(now);
            std::atomic<u64>& g = groups[page >> kGroupShift];
            for (u64 was = g.load(); was < now && !g.compare_exchange_weak(was, now);) {}
        }
        std::atomic<DeviceHolder*> holder{nullptr};
        std::atomic<u64> holds{0};                   // of all pages
    };
    Track* track() const { return track_.load(std::memory_order_acquire); }
    Track& MakeTrack();
    // A write has changed this page (after the bytes: then either a watcher that starts at the same moment
    // reads them, or its flag is seen here).
    static void Written(Track& t, u64 page) {
        if (!t.watched[page].load()) return;
        // (In this order. The other way round a watcher could start in between: it found the flag still set, and then it went out with a
        // mark that is older than the watcher, so that Unwritten, which looks at a whole group's marks first, saw nothing of what followed.)
        t.watched[page].store(0);
        t.open[page >> Track::kGroupShift].store(1); // (a mark's number is taken before it is there to see: a watcher can start between the two)
        t.Note(page);
    }

private:
    u64 size_;
    u8* data_ = nullptr;
    HostAllocation own_;
    std::shared_ptr<HostChunk> chunk_;
    std::unique_ptr<Track> owned_track_;
    std::atomic<Track*> track_{nullptr};
    std::mutex track_lock_;
};
using BlockPtr = std::shared_ptr<MemoryBlock>;

// How much host memory all blocks have together, and about how much of it is in the computer's memory now: a look at one page of
// every sixteen (some milliseconds for a large game).
struct GuestRam { u64 size = 0, resident = 0; };
GuestRam MeasureGuestRam();

enum class Result : u8 {
    Ok,
    Misaligned,  // address, size or block offset not page aligned, or size is zero
    OutOfRange,  // outside the address space, wraps around, or beyond the end of the block
    Overlap,     // Map: some page in the range is already mapped
    NotMapped,   // Unmap/Protect: some page in the range is not mapped
};

struct FaultInfo {
    u64 addr = 0;                // the first guest address that could not be accessed
    Access access = Access::Read;
    MemFault reason = MemFault::None;
};

// What QueryRegion reports: the maximal run of pages around an address that share the same state
// (mapped with identical permission and tag, or unmapped).
struct RegionInfo {
    u64 base = 0;
    u64 size = 0;
    bool mapped = false;
    u8 perm = PermNone;
    u32 tag = 0;
};

class WriteObserver {
public:
    virtual ~WriteObserver() = default;
    // Called after bytes [addr, addr+n) were successfully written through Write(), and after
    // Unmap/Protect of a range (its contents or permissions changed). Direct writes through a host span
    // are the caller's responsibility to report with NotifyWrite().
    virtual void OnGuestWrite(u64 addr, size_t n) = 0;
};

// Writer-preferring reader/writer lock. Guest cores take it shared on every access; the kernel
// takes it exclusive to remap. A reader-preferring lock (the default on glibc) lets cores that never
// stop starve a Map/Unmap call indefinitely, which the concurrency test demonstrated (30 s).
class RwLock {
public:
    void lock_shared() {
        std::atomic<int>& mine = readers_[Place()].n;
        for (;;) {
            while (writer_.load()) std::this_thread::yield();
            mine.fetch_add(1);
            if (!writer_.load()) return;
            mine.fetch_sub(1);
        }
    }
    void unlock_shared() { readers_[Place()].n.fetch_sub(1); } // (by the thread that took it)
    void lock() {
        wm_.lock();
        writer_.store(true);
        for (const Readers& r : readers_) while (r.n.load() != 0) std::this_thread::yield();
    }
    void unlock() {
        writer_.store(false);
        wm_.unlock();
    }

private:
    // Each thread counts itself in a place of its own: one counter for all cores went back and forth between the host's caches.
    static constexpr unsigned kPlaces = 16;
    struct alignas(64) Readers { std::atomic<int> n{0}; };
    static unsigned Place() {
        return MyThread().number % kPlaces;
    }
    std::array<Readers, kPlaces> readers_{};
    std::atomic<bool> writer_{false};
    std::mutex wm_;
};

class AddressSpace final : public GuestMemory {
public:
    // address_bits: size of the virtual address space (the Switch uses 36 or 39). 12 < bits <= 48.
    explicit AddressSpace(unsigned address_bits = 39);
    ~AddressSpace() override;
    AddressSpace(const AddressSpace&) = delete;
    AddressSpace& operator=(const AddressSpace&) = delete;

    unsigned address_bits() const { return bits_; }
    u64 limit() const { return u64{1} << bits_; } // first address outside the space

    // ---- mapping (kernel-side operations) ----
    // Map `size` bytes of `block`, starting at `block_offset`, at guest address `addr`.
    Result Map(u64 addr, u64 size, BlockPtr block, u64 block_offset, u8 perm, u32 tag = 0);
    // Convenience: allocate a fresh zeroed block and map it.
    Result MapNew(u64 addr, u64 size, u8 perm, u32 tag = 0, BlockPtr* out_block = nullptr);
    Result Unmap(u64 addr, u64 size);
    // Map the pages currently mapped at [src, src+size) a second time at dst, sharing their backing
    // (no copy), with the given permissions and tag. All-or-nothing: NotMapped if any source page
    // is unmapped, Overlap if any destination page is mapped. The source mapping is unchanged.
    Result Alias(u64 dst, u64 src, u64 size, u8 perm, u32 tag);
    Result Protect(u64 addr, u64 size, u8 perm);
    Result Retag(u64 addr, u64 size, u32 tag);

    RegionInfo QueryRegion(u64 addr) const;
    bool IsMapped(u64 addr, u64 size) const;
    u64 MappedPages() const;

    // ---- access (CPU, services) ----
    MemFault Read(u64 addr, void* dst, size_t n, Access kind = Access::Read) override;
    MemFault Write(u64 addr, const void* src, size_t n) override;
    MemFault CompareExchange(u64 addr, const void* expected, const void* desired, size_t n, bool& stored) override;
    // Atomic accesses that are not aligned but lie within 16 aligned bytes are no alignment faults (FEAT_LSE2: the Switch 2's Cortex-A78C
    // has it, ID_AA64MMFR2_EL1.AT = 1; the first Switch's Cortex-A57 does not).
    void AllowUnalignedAtomics(bool on) { unaligned_atomics_ = on; }
    bool HeldBeside(u64 page) override;
    u8* HostPage(u64 page, bool write) override; // valid until Unmap/Protect, which notify observers
    // The host-backed runs (contiguous pages of one block), for devices that use guest memory in place.
    bool HostRuns(u64 addr, u64 size, std::vector<HostRun>& out) override;
    u64 MapGeneration() const override { return generation_.load(std::memory_order_acquire); }
    bool ChangedMaps(u64 generation, std::vector<std::pair<u64, u64>>& out) const override { return changes_.Since(generation, out); }
    bool MappedSince(u64 addr, u64 size, u64 generation) const override { return MapGeneration() >= generation && changes_.Over(addr, size, generation); }
    void NotifyDeviceWrite(u64 addr, u64 n) override { NotifyWrite(addr, static_cast<size_t>(n)); }
    bool Watch(u64 addr, u64 size) override;
    bool Unwritten(u64 addr, u64 size, u64 serial) const override;
    bool Hold(u64 addr, u64 size, DeviceHolder& holder, std::vector<HeldRange>& out) override;
    void BeforeHostAccess(u64 addr, u64 size, bool write) override;
    // Fault details of the calling thread's most recent failed Read/Write on any AddressSpace.
    static const FaultInfo& LastFault();

    // ---- host views (GPU DMA, services) ----
    // If [addr, addr+size) is one contiguous run of a single block with at least `need` permissions,
    // returns a host span over it. The span stays valid while the mapping and the block exist; the
    // caller must not use it after Unmap/Protect of the range. Empty span on failure.
    std::span<u8> HostSpan(u64 addr, u64 size, u8 need);

    void AddWriteObserver(WriteObserver* o);
    void RemoveWriteObserver(WriteObserver* o);
    void NotifyWrite(u64 addr, size_t n);

private:
    struct Page {
        BlockPtr block;      // null = unmapped
        u64 offset = 0;      // byte offset of this page within the block
        u32 tag = 0;
        u8 perm = PermNone;
    };
    struct Node;

    Page* Lookup(u64 pn) const;       // nullptr if its leaf does not exist
    Node* Leaf(u64 pn) const;         // the node that holds the page; null if it does not exist
    void Changed(u64 pn, u64 count);  // the permission or tag of these pages was written: what their leaves know is out of date
    static bool Uniform(const Node& leaf); // every page mapped, with one permission and tag
    static bool OneRun(const Node& leaf);  // every page mapped, to pages of one block that follow each other
    void SetPage(u64 pn, Page p);     // creates nodes as needed
    void MapsChanged(u64 addr, u64 size); // (with the lock)
    void ClearPage(u64 pn);           // clears the page, prunes empty nodes
    bool NextMappedIn(const Node* n, unsigned level, u64 base, u64 from, u64& out) const;
    bool PrevMappedIn(const Node* n, unsigned level, u64 base, u64 from, u64& out) const;
    bool RangeOk(u64 addr, u64 size) const;
    bool NextMapped(u64 from_pn, u64& out_pn) const;  // first mapped page >= from_pn
    bool PrevMapped(u64 from_pn, u64& out_pn) const;  // last mapped page <= from_pn
    // Lets go of held pages in [addr, addr+size) (their holder writes its bytes back first).
    void Release(u64 addr, u64 size);
    // Copies, or with `expected` stores only over those bytes (`stored`: whether it did).
    MemFault Transfer(u64 addr, void* host, size_t n, Access kind, bool is_write, const void* expected = nullptr, bool* stored = nullptr);
    // Waits until no emulated core uses a host address it had before a change of the mappings.
    static void Settle(u64 addr, u64 size) {
        AccessChange c{AccessChange::GuestRange, 1, {}};
        c.range[0] = {addr, addr + size};
        GuestCore::WaitForAll(AccessChanges::Raise(c));
    }

    unsigned bits_;
    unsigned levels_;
    std::atomic<u64> generation_{NextMapGeneration()}; // Map, Unmap, Alias: HostRuns may change
    ChangedRanges changes_; // where that was
    u64 mapped_pages_ = 0;
    std::unique_ptr<Node> root_;
    mutable RwLock lock_;
    std::mutex observer_lock_;
    std::atomic<unsigned> observer_count_{0};
    bool unaligned_atomics_ = false; // (set before the program runs)
    std::vector<WriteObserver*> observers_;
};

} // namespace nexus::mem
