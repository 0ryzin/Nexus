// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): SVC implementations (threads, synchronisation, memory, information,
// debug). Original NEXUS code. Register usage per SVC follows https://switchbrew.org/wiki/SVC; result
// codes follow https://switchbrew.org/wiki/Error_codes. Behaviour that the documentation does not pin
// down is marked "NEXUS choice" and listed in docs/stage2/KERNEL.md.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include "kernel/kernel.h"
#include "kernel/memory_state.h"

namespace nexus::kernel {

HandlerStatus SendSyncRequest(Kernel& k, Process& p, Thread& t, Handle h, std::string& gap, u64 buffer = 0, u64 buffer_size = 0); // ipc.cpp

struct SvcImpl {
    Kernel& k;

    static Thread& T(SvcCall& c) { return *c.thread(); }
    static Process& P(SvcCall& c) { return *c.thread()->owner.lock(); }

    SvcStatus Gap(std::string what) {
        k.svc_gap_ = std::move(what);
        return SvcStatus::NotImplemented;
    }
    static SvcStatus Done(SvcCall& c, Result r) {
        c.SetResult(r);
        return SvcStatus::Done;
    }
    static std::string Hex(u64 v) {
        char b[24];
        std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
        return b;
    }

    // Handle lookup with the pseudo-handles of the calling thread.
    template <typename X>
    static std::shared_ptr<X> Get(SvcCall& c, Handle h) {
        if constexpr (std::is_same_v<X, Thread>) {
            if (h == kCurrentThreadPseudoHandle) return std::static_pointer_cast<Thread>(T(c).shared_from_this());
        }
        if constexpr (std::is_same_v<X, Process>) {
            if (h == kCurrentProcessPseudoHandle) return std::static_pointer_cast<Process>(P(c).shared_from_this());
        }
        return P(c).handles.GetAs<X>(h);
    }

    bool Read32(Process& p, u64 a, u32& v) { return p.memory->ReadValue(a, v) == MemFault::None; }
    bool Write32(Process& p, u64 a, u32 v) { return p.memory->WriteValue(a, v) == MemFault::None; }
    // Changes a word that guest code on another core may change at the same time. `next(value, out)` gives the new
    // value, or false to leave it. `old` is what was there; false: not accessible.
    template <typename F> bool Update32(Process& p, u64 a, u32& old, F&& next) {
        for (;;) {
            u32 v = 0;
            bool stored = false;
            if (!Read32(p, a, old)) return false;
            if (!next(old, v)) return true;
            if (p.memory->CompareExchange(a, &old, &v, 4, stored) != MemFault::None) return false;
            if (stored) return true;
        }
    }

    // ---------------- threads ----------------
    SvcStatus CreateThread(SvcCall& c) {
        std::shared_ptr<Thread> t;
        Handle h = 0;
        const Result r = k.CreateThread(P(c), c.X(1), c.X(2), c.X(3), static_cast<i32>(c.W(4)), static_cast<i32>(c.W(5)), &t, &h);
        c.SetResult(r);
        if (r.ok()) c.OutW(1, h);
        return SvcStatus::Done;
    }
    SvcStatus StartThread(SvcCall& c) {
        auto t = Get<Thread>(c, c.W(0));
        if (!t) return Done(c, result::InvalidHandle);
        if (t->state != ThreadState::Created) return Done(c, result::InvalidState);
        k.StartThread(*t);
        return Done(c, result::Success);
    }
    SvcStatus SleepThread(SvcCall& c) {
        const i64 ns = c.S64(0);
        if (ns > 0) {
            k.Block(T(c), WaitKind::Sleep, ns);
            return SvcStatus::Blocked;
        }
        if (ns == 0 || ns == -1 || ns == -2) { // the three documented yield forms
            k.Requeue(T(c));
            return SvcStatus::Done;
        }
        return SvcStatus::Done; // any other negative value does nothing
    }
    SvcStatus GetThreadPriority(SvcCall& c) {
        auto t = Get<Thread>(c, c.W(1));
        if (!t) return Done(c, result::InvalidHandle);
        c.SetResult(result::Success);
        c.OutW(1, static_cast<u32>(t->priority));
        return SvcStatus::Done;
    }
    SvcStatus SetThreadPriority(SvcCall& c) {
        auto t = Get<Thread>(c, c.W(0));
        const i32 prio = static_cast<i32>(c.W(1));
        if (!t) return Done(c, result::InvalidHandle);
        const Capabilities& caps = P(c).caps;
        if (prio < 0 || prio > 63 || prio < caps.highest_priority || prio > caps.lowest_priority) return Done(c, result::InvalidPriority);
        t->priority = prio;
        k.Kick(*t);
        if (t->on_core >= 0) k.PokeAfter(static_cast<u32>(t->on_core)); // (another thread may come first now)
        return Done(c, result::Success);
    }
    SvcStatus GetThreadCoreMask(SvcCall& c) {
        auto t = Get<Thread>(c, c.W(2));
        if (!t) return Done(c, result::InvalidHandle);
        c.SetResult(result::Success);
        c.OutW(1, static_cast<u32>(t->any_core ? -1 : t->ideal_core));
        c.OutX(2, t->affinity_mask);
        return SvcStatus::Done;
    }
    SvcStatus SetThreadCoreMask(SvcCall& c) {
        auto t = Get<Thread>(c, c.W(0));
        i32 core = static_cast<i32>(c.W(1)); // or -1: any, -2: the process's, -3: as it is
        u64 mask = c.X(2);
        if (core == -2) { core = P(c).caps.default_core; mask = u64{1} << core; }
        if (mask & ~P(c).caps.core_mask) return Done(c, result::InvalidCoreId);
        if (mask == 0) return Done(c, result::InvalidCombination);
        if (core >= static_cast<i32>(P(c).Cores()) || core < -3) return Done(c, result::InvalidCoreId);
        if (core >= 0 && !((mask >> core) & 1)) return Done(c, result::InvalidCombination);
        if (!t) return Done(c, result::InvalidHandle);
        if (core == -3) {
            if (t->any_core) core = -1;
            else if (!((mask >> (core = t->ideal_core)) & 1)) return Done(c, result::InvalidCombination);
        }
        t->any_core = core < 0;
        if (core < 0) core = (mask >> t->ideal_core) & 1 ? t->ideal_core : 63 - std::countl_zero(mask); // where it is, else the last one allowed
        t->ideal_core = core;
        t->pinned_core = -1;
        t->affinity_mask = mask;
        k.Kick(*t);
        k.WaitUntilOffCore(*t, ~mask); // (it may be running on one of the new ones by then)
        return Done(c, result::Success);
    }
    SvcStatus GetCurrentProcessorNumber(SvcCall& c) {
        c.OutX(0, k.running_core_);
        return SvcStatus::Done;
    }
    SvcStatus GetThreadId(SvcCall& c) {
        auto t = Get<Thread>(c, c.W(1));
        if (!t) return Done(c, result::InvalidHandle);
        c.SetResult(result::Success);
        c.OutX(1, t->thread_id);
        return SvcStatus::Done;
    }
    SvcStatus GetProcessId(SvcCall& c) {
        const Handle h = c.W(1);
        u64 pid;
        if (auto p = Get<Process>(c, h)) pid = p->process_id;
        else if (auto t = Get<Thread>(c, h)) pid = t->owner.lock()->process_id;
        else return Done(c, result::InvalidHandle);
        c.SetResult(result::Success);
        c.OutX(1, pid);
        return SvcStatus::Done;
    }

    // ---------------- handles, events, waiting ----------------
    SvcStatus CloseHandle(SvcCall& c) { return Done(c, P(c).handles.Close(c.W(0))); }

    SvcStatus CreateEvent(SvcCall& c) {
        auto r = std::make_shared<ReadableEvent>();
        auto w = std::make_shared<WritableEvent>();
        w->readable = r;
        Handle hw = 0, hr = 0;
        Process& p = P(c);
        if (Result e = p.handles.Add(w, &hw); !e.ok()) return Done(c, e);
        if (Result e = p.handles.Add(r, &hr); !e.ok()) {
            p.handles.Close(hw);
            return Done(c, e);
        }
        c.SetResult(result::Success);
        c.OutW(1, hw);
        c.OutW(2, hr);
        return SvcStatus::Done;
    }
    SvcStatus SignalEvent(SvcCall& c) {
        auto w = Get<WritableEvent>(c, c.W(0));
        if (!w) return Done(c, result::InvalidHandle);
        w->readable->signaled = true;
        k.Notify(*w->readable);
        return Done(c, result::Success);
    }
    SvcStatus ClearEvent(SvcCall& c) {
        if (auto w = Get<WritableEvent>(c, c.W(0))) { w->readable->signaled = false; return Done(c, result::Success); }
        if (auto r = Get<ReadableEvent>(c, c.W(0))) { r->signaled = false; return Done(c, result::Success); }
        return Done(c, result::InvalidHandle);
    }
    SvcStatus ResetSignal(SvcCall& c) {
        if (auto r = Get<ReadableEvent>(c, c.W(0))) {
            if (!r->signaled) return Done(c, result::InvalidState);
            r->signaled = false;
            return Done(c, result::Success);
        }
        if (auto p = Get<Process>(c, c.W(0))) {
            if (!p->state_changed) return Done(c, result::InvalidState);
            p->state_changed = false;
            return Done(c, result::Success);
        }
        return Done(c, result::InvalidHandle);
    }
    SvcStatus WaitSynchronization(SvcCall& c) {
        const u64 ptr = c.X(1);
        const i32 n = static_cast<i32>(c.W(2));
        const i64 timeout = c.S64(3);
        Thread& t = T(c);
        Process& p = P(c);
        if (n < 0 || n > 0x40) return Done(c, result::OutOfRange);
        std::vector<std::shared_ptr<SyncObject>> objs;
        for (i32 i = 0; i < n; ++i) {
            u32 h = 0;
            if (!Read32(p, ptr + 4u * static_cast<u64>(i), h)) return Done(c, result::InvalidPointer);
            // Pseudo-handles are not accepted here (switchbrew); the handle table never returns them.
            auto o = std::dynamic_pointer_cast<SyncObject>(p.handles.Get(h));
            if (!o) return Done(c, result::InvalidHandle);
            objs.push_back(std::move(o));
        }
        if (t.wait.cancel_pending) {
            t.wait.cancel_pending = false;
            return Done(c, result::Cancelled);
        }
        for (size_t i = 0; i < objs.size(); ++i)
            if (objs[i]->IsSignaled()) {
                c.SetResult(result::Success);
                c.OutW(1, static_cast<u32>(i));
                return SvcStatus::Done;
            }
        if (timeout == 0) return Done(c, result::TimedOut);
        t.wait.objects = std::move(objs);
        k.Block(t, WaitKind::Sync, timeout);
        return SvcStatus::Blocked;
    }
    SvcStatus CancelSynchronization(SvcCall& c) {
        auto t = Get<Thread>(c, c.W(0));
        if (!t) return Done(c, result::InvalidHandle);
        if (t->state == ThreadState::Waiting && t->wait.kind == WaitKind::Sync) k.Wake(*t, result::Cancelled);
        else t->wait.cancel_pending = true;
        return Done(c, result::Success);
    }

    // ---------------- user-space mutexes and condition variables ----------------
    // A mutex word holds the owner's handle, with kMutexHasWaiters set while threads wait in the
    // kernel. ArbitrateLock waits for the owner to release; ArbitrateUnlock hands the lock to the
    // highest-priority waiter (FIFO among equals) and keeps the waiter flag if more remain.
    SvcStatus ArbitrateLock(SvcCall& c) {
        const Handle owner = c.W(0);
        const u64 addr = c.X(1);
        const u32 tag = c.W(2);
        Process& p = P(c);
        if (addr & 3) return Done(c, result::InvalidAddress);
        u32 v = 0;
        if (!Read32(p, addr, v)) return Done(c, result::InvalidCurrentMemory);
        if (v != (owner | kMutexHasWaiters)) return Done(c, result::Success); // released meanwhile: retry in user space
        if (!Get<Thread>(c, owner)) return Done(c, result::InvalidHandle);
        Thread& t = T(c);
        t.wait.address = addr;
        t.wait.tag = tag;
        k.Block(t, WaitKind::Mutex, -1);
        return SvcStatus::Blocked;
    }
    SvcStatus ArbitrateUnlock(SvcCall& c) {
        const u64 addr = c.X(0);
        if (addr & 3) return Done(c, result::InvalidAddress);
        u32 v = 0;
        if (!Read32(P(c), addr, v)) return Done(c, result::InvalidCurrentMemory);
        k.ReleaseMutex(P(c), addr);
        return Done(c, result::Success);
    }
    SvcStatus WaitProcessWideKeyAtomic(SvcCall& c) {
        const u64 mutex = c.X(0), key = c.X(1);
        const u32 tag = c.W(2);
        const i64 timeout = c.S64(3);
        Process& p = P(c);
        if (mutex & 3) return Done(c, result::InvalidAddress);
        u32 v = 0;
        if (!Read32(p, mutex, v) || !Write32(p, key, 1)) return Done(c, result::InvalidCurrentMemory);
        k.ReleaseMutex(p, mutex);
        Thread& t = T(c);
        t.wait.address = key;
        t.wait.mutex_address = mutex;
        t.wait.tag = tag;
        k.Block(t, WaitKind::CondVar, timeout < 0 ? -1 : timeout); // 0: times out at the next round
        return SvcStatus::Blocked;
    }
    SvcStatus SignalProcessWideKey(SvcCall& c) {
        const u64 key = c.X(0);
        const i32 count = static_cast<i32>(c.W(1));
        Process& p = P(c);
        auto waiters = k.Waiters(p, WaitKind::CondVar, key);
        size_t n = count <= 0 ? waiters.size() : std::min<size_t>(waiters.size(), static_cast<size_t>(count));
        for (size_t i = 0; i < n; ++i) {
            Thread& w = *waiters[i];
            // The woken thread must own its mutex again before it returns.
            u32 mv = 0;
            const auto take = [&](u32 v, u32& to) { to = v ? v | kMutexHasWaiters : w.wait.tag; return true; };
            if (!Update32(p, w.wait.mutex_address, mv, take)) { k.Wake(w, result::InvalidCurrentMemory); continue; }
            if (mv == 0) {
                k.Wake(w, result::Success);
            } else {
                w.wait.kind = WaitKind::Mutex;
                w.wait.address = w.wait.mutex_address;
                w.wait.deadline = 0;
            }
        }
        if (n == waiters.size()) Write32(p, key, 0);
        return SvcStatus::Done; // void SVC
    }
    SvcStatus WaitForAddress(SvcCall& c) {
        const u64 addr = c.X(0);
        const u32 type = c.W(1);
        const i32 value = static_cast<i32>(c.W(2));
        const i64 timeout = c.S64(3);
        Process& p = P(c);
        if (addr & (type == 3 ? 7 : 3)) return Done(c, result::InvalidAddress);
        if (type == 3) { // WaitIfEqual64 (Switch 2): the value is the whole register (Lichii: k_address_arbiter.cpp)
            u64 now = 0;
            if (p.memory->Read(addr, &now, 8, Access::Read) != MemFault::None) return Done(c, result::InvalidCurrentMemory);
            if (now != c.X(2)) return Done(c, result::InvalidState);
            if (timeout == 0) return Done(c, result::TimedOut);
            T(c).wait.address = addr;
            k.Block(T(c), WaitKind::Address, timeout);
            return SvcStatus::Blocked;
        }
        u32 cur = 0;
        // (DecrementAndWaitIfLessThan changes the word in the step that compares it)
        const auto decrement = [&](u32 v, u32& to) { to = v - 1; return type == 1 && timeout != 0 && static_cast<i32>(v) < value; };
        if (!Update32(p, addr, cur, decrement)) return Done(c, result::InvalidCurrentMemory);
        const i32 sc = static_cast<i32>(cur);
        switch (type) {
        case 0: if (!(sc < value)) return Done(c, result::InvalidState); break;           // WaitIfLessThan
        case 1:                                                                           // DecrementAndWaitIfLessThan
            if (!(sc < value)) return Done(c, result::InvalidState);
            break;
        case 2: if (sc != value) return Done(c, result::InvalidState); break;            // WaitIfEqual
        default: return Gap("svcWaitForAddress arbitration type " + std::to_string(type));
        }
        if (timeout == 0) return Done(c, result::TimedOut);
        Thread& t = T(c);
        t.wait.address = addr;
        k.Block(t, WaitKind::Address, timeout);
        return SvcStatus::Blocked;
    }
    SvcStatus SignalToAddress(SvcCall& c) {
        const u64 addr = c.X(0);
        const u32 type = c.W(1);
        const i32 value = static_cast<i32>(c.W(2));
        const i32 count = static_cast<i32>(c.W(3));
        Process& p = P(c);
        if (addr & 3) return Done(c, result::InvalidAddress);
        if (type == 1) { // SignalAndIncrementIfEqual
            u32 cur = 0;
            if (!Update32(p, addr, cur, [&](u32 v, u32& to) { to = v + 1; return static_cast<i32>(v) == value; })) return Done(c, result::InvalidCurrentMemory);
            if (static_cast<i32>(cur) != value) return Done(c, result::InvalidState);
        } else if (type == 2) { // SignalAndModifyByWaitingCountIfEqual: the word then says who still waits (as in Lichii)
            const i32 waiting = static_cast<i32>(k.Waiters(p, WaitKind::Address, addr).size());
            const i32 change = !waiting ? 1 : count <= 0 ? -2 : waiting <= count ? -1 : 0;
            u32 cur = 0;
            if (!Update32(p, addr, cur, [&](u32 v, u32& to) { to = v + static_cast<u32>(change); return change && static_cast<i32>(v) == value; })) return Done(c, result::InvalidCurrentMemory);
            if (static_cast<i32>(cur) != value) return Done(c, result::InvalidState);
        } else if (type != 0) {
            return Gap("svcSignalToAddress signal type " + std::to_string(type));
        }
        auto waiters = k.Waiters(p, WaitKind::Address, addr);
        const size_t n = count <= 0 ? waiters.size() : std::min<size_t>(waiters.size(), static_cast<size_t>(count));
        for (size_t i = 0; i < n; ++i) k.Wake(*waiters[i], result::Success);
        return Done(c, result::Success);
    }

    // ---------------- memory ----------------
    // Uniform state check over a range: every page mapped (or not) with one state, attributes and permission.
    bool RangeState(Process& p, u64 addr, u64 size, mem::RegionInfo& out) {
        out = p.memory->QueryRegion(addr);
        return out.base <= addr && size <= out.size && addr - out.base <= out.size - size;
    }
    SvcStatus SetHeapSize(SvcCall& c) {
        const u64 size = c.X(1);
        Process& p = P(c);
        const Region& heap = p.layout.heap; // (the first console allows 4 GiB; games of the Switch 2 ask for more)
        if (size % 0x200000 || size > (p.switch2 ? heap.size : u64{1} << 32)) return Done(c, result::InvalidSize);
        if (size > heap.size) return Done(c, result::OutOfMemory);
        if (size > p.heap_size) {
            const u64 grow = size - p.heap_size;
            if (p.UsedMemory() + grow > p.total_memory) return Done(c, result::LimitReached);
            if (Result r = k.MapNew(p, heap.base + p.heap_size, grow, memstate::Normal, mem::PermRW); !r.ok())
                return Done(c, result::InvalidCurrentMemory);
        } else if (size < p.heap_size) {
            const u64 at = heap.base + size, len = p.heap_size - size;
            mem::RegionInfo ri;
            if (!RangeState(p, at, len, ri) || memstate::StateOf(ri.tag) != memstate::Normal || memstate::AttrOf(ri.tag))
                return Done(c, result::InvalidCurrentMemory);
            p.memory->Unmap(at, len);
            p.used_memory -= len;
        }
        p.heap_size = size;
        c.SetResult(result::Success);
        c.OutX(1, heap.base);
        return SvcStatus::Done;
    }
    SvcStatus SetMemoryAttribute(SvcCall& c) { // (addr, size, mask, value): 8 uncached, 0x10 permissions locked
        const u64 addr = c.X(0), size = c.X(1);
        const u32 mask = c.W(2), value = c.W(3);
        Process& p = P(c);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        if ((mask | value) != mask || (mask & ~0x18u)) return Done(c, result::InvalidCombination);
        if ((mask & 0x10) != (value & 0x10)) return Done(c, result::InvalidCombination); // (a lock stays)
        return Attribute(c, p, addr, size, mask, value);
    }
    // The Switch 2: memory that its graphics chip may use (facts from Lichii, svc.cpp). Only remembered, as above.
    SvcStatus SetGpuMemoryAttribute(SvcCall& c) {
        const u64 addr = c.X(0), size = c.X(1);
        const u32 mask = c.W(2), value = c.W(3);
        Process& p = P(c);
        if (!p.switch2) return SvcStatus::NotImplemented;
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        if ((value & ~mask) || (mask & ~memstate::AttrGpuAccessible)) return Done(c, result::InvalidCombination);
        return Attribute(c, p, addr, size, mask, value);
    }
    SvcStatus Attribute(SvcCall& c, Process& p, u64 addr, u64 size, u32 mask, u32 value) {
        if (addr + size <= addr || addr + size > p.memory->limit()) return Done(c, result::InvalidCurrentMemory);
        for (int turn = 0; turn < 2; ++turn) // all of it is looked at before any of it is changed; the parts may have different attributes
            for (u64 at = addr; at < addr + size;) {
                const mem::RegionInfo r = p.memory->QueryRegion(at);
                const u64 end = std::min(r.base + r.size, addr + size);
                const u32 state = memstate::StateOf(r.tag), attr = memstate::AttrOf(r.tag);
                // (NEXUS's memory is coherent with every device, so the attribute is only remembered)
                if (turn) p.memory->Retag(at, end - at, memstate::TagOf(state, (attr & ~mask) | value));
                else if (!r.mapped || end <= at || ((mask & (memstate::AttrUncached | memstate::AttrGpuAccessible)) && !(state & memstate::FlagCanChangeAttribute)) ||
                         ((mask & memstate::AttrPermissionLocked) && state != memstate::CodeData && state != memstate::AliasCodeData) ||
                         (attr & ~(memstate::AttrUncached | memstate::AttrPermissionLocked | memstate::AttrGpuAccessible)))
                    return Done(c, result::InvalidCurrentMemory);
                at = end;
            }
        return Done(c, result::Success);
    }
    // Memory of the program (for those that have a system resource), at addresses it chooses in the alias region. Pages
    // that are mapped already (map) or not (unmap) are left as they are.
    static constexpr u64 kMayExceed = u64{3} << 30;
    SvcStatus PhysicalMemory(SvcCall& c, bool map) {
        const u64 addr = c.X(0), size = c.X(1);
        Process& p = P(c);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        if (addr + size < addr) return Done(c, result::InvalidMemoryRegion);
        if (!p.system_resource) return Done(c, result::InvalidState);
        if (!p.layout.alias.Contains(addr, size)) return Done(c, result::InvalidMemoryRegion);
        std::vector<std::pair<u64, u64>> parts; // the ranges to change
        u64 bytes = 0;
        for (u64 at = addr; at < addr + size;) {
            const mem::RegionInfo r = p.memory->QueryRegion(at);
            const u64 end = std::min(addr + size, r.base + r.size);
            if (r.mapped && (memstate::StateOf(r.tag) != memstate::Normal || (!map && memstate::AttrOf(r.tag)))) return Done(c, result::InvalidCurrentMemory);
            if (r.mapped != map) { parts.emplace_back(at, end - at); bytes += end - at; }
            at = end;
        }
        if (map && p.UsedMemory() + bytes > p.total_memory) {
            // A game that plans with all of its memory is short of the last pieces when what is counted here differs a little from
            // the console (Ocarina of Time asked for 148 MiB more while it loaded its world, was refused, and went on with pictures at
            // addresses without memory; with 512 MiB more it was refused another 39, drew without memory again and stopped at a
            // pointer that was none). So a Switch 2 game gets more, and it is told. The computer's memory is only used for what the game writes.
            const u64 over = p.UsedMemory() + bytes - p.total_memory;
            if (!p.switch2 || over > kMayExceed) return Done(c, result::LimitReached);
            if (k.on_notice && !std::exchange(p.exceeded, true)) {
                u64 physical = 0;
                for (const auto& [at, chunk] : p.physical) physical += u64{chunk.pages} << 12;
                k.on_notice("the game uses more memory than a console gives it, and gets it: " + std::to_string((p.UsedMemory() + bytes) >> 20) + " of " + std::to_string(p.total_memory >> 20) + " MiB (its heap " +
                            std::to_string(p.heap_size >> 20) + ", memory it maps itself " + std::to_string(physical >> 20) + ", its system resource " + std::to_string(p.system_resource >> 20) + ")");
            }
        }
        (map ? p.physical_mapped : p.physical_unmapped) += bytes;
        if (p.physical_mapped >= p.physical_told + (u64{256} << 20)) { // how it got there
            p.physical_told = p.physical_mapped;
            k.Trace("memory: the game has mapped " + std::to_string(p.physical_mapped >> 20) + " MiB itself so far and unmapped " + std::to_string(p.physical_unmapped >> 20) + "; in use " + std::to_string((p.UsedMemory() + (map ? bytes : 0)) >> 20) + " of " + std::to_string(p.total_memory >> 20) + " MiB");
        }
        for (const auto& [at, n] : parts) {
            if (!map) { p.memory->Unmap(at, n); p.used_memory -= n; }
            for (u64 a = at; a < at + n;) {
                u64 end = std::min(at + n, (a | 0x1FFFFF) + 1);
                if (map && !(a & 0x1FFFFF)) { // whole ones together, in one piece of the host's memory
                    const u64 whole = (at + n - a) & ~u64{0x1FFFFF};
                    if (whole) {
                        if (Result e = k.MapNew(p, a, whole, memstate::Normal, mem::PermRW); !e.ok()) return Done(c, e);
                        for (end = a + whole; a < end; a += 0x200000) p.physical[a >> 21] = {512, nullptr, {}};
                        continue;
                    }
                }
                Process::PhysicalChunk& chunk = p.physical[a >> 21];
                const u32 count = static_cast<u32>((end - a) >> 12);
                if (!map) {
                    if (chunk.pages <= count) p.physical.erase(a >> 21); else chunk.pages -= count;
                } else {
                    if (!chunk.block) { chunk.block = std::make_shared<mem::MemoryBlock>(0x200000); chunk.used.reset(); }
                    if (p.memory->Map(a, end - a, chunk.block, a & 0x1FFFFF, mem::PermRW, memstate::TagOf(memstate::Normal, 0)) != mem::Result::Ok) return Done(c, result::InvalidCurrentMemory);
                    p.used_memory += end - a;
                    chunk.pages += count;
                    static const u8 zeros[0x1000] = {};
                    for (u64 page = a; page < end; page += 0x1000) { // new memory is empty
                        const size_t n2 = page >> 12 & 511;
                        if (chunk.used[n2]) p.memory->Write(page, zeros, sizeof zeros);
                        chunk.used[n2] = true;
                    }
                }
                a = end;
            }
        }
        return Done(c, result::Success);
    }
    SvcStatus MapPhysicalMemory(SvcCall& c) { return PhysicalMemory(c, true); }
    SvcStatus UnmapPhysicalMemory(SvcCall& c) { return PhysicalMemory(c, false); }

    // Limits of the application: 0 memory, 1 threads, 2 events, 3 transfer memories, 4 sessions. The counts
    // are the console's for applications (switchbrew "Resource limits"); only the memory's is enforced.
    SvcStatus ResourceValue(SvcCall& c, bool limit) {
        auto r = Get<ResourceLimit>(c, c.W(1));
        if (!r) return Done(c, result::InvalidHandle);
        const u32 which = c.W(2);
        auto p = r->process.lock();
        if (which > 4 || !p) return Done(c, result::InvalidEnumValue); // InvalidEnumValue
        static const u64 kLimits[5] = {0, 800, 900, 200, 1133};
        u64 used = p->ToldMemory();
        if (which == 1) used = static_cast<u64>(std::count_if(p->threads.begin(), p->threads.end(), [](const auto& t) { return t->state != ThreadState::Terminated; }));
        else if (which) used = p->handles.CountOf(which == 2 ? ObjectType::ReadableEvent : which == 3 ? ObjectType::TransferMemory : ObjectType::ClientSession);
        c.SetResult(result::Success);
        c.OutX(1, limit ? (which ? kLimits[which] : p->total_memory) : used);
        return SvcStatus::Done;
    }
    SvcStatus GetResourceLimitLimitValue(SvcCall& c) { return ResourceValue(c, true); }
    SvcStatus GetResourceLimitCurrentValue(SvcCall& c) { return ResourceValue(c, false); }

    SvcStatus SetThreadActivity(SvcCall& c) { // 0 runnable, 1 paused
        auto t = Get<Thread>(c, c.W(0));
        const u32 a = c.W(1);
        if (!t) return Done(c, result::InvalidHandle);
        if (a > 1) return Done(c, result::InvalidEnumValue);
        if (t.get() == &T(c)) return Done(c, result::Busy); // Busy: a thread cannot pause itself
        if (t->owner.lock().get() != &P(c)) return Done(c, result::InvalidHandle);
        if (t->paused == (a == 1) || t->state == ThreadState::Terminated) return Done(c, result::InvalidState);
        t->paused = a == 1;
        if (t->paused) k.WaitUntilOffCore(*t); // its registers can be read when this returns
        else k.Kick(*t);
        return Done(c, result::Success);
    }
    SvcStatus GetThreadContext3(SvcCall& c) { // of a paused thread
        auto t = Get<Thread>(c, c.W(1));
        if (!t || t->owner.lock().get() != &P(c)) return Done(c, result::InvalidHandle);
        if (t.get() == &T(c)) return Done(c, result::Busy);
        if (!t->paused) return Done(c, result::InvalidState);
        struct Context { u64 r[29], fp, lr, sp, pc; u32 psr, pad; u64 v[32][2]; u32 fpcr, fpsr; u64 tpidr; } x{};
        static_assert(sizeof(Context) == 0x320);
        const cpu::State& s = t->context;
        std::copy(s.x, s.x + 29, x.r);
        x.fp = s.x[29]; x.lr = s.x[30]; x.sp = s.sp; x.pc = s.pc;
        x.psr = static_cast<u32>(s.n) << 31 | static_cast<u32>(s.z) << 30 | static_cast<u32>(s.c) << 29 | static_cast<u32>(s.v) << 28;
        if (s.aarch32) { x.psr |= 0x10 | (s.thumb ? 0x20u : 0u); x.sp = x.lr = x.fp = 0; }
        std::memcpy(x.v, s.vreg, sizeof x.v);
        x.fpcr = s.fpcr; x.fpsr = s.fpsr; x.tpidr = s.tpidr_el0;
        if (P(c).memory->Write(c.X(0), &x, sizeof x) != MemFault::None) return Done(c, result::InvalidPointer);
        return Done(c, result::Success);
    }
    // The thread is done with the part that must not be switched out (Kernel::Pin): the one that waits for the core gets it.
    SvcStatus SynchronizePreemptionState(SvcCall& c) {
        const u16 none = 0;
        P(c).memory->Write(T(c).tls_address + 0x102, &none, 2);
        T(c).pinned_core = -1;
        T(c).pinned_ticks = 0;
        return SvcStatus::Done;
    }

    // Memory lent by another process (or this one): mapped with the permission it was created with.
    SvcStatus MapTransferMemory(SvcCall& c) {
        const u64 addr = c.X(1), size = c.X(2);
        const u32 perm = c.W(3);
        Process& p = P(c);
        auto tm = Get<TransferMemory>(c, c.W(0));
        if (!tm) return Done(c, result::InvalidHandle);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size != tm->size) return Done(c, result::InvalidSize);
        if (perm != tm->perm) return Done(c, result::InvalidState);
        if (!p.layout.stack.Contains(addr, size)) return Done(c, result::InvalidMemoryRegion);
        mem::RegionInfo r;
        auto owner = tm->owner.lock();
        if (owner.get() != &p) return Gap("svcMapTransferMemory of another process's memory");
        if (!RangeState(p, addr, size, r) || r.mapped) return Done(c, result::InvalidCurrentMemory);
        if (p.memory->Alias(addr, tm->address, size, mem::PermRW, memstate::TagOf(perm ? memstate::SharedTransfered : memstate::Transfered, 0)) != mem::Result::Ok) return Done(c, result::InvalidCurrentMemory);
        return Done(c, result::Success);
    }
    SvcStatus UnmapTransferMemory(SvcCall& c) {
        const u64 addr = c.X(1), size = c.X(2);
        Process& p = P(c);
        auto tm = Get<TransferMemory>(c, c.W(0));
        if (!tm) return Done(c, result::InvalidHandle);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size != tm->size) return Done(c, result::InvalidSize);
        mem::RegionInfo r;
        const u32 want = tm->perm ? memstate::SharedTransfered : memstate::Transfered;
        if (!RangeState(p, addr, size, r) || !r.mapped || memstate::StateOf(r.tag) != want) return Done(c, result::InvalidCurrentMemory);
        p.memory->Unmap(addr, size);
        return Done(c, result::Success);
    }

    SvcStatus CreateCodeMemory(SvcCall& c) { // (address, size) -> handle
        const u64 addr = c.X(1), size = c.X(2);
        Process& p = P(c);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        mem::RegionInfo r;
        if (addr + size < addr || !RangeState(p, addr, size, r) || !r.mapped || !(memstate::StateOf(r.tag) & memstate::FlagCanCodeMemory) || memstate::AttrOf(r.tag) || r.perm != mem::PermRW)
            return Done(c, result::InvalidCurrentMemory);
        auto cm = std::make_shared<CodeMemory>();
        cm->owner = std::static_pointer_cast<Process>(p.shared_from_this());
        cm->address = addr;
        cm->size = size;
        Handle h = 0;
        if (Result e = p.handles.Add(cm, &h); !e.ok()) return Done(c, e);
        p.memory->Retag(addr, size, memstate::TagOf(memstate::StateOf(r.tag), memstate::AttrLocked));
        p.memory->Protect(addr, size, mem::PermNone);
        c.SetResult(result::Success);
        c.OutW(1, h);
        return SvcStatus::Done;
    }
    // (handle, operation: 0 map to write, 1 map to execute, 2 and 3 unmap them, address, size, permission). The
    // console lets a process do this only with another's memory; as Atmosphere does for homebrew, its own is taken.
    SvcStatus ControlCodeMemory(SvcCall& c) {
        const u32 op = c.W(1), perm = c.W(4);
        const u64 addr = c.X(2), size = c.X(3);
        Process& p = P(c);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        auto cm = Get<CodeMemory>(c, c.W(0));
        if (!cm) return Done(c, result::InvalidHandle);
        if (op > 3) return Done(c, result::InvalidEnumValue);
        if (cm->owner.lock().get() != &p) return Gap("svcControlCodeMemory of another process's memory");
        const u32 side = op & 1, state = side ? memstate::GeneratedCode : memstate::CodeOut;
        mem::RegionInfo r;
        if (size != cm->size) return Done(c, result::InvalidSize);
        if (op < 2) {
            if (side ? perm != mem::PermR && perm != mem::PermRX : perm != mem::PermRW) return Done(c, result::InvalidNewMemoryPermission);
            if (cm->mapped[side]) return Done(c, result::InvalidState);
            if (addr + size < addr || !RangeState(p, addr, size, r) || r.mapped) return Done(c, result::InvalidCurrentMemory);
            if (p.memory->Alias(addr, cm->address, size, static_cast<u8>(perm), memstate::TagOf(state, 0)) != mem::Result::Ok) return Done(c, result::InvalidCurrentMemory);
        } else {
            if (perm) return Done(c, result::InvalidNewMemoryPermission);
            if (addr + size < addr || !RangeState(p, addr, size, r) || !r.mapped || memstate::StateOf(r.tag) != state) return Done(c, result::InvalidCurrentMemory);
            p.memory->Unmap(addr, size);
        }
        cm->mapped[side] = op < 2;
        return Done(c, result::Success);
    }

    SvcStatus QueryMemory(SvcCall& c) {
        const u64 out = c.X(0), addr = c.X(2);
        Process& p = P(c);
        memstate::MemoryInfo mi{};
        const u64 limit = p.memory->limit();
        if (addr >= limit) {
            // NEXUS choice (undocumented): everything above the address space is one Inaccessible region.
            mi.base_address = limit;
            mi.size = 0 - limit;
            mi.type = memstate::Inaccessible & 0xFF;
        } else {
            const mem::RegionInfo r = p.memory->QueryRegion(addr);
            mi.base_address = r.base;
            mi.size = r.size;
            if (r.mapped) {
                mi.type = memstate::StateOf(r.tag) & 0xFF;
                mi.attribute = memstate::AttrOf(r.tag);
                mi.permission = r.perm;
            }
        }
        if (p.memory->Write(out, &mi, sizeof mi) != MemFault::None) return Done(c, result::InvalidPointer);
        c.SetResult(result::Success);
        c.OutW(1, 0); // PageInfo
        return SvcStatus::Done;
    }
    SvcStatus SetMemoryPermission(SvcCall& c) {
        const u64 addr = c.X(0), size = c.X(1);
        const u32 perm = c.W(2);
        Process& p = P(c);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        if (perm != 0 && perm != mem::PermR && perm != mem::PermRW) return Done(c, result::InvalidNewMemoryPermission);
        mem::RegionInfo ri;
        if (!RangeState(p, addr, size, ri) || !ri.mapped || !(memstate::StateOf(ri.tag) & memstate::FlagCanReprotect) || memstate::AttrOf(ri.tag))
            return Done(c, result::InvalidCurrentMemory);
        p.memory->Protect(addr, size, static_cast<u8>(perm));
        return Done(c, result::Success);
    }
    // svcMapMemory: maps the source pages again in the stack region (state Stack, RW) and locks the
    // source (attribute Locked, no access) until svcUnmapMemory. The source permission change is a
    // NEXUS choice from public descriptions of the kernel; switchbrew documents the Locked attribute.
    SvcStatus MapMemory(SvcCall& c) {
        const u64 dst = c.X(0), src = c.X(1), size = c.X(2);
        Process& p = P(c);
        if ((dst | src) & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        if (!p.layout.stack.Contains(dst, size)) return Done(c, result::InvalidMemoryRegion);
        mem::RegionInfo d, s;
        if (!RangeState(p, dst, size, d) || d.mapped) return Done(c, result::InvalidCurrentMemory);
        if (!RangeState(p, src, size, s) || !s.mapped || !(memstate::StateOf(s.tag) & memstate::FlagCanAlias) ||
            memstate::AttrOf(s.tag) || s.perm != mem::PermRW)
            return Done(c, result::InvalidCurrentMemory);
        if (p.memory->Alias(dst, src, size, mem::PermRW, memstate::TagOf(memstate::Stack, 0)) != mem::Result::Ok)
            return Done(c, result::InvalidCurrentMemory);
        p.memory->Retag(src, size, memstate::TagOf(memstate::StateOf(s.tag), memstate::AttrLocked));
        p.memory->Protect(src, size, mem::PermNone);
        return Done(c, result::Success);
    }
    SvcStatus UnmapMemory(SvcCall& c) {
        const u64 dst = c.X(0), src = c.X(1), size = c.X(2);
        Process& p = P(c);
        if ((dst | src) & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask)) return Done(c, result::InvalidSize);
        if (!p.layout.stack.Contains(dst, size)) return Done(c, result::InvalidMemoryRegion);
        mem::RegionInfo d, s;
        if (!RangeState(p, dst, size, d) || !d.mapped || memstate::StateOf(d.tag) != memstate::Stack ||
            !RangeState(p, src, size, s) || !s.mapped || memstate::AttrOf(s.tag) != memstate::AttrLocked)
            return Done(c, result::InvalidCurrentMemory);
        p.memory->Unmap(dst, size);
        p.memory->Retag(src, size, memstate::TagOf(memstate::StateOf(s.tag), 0));
        p.memory->Protect(src, size, mem::PermRW);
        return Done(c, result::Success);
    }

    // svcMapSharedMemory(handle, addr, size, perm): maps a shared memory object (made by a host
    // service) anywhere in the address space outside the heap and alias regions, with at most the
    // permission the object allows (R or RW). switchbrew SVC page: InvalidHandle, InvalidAddress,
    // InvalidSize (zero, unaligned, or not the object's size), InvalidNewMemoryPermission,
    // InvalidMemoryRegion, InvalidCurrentMemory.
    SvcStatus MapSharedMemory(SvcCall& c) {
        const u64 addr = c.X(1), size = c.X(2);
        const u32 perm = c.W(3);
        Process& p = P(c);
        auto shm = Get<SharedMemory>(c, c.W(0));
        if (!shm) return Done(c, result::InvalidHandle);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask) || size != shm->block->size()) return Done(c, result::InvalidSize);
        if ((perm != mem::PermR && perm != mem::PermRW) || (perm & ~shm->user_perm)) return Done(c, result::InvalidNewMemoryPermission);
        const u64 limit = u64{1} << p.layout.address_bits;
        if (addr + size < addr || addr + size > limit || p.layout.heap.Contains(addr, 1) || p.layout.alias.Contains(addr, 1) ||
            (addr < p.layout.heap.base && addr + size > p.layout.heap.base) || (addr < p.layout.alias.base && addr + size > p.layout.alias.base))
            return Done(c, result::InvalidMemoryRegion);
        mem::RegionInfo r;
        if (!RangeState(p, addr, size, r) || r.mapped) return Done(c, result::InvalidCurrentMemory);
        if (p.memory->Map(addr, size, shm->block, 0, static_cast<u8>(perm), memstate::TagOf(memstate::Shared, 0)) != mem::Result::Ok)
            return Done(c, result::InvalidCurrentMemory);
        return Done(c, result::Success);
    }
    SvcStatus UnmapSharedMemory(SvcCall& c) {
        const u64 addr = c.X(1), size = c.X(2);
        Process& p = P(c);
        auto shm = Get<SharedMemory>(c, c.W(0));
        if (!shm) return Done(c, result::InvalidHandle);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask) || size != shm->block->size()) return Done(c, result::InvalidSize);
        mem::RegionInfo r;
        if (!RangeState(p, addr, size, r) || !r.mapped || memstate::StateOf(r.tag) != memstate::Shared) return Done(c, result::InvalidCurrentMemory);
        p.memory->Unmap(addr, size);
        return Done(c, result::Success);
    }

    // svcCreateTransferMemory(addr, size, perm) -> handle. switchbrew SVC page: the source is
    // reprotected with `perm` (no execute) and gets attribute bit 0 (Locked) until every handle to the
    // object is closed. The checks on the source (a state that allows transfer, no attribute, RW) and
    // the result codes chosen for them are NEXUS choices following svcMapMemory's.
    SvcStatus CreateTransferMemory(SvcCall& c) {
        const u64 addr = c.X(1), size = c.X(2);
        const u32 perm = c.W(3);
        Process& p = P(c);
        if (addr & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask) || addr + size < addr) return Done(c, result::InvalidSize);
        if (perm != mem::PermNone && perm != mem::PermR && perm != mem::PermRW) return Done(c, result::InvalidNewMemoryPermission);
        mem::RegionInfo r;
        if (!RangeState(p, addr, size, r) || !r.mapped || !(memstate::StateOf(r.tag) & memstate::FlagCanTransfer) ||
            memstate::AttrOf(r.tag) || r.perm != mem::PermRW)
            return Done(c, result::InvalidCurrentMemory);
        auto tm = std::make_shared<TransferMemory>();
        tm->owner = std::static_pointer_cast<Process>(p.shared_from_this());
        tm->address = addr;
        tm->size = size;
        tm->perm = static_cast<u8>(perm);
        tm->state = memstate::StateOf(r.tag);
        Handle h = 0;
        if (Result e = p.handles.Add(tm, &h); !e.ok()) return Done(c, e);
        p.memory->Retag(addr, size, memstate::TagOf(tm->state, memstate::AttrLocked));
        p.memory->Protect(addr, size, tm->perm);
        c.SetResult(result::Success);
        c.OutW(1, h);
        return SvcStatus::Done;
    }

    // ---------------- information, debug, process ----------------
    SvcStatus GetSystemTick(SvcCall& c) {
        c.OutX(0, P(c).GuestTicks(k.Ticks()));
        return SvcStatus::Done;
    }
    SvcStatus OutputDebugString(SvcCall& c) {
        const u64 ptr = c.X(0), size = c.X(1);
        Process& p = P(c);
        if (size > 0x10000) return Gap("svcOutputDebugString of " + std::to_string(size) + " bytes");
        std::string s(size, '\0');
        if (size && p.memory->Read(ptr, s.data(), size) != MemFault::None) return Done(c, result::InvalidPointer);
        if (k.on_debug_output) k.on_debug_output(p, s);
        return Done(c, result::Success);
    }
    SvcStatus ReturnFromException(SvcCall& c) {
        Process& p = P(c);
        const auto t = p.exception_thread.lock();
        const auto end = [&](std::string why) { k.svc_gap_ = std::move(why); return SvcStatus::Break; };
        if (!t || t.get() != c.thread()) return end("svcReturnFromException outside an exception handler");
        p.exception_thread.reset();
        if (static_cast<u32>(c.X(0))) return end(p.exception); // the program does not handle it
        cpu::State& s = t->context;
        const auto flags = [&s](u32 v) { s.n = v >> 31 & 1; s.z = v >> 30 & 1; s.c = v >> 29 & 1; s.v = v >> 28 & 1; };
        if (!s.aarch32) {
            u64 r[13]; // X0..X8, LR, SP, PC, PSTATE
            if (p.memory->Read(p.exception_context + 0x1C0 - 0x78, r, sizeof r) != MemFault::None) return end(p.exception);
            std::copy_n(r, 9, s.x);
            s.x[30] = r[9]; s.sp = r[10]; s.pc = r[11];
            flags(static_cast<u32>(r[12]));
        } else {
            u32 r[13]; // R0..R7, SP, LR, PC, flags, CPSR
            if (p.memory->Read(p.exception_context + 0x1C0 - 0x48, r, sizeof r) != MemFault::None) return end(p.exception);
            std::copy_n(r, 8, s.x);
            s.x[13] = r[8]; s.x[14] = r[9]; s.pc = r[10];
            const u32 v = r[12];
            flags(v);
            s.thumb = v >> 5 & 1; s.q = v >> 27 & 1; s.ge = v >> 16 & 15; s.itstate = static_cast<u8>((v >> 25 & 3) | (v >> 10 & 0x3F) << 2);
        }
        k.Trace("kernel: the program's exception handler has returned");
        return SvcStatus::Done;
    }
    SvcStatus Break(SvcCall& c) {
        const u64 reason = c.X(0);
        if (reason & 0x80000000) { // notification only (switchbrew): the call returns 0
            k.Trace("kernel: svcBreak notification " + Hex(reason));
            return Done(c, result::Success);
        }
        k.svc_gap_ = "svcBreak (reason " + Hex(reason) + ", " + Hex(c.X(1)) + ", " + Hex(c.X(2)) + ")";
        u32 why = 0; // a program that gives up on a result passes it here
        if (c.X(2) == 4 && P(c).memory->Read(c.X(1), &why, 4) == MemFault::None) k.svc_gap_ += ", result " + Hex(why) + " (" + std::to_string(2000 + (why & 0x1FF)) + "-" + std::to_string(10000 + (why >> 9 & 0x1FFF)).substr(1) + ")";
        k.svc_gap_ += Kernel::CallersOf(c.regs(), *P(c).memory);
        for (const std::string& t : k.DescribeThreads()) k.Trace("at the end: " + t);
        k.DescribeBreak(c.regs(), *P(c).memory, c.thread());
        return SvcStatus::Break;
    }
    SvcStatus GetInfo(SvcCall& c) {
        const u32 type = c.W(1);
        const Handle h = c.W(2);
        const u64 sub = c.X(3);
        Process& self = P(c);
        auto out = [&](u64 v) { c.SetResult(result::Success); c.OutX(1, v); return SvcStatus::Done; };
        if (type == 11) { // RandomEntropy: handle must be 0, sub-type 0..3
            if (h != 0) return Done(c, result::InvalidHandle);
            if (sub > 3) return Done(c, result::InvalidCombination);
            return out(k.NextRandom());
        }
        if (type == 8) { // DebuggerAttached, of the caller: handle 0
            if (h != 0) return Done(c, result::InvalidHandle);
            return sub ? Done(c, result::InvalidCombination) : out(0);
        }
        auto ticks = [](u64 c2) { return c2 / 425 * 8 + (c2 % 425) * 8 / 425; }; // 1020 MHz cycles to 19.2 MHz ticks
        if (type == 10) { // IdleTickCount: handle 0, a core or -1 for this one
            if (h != 0) return Done(c, result::InvalidHandle);
            const u64 core = sub == ~u64{0} ? k.running_core_ : sub;
            if (core >= self.Cores()) return Done(c, result::InvalidCombination);
            const u64 busy = std::min(ticks(k.busy_cycles_[core]), k.Ticks());
            return out(self.GuestTicks(k.Ticks() - busy));
        }
        if (type == 19 || type > 38) return Done(c, result::InvalidEnumValue); // InitialProcessIdRange went with 5.0.0; what a program tries to know the kernel by
        if (type == 25) { // ThreadTickCount: a core, or -1 for the whole
            auto t = Get<Thread>(c, h);
            if (!t) return Done(c, result::InvalidHandle);
            return out(self.GuestTicks(ticks(t->cpu_cycles)));
        }
        if (type == 26) return h != 0 ? Done(c, result::InvalidHandle) : sub == 0x36 ? out(1) : Done(c, result::InvalidCombination); // IsSvcPermitted
        if (type == 9) { // ResourceLimit: a handle to the process's limits
            if (h != 0) return Done(c, result::InvalidHandle);
            if (sub != 0) return Done(c, result::InvalidCombination);
            auto r = std::make_shared<ResourceLimit>();
            r->process = std::static_pointer_cast<Process>(self.shared_from_this());
            Handle nh = 0;
            if (Result e = self.handles.Add(r, &nh); !e.ok()) return Done(c, e);
            return out(nh);
        }
        std::shared_ptr<Process> p = Get<Process>(c, h);
        if (!p) return Done(c, result::InvalidHandle);
        if (sub != 0) return Done(c, result::InvalidCombination);
        const Layout& l = p->layout;
        switch (type) {
        case 0: return out(p->caps.core_mask);
        case 1: {
            u64 m = 0;
            for (i32 i = p->caps.highest_priority; i <= p->caps.lowest_priority; ++i) m |= u64{1} << i;
            return out(m);
        }
        case 2: return out(l.alias.base);
        case 3: return out(l.alias.size);
        case 4: return out(l.heap.base);
        case 5: return out(l.heap.size);
        case 6: return out(p->total_memory);
        case 7: return out(p->ToldMemory());
        case 21: return out(p->total_memory - std::min(p->total_memory, p->system_resource)); // the same without the system resource
        case 22: return out(std::min(p->used_memory, p->total_memory - std::min(p->total_memory, p->system_resource)));
        case 12: return out(l.AslrBase());               // ASLR region: from there to the end
        case 13: return out(p->memory->limit() - l.AslrBase());
        case 14: return out(l.stack.base);
        case 15: return out(l.stack.size);
        case 16: return out(p->system_resource);
        case 17: return out(p->SystemResourceUsed());
        case 18: return out(p->program_id);
        case 20: // UserExceptionContextAddress
            if (!p->exception_context)
                if (Result e = k.AllocateTls(*p, p->exception_context); !e.ok()) return Done(c, e);
            return out(p->exception_context);
        case 23: return out(1); // IsApplication
        case 24: return out(800 - std::min<u64>(800, p->threads.size())); // FreeThreadCount
        case 28: return out(0); // AliasRegionExtraSize
        // The Switch 2's. What they are is known from how its SDK uses them (docs/stage2/SWITCH2.md): the region its
        // memory manager reserves addresses in (here the upper half of the alias region), memory lent by another part of
        // the system (none: size, used), and the granule of that manager.
        case 29: case 30: case 31: case 32: case 33:
            if (!p->switch2) return Done(c, result::InvalidEnumValue);
            return out(type == 29 ? l.alias.base + l.alias.size / 2 : type == 30 ? l.alias.size / 2 : type == 33 ? mem::kPageSize : 0);
        case 36: return out(u64{1} << p->layout.address_bits); // AddressSpaceSize
        case 37: case 38: return out(0); // the region of shadow stacks, which this processor does not have
        default: (void)self; return Gap("svcGetInfo type " + std::to_string(type));
        }
    }
    SvcStatus ConnectToNamedPort(SvcCall& c) {
        Process& p = P(c);
        char name[13] = {};
        for (int i = 0; i < 12; ++i) {
            if (p.memory->Read(c.X(1) + static_cast<u64>(i), &name[i], 1) != MemFault::None) return Done(c, result::InvalidPointer);
            if (!name[i]) break;
        }
        if (name[11] && name[12] == 0 && std::strlen(name) > 11) return Done(c, result::OutOfRange);
        auto it = k.named_ports_.find(name);
        if (it == k.named_ports_.end()) {
            k.Trace(std::string("kernel: named port '") + name + "' does not exist in NEXUS");
            return Done(c, result::NotFound);
        }
        const Handle h = k.AddSessionHandle(p, it->second());
        if (!h) return Done(c, result::OutOfHandles);
        k.Trace(std::string("kernel: connected to named port '") + name + "'");
        c.SetResult(result::Success);
        c.OutW(1, h);
        return SvcStatus::Done;
    }
    SvcStatus SendSyncWithUserBuffer(SvcCall& c) { // (buffer, size, session)
        const u64 at = c.X(0), size = c.X(1);
        if (at & mem::kPageMask) return Done(c, result::InvalidAddress);
        if (size == 0 || (size & mem::kPageMask) || size > (1u << 20)) return Done(c, result::InvalidSize);
        std::string gap;
        if (SendSyncRequest(k, P(c), T(c), c.W(2), gap, at, size) == HandlerStatus::NotImplemented) return Gap(gap);
        if (P(c).exit_requested) return SvcStatus::ExitProcess;
        return SvcStatus::Done;
    }
    SvcStatus SendSync(SvcCall& c) {
        std::string gap;
        if (SendSyncRequest(k, P(c), T(c), c.W(0), gap) == HandlerStatus::NotImplemented) return Gap(gap);
        if (P(c).exit_requested) return SvcStatus::ExitProcess;
        return SvcStatus::Done; // W0 written by SendSyncRequest
    }
};

void Kernel::ReleaseMutex(Process& p, u64 addr) {
    auto ws = Waiters(p, WaitKind::Mutex, addr);
    if (ws.empty()) {
        p.memory->WriteValue<u32>(addr, 0);
        return;
    }
    Thread& next = *ws.front();
    p.memory->WriteValue<u32>(addr, next.wait.tag | (ws.size() > 1 ? kMutexHasWaiters : 0));
    Wake(next, result::Success);
}

std::vector<std::shared_ptr<Thread>> Kernel::Waiters(Process& p, WaitKind kind, u64 address) {
    std::vector<std::shared_ptr<Thread>> v;
    for (auto& t : p.threads)
        if (t->state == ThreadState::Waiting && t->wait.kind == kind && t->wait.address == address) v.push_back(t);
    std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        return a->priority != b->priority ? a->priority < b->priority : a->enqueue_seq < b->enqueue_seq;
    });
    return v;
}

void RegisterSvcs(Kernel& k, SvcTable& t) {
    auto impl = std::make_shared<SvcImpl>(SvcImpl{k});
    auto reg = [&](u32 id, SvcStatus (SvcImpl::*fn)(SvcCall&)) {
        t.Register(id, [impl, fn](SvcCall& c) { return ((*impl).*fn)(c); });
    };
    reg(0x01, &SvcImpl::SetHeapSize);
    reg(0x02, &SvcImpl::SetMemoryPermission);
    reg(0x03, &SvcImpl::SetMemoryAttribute);
    reg(0x04, &SvcImpl::MapMemory);
    reg(0x80, &SvcImpl::SetGpuMemoryAttribute);
    reg(0x05, &SvcImpl::UnmapMemory);
    reg(0x06, &SvcImpl::QueryMemory);
    // caches: every core and the graphics card see memory as it is, so there is nothing to write back
    const auto flushed = [](SvcCall& c) { c.SetResult(result::Success); return SvcStatus::Done; };
    t.Register(0x2A, flushed);
    t.Register(0x2B, flushed);
    t.Register(0x07, [](SvcCall&) { return SvcStatus::ExitProcess; });
    reg(0x08, &SvcImpl::CreateThread);
    reg(0x09, &SvcImpl::StartThread);
    t.Register(0x0A, [](SvcCall&) { return SvcStatus::ExitThread; });
    reg(0x0B, &SvcImpl::SleepThread);
    reg(0x0C, &SvcImpl::GetThreadPriority);
    reg(0x0D, &SvcImpl::SetThreadPriority);
    reg(0x0E, &SvcImpl::GetThreadCoreMask);
    reg(0x0F, &SvcImpl::SetThreadCoreMask);
    reg(0x10, &SvcImpl::GetCurrentProcessorNumber);
    reg(0x11, &SvcImpl::SignalEvent);
    reg(0x12, &SvcImpl::ClearEvent);
    reg(0x13, &SvcImpl::MapSharedMemory);
    reg(0x14, &SvcImpl::UnmapSharedMemory);
    reg(0x15, &SvcImpl::CreateTransferMemory);
    reg(0x16, &SvcImpl::CloseHandle);
    reg(0x17, &SvcImpl::ResetSignal);
    reg(0x18, &SvcImpl::WaitSynchronization);
    reg(0x19, &SvcImpl::CancelSynchronization);
    reg(0x1A, &SvcImpl::ArbitrateLock);
    reg(0x1B, &SvcImpl::ArbitrateUnlock);
    reg(0x1C, &SvcImpl::WaitProcessWideKeyAtomic);
    reg(0x1D, &SvcImpl::SignalProcessWideKey);
    reg(0x1E, &SvcImpl::GetSystemTick);
    reg(0x1F, &SvcImpl::ConnectToNamedPort);
    reg(0x21, &SvcImpl::SendSync);
    reg(0x22, &SvcImpl::SendSyncWithUserBuffer);
    reg(0x24, &SvcImpl::GetProcessId);
    reg(0x25, &SvcImpl::GetThreadId);
    reg(0x26, &SvcImpl::Break);
    reg(0x28, &SvcImpl::ReturnFromException);
    reg(0x27, &SvcImpl::OutputDebugString);
    reg(0x29, &SvcImpl::GetInfo);
    reg(0x2C, &SvcImpl::MapPhysicalMemory);
    reg(0x2D, &SvcImpl::UnmapPhysicalMemory);
    reg(0x30, &SvcImpl::GetResourceLimitLimitValue);
    reg(0x31, &SvcImpl::GetResourceLimitCurrentValue);
    reg(0x32, &SvcImpl::SetThreadActivity);
    reg(0x33, &SvcImpl::GetThreadContext3);
    reg(0x36, &SvcImpl::SynchronizePreemptionState);
    reg(0x4B, &SvcImpl::CreateCodeMemory);
    reg(0x4C, &SvcImpl::ControlCodeMemory);
    reg(0x51, &SvcImpl::MapTransferMemory);
    reg(0x52, &SvcImpl::UnmapTransferMemory);
    reg(0x34, &SvcImpl::WaitForAddress);
    reg(0x35, &SvcImpl::SignalToAddress);
    reg(0x45, &SvcImpl::CreateEvent);
}

CodeMemory::~CodeMemory() {
    auto p = owner.lock();
    if (!p || !p->memory) return;
    p->memory->Retag(address, size, memstate::TagOf(memstate::Normal, 0));
    p->memory->Protect(address, size, mem::PermRW);
}

TransferMemory::~TransferMemory() {
    auto p = owner.lock();
    if (!p || !p->memory) return;
    p->memory->Retag(address, size, memstate::TagOf(state, 0));
    p->memory->Protect(address, size, mem::PermRW);
}

} // namespace nexus::kernel
