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
#include <cstring>
#include <map>
#include <set>

#include "gpu/gpu.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/process.h"

namespace nexus::horizon {

namespace {
using EventPtr = std::shared_ptr<kernel::ReadableEvent>;
constexpr kernel::Result kInvalidHandle = kernel::result::InvalidHandle;
constexpr u32 kModuleVi = 114;

struct NativeMemory { u64 size = 0, address = 0, bound = 0; u32 parent = 0; u64 parent_offset = 0; };
struct NativeImage { u32 memory = 0, count = 1; std::array<u32, 16> preference{}; };

struct State {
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
constexpr u64 kVaStart = 0x8000000, kVaEnd = 0xC100000000; // what the GPU's address spaces cover (log)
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
        for (auto& e : events_) e = std::make_shared<kernel::ReadableEvent>();
    }

private:
    StatePtr s_;
    std::array<EventPtr, kIds> events_;
    std::array<bool, 64> devices_{};
};

// ---------------- nx2:vi2 ----------------
constexpr u64 kDefaultDisplay = 0x00746C7561666564ull; // "default"
class Vi2 final : public TableService {
public:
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
        On(104, [](CmifContext& c) { c.Out<u64>(1); c.Out<u32>(0); return kReplied; }); // 1: no HDR
        On(106, [this](CmifContext& c) { // the largest picture a buffer may have: 4 is 2560x1440, 2 is 1920x1080
            u64 name = 0;
            if (!c.In(0, name) || name != kDefaultDisplay) return Refuse(c, kernel::Result{kModuleVi, 7});
            c.Out<u64>(s_->cfg->docked ? 4 : 2);
            return kReplied;
        });
        On(301, Ack()); // what the game can show (120 Hz, variable refresh): this display has 60 Hz only
        for (u32 cmd : {51u, 101u, 111u, 201u, 251u}) On(cmd, Unknown(s_, "nx2:vi2"));
        for (auto& e : events_) e = std::make_shared<kernel::ReadableEvent>();
    }

private:
    HandlerStatus Native(CmifContext& c) {
        u32 n = 0;
        if (!c.In(0, n) || n >= kSlots) return c.Gap("a display event with number " + std::to_string(n));
        if (!used_[n]) used_[n] = vsync_[n] = true; // (until it is bound to something, at every refresh)
        if (!ticking_) {
            ticking_ = true;
            const u32 percent = std::clamp(s_->cfg->speed_percent, 10u, 1000u);
            c.kernel.AddHostTimer(19'200'000ull / 60 * 100 / percent, [w = weak_from_this(), this, k = &c.kernel] {
                const auto alive = w.lock();
                if (!alive) return;
                for (u32 i = 0; i < kSlots; ++i) if (vsync_[i]) k->SignalEvent(*events_[i]);
            });
        }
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
        theirs_ = std::dynamic_pointer_cast<kernel::TransferMemory>(c.in_copy[0]);
        ours_ = std::dynamic_pointer_cast<kernel::TransferMemory>(c.in_copy[1]);
        if (!theirs_ || !ours_ || theirs_->size < 0x1000 || ours_->size < 0x2000) return false;
        count_ = std::min<u32>(count_, (kOurSummary - kValues) / 8);
        memory_ = c.client.memory;
        gpu_ = s->gpu;
        const u32 head[8] = {1, 0, count_, kValues, kTheirSummary, kOurSummary, kTheirBits, kOurBits};
        memory_->Write(ours_->address, head, sizeof head);
        for (u32 id = 0; id < std::min(count_, gpu::kSyncpointCount); ++id) Value(id, gpu_->syncpoints.Value(id));
        watcher_ = std::make_shared<std::function<void(u32, u32)>>([this](u32 id, u32 v) { if (id < count_) Value(id, v); });
        s->syncpoint_watchers.push_back(watcher_);
        c.kernel.AddHostTimer(19'200, [w = weak_from_this(), k = &c.kernel] { if (const auto me = w.lock()) me->Answer(*k); }); // each ms
        return true;
    }

private:
    void Value(u32 id, u64 v) { memory_->Write(ours_->address + kValues + u64{8} * id, &v, 8); }
    void Answer(kernel::Kernel& k) { // the values are current: whoever waits looks at them, and asks again if it has to
        bool any = false;
        for (u32 n = 0; n < (count_ + 63) / 64; ++n) {
            u64 a = 0, b = 0;
            memory_->Read(theirs_->address + kTheirBits + 8 * n, &a, 8, Access::Read);
            memory_->Read(ours_->address + kOurBits + 8 * n, &b, 8, Access::Read);
            if (a == b) continue;
            memory_->Write(ours_->address + kOurBits + 8 * n, &a, 8);
            any = true;
        }
        if (!any) return;
        u64 sum = 0;
        memory_->Read(theirs_->address + kTheirSummary, &sum, 8, Access::Read);
        memory_->Write(ours_->address + kOurSummary, &sum, 8);
        k.SignalEvent(*notify);
    }
    std::shared_ptr<kernel::TransferMemory> theirs_, ours_;
    std::shared_ptr<mem::AddressSpace> memory_;
    std::shared_ptr<gpu::Gpu> gpu_;
    std::shared_ptr<std::function<void(u32, u32)>> watcher_;
    u32 count_ = 0;
};

std::shared_ptr<kernel::ServiceObject> MakeGsv(StatePtr s) {
    auto t = std::make_shared<TableService>("nx2:gsv");
    t->On(0, Handshake);
    for (u32 cmd : {4u, 101u}) t->On(cmd, Unknown(s, "nx2:gsv"));
    t->On(115, [](CmifContext& c) { u64 wanted = 0; c.In(0, wanted); c.Out(wanted); return kReplied; }); // features asked for -> granted
    t->On(126, Returns<u32>(0));
    for (u32 cmd : {201u, 301u, 401u, 402u, 403u, 1101u, 1102u, 1501u, 1502u, 1503u}) t->On(cmd, Ack()); // may the game use a feature: yes
    t->On(202, OpensSession([s] { return MakeSyncpt(s); }));
    t->On(305, OpensSession([s] { return std::make_shared<Vi2>(s); }));
    t->On(497, OpensSession([s] { return std::make_shared<Gpu2>(s); }));
    t->On(1402, OpensSession([s] { return s->nvdrv(); }));
    auto shared = std::make_shared<std::shared_ptr<SharedSyncpoints>>();
    t->On(204, [s, shared](CmifContext& c) {
        auto m = std::make_shared<SharedSyncpoints>();
        if (!m->Attach(c, s)) return c.Gap("the memory for the syncpoints' values");
        c.out_copy.push_back(m->request);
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
