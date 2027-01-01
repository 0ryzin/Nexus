// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU (Stage 2): the state the Tegra X1 GPU driver interface (nvdrv) and the GPU command
// processor share. Original NEXUS code.
//
//  * Syncpoints: host1x counters the GPU increments as it finishes work and the CPU waits on. A
//    fence is (syncpoint id, value); it is reached once the counter is at or past the value
//    (compared with wrap-around, as 32-bit counters). Tegra X1's host1x has 192 syncpoints (public
//    Linux tegra210 host1x description).
//  * GPU address spaces: GPU virtual addresses (40 bits on GM20B: gpu_va_bit_count 0x28 in the
//    characteristics switchbrew documents) map to ranges of a process's memory. nvhost-as-gpu
//    reserves ranges (AllocSpace) and maps nvmap buffers into them (MapBufferEx).
//  * Channels: a GPFIFO ring per channel, bound to one address space and a syncpoint.
//
// The command processor (command_processor.cpp) decodes GPFIFO entries and pushbuffers and hands
// methods to the host class or the engine bound to the subchannel (engines.h).
#pragma once
#include <thread>
#include <condition_variable>
#include <atomic>
#include <array>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <string>
#include <vector>

#include "common/guest_memory.h"
#include "gpu/block_linear.h"
#include "common/thread_block.h"
#include "common/types.h"

namespace nexus::gpu::shader { class ShaderCache; }
#include "gpu/block_linear.h"
#include "gpu/engines.h"
#include "gpu/renderer.h"

namespace nexus::gpu {

constexpr u32 kSyncpointCount = 192;

struct Fence { u32 id = 0, value = 0; };

class Syncpoints {
public:
    // A free syncpoint id (never 0: NEXUS keeps id 0 unused so 0 can mean "none"), or 0 if all are taken.
    u32 Allocate();
    void Free(u32 id);
    static constexpr bool Valid(u32 id) { return id != 0 && id < kSyncpointCount; }
    u32 Value(u32 id) const { return Valid(id) ? value_[id].load() : 0; }
    // The value the last submitted work will leave the syncpoint at.
    u32 Max(u32 id) const { return Valid(id) ? max_[id].load() : 0; }
    u32 ReserveIncrements(u32 id, u32 n) { return Valid(id) ? max_[id].fetch_add(n) + n : 0; }
    void Increment(u32 id);
    static bool ValueReached(u32 value, u32 threshold) { return static_cast<i32>(value - threshold) >= 0; }
    bool Reached(u32 id, u32 threshold) const { return ValueReached(Value(id), threshold); }
    // A fence of a syncpoint NEXUS never handed out (for example id 0 or -1, "no fence") counts as reached.
    // Increments that come when the card is done with what was recorded before them. What the card does later comes after them anyway: such work
    // sees them as if they were there (the caller holds the work lock).
    void ToCome(u32 id, int n) { if (Valid(id)) to_come_[id] += static_cast<u32>(n); }
    bool WillBeReached(u32 id, u32 threshold) const { return Valid(id) && ValueReached(Value(id) + to_come_[id], threshold); }
    bool FenceReached(const Fence& f) const { return !Valid(f.id) || Reached(f.id, f.value); }
    // Called after every increment (nvhost-ctrl's asynchronous waits signal their events from it).
    std::function<void(u32 id, u32 value)> on_increment;
    std::vector<std::function<void(u32 id, u32 value)>> listeners; // on_increment calls them too (on the kernel's thread)

private:
    std::atomic<u32> value_[kSyncpointCount] = {}, max_[kSyncpointCount] = {}; // (the GPU's thread increments)
    bool used_[kSyncpointCount] = {};
    std::atomic<u32> to_come_[kSyncpointCount] = {};
};

class AddressSpace;
// When a copy of guest bytes was last known to be what is there (AddressSpace::Watch).
struct MemoryStamp { bool valid = false; u64 serial = 0, looked = 0, maps = 0; u64 device = 0; }; // device: of the observer
// Told before any engine reads or writes guest memory through an address space (so that a renderer
// can first write back results it still holds there), and when the address space goes away.
class AccessObserver {
public:
    virtual ~AccessObserver() = default;
    // False fails the access.
    enum class Kind { Read, Write, Map }; // Map: what is mapped there changes
    virtual bool BeforeAccess(AddressSpace& as, u64 gpu_addr, u64 size, Kind kind) = 0;
    virtual void Destroyed(AddressSpace& as) = 0;
    // Whether a read there finds what is to be read without anything being done first; true for as long as `changes` stays the same.
    virtual bool Untouched(const AddressSpace& as, u64 gpu_addr, u64 size, const u8* host) const { (void)as; (void)gpu_addr; (void)size; (void)host; return false; }
    // Of a copy that is about to be made; and whether the bytes are still the same, whoever may have written them (false: not known).
    virtual void Mark(AddressSpace& as, u64 gpu_addr, u64 size, MemoryStamp& stamp) { (void)as; (void)gpu_addr; (void)size; stamp = {}; }
    virtual bool Same(AddressSpace& as, u64 gpu_addr, u64 size, MemoryStamp& stamp) { (void)as; (void)gpu_addr; (void)size; (void)stamp; return false; }
    // Whether a program's code is as it was at `stamp`. Nothing is waited for or written back for this: what programs of the graphics
    // card write is data, but the end of a buffer is often not known, and code can lie behind it on the same pages.
    virtual bool SameCode(AddressSpace& as, u64 gpu_addr, const std::vector<u8>& code, MemoryStamp& stamp) { return Same(as, gpu_addr, code.size(), stamp); }
    u64 changes = 1; // goes up when something that was untouched may not be any more
};

// A GPU virtual address space.
class AddressSpace {
public:
    struct Region { u64 base = 0, size = 0; u32 page_size = 0; };
    // (`whole`: at the start of what one Map made, its size; a part whose kind was changed is a mapping of its own with 0)
    struct Mapping { u64 size = 0; std::shared_ptr<GuestMemory> memory; u64 cpu_addr = 0; u32 kind = 0; u64 whole = 0; };

    AddressSpace();
    ~AddressSpace();
    AddressSpace(const AddressSpace&) = delete;
    AddressSpace& operator=(const AddressSpace&) = delete;
    // Unique in the process (never reused, unlike the object's address).
    u64 id() const { return id_; }
    // One observer (the renderer); null removes it.
    void SetAccessObserver(AccessObserver* o) { observer_ = o; }
    AccessObserver* access_observer() const { return observer_; }
    // What is read next, for the list of reasons why the processor waited for the graphics card.
    struct Reading {
        const AddressSpace& as;
        const char* const before;
        Reading(const AddressSpace& a, const char* what) : as(a), before(a.reading) { a.reading = what; }
        ~Reading() { as.reading = before; }
        Reading(const Reading&) = delete;
        Reading& operator=(const Reading&) = delete;
    };
    mutable const char* reading = nullptr;
    // A page that Read has just read from may be read from where it lies until something is recorded, written or mapped: its bytes in the
    // process, or null (Read looks again each time then).
    const u8* Lying(u64 page) const;
    void WrittenByDevice() const { ++writes_; }
    // nvhost-as-gpu's two regions: small pages (4 KiB) and big pages (big_page_size).
    const Region& small() const { return small_; }
    const Region& big() const { return big_; }
    u32 big_page_size() const { return big_.page_size; }
    // Sets the layout (InitializeEx / ALLOC_AS_EX). False if a range is malformed.
    bool Configure(u32 big_page_size, u64 va_start, u64 va_split, u64 va_end);
    bool initialized() const { return initialized_; }

    // Reserves `size` bytes. With `fixed`, at `addr`; otherwise the lowest free range aligned to
    // `align` in the region whose page size is `page_size`. Returns the address, or 0 on failure.
    // A sparse reservation may be used where nothing is mapped: it reads as zeros, writes to it are lost.
    u64 Reserve(u64 size, u32 page_size, u64 align, bool fixed, u64 addr, bool sparse = false);
    bool Unreserve(u64 addr, u64 size);
    // Maps [cpu_addr, cpu_addr+size) of `memory` at `gpu_addr` (or a free address). Returns the GPU
    // address or 0. A fixed mapping must lie inside a reservation; a free one gets its own.
    u64 Map(std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u64 size, u32 page_size, u32 kind, bool fixed, u64 gpu_addr);
    // Gives [offset, offset + size) of the mapping at `gpu_addr` another kind; Unmap still takes the whole away.
    bool SetKind(u64 gpu_addr, u64 offset, u64 size, u32 kind);
    // Puts memory (or nothing, with a null `memory`) at a part of a sparse reservation, in place of what was there.
    bool Remap(u64 gpu_addr, u64 size, std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u32 kind);
    bool Unmap(u64 gpu_addr);
    // Without reservations, in place of whatever is there: how the Switch 2's graphics system maps (Gpu::unified).
    void MapOver(u64 gpu_addr, u64 size, std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u32 kind); // (null memory: nothing)
    // Where nothing is mapped, reads there are zeros and writes are lost.
    void SetSparse(u64 gpu_addr, u64 size, bool on);
    void CopyTo(AddressSpace& o) const; // what those two made
    const Mapping* Find(u64 gpu_addr, u64* base = nullptr) const;
    // Whether the memory there is mapped with a block-linear kind (0 and 0xFD are the pitch ones).
    bool BlockKind(u64 gpu_addr) const { const Mapping* m = Find(gpu_addr); return m && (m->kind & 0xFF) != 0 && (m->kind & 0xFF) != 0xFD; }
    // Copies through the mappings. False if part of the range is not mapped.
    bool Read(u64 gpu_addr, void* dst, size_t n) const;
    bool Write(u64 gpu_addr, const void* src, size_t n) const;
    // Read, with zeros for what is not mapped; false if there was such a part (outside sparse reservations).
    bool ReadZeros(u64 gpu_addr, void* dst, size_t n) const;
    // Watching memory instead of comparing it (GuestMemory::Watch). Watch: starts, and stamps `out` with
    // now; false if some of it cannot be watched. Unchanged: nothing in the range was written (other than
    // in place by programs) or mapped anew since the stamp; it may note in the stamp that it looked.
    using Stamp = MemoryStamp;
    bool Watch(u64 gpu_addr, u64 size, Stamp& out) const;
    bool Unchanged(u64 gpu_addr, u64 size, Stamp& stamp) const;
    // The guest memory behind [gpu_addr, gpu_addr+size), if it is one piece. Two GPU addresses can name the
    // same memory (drivers map their pools twice), so what must match bytes compares these.
    struct Place {
        const GuestMemory* memory = nullptr;
        u64 lo = 0, hi = 0;
        explicit operator bool() const { return memory != nullptr; }
        bool Overlaps(const Place& o) const { return memory && memory == o.memory && lo < o.hi && o.lo < hi; }
    };
    Place Resolve(u64 gpu_addr, u64 size) const;
    // The pieces of memory behind a range, without a sparse reservation's holes. Empty if some of it is not mapped.
    std::vector<Place> Places(u64 gpu_addr, u64 size) const;
    // GuestMemory::Hold over the mappings. False, and nothing held, if some of it cannot be.
    bool Hold(u64 gpu_addr, u64 size, DeviceHolder& holder, std::vector<HeldRange>& out) const;
    // Every mapping by GPU address, and a number that changes whenever one is added or removed
    // (for caches of what the mappings resolve to). Generations are unique across address spaces.
    const std::map<u64, Mapping>& mappings() const { return mappings_; }
    u64 generation() const { return generation_; }
    u64 writes() const { return writes_; } // how many Write calls so far

private:
    struct Reservation { u64 size = 0; u32 page_size = 0; bool auto_for_map = false, sparse = false; };
    bool Free(u64 addr, u64 size) const; // no reservation overlaps
    bool InsideReservation(u64 addr, u64 size) const;
    u64 HoleEnd(u64 gpu_addr) const; // of an unmapped place in a sparse reservation: where the hole ends; otherwise 0
    void Split(u64 at);              // a mapping starts at `at`, if one covers it
    // fn(memory, cpu address, bytes) for each mapped piece; false if one is missing or fn says so
    // (`holes`: those of a sparse reservation are passed over)
    template <typename F> bool Pieces(u64 gpu_addr, u64 size, bool holes, F&& fn) const;
    Region small_, big_;
    bool initialized_ = false;
    std::map<u64, Reservation> reservations_;
    std::map<u64, Mapping> mappings_;
    u64 generation_ = NextMapGeneration(); // unique in the process (common/guest_memory.h)
    ChangedRanges changes_;
    void MapsChanged(u64 at, u64 size);
    u64 id_ = NextMapGeneration();
    void Focus(ThreadBlock::Lens& l, u64 page) const;
    AccessObserver* observer_ = nullptr;
    mutable u64 writes_ = 0;
    std::map<u64, u64> sparse_; // SetSparse
};

// A GPFIFO entry (clb06f.h NVB06F_GP_ENTRY0/1): entry0 bit 0 FETCH (conditional), bits 31:2 GET
// (pushbuffer address bits 31:2); entry1 bits 7:0 GET_HI, bit 8 PRIV, bit 9 LEVEL (subroutine),
// bits 30:10 LENGTH (words; 0 = a control entry whose OPCODE is entry1 bits 7:0), bit 31 SYNC.
struct GpfifoEntry {
    u64 raw = 0;
    u64 address() const { return (raw & 0xFFFFFFFCull) | ((raw >> 32 & 0xFF) << 32); }
    u32 words() const { return static_cast<u32>(raw >> 42) & 0x1FFFFF; }
    bool conditional() const { return raw & 1; }
    bool subroutine() const { return (raw >> 41) & 1; }
    u32 control_opcode() const { return static_cast<u32>(raw >> 32) & 0xFF; }
    bool sync() const { return (raw >> 63) & 1; }
};

// /dev/nvmap's objects: buffers of process memory, named by handle (and by id, which NEXUS makes
// the same number). The display service reads presented buffers through them.
struct NvMapObject {
    u32 size = 0;
    u32 align = 0, heap = 0, flags = 0;
    u8 kind = 0;
    u64 addr = 0;
    bool allocated = false;
    u32 refs = 1;
    std::shared_ptr<GuestMemory> memory;
    // What may be mapped of it: the driver rounds an object up to its alignment, a page at least (Lichii: nvmap.cpp, aligned_size)
    u64 Extent() const { const u64 a = align > 0x1000 ? align : 0x1000; return (u64{size} + a - 1) / a * a; }
};
struct NvMap {
    std::map<u32, NvMapObject> objects;
    u32 next_handle = 1;
    const NvMapObject* Find(u32 id) const { auto it = objects.find(id); return it == objects.end() ? nullptr : &it->second; }
};

class Engine;
struct AmpereShared; // mme_turing.h

// Semaphores of the Switch 2's queues. A queue has a region of two pages: the GPU releases to the second, the CPU
// polls it, and GPU acquires read the same place in the first. What copies one into the other on the console is not
// known (found by the Lichii engine); here a release into a second page lands in the first as well. A word of a first
// page that is released to directly keeps its own value, and the mirrored one is seen by acquires only.
class SemaphorePages {
public:
    void Add(u64 start) { regions_.insert(start); }
    void Remove(u64 start) { regions_.erase(start); }
    bool Any() const { return !regions_.empty(); }
    void Released(AddressSpace& as, u64 addr, u32 bytes); // memory there has just been written
    u32 Seen(AddressSpace& as, u64 addr, u32 in_memory);  // what an acquire of the word sees
private:
    std::set<u64> regions_, direct_;
    struct Mirrored { u32 value, memory; };
    std::map<u64, Mirrored> apart_;
};

// One queued piece of work: a GPFIFO entry, or the syncpoint increment the driver appends after a
// submission that asked for a fence, or the fence that a submission waits for first.
struct WorkItem {
    GpfifoEntry entry;
    u32 increment_syncpoint = 0; // nonzero: this item is that increment
    Fence wait;                  // a valid syncpoint: this item is that wait
};

struct Channel {
    Channel();
    ~Channel();
    std::shared_ptr<AddressSpace> address_space;
    u32 syncpoint = 0;
    u32 gpfifo_entries = 0;    // set by AllocGpfifoEx2; 0 until then
    std::set<u32> classes;     // AllocObjCtx class numbers
    u64 user_data = 0;
    u32 priority = 0;
    u32 timeout = 0;
    bool error_notifier = false;
    u64 zcull_va = 0;
    u32 zcull_mode = 0;

    // ---- execution (command_processor.cpp)
    std::deque<WorkItem> queue;
    struct Push {               // the pushbuffer segment being decoded
        bool active = false;
        u64 addr = 0;           // next word
        u32 left = 0;           // words left in the segment
        u32 method = 0;         // method dword address of the next data word
        u32 subchannel = 0;
        u32 count = 0;          // data words left for the current header
        u8 mode = 0;            // 1 incrementing, 2 non-incrementing, 3 increment once
        // the words from `at` on, read ahead (until something is written through the address space: a GPU engine
        // may write the pushbuffer it is running)
        std::array<u32, 256> ahead;
        u64 at = 0, writes = 0;
        u32 words = 0;
    } push;
    // Methods cut by the end of an entry whose data goes on after the entries of a called list (the Switch 2's driver).
    struct Parked { u64 resume = 0; u32 method = 0, subchannel = 0, count = 0; u8 mode = 0; };
    std::vector<Parked> parked;
    std::map<u32, std::unique_ptr<Engine>> engines; // by class
    Engine* subchannels[8] = {};
    Engine* last_engine = nullptr; // the one written last: it may hold something back (EndOfSegment)
    u32 semaphore_a = 0, semaphore_b = 0, semaphore_c = 0; // host semaphore address and payload
    u32 syncpoint_payload = 0;
    std::array<u32, 5> sem{};      // the Switch 2's host semaphore: address low, high, payload low, high
    bool ampere = false;           // its GPFIFO class is the Switch 2's (0xC56F)
    std::shared_ptr<AmpereShared> ampere_shared; // made by the first engine that needs it
    // The word this channel waits for (a semaphore acquire that was not met). A release elsewhere that meets it lets the
    // channel go on even if the word has moved on again before the channel looks.
    struct Waiting { bool on = false, met = false, wide = false; u64 address = 0, want = 0; u32 test = 0; } waiting;
    u32 reference = 0;
    std::atomic<bool> stopped{false}; // `error` is set (it does not change after that)
    std::string error; // set when the channel stopped (a NEXUS gap or a channel error)
    u64 methods_executed = 0;
};

// Programs read from guest memory (gpu/engines.cpp, ReadProgramCached), by address space and address.
struct ProgramCode {
    u32 header_bytes = 0;
    std::vector<u8> code;
    u64 hash = 0;          // ShaderCache::HashCode of it
    MemoryStamp stamp;     // of the code in guest memory
    std::map<u32, u32> constants; // constant buffer words the code's extent depended on (jump tables)
};
using ProgramCodeCache = std::map<std::pair<u64, u64>, ProgramCode>;

class Gpu {
public:
    ProgramCodeCache program_code;
    Syncpoints syncpoints;
    SemaphorePages semaphore_pages;
    // The Switch 2's compute launches: what the hardware's scheduler knows of each launch description (QMD), by its
    // address (the same in every address space there). A launch runs once it is scheduled and nothing it waits for is left (gpu/engines.cpp).
    struct Launch { i32 waits_for = 0, early = 0; bool loaded = false, scheduled = false, done = false; };
    std::map<u64, Launch> launches;
    NvMap nvmap;
    // Queues the entries on the channel (and, with `fence_syncpoint`, the driver's syncpoint
    // increment after them; with `wait`, the wait for that fence before them) and runs every channel as far
    // as it can. Returns false with `gap` set when a channel stops on something NEXUS does not implement or
    // on a channel error. With a thread (below) the work runs there, and a gap comes back later.
    bool Submit(Channel& ch, const std::vector<GpfifoEntry>& entries, u32 syncpoint_increments, std::string& gap, Fence wait = {});
    // Runs queued work on every channel until each is empty or waiting. False with `gap` if one stops.
    bool Run(std::string& gap);
    bool Pending(const Channel& ch) const { return !ch.queue.empty() || ch.push.active; } // (without a thread)
    // Runs queued work until the syncpoint is there or nothing can bring it there. False with `gap`: a channel stopped.
    bool WaitFor(u32 id, u32 threshold, bool& reached, std::string& gap);

    // ---- a thread for the GPU's work (docs/stage2/THREADS.md) ----
    // From now on Submit and Do only queue; `post` must run what it is given on the caller's thread some time
    // (syncpoint events), and `busy` is told when there is work (true) and when there is none left.
    void StartThread(std::function<void(std::function<void()>)> post, std::function<void(bool)> busy);
    void StopThread(); // finishes nothing: queued work is dropped
    bool polls() const { return polls_; } // some channel waits for a word that the CPU may write
    WorkLock* LockOfThread() { return threaded() ? &Lock() : nullptr; } // what the graphics thread works under (none: null)
    bool threaded() const { return threaded_.load(std::memory_order_relaxed); }
    bool Idle(); // the thread has nothing left that it can do, and neither have others that reach syncpoints
    std::atomic<int> other_work{0}; // those (the video engines), while they have work
    // Something to do after all the work queued before it (showing a frame); at once without a thread.
    void Do(std::function<void()> job);
    // To be held by other threads around anything that the GPU's work uses: channels, address spaces, the
    // renderer. The thread lets others in between two methods.
    class Guard {
    public:
        explicit Guard(Gpu& g) : l_(g.threaded() ? &g.Lock() : nullptr) { if (l_) l_->Take(); }
        ~Guard() { if (l_) l_->Give(); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    private:
        WorkLock* l_;
    };
    // After a write to a semaphore: whoever waits for that value has seen it.
    void MeetWaiting(AddressSpace& as);
    void AddChannel(Channel* ch) { EditChannels([&] { channels_.push_back(ch); desktop_gobs = ch->ampere; }); }
    void RemoveChannel(Channel* ch);
    // Told of a command that NEXUS cannot carry out (or that the guest got wrong): true leaves it out and goes on, false
    // (or no function) stops the channel there. Called on the GPU's thread.
    std::function<bool(const std::string&)> on_refusal;
    // Told of something the guest wrote whose meaning no source gives: it was kept, and the work goes on.
    std::function<void(const std::string&)> on_unknown;
    // The same, once for each text.
    std::vector<TextureTraits> texture_traits; // (the thread that runs the engines)
    void TellOnce(const std::string& what) {
        std::lock_guard<std::mutex> g(told_lock_);
        if (on_unknown && told_once_.size() < 256 && told_once_.insert(what).second) on_unknown(what);
    }
    // What the graphics card itself brought to a place with the commands (InlineToMemory::Take): `from`, where its programs made it; 0: something
    // else is there now. And a launch's grid, when all three numbers came so, from three words after each other: where these are.
    void PutThere(u64 at, u64 size, u64 from) {
        std::erase_if(put_, [&](Put& p) {
            if (p.at >= at + size || at >= p.at + p.size) return false;
            if (p.at >= at) return true;
            p.size = at - p.at; // (its first bytes stay)
            return false;
        });
        if (!from) return;
        if (put_.size() >= 48) put_.erase(put_.begin());
        put_.push_back({at, size, from});
    }
    // `packed`: 0 three words; else the bytes that came in one piece: 6, the first two numbers (the third is in the description, or, with
    // `third`, the card brought its two bytes from there by themselves); 8, all three.
    u64 GridFromCard(u64 at, u32& packed, u64& third) const {
        u64 from[3] = {};
        packed = 0;
        third = 0;
        for (const Put& p : put_) {
            if (p.at == at && (p.size == 6 || p.size == 8)) {
                packed = static_cast<u32>(p.size);
                if (packed == 6) for (const Put& z : put_) if (z.at == at + 6 && z.size >= 2) third = z.from;
                return p.from;
            }
            if (p.at == at && p.size == 4) from[0] = p.from;
            if (p.at == at + 4 && (p.size == 4 || p.size == 2)) from[1] = p.from;
            if (p.at == at + 6 && (p.size == 4 || p.size == 2)) from[2] = p.from;
        }
        return from[0] && !(from[0] & 3) && from[1] == from[0] + 4 && from[2] == from[0] + 8 ? from[0] : 0;
    }
    bool LeaveOut(const std::string& what) { return on_refusal && what.find("VK_ERROR") == std::string::npos && on_refusal(what); } // (a driver that failed is no gap)
    // GPU time in nanoseconds (semaphore timestamps); set by the host.
    std::function<u64()> clock_ns;
    // The memory that the Switch 2's graphics system maps for a program: the same in all of its address spaces, also those made
    // later. Changes happen in the order of the GPU's work.
    void MapUnified(u64 gpu_addr, u64 size, std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u32 kind);
    void SparseUnified(u64 gpu_addr, u64 size, bool on);
    void UnmapUnified(std::shared_ptr<GuestMemory> memory, u64 cpu_addr, u64 size); // wherever this memory is
    const AddressSpace& Unified() const { return *unified_; } // (for a job of Do)
    void AddUnifiedSpace(const std::shared_ptr<AddressSpace>& as);
    // Shader compilation for draws (created on first use with the default configuration unless set)
    // and the renderer draws go to (none: draws stop the channel with a gap naming what is missing).
    std::shared_ptr<shader::ShaderCache> shader_cache;
    Renderer* renderer = nullptr;
    // A synchronisation point for work in `as`: the renderer writes back what it still holds there.
    std::string Synchronise(AddressSpace& as);
    // The same before a signal: a semaphore's release (semaphore::Release) or Increment, which wait for the device by themselves.
    std::string BeforeSignal(AddressSpace& as, bool last = false); // (last: the end of the submitted work)
    void Increment(AddressSpace& as, u32 syncpoint);
    std::string Waits(); // whether there is work, and which channel waits for what (for the trail)
    ~Gpu() { StopThread(); }

private:
    std::vector<std::weak_ptr<AddressSpace>> unified_spaces_; // (these under the work lock)
    static constexpr u32 kPlaceStep = 21;
    std::set<std::tuple<const GuestMemory*, u64, u64, u64>> places_; // memory and address >> kPlaceStep: GPU addresses and sizes that it was mapped at
    std::shared_ptr<AddressSpace> unified_ = std::make_shared<AddressSpace>(); // what all of them have
    bool RunQueued(std::string& gap);
    Exec RunChannel(Channel& ch, std::string& gap, bool& progress);
    WorkLock& Lock() { return renderer ? renderer->lock : own_lock_; }
    void Work();
    void EditChannels(const std::function<void()>& edit); // while the thread is not running any
    bool Yield(); // between methods, on the thread; false: stop this run
    std::vector<Channel*> channels_;
    bool polls_ = false; // a channel waits for a word in memory, which the CPU may write at any time

    WorkLock own_lock_;
    std::thread thread_;
    std::atomic<bool> threaded_{false};
    std::function<void(std::function<void()>)> post_;
    std::function<void(bool)> busy_;
    struct Queued { Channel* ch = nullptr; std::vector<WorkItem> items; std::function<void()> job; };
    std::mutex queue_lock_;               // the members below
    std::condition_variable wake_, progress_;
    std::deque<Queued> queue_;
    bool stop_ = false, idle_ = true, again_ = false;
    std::mutex told_lock_;
    std::set<std::string> told_once_;
    struct Put { u64 at, size, from; };
    std::vector<Put> put_; // (the thread that runs the engines)
    std::string gap_;                     // why a channel stopped, until somebody is told
    bool Told(std::string& gap) { if (gap_.empty()) return false; gap = std::move(gap_); gap_.clear(); return true; }
    std::atomic<int> interrupt_{0};       // somebody waits for the thread to leave the channels alone
    bool in_run_ = false;                 // (under the work lock)
};

} // namespace nexus::gpu
