// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): guest threads (interface). Original NEXUS code.
//
// A guest thread is its saved CPU context (cpu::State) plus scheduling and wait bookkeeping. While
// it runs, its registers live in a core's Interpreter; the core runner copies them in and out at
// slice boundaries, so the interpreter stays the single source of execution semantics (and a future
// recompiler only needs to load and store the same State).
//
// Status: interface and data layout only. Creation, scheduling and waiting are not implemented yet.
#pragma once
#include <memory>
#include <vector>

#include "cpu/a64_interp.h"
#include "kernel/object.h"

namespace nexus::kernel {

class Process;

enum class ThreadState : u8 {
    Created,    // svcCreateThread done, svcStartThread not yet
    Runnable,   // in its core's run queue, or running
    Waiting,    // blocked in a wait (sync objects, arbiter, sleep, IPC reply)
    Suspended,  // svcSetThreadActivity / debugger pause
    Terminated, // exited; signaled for waiters
};

// Per-thread data the guest can see. Each thread owns 0x200 bytes of thread-local storage in its
// process; TPIDRRO_EL0 holds its address and the first 0x100 bytes are the IPC message buffer used
// by svcSendSyncRequest (libnx's documented layout; to be confirmed against the kernel's own TLS
// allocation when the loader lands).
constexpr u64 kTlsSize = 0x200;
constexpr u64 kIpcBufferSize = 0x100;

class Thread final : public SyncObject {
public:
    static constexpr ObjectType kType = ObjectType::Thread;
    ObjectType type() const override { return kType; }
    bool IsSignaled() const override { return state == ThreadState::Terminated; }

    u64 thread_id = 0;
    std::weak_ptr<Process> owner;
    cpu::State context;      // registers while not running on a core
    u64 tls_address = 0;     // also in context.tpidrro_el0
    ThreadState state = ThreadState::Created;

    // Scheduling: Horizon priorities are 0 (highest) .. 63 (lowest); the process's capabilities limit
    // the range a thread may use. ideal_core is where it is queued; affinity limits migration.
    i32 priority = 0;        // set by svcCreateThread (validated against the process capabilities)
    i32 ideal_core = 0;
    u64 affinity_mask = 1;

    // Wait bookkeeping, owned by the scheduler.
    struct Wait {
        std::vector<std::shared_ptr<SyncObject>> objects; // what WaitSynchronization waits on
        u64 deadline_tick = 0;                            // 0 = no timeout; otherwise CNTVCT value
        bool cancel_pending = false;                      // CancelSynchronization arrived while not waiting
        u64 arbiter_address = 0;                          // ArbitrateLock / WaitForAddress / condvar key
    } wait;
};

} // namespace nexus::kernel
