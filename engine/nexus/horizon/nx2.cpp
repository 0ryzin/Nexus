// SPDX-License-Identifier: GPL-3.0-or-later
// The Switch 2's graphics system: what a game of that console reaches through am (ISelfController 2000) before and beside nvdrv.
// Original NEXUS code. There is no public documentation; the commands, their arguments and what the console's SDK does with the
// answers are facts from Lichii's source (core/hle/service/nx2_gsv.h) and from its log of a game that starts
// (docs/stage2/SWITCH2.md). Every session speaks TIPC: one command is one message, words in, a result and words out.
//
//   nx2:gsv     the graphics system: 202, 305, 497, 1402 open the sessions below; 204 shares the syncpoints' values with the game
//               in memory; 11x, 42x: memory and images of its own
//   nx2:syncpt  events for syncpoints
//   nx2:gpu     address spaces and memory of the GPU
//   nx2:vi2     the display
//
// A command that only sets something up, whose meaning is not known and which the production engine answers with success as well,
// is acknowledged and named in the report (Unknown). Any other command that is not here stops the game with its name.
#include <algorithm>
#include <array>
#include <bit>
#include <deque>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include "gpu/gpu.h"
#include "horizon/applets.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/process.h"
#include "video/movie.h"

namespace nexus::horizon {

namespace {
using EventPtr = std::shared_ptr<kernel::ReadableEvent>;
constexpr kernel::Result kInvalidHandle = kernel::result::InvalidHandle;
constexpr u32 kModuleVi = 114;

struct NativeMemory { u64 size = 0, address = 0, bound = 0; u32 parent = 0; u64 parent_offset = 0; };
struct NativeImage { u32 memory = 0, count = 1; std::array<u32, 16> preference{}; bool decoder = false; u64 offset = 0; }; // (offset: of a decoder's)

// What nx2:gpu keeps of the GPU's memory.
struct GpuMemory { u64 address = 0, size = 0; };
struct State {
    std::map<u32, GpuMemory> gpu_memories; // by the number that 101 gives
    u32 next_gpu_memory = 1;
    std::shared_ptr<mem::AddressSpace> own; // regions the system gives the GPU memory for (214), at their GPU addresses
    std::shared_ptr<HostConfig> cfg;
    std::shared_ptr<gpu::Gpu> gpu;
    std::function<std::shared_ptr<kernel::ServiceObject>()> nvdrv;
    std::map<u32, NativeMemory> memories;
    std::map<u32, NativeImage> images;
    u32 next_memory = 1, next_image = 1;
    std::vector<std::weak_ptr<std::function<void(u32, u32)>>> syncpoint_watchers;
    bool watching = false;
    std::set<std::string> told;
};
using StatePtr = std::shared_ptr<State>;

TableService::Fn Unknown(StatePtr s, std::string name) {
    return [s, name](CmifContext& c) {
        if (s->told.insert(name + " " + std::to_string(c.command)).second)
            c.kernel.Notice(name + " command " + std::to_string(c.command) + " (Switch 2) is acknowledged; what it sets up is not known");
        c.Out(std::array<u64, 4>{});
        return kReplied;
    };
}
// The handle of a new session, outside a domain even when the request came through one.
TableService::Fn OpensSession(std::function<std::shared_ptr<kernel::ServiceObject>()> make) {
    return [make](CmifContext& c) {
        auto session = std::make_shared<kernel::ClientSession>();
        session->service = make();
        c.out_copy.push_back(std::move(session));
        return kReplied;
    };
}
// 0(u64): newer SDKs begin with it and expect their number back.
HandlerStatus Handshake(CmifContext& c) {
    u64 token = 0;
    if (!c.In(0, token)) return c.Gap("a handshake without its number");
    c.Out(token);
    return kReplied;
}
HandlerStatus Refuse(CmifContext& c, kernel::Result r) { c.result = r; return kReplied; }

// ---------------- nx2:syncpt ----------------
// A counter is named by the complement of its syncpoint's number.
std::shared_ptr<kernel::ServiceObject> MakeSyncpt(StatePtr s) {
    struct Slot { EventPtr event = std::make_shared<kernel::ReadableEvent>(); bool armed = false; u32 id = 0, value = 0; };
    struct Slots { std::map<u32, Slot> of; std::shared_ptr<std::function<void(u32, u32)>> watcher; };
    auto slots = std::make_shared<Slots>();
    auto t = std::make_shared<TableService>("nx2:syncpt");
    t->On(0, Handshake);
    t->On(1, Returns<u32>(32)); // how many slots
    t->On(21, Unknown(s, "nx2:syncpt"));
    t->On(22, [slots](CmifContext& c) { // the event of a slot
        u32 slot = 0;
        if (!c.In(0, slot)) return c.Gap("no slot");
        c.out_copy.push_back(slots->of[slot].event);
        return kReplied;
    });
    t->On(103, [s](CmifContext& c) { // the value of a counter
        u32 counter = 0;
        if (!c.In(0, counter)) return c.Gap("no counter");
        c.Out<u64>(s->gpu->syncpoints.Value(~counter));
        c.Out<u32>(0);
        return kReplied;
    });
    t->On(201, [s, slots](CmifContext& c) { // {slot, counter, u64 value, mode}: the slot's event at that value
        u32 slot = 0, counter = 0;
        u64 value = 0;
        if (!c.In(0, slot) || !c.In(4, counter) || !c.In(8, value)) return c.Gap("a wait without its value");
        Slot& w = slots->of[slot];
        w.event->signaled = false; // (slots are used again)
        w.id = ~counter;
        w.value = static_cast<u32>(value);
        w.armed = gpu::Syncpoints::Valid(w.id) && !s->gpu->syncpoints.Reached(w.id, w.value);
        if (!slots->watcher) {
            slots->watcher = std::make_shared<std::function<void(u32, u32)>>([p = slots.get(), k = &c.kernel](u32 id, u32 now) {
                for (auto& [n, x] : p->of)
                    if (x.armed && x.id == id && gpu::Syncpoints::ValueReached(now, x.value)) { x.armed = false; k->SignalEvent(*x.event); }
            });
            s->syncpoint_watchers.push_back(slots->watcher);
        }
        if (w.armed && s->gpu->syncpoints.Reached(w.id, w.value)) w.armed = false; // (reached meanwhile, on the GPU's thread)
        if (!w.armed) c.kernel.SignalEvent(*w.event);
        return kReplied;
    });
    t->On(202, [slots](CmifContext& c) { // the wait is given up; the client then waits for the event all the same
        u32 slot = 0;
        if (!c.In(0, slot)) return c.Gap("no slot");
        Slot& w = slots->of[slot];
        w.armed = false;
        c.kernel.SignalEvent(*w.event);
        return kReplied;
    });
    return t;
}

// ---------------- nx2:gpu ----------------
constexpr u64 kVaStart = 0x8000000, kVaEnd = 0xC000000000; // what the GPU's address spaces cover (log)
class Gpu2 final : public TableService {
public:
    static constexpr u32 kIds = 32;
    explicit Gpu2(StatePtr s) : TableService("nx2:gpu"), s_(std::move(s)) {
        On(0, Handshake);
        On(11, [](CmifContext& c) { c.Out<u32>(0); c.Out<u32>(kIds - 1); return kReplied; }); // the numbers of the jobs' events
        On(12, [this](CmifContext& c) {
            u32 id = 0;
            if (!c.In(0, id)) return c.Gap("no number");
            c.out_copy.push_back(events_[id % kIds]);
            return kReplied;
        });
        On(21, [this](CmifContext& c) { // a job that has nothing to do here: finished
            u32 id = 0;
            if (!c.In(0, id)) return c.Gap("no number");
            c.kernel.SignalEvent(*events_[id % kIds]);
            return kReplied;
        });
        On(22, OpensSession([this] { return shared_from_this(); })); // a session for jobs; they signal the same events
        for (u32 cmd : {23u, 24u, 25u, 34u, 51u}) On(cmd, Unknown(s_, "nx2:gpu"));
        On(33, Returns<u32>(1));                                       // the number of the address space
        On(41, [this](CmifContext& c) {                              // CreateGraphicsDevice(name, flags, label) -> its number, never 0
            for (u32 id = 1; id < devices_.size(); ++id)
                if (!devices_[id]) { devices_[id] = true; c.Out(id); return kReplied; }
            return Refuse(c, kernel::result::OutOfResource);
        });
        On(42, [this](CmifContext& c) {
            u32 id = 0;
            c.In(0, id);
            id &= 0xFF;
            if (id >= devices_.size() || !devices_[id]) return Refuse(c, kernel::result::NotFound);
            devices_[id] = false;
            return kReplied;
        });
        On(201, [](CmifContext& c) { c.Out(kVaStart); c.Out(kVaEnd - kVaStart); return kReplied; }); // the game's part of the addresses
        On(202, [](CmifContext& c) { c.Out(~u64{0}); c.Out<u64>(0); return kReplied; });              // the system's: empty is (all ones, 0)
        On(203, [](CmifContext& c) { c.Out<u64>(1); c.Out(kVaStart); c.Out(kVaEnd - kVaStart); return kReplied; });
        // ---- the GPU's memory. A job names the slot of the event that tells its end.
        On(101, [this](CmifContext& c) { // the program's memory [first, last] for the GPU, at the same address -> its number
            u64 first = 0, last = 0;
            if (!c.In(0, first) || !c.In(8, last) || last < first) return c.Gap("GPU memory without its place");
            const u32 id = s_->next_gpu_memory++;
            s_->gpu_memories[id] = {first, last - first + 1};
            s_->gpu->MapUnified(first, last - first + 1, c.client.memory, first, 0);
            if (last - first + 1 == 0x2000) s_->gpu->Do([first, gpu = s_->gpu.get()] { gpu->semaphore_pages.Add(first); }); // (what queues have their semaphores in: gpu.h)
            c.Out(id);
            return kReplied;
        });
        On(102, [this](CmifContext& c) { // {number, slot}: no longer
            u32 id = 0, slot = 0;
            c.In(0, id); c.In(4, slot);
            if (const auto m = s_->gpu_memories.find(id); m != s_->gpu_memories.end()) {
                s_->gpu->UnmapUnified(c.client.memory, m->second.address, m->second.size);
                if (m->second.size == 0x2000) s_->gpu->Do([first = m->second.address, gpu = s_->gpu.get()] { gpu->semaphore_pages.Remove(first); });
                s_->gpu_memories.erase(m);
            }
            Finish(c, slot);
            return kReplied;
        });
        On(211, [this](CmifContext& c) { // {space, u64 first, u64 last, number, u64 offset, kinds .., slot (word 15)}: at a GPU address too
            u64 first = 0, last = 0, offset = 0;
            u32 id = 0, slot = 0;
            if (!c.In(4, first) || !c.In(12, last) || !c.In(20, id) || !c.In(24, offset) || !c.In(60, slot) || last < first) return c.Gap("a map job without its arguments");
            const auto m = s_->gpu_memories.find(id);
            if (m == s_->gpu_memories.end() || last - first >= m->second.size || offset > m->second.size - (last - first + 1)) return Refuse(c, kernel::result::NotFound);
            s_->gpu->MapUnified(first, last - first + 1, c.client.memory, m->second.address + offset, 0);
            Finish(c, slot);
            return kReplied;
        });
        On(212, [this](CmifContext& c) { // {space, u64 first, u64 last, kind, second choice, flag, slot} -> the kind: compression is not modelled
            u32 kind = 0, slot = 0;
            if (!c.In(20, kind) || !c.In(32, slot)) return c.Gap("a kind job without its arguments");
            Finish(c, slot);
            c.Out<u32>(kind & 0xFF);
            return kReplied;
        });
        On(213, [this](CmifContext& c) { // {space, u64 first, u64 last, .., slot (word 6)}
            u64 first = 0, last = 0;
            u32 slot = 0;
            if (!c.In(4, first) || !c.In(12, last) || !c.In(24, slot) || last < first) return c.Gap("an unmap job without its arguments");
            s_->gpu->MapUnified(first, last - first + 1, nullptr, 0, 0);
            Finish(c, slot);
            return kReplied;
        });
        On(214, [this](CmifContext& c) { // {space, u64 first, u64 last, flags (0x200: the game maps memory into it itself, 216), .., slot (word 9)}
            u64 first = 0, last = 0;
            u32 flags = 0, slot = 0;
            if (!c.In(4, first) || !c.In(12, last) || !c.In(20, flags) || !c.In(36, slot) || last < first || ((last + 1 - first) & 0xFFF)) return c.Gap("a region without its place");
            const u64 size = last + 1 - first;
            Drop(first);
            regions_[first] = {size, !(flags & 0x200)};
            if (flags & 0x200) s_->gpu->SparseUnified(first, size, true);
            else {
                if (!s_->own) s_->own = std::make_shared<mem::AddressSpace>(40);
                if (s_->own->MapNew(first, size, mem::PermRW, 0) != mem::Result::Ok) return Refuse(c, kernel::result::OutOfResource);
                s_->gpu->MapUnified(first, size, s_->own, first, 0);
            }
            Finish(c, slot);
            return kReplied;
        });
        On(215, [this](CmifContext& c) { // {space, u64 first, u64 last, .., slot (word 6)}
            u64 first = 0;
            u32 slot = 0;
            if (!c.In(4, first) || !c.In(24, slot)) return c.Gap("a region without its place");
            Drop(first);
            Finish(c, slot);
            return kReplied;
        });
        On(216, [this](CmifContext& c) { // an A buffer of requests, a B buffer for the kinds they got; {.., slot (word 6 after the descriptors)} -> how many (u64)
            struct Request { u64 address, size; u8 no_write, cached, r12, kind, kind2, r15; u16 r16; u32 memory, r1c; u64 offset; };
            static_assert(sizeof(Request) == 40);
            std::vector<u8> raw;
            u32 slot = 0;
            if (!c.In(24, slot) || !c.ReadInBuffer(0, raw, true)) return c.Gap("map requests that cannot be read");
            std::vector<u8> kinds;
            for (size_t at = 0; at + sizeof(Request) <= raw.size(); at += sizeof(Request)) {
                Request q;
                std::memcpy(&q, raw.data() + at, sizeof q);
                kinds.push_back(q.kind);
                if (!q.size || q.address + q.size < q.address) continue;
                const auto m = s_->gpu_memories.find(q.memory);
                if (q.memory && (m == s_->gpu_memories.end() || q.offset > m->second.size || q.size > m->second.size - q.offset)) continue;
                const u64 region = RegionOf(q.address);
                if (q.memory) s_->gpu->MapUnified(q.address, q.size, c.client.memory, m->second.address + q.offset, q.kind);
                else if (region && regions_[region].own) s_->gpu->MapUnified(q.address, q.size, s_->own, q.address, 0); // its own memory again
                else s_->gpu->MapUnified(q.address, q.size, nullptr, 0, 0);
            }
            size_t w = 0;
            if (!c.request.b.empty()) c.WriteOutBuffer(0, kinds.data(), kinds.size(), &w);
            Finish(c, slot);
            c.Out<u64>(kinds.size());
            return kReplied;
        });
        for (auto& e : events_) e = std::make_shared<kernel::ReadableEvent>();
    }

private:
    struct Region { u64 size = 0; bool own = false; };
    std::map<u64, Region> regions_; // 214's
    u64 RegionOf(u64 at) const {
        auto r = regions_.upper_bound(at);
        return r != regions_.begin() && at - (--r)->first < r->second.size ? r->first : 0;
    }
    void Drop(u64 first) {
        const auto r = regions_.find(first);
        if (r == regions_.end()) return;
        s_->gpu->MapUnified(first, r->second.size, nullptr, 0, 0);
        if (r->second.own) s_->gpu->Do([own = s_->own, first, size = r->second.size] { own->Unmap(first, size); });
        else s_->gpu->SparseUnified(first, r->second.size, false);
        regions_.erase(r);
    }
    // The end of a job: once the GPU has done all that was queued before it.
    void Finish(CmifContext& c, u32 slot) {
        s_->gpu->Do([threaded = s_->gpu->threaded(), k = &c.kernel, e = events_[slot % kIds]] {
            if (threaded) k->Post([k, e] { k->SignalEvent(*e); }); else k->SignalEvent(*e);
        });
    }
    StatePtr s_;
    std::array<EventPtr, kIds> events_;
    std::array<bool, 64> devices_{};
};

// ---------------- nx2:vi2 ----------------
constexpr u64 kDefaultDisplay = 0x00746C7561666564ull; // "default"
class Vi2 final : public TableService {
public:
    // What the console's own calibration starts with: 300 nits at most, white paper at two thirds of it (found in the Lichii engine).
    static constexpr u32 kPeakNits = 300, kPaperWhiteNits = 200;
    static constexpr u32 kSlots = 8;
    explicit Vi2(StatePtr s) : TableService("nx2:vi2"), s_(std::move(s)) {
        On(0, Handshake);
        On(1, Returns<u32>(1));
        On(3, Returns<u32>(1)); // one display
        On(5, Returns<u32>(7)); // recorders of the times of a frame
        On(11, GivesEvent(never_));
        On(31, [this](CmifContext& c) { return Native(c); });
        On(32, [this](CmifContext& c) { return Native(c); }); // the same event once more, for a handle of it
        On(261, [this](CmifContext& c) { return Bind(c, true); }); // the slot's event at every refresh
        for (u32 cmd : {263u, 265u, 267u, 269u, 271u}) On(cmd, [this](CmifContext& c) { return Bind(c, false); }); // when the display changes: never here
        for (u32 cmd : {262u, 264u, 266u, 268u, 270u, 272u})
            On(cmd, [this](CmifContext& c) { u32 n = 0; if (c.In(8, n) && n < kSlots) vsync_[n] = false; return kReplied; });
        On(103, Returns<u64>(1)); // refresh rate: 1 is 60 Hz
        On(104, [](CmifContext& c) { c.Out<u64>(1); c.Out<u32>(kPeakNits); return kReplied; }); // 1: no HDR; and how bright the display gets, which games
                                                                                                          // scale all they show by, HDR or not (0: all of it is black)
        On(106, [this](CmifContext& c) { // the largest picture a buffer may have: 4 is 2560x1440, 2 is 1920x1080
            u64 name = 0;
            if (!c.In(0, name) || name != kDefaultDisplay) return Refuse(c, kernel::Result{kModuleVi, 7});
            c.Out<u64>(s_->cfg->docked ? 4 : 2);
            return kReplied;
        });
        On(53, [this](CmifContext& c) { // when a frame was shown: {u32 recorder, u64 which times, u64 at most} -> bytes, not yet
            u32 n = 0;
            u64 which = 0, most = 0;
            if (!c.In(0, n) || !c.In(4, which) || !c.In(12, most)) return c.Gap("times of a frame without its recorder");
            const u64 t = n < 7 ? shown_[n] : 0;
            const std::vector<u64> ticks(t ? std::min<u64>(static_cast<u64>(std::popcount(which & 0x1F)), most) : 0, t);
            size_t w = 0;
            if (!ticks.empty() && !c.WriteOutBuffer(0, ticks.data(), std::min<u64>(ticks.size() * 8, c.OutBufferSize(0)), &w)) return c.Gap("times that cannot be written");
            c.Out<u64>(w);
            c.Out<u32>(t ? 0 : 1);
            return kReplied;
        });
        On(212, Returns<u64>(0x7FFF)); // the buffers that may be used
        On(228, [](CmifContext& c) { c.Out<u64>(0x7FFF); c.Out<u64>(0); c.Out<u64>(0); return kReplied; }); // a buffer given back unshown
        On(229, [this](CmifContext& c) { return Present(c); });
        On(301, Ack()); // what the game can show (120 Hz, variable refresh): this display has 60 Hz only
        On(105, Returns<u32>(kPaperWhiteNits));
        for (u32 cmd : {13u, 51u, 101u, 102u, 107u, 108u, 111u, 112u, 113u, 201u, 202u, 230u, 231u, 232u, 251u, 252u, 302u, 351u, 352u, 353u, 354u, 355u, 356u, 358u, 359u}) On(cmd, Unknown(s_, "nx2:vi2"));
        for (auto& e : events_) e = std::make_shared<kernel::ReadableEvent>();
    }

private:
    // {u64 token, u32 slot, u32 image, .., u32 size shown (word 5), .., u32 interval (word 10), .., u32 recorder (word 16), .., the
    // frame's fence: counter (word 20), .., value (word 22)} -> buffers that may be used, and the fence after which this one is free
    struct Frame { u32 image = 0, size = 0, interval = 1, recorder = 0; gpu::Fence fence, release; };
    HandlerStatus Present(CmifContext& c) {
        Frame f;
        u32 interval = 0, counter = 0;
        if (!c.In(12, f.image) || !c.In(20, f.size) || !c.In(40, interval) || !c.In(64, f.recorder) || !c.In(80, counter) || !c.In(88, f.fence.value)) return c.Gap("a frame without its description");
        f.fence.id = ~counter;
        f.interval = std::clamp<u32>(interval >> 16, 1, 60);
        if (!s_->images.count(f.image)) return Refuse(c, kInvalidHandle);
        if (!release_) release_ = std::shared_ptr<u32>(new u32(s_->gpu->syncpoints.Allocate()), [g = s_->gpu](u32* id) { g->syncpoints.Free(*id); delete id; });
        if (!*release_) return c.Gap("no free syncpoint for the display");
        f.release = {*release_, s_->gpu->syncpoints.ReserveIncrements(*release_, 1)};
        frames_.push_back(f);
        Tick(c.kernel);
        c.Out<u64>(0x7FFF);
        c.Out<u32>(~f.release.id);
        c.Out<u32>(0);
        c.Out<u32>(f.release.value);
        c.Out<u32>(0);
        return kReplied;
    }
    void Refresh(kernel::Kernel& k) {
        ++refreshes_;
        ShowDue(k);
    }
    // The next picture, where the one before has stayed long enough and the work for it is done: at a refresh, or as soon as it is done when it
    // is late (horizon/vi.cpp, ShowLate).
    void ShowDue(kernel::Kernel& k) {
        if (frames_.empty() || refreshes_ < hold_until_ || !s_->gpu->syncpoints.FenceReached(frames_.front().fence)) return;
        const Frame f = frames_.front();
        frames_.pop_front();
        hold_until_ = refreshes_ + f.interval;
        if (f.recorder & 15) shown_[((f.recorder & 15) - 1) % 7] = k.Ticks() / 384 * 625;
        const auto image = s_->images.find(f.image);
        const NativeMemory* m = nullptr;
        if (image != s_->images.end()) if (const auto it = s_->memories.find(image->second.memory); it != s_->memories.end()) m = &it->second;
        PresentedFrame p;
        u64 at = 0;
        if (m) {
            const auto& w = image->second.preference; // [2] width - 1, height - 1; [4] log2 of a block's rows; [5] pitch in 64 bytes; [6] format
            at = m->address;
            p.frame = refreshes_;
            p.layer = 1;
            p.width = (w[2] & 0xFFFF) + 1;
            p.height = (w[2] >> 16) + 1;
            const u32 bytes = w[6] == 5 ? 8 : 4, rows = w[4] <= 8 ? w[4] : 7;
            p.pitch = w[5] && w[5] <= 4096 ? w[5] * 64 : (p.width * bytes + 63) & ~63u;
            p.stride = p.pitch / bytes;
            p.format = w[6] == 4 ? kRgb10A2 : w[6] == 5 ? kRgba16F : 1;
            p.layout = 3;
            p.block_height_log2 = rows > 3 ? rows - 3 : 0;
            p.size = u64{p.pitch} * ((p.height + (1u << rows) - 1) >> rows << rows);
            if (f.size && (f.size & 0xFFFF) < p.width && (f.size >> 16) < p.height) { p.crop[2] = static_cast<i32>((f.size & 0xFFFF) + 1); p.crop[3] = static_cast<i32>((f.size >> 16) + 1); }
            p.swap_interval = f.interval;
        }
        s_->gpu->Do([g = s_->gpu, cfg = s_->cfg, p, at, id = f.release.id]() mutable {
            u64 base = 0;
            if (const auto* map = p.size ? g->Unified().Find(at, &base) : nullptr; map && cfg->present) {
                p.memory = map->memory;
                p.address = map->cpu_addr + (at - base);
                cfg->present(p);
            }
            g->syncpoints.Increment(id); // the picture has been taken: the buffer is free
        });
    }
    void Tick(kernel::Kernel& kernel) {
        if (ticking_) return;
        ticking_ = true;
        const u32 percent = std::clamp(s_->cfg->speed_percent, 10u, 1000u);
        kernel.AddHostTimer(19'200'000ull * 100 / percent / std::clamp(s_->cfg->refresh_rate, 30u, 240u), [w = weak_from_this(), this, k = &kernel] {
            const auto alive = w.lock();
            if (!alive) return;
            for (u32 i = 0; i < kSlots; ++i) if (vsync_[i]) k->SignalEvent(*events_[i]);
            Refresh(*k);
        });
        if (s_->gpu->threaded()) kernel.AddHostTimer(19'200, [w = weak_from_this(), this, k = &kernel] { if (const auto alive = w.lock()) ShowDue(*k); }); // each ms
    }
    static constexpr u32 kRgb10A2 = 0x2B, kRgba16F = 0x16; // (HAL_PIXEL_FORMAT_RGBA_1010102, _RGBA_FP16)
    std::deque<Frame> frames_;
    std::shared_ptr<u32> release_;
    std::array<u64, 7> shown_{};
    u64 refreshes_ = 0, hold_until_ = 0;
    HandlerStatus Native(CmifContext& c) {
        u32 n = 0;
        if (!c.In(0, n) || n >= kSlots) return c.Gap("a display event with number " + std::to_string(n));
        if (!used_[n]) used_[n] = vsync_[n] = true; // (until it is bound to something, at every refresh)
        Tick(c.kernel);
        c.out_copy.push_back(events_[n]);
        return kReplied;
    }
    HandlerStatus Bind(CmifContext& c, bool refresh) { // {u64 display, u32 slot}
        u32 n = 0;
        if (!c.In(8, n) || n >= kSlots) return c.Gap("a display event with number " + std::to_string(n));
        vsync_[n] = refresh;
        if (!refresh) c.kernel.SignalEvent(*events_[n]); // the game reads the state once
        return kReplied;
    }
    StatePtr s_;
    std::array<EventPtr, kSlots> events_;
    std::array<bool, kSlots> vsync_{}, used_{};
    bool ticking_ = false;
    EventPtr never_ = std::make_shared<kernel::ReadableEvent>();
};

// ---------------- nx2:vdec ----------------
#include "horizon/nx2_video.inc"

// ---------------- nx2:gsv ----------------
// 204: {u32 version 1, u32 syncpoints} with two transfer memories: 4 KiB the game writes and 8 KiB it reads. In the second, a
// header: version, first number, count, then where things are: the values (u64 each), the game's summary, ours, the game's bits,
// ours. To wait, the game flips its bit of a syncpoint and signals the first event; the second one says that ours are equal again.
class SharedSyncpoints : public std::enable_shared_from_this<SharedSyncpoints> {
public:
    static constexpr u32 kValues = 0x40, kOurSummary = 0x1040, kOurBits = 0x1100, kTheirSummary = 0, kTheirBits = 0x100;
    EventPtr request = std::make_shared<kernel::ReadableEvent>(), notify = std::make_shared<kernel::ReadableEvent>();
    bool Attach(CmifContext& c, const StatePtr& s) {
        u32 version = 0;
        c.In(0, version); c.In(4, count_);
        if (c.in_copy.size() < 2 || version != 1) return false;
        auto theirs = std::dynamic_pointer_cast<kernel::TransferMemory>(c.in_copy[0]), ours = std::dynamic_pointer_cast<kernel::TransferMemory>(c.in_copy[1]);
        if (!theirs || !ours || theirs->size < 0x1000 || ours->size < 0x2000) return false;
        theirs_ = std::make_unique<StorageData>(theirs, theirs->size);
        ours_ = std::make_unique<StorageData>(ours, ours->size); // (the game itself may only read it)
        count_ = std::min<u32>(count_, (kOurSummary - kValues) / 8);
        gpu_ = s->gpu;
        const u32 head[8] = {1, 0, count_, kValues, kTheirSummary, kOurSummary, kTheirBits, kOurBits};
        if (!ours_->Write(0, head, sizeof head)) return false;
        for (u32 id = 0; id < std::min(count_, gpu::kSyncpointCount); ++id) Value(id, gpu_->syncpoints.Value(id));
        watcher_ = std::make_shared<std::function<void(u32, u32)>>([this](u32 id, u32 v) { if (id < count_) Value(id, v); });
        s->syncpoint_watchers.push_back(watcher_);
        c.kernel.AddHostTimer(19'200, [w = weak_from_this(), k = &c.kernel] { if (const auto me = w.lock()) me->Answer(*k); }); // each ms
        return true;
    }

private:
    void Value(u32 id, u64 v) { ours_->Write(kValues + u64{8} * id, &v, 8); }
    void Answer(kernel::Kernel& k) { // the values are current: whoever waits looks at them, and asks again if it has to
        bool any = false;
        for (u32 n = 0; n < (count_ + 63) / 64; ++n) {
            u64 a = 0, b = 0;
            theirs_->Read(kTheirBits + 8 * n, &a, 8);
            ours_->Read(kOurBits + 8 * n, &b, 8);
            if (a == b) continue;
            ours_->Write(kOurBits + 8 * n, &a, 8);
            any = true;
        }
        if (!any) return;
        u64 sum = 0;
        theirs_->Read(kTheirSummary, &sum, 8);
        ours_->Write(kOurSummary, &sum, 8);
        k.SignalEvent(*notify);
    }
    std::unique_ptr<StorageData> theirs_, ours_;
    std::shared_ptr<gpu::Gpu> gpu_;
    std::shared_ptr<std::function<void(u32, u32)>> watcher_;
    u32 count_ = 0;
};

std::shared_ptr<kernel::ServiceObject> MakeGsv(StatePtr s) {
    auto t = std::make_shared<TableService>("nx2:gsv");
    t->On(0, Handshake);
    for (u32 cmd : {4u, 5u, 11u, 101u, 113u, 120u, 121u, 122u, 123u, 124u, 125u, 131u, 133u, 187u, 211u, 212u, 213u, 214u, 215u, 303u, 424u, 425u, 436u, 461u, 462u, 463u, 464u, 465u, 466u, 467u, 468u, 493u, 1111u, 1112u, 1113u})
        t->On(cmd, Unknown(s, "nx2:gsv"));
    AddVideo(*t, s);
    t->On(115, [](CmifContext& c) { u64 wanted = 0; c.In(0, wanted); c.Out(wanted); return kReplied; }); // features asked for -> granted
    t->On(126, Returns<u32>(0));
    for (u32 cmd : {201u, 301u, 401u, 402u, 403u, 494u, 801u, 1101u, 1102u, 1501u, 1502u, 1503u, 1601u}) t->On(cmd, Ack()); // may the game use a feature: yes
    t->On(202, OpensSession([s] { return MakeSyncpt(s); }));
    t->On(305, OpensSession([s] { return std::make_shared<Vi2>(s); }));
    t->On(497, OpensSession([s] { return std::make_shared<Gpu2>(s); }));
    t->On(1402, OpensSession([s] { return s->nvdrv(); }));
    auto shared = std::make_shared<std::shared_ptr<SharedSyncpoints>>();
    t->On(204, [s, shared](CmifContext& c) {
        auto m = std::make_shared<SharedSyncpoints>();
        if (!m->Attach(c, s)) return c.Gap("the memory for the syncpoints' values");
        const auto client = std::make_shared<kernel::WritableEvent>(); // the game signals this one (Lichii: "attaches that handle as writable")
        client->readable = m->request;
        c.out_copy.push_back(client);
        c.out_copy.push_back(m->notify);
        *shared = std::move(m);
        return kReplied;
    });
    t->On(434, Ack()); // the session holds on to an address space (its number: nx2:gpu 33)
    t->On(111, [s](CmifContext& c) { // CreateNativeMemory {u8 mode, u64 size} -> number
        u64 size = 0;
        if (!c.In(4, size) || !size) return c.Gap("memory without a size");
        s->memories[s->next_memory].size = size;
        c.Out(s->next_memory++);
        return kReplied;
    });
    t->On(112, [s](CmifContext& c) { u32 id = 0; c.In(0, id); s->memories.erase(id); return kReplied; });
    const auto bind = [s](bool gpu) { // 114, 423: {number, u64 address, u64 size, (u32 memory of the GPU, u64 offset in it)}
        return [s, gpu](CmifContext& c) {
            u32 id = 0;
            u64 address = 0, size = 0;
            if (!c.In(0, id) || !c.In(4, address) || !c.In(12, size)) return c.Gap("memory without its place");
            const auto m = s->memories.find(id);
            if (m == s->memories.end()) return Refuse(c, kInvalidHandle);
            m->second.address = address;
            m->second.bound = size;
            if (gpu) { c.In(20, m->second.parent); c.In(24, m->second.parent_offset); }
            return kReplied;
        };
    };
    t->On(114, bind(false));
    t->On(423, bind(true));
    t->On(429, [s](CmifContext& c) { // CreateNativeImage {16 words that describe it, u32 count, u32 memory} -> number of the first
        NativeImage im;
        if (!c.In(0, im.preference) || !c.In(64, im.count) || !c.In(68, im.memory)) return c.Gap("an image without its description");
        im.count = std::max<u32>(im.count, 1);
        if (!s->memories.count(im.memory)) return Refuse(c, kInvalidHandle);
        if (im.count > 1024) return Refuse(c, kernel::result::OutOfResource);
        const u32 id = s->next_image;
        s->next_image += im.count; // (the numbers after it are the other images')
        s->images[id] = im;
        c.Out(id);
        return kReplied;
    });
    for (u32 cmd : {435u, 1510u}) t->On(cmd, [](CmifContext& c) { // {16 words that describe an image, u32 count} -> the memory it needs (1510: and its alignment)
        std::array<u32, 16> w;
        u32 count = 0;
        if (!c.In(0, w) || !c.In(64, count)) return c.Gap("an image without its description");
        const u32 bytes = w[6] == 5 ? 8 : 4, width = (w[2] & 0xFFFF) + 1, height = (w[2] >> 16) + 1;
        const bool said = w[4] <= 8 && w[5] >= (width * bytes + 63) / 64 && w[5] <= 4096;
        const u64 rows = u64{1} << (said ? w[4] : 7), pitch = said ? u64{w[5]} * 64 : (u64{width} * bytes + 63) & ~u64{63};
        c.Out<u64>(pitch * ((height + rows - 1) / rows * rows) * (c.command == 435 ? std::clamp(count, 1u, 1024u) : 1));
        if (c.command == 1510) c.Out<u64>(std::max<u64>(64 * rows, 0x1000));
        return kReplied;
    });
    t->On(430, [s](CmifContext& c) { u32 id = 0; c.In(0, id); s->images.erase(id); return kReplied; });
    for (u32 cmd : {314u, 315u}) t->On(cmd, [s](CmifContext& c) { // the images a window shows
        u32 id = 0;
        c.In(0, id);
        return c.command == 315 && !s->images.count(id) ? Refuse(c, kInvalidHandle) : kReplied;
    });
    return t;
}
} // namespace

// am hands the graphics system out. `nvdrv` makes a session of the GPU driver.
std::function<std::shared_ptr<kernel::ServiceObject>()> MakeGraphicsSystem(std::shared_ptr<HostConfig> cfg, std::shared_ptr<gpu::Gpu> gpu,
                                                                             std::function<std::shared_ptr<kernel::ServiceObject>()> nvdrv) {
    auto s = std::make_shared<State>();
    s->cfg = std::move(cfg);
    s->gpu = std::move(gpu);
    s->nvdrv = std::move(nvdrv);
    return [s] {
        if (!s->watching) {
            s->watching = true;
            s->gpu->syncpoints.listeners.push_back([w = std::weak_ptr<State>(s)](u32 id, u32 value) {
                const auto me = w.lock();
                if (!me) return;
                std::erase_if(me->syncpoint_watchers, [](const auto& f) { return f.expired(); });
                for (size_t n = 0; n < me->syncpoint_watchers.size(); ++n)
                    if (const auto f = me->syncpoint_watchers[n].lock()) (*f)(id, value);
            });
        }
        return MakeGsv(s);
    };
}

} // namespace nexus::horizon
