// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): the Horizon kernel environment that runs guest processes on the NEXUS CPU.
// Original NEXUS code; design in docs/stage2/KERNEL.md.
//
// Execution model (phase 1, deterministic): one host thread drives four emulated cores. Each round,
// every core runs its highest-priority runnable thread for at most one slice on that process's
// interpreter (RunSlice); SVCs, faults and slice ends come back as GuestEvents. Virtual time advances
// with executed instructions at the A57's nominal clock (1020 MHz) and is read by the guest as
// CNTVCT_EL0 (19.2 MHz). Equal-priority threads on a core are time-sliced round-robin; a higher
// priority thread always runs first. The same inputs always give the same execution.
#pragma once
#include "cpu/a32_interp.h"
#include "jit/jit.h"
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "cpu/a64_interp.h"
#include "kernel/cpu_bridge.h"
#include "kernel/event.h"
#include "kernel/ipc.h"
#include "kernel/process.h"
#include "kernel/svc.h"

namespace nexus::kernel {

class ReadableEvent;

constexpr u32 kCoreCount = 4;
constexpr u32 kMutexHasWaiters = 0x40000000; // waiter flag in a user-space mutex word

struct KernelOptions {
    u64 slice_instructions = 20000;
    u64 random_seed = 0x4E455855535345ull; // svcGetInfo RandomEntropy and csrng draw from this (deterministic runs)
    bool use_jit = false; // threads (AArch64 and AArch32) run on the NEXUS recompiler (one per process) instead of the interpreters
};

struct RunResult {
    enum Kind { AllExited, Stopped, Deadlock, InstructionLimit } kind = AllExited;
    std::string message;   // why the run stopped (gap, fault, break, deadlock)
    u64 instructions = 0;  // guest instructions executed in this Run
};

class Kernel {
public:
    explicit Kernel(KernelOptions opt = {});
    ~Kernel();

    // ---- setup (loader side) ----
    std::shared_ptr<Process> CreateProcess(std::string name, const Layout& layout, const Capabilities& caps,
                                           u64 program_id, u64 total_memory);
    Result CreateThread(Process& p, u64 entry, u64 arg, u64 stack_top, i32 priority, i32 core,
                        std::shared_ptr<Thread>* out, Handle* out_handle);
    void StartThread(Thread& t);
    // Maps a new zeroed region with a Horizon memory state (and its permission).
    // A zeroed 0x200-byte slot of thread-local storage.
    Result AllocateTls(Process& p, u64& out);
    Result MapNew(Process& p, u64 addr, u64 size, u32 state, u8 perm);

    // Services reachable through svcConnectToNamedPort and through sm:'s GetServiceHandle.
    void RegisterNamedPort(const std::string& name, ServiceFactory f);
    void RegisterService(const std::string& name, ServiceFactory f);
    ServiceFactory FindService(const std::string& name) const;
    ServiceFactory FindNamedPort(const std::string& name) const;

    // ---- execution ----
    RunResult Run(u64 max_instructions);

    // ---- observation ----
    std::function<void(const Process&, std::string_view)> on_debug_output; // svcOutputDebugString
    std::function<void(std::string_view)> on_trace;                         // which subsystem handled what
    u64 Ticks() const;
    // How often each SVC was dispatched (diagnostics; shows which kernel paths a run exercised).
    const std::array<u64, SvcTable::kCount>& svc_counts() const { return svc_counts_; }
    u64 NextRandom();

    // ---- used by services (ipc.cpp) ----
    Handle AddSessionHandle(Process& p, std::shared_ptr<ServiceObject> s);
    // Signals an event from the host side and wakes its waiters.
    void SignalEvent(ReadableEvent& e);
    // Calls fn every period_ticks of emulated time (19.2 MHz ticks), from the scheduler, between
    // guest slices. Timers alone never count as progress: when every thread waits without a
    // timeout for 10 emulated seconds while only timers run, Run reports a deadlock.
    void AddHostTimer(u64 period_ticks, std::function<void()> fn);
    // Advances emulated time by `ticks` with no guest code running and fires the host timers due
    // (for hosts and tests that drive the kernel without Run).
    void AdvanceTime(u64 ticks);
    // While this is not 0 a service waits for the host's user (a dialog), so threads that all wait are
    // not a deadlock.
    std::atomic<int> host_input{0};
    // The same while a host thread (the GPU's) works on something that may end a guest's wait.
    std::atomic<int> host_work{0};
    // From other host threads: runs `fn` on this kernel's thread before the next guest slice, and ends the
    // wait of an idle kernel (`idler`).
    void Post(std::function<void()> fn);
    // Waits up to `time` for something posted; true if there is.
    bool WaitForPost(std::chrono::microseconds time);
    // The emulated time as other host threads may read it (up to date between slices).
    u64 SharedTicks() const { return shared_ticks_.load(std::memory_order_relaxed); }
    // Called first when the kernel goes away, to stop host threads that use it.
    void AtShutdown(std::function<void()> fn) { at_shutdown_.push_back(std::move(fn)); }
    // With a host thread that posts: called instead of jumping to `until` (19.2 MHz ticks) when no guest
    // thread can run. It waits until the wall clock is there or something was posted, and returns the emulated time
    // it is then (at most `until`).
    std::function<u64(u64 until)> idler;
    void Trace(std::string_view s) { if (on_trace) on_trace(s); }
    // Called by Run after each scheduling round with the emulated time (19.2 MHz ticks): hosts
    // that run in real time sleep here while emulated time is ahead of the wall clock. Returning
    // false ends this Run (RunResult::InstructionLimit), so a host can stop or pause a session.
    std::function<bool(u64 ticks)> pacer;

private:
    friend struct SvcImpl;
    struct CoreRunner;

    // scheduling
    void Requeue(Thread& t) { t.enqueue_seq = ++seq_; }  // to the back of its priority level
    std::shared_ptr<Thread> Pick(u32 core);
    void Block(Thread& t, WaitKind kind, i64 timeout_ns);
    void Wake(Thread& t, Result r, int index = -1, bool write_result = true);
    void Notify(SyncObject& o);
    void WakeExpired();
    u64 NextDeadline() const;
    void ExitThread(Thread& t);
    void StopProcess(Process& p, const std::string& why);
    void FinishProcess(Process& p);
    cpu::Interpreter& InterpreterFor(Process& p, u32 core);
    cpu::A32Interpreter& Interpreter32For(Process& p, u32 core);
    void HandleExit(const std::shared_ptr<Thread>& t, Process& p, const GuestExit& e, u32 core);
    u64 DeadlineAfterNs(i64 ns) const;

    // arbitration helpers (svc_sync.cpp)
    void ReleaseMutex(Process& p, u64 addr);
    std::vector<std::shared_ptr<Thread>> Waiters(Process& p, WaitKind kind, u64 address);

    KernelOptions opt_;
    SvcTable svcs_;
    std::vector<std::shared_ptr<Process>> processes_;
    std::map<std::string, ServiceFactory> named_ports_, services_;
    std::map<const Process*, std::array<std::unique_ptr<cpu::Interpreter>, kCoreCount>> cores_;
    std::map<const Process*, std::array<std::unique_ptr<cpu::A32Interpreter>, kCoreCount>> cores32_;
    struct JitSlot; // a process's recompiler and its memory observer (kernel.cpp)
    std::map<const Process*, std::unique_ptr<JitSlot>> jits_;
    jit::Jit& JitFor(Process& p);
    struct HostTimer { u64 next, period; std::function<void()> fn; };
    std::vector<HostTimer> timers_;
    void FireTimers(u64 now);
    u64 NextThreadDeadline() const;
    u64 idle_since_ = ~0ull; // when every thread started waiting without a timeout while timers ran
    std::array<u64, kCoreCount> busy_cycles_{}; // executed on each core (GetInfo IdleTickCount)
    u64 cycles_ = 0;          // virtual CPU cycles (1020 MHz)
    std::mutex post_lock_;
    std::condition_variable posted_;
    std::vector<std::function<void()>> posts_;
    std::atomic<bool> any_posts_{false};
    void RunPosts();
    std::atomic<u64> shared_ticks_{0};
    std::vector<std::function<void()>> at_shutdown_;
    u64 slice_start_ = 0;     // interpreter instruction count at the start of the current slice
    std::function<u64()> running_; // instruction count of the interpreter running a slice
    u32 running_core_ = 0;
    u64 seq_ = 0, next_pid_ = 0x51, next_tid_ = 0x100;
    u64 rng_;
    std::array<u64, SvcTable::kCount> svc_counts_{};
    std::string stop_message_;   // why the run stops (set with StopProcess)
    std::string svc_gap_;        // set by an SVC handler that returns NotImplemented
    bool stopped_ = false;
};

} // namespace nexus::kernel
