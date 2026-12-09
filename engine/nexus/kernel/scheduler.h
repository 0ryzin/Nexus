// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): scheduling and waiting (interface). Original NEXUS code.
//
// The scheduler decides which guest thread each emulated core runs, and owns every wait: sync
// objects, timeouts, address arbitration and IPC replies all block and wake threads through it, under
// one lock, so a wake can never be lost between "check" and "sleep".
//
// Time is the guest's virtual counter (CNTVCT_EL0, 19.2 MHz on the Switch) from a Clock, never the
// host clock directly, so a run can be made deterministic for tests and replays.
//
// Status: interface only. The first implementation is planned as a deterministic single-host-thread
// scheduler that round-robins the four emulated cores in fixed instruction slices (see
// docs/stage2/KERNEL.md); a host-thread-per-core scheduler comes later behind the same interface.
#pragma once
#include <memory>
#include <span>

#include "kernel/result.h"
#include "kernel/thread.h"

namespace nexus::kernel {

class Clock {
public:
    virtual ~Clock() = default;
    virtual u64 Ticks() const = 0;            // CNTVCT_EL0
    static constexpr u64 kFrequency = 19'200'000;
};

enum class YieldKind : u8 {
    // svcSleepThread with 0, -1, -2: the documented yield variants (without / with core migration,
    // to any thread). Exact semantics to be confirmed when svcSleepThread is implemented.
    WithoutCoreMigration,
    WithCoreMigration,
    ToAnyThread,
};

class Scheduler {
public:
    virtual ~Scheduler() = default;

    virtual void AddThread(const std::shared_ptr<Thread>& t) = 0;     // svcStartThread
    virtual void RemoveThread(Thread& t) = 0;                          // exit / termination
    virtual void SetPriority(Thread& t, i32 priority) = 0;
    virtual void SetAffinity(Thread& t, i32 ideal_core, u64 mask) = 0;

    // svcWaitSynchronization. If an object is already signaled, returns Success with its index and
    // the thread keeps running. Otherwise (timeout != 0) the thread is blocked and Blocked is
    // reported through `blocked`; the scheduler writes W0/W1 when it wakes the thread (Success with
    // the index, TimedOut, Cancelled or TerminationRequested).
    virtual Result Wait(Thread& t, std::span<const std::shared_ptr<SyncObject>> objects, i64 timeout_ns,
                        i32* index, bool* blocked) = 0;
    // An object's signal state may have changed: re-check and wake its waiters.
    virtual void Notify(SyncObject& o) = 0;
    virtual void Cancel(Thread& t) = 0;                                // svcCancelSynchronization
    virtual void Sleep(Thread& t, i64 timeout_ns) = 0;                 // svcSleepThread (> 0)
    virtual void Yield(Thread& t, YieldKind kind) = 0;

    // The thread core `core` should run next (null = idle), and how many instructions it may run
    // before the scheduler wants control back (preemption, a timer expiring).
    virtual std::shared_ptr<Thread> Next(u32 core, u64* budget) = 0;
};

} // namespace nexus::kernel
