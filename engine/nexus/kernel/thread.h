// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): guest threads. Original NEXUS code.
//
// A guest thread is its saved CPU context (cpu::State) plus scheduling and wait bookkeeping. While
// it runs, its registers live in a core's Interpreter; RunSlice copies them in and out at slice
// boundaries, so the interpreter stays the single source of execution semantics.
#pragma once
#include <memory>
#include <vector>

#include "cpu/a64_interp.h"
#include "kernel/object.h"
#include "kernel/result.h"

namespace nexus::kernel {

class Process;

enum class ThreadState : u8 {
    Created,    // svcCreateThread done, svcStartThread not yet
    Runnable,   // queued on its core, or running
    Waiting,    // blocked (see Wait::kind)
    Terminated, // exited; signaled for waiters
};

// Each thread owns 0x200 bytes of thread-local storage; TPIDRRO_EL0 holds its address and the first
// 0x100 bytes are the IPC message buffer used by svcSendSyncRequest (libnx's documented layout).
constexpr u64 kTlsSize = 0x200;
constexpr u64 kIpcBufferSize = 0x100;

enum class WaitKind : u8 { None, Sync, Sleep, Mutex, CondVar, Address, Data /* Kernel::ReadSlowly */ };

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

    // Horizon priorities: 0 (highest) .. 63 (lowest).
    i32 priority = 0;
    i32 ideal_core = 0;
    bool any_core = false;   // the guest named no ideal core (-1): `ideal_core` is one that NEXUS took
    u64 affinity_mask = 1;
    bool paused = false;     // svcSetThreadActivity: not scheduled until resumed
    i32 pinned_core = -1;    // in a part of the program that must not be switched out: the only one that runs there (Kernel::Pin)
    u64 pinned_ticks = 0;    // for how long
    i32 on_core = -1;        // with a host thread per core: the one whose generated code has the registers now
    u64 cpu_ticks = 0;         // of the processor, in all (with a host thread per core)
    u64 turn_instructions = 0; // the same, in the deterministic scheduler
    // The last instructions of a program that is starting: where, and what each one changed. A program that gives up right
    // after a call of the kernel is explained by them (Kernel::DescribeBreak).
    struct Step { u64 pc, value[2]; u8 reg[2], flags; }; // reg: 0-30, 31 SP, 32-63 the low half of V0-V31, 0xFF none; flags: NZCV
    static constexpr size_t kSteps = 8192;
    std::vector<Step> steps;   // a ring, `stepped` of them so far
    u64 stepped = 0;
    u32 steps_left = 0;        // to note from here on
    u64 quiet_ticks = 0;       // processor time since its last call of the kernel
    u8 quiet_told = 0;         // how often a long time without a call has been looked at
    bool tell_steps = false;   // once the steps are noted
    u64 yielding = 0;        // since when it does nothing but yield (ticks; 0: it does not)
    u64 turn_ticks = 0;      // how long it ran since it last let others go first (core_threads)
    u64 cpu_cycles = 0;      // executed so far (GetInfo ThreadTickCount)
    u64 enqueue_seq = 0;     // FIFO order within a priority level

    struct Wait {
        WaitKind kind = WaitKind::None;
        std::vector<std::shared_ptr<SyncObject>> objects; // Sync
        u64 deadline = 0;              // virtual ticks; 0 = no timeout
        bool cancel_pending = false;   // CancelSynchronization while not waiting
        u64 address = 0;               // Mutex: mutex word; CondVar: condition key; Address: word
        u64 mutex_address = 0;         // CondVar: the mutex to reacquire when signaled
        u32 tag = 0;                   // Mutex/CondVar: this thread's tag (handle) for the mutex word
    } wait;
};

} // namespace nexus::kernel
