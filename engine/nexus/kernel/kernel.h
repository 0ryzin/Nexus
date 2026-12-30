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
//
// With KernelOptions::core_threads each emulated core has a host thread instead (cores.cpp; design in
// docs/stage2/THREADS.md): guest code of the four cores runs at the same time, everything in the kernel and its
// services under one lock, and emulated time is the wall clock while Run is active.
#pragma once
#include "cpu/a32_interp.h"
#include "common/host_sleep.h"
#include "jit/jit.h"
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "cpu/a64_interp.h"
#include "kernel/cpu_bridge.h"
#include "kernel/event.h"
#include "kernel/ipc.h"
#include "kernel/kernel_lock.h"
#include "kernel/process.h"
#include "kernel/svc.h"

namespace nexus::kernel {

class ReadableEvent;

constexpr u32 kCoreCount = 6; // the most a console gives a game: the Switch 2 (the Switch: 4, Process::Cores)
constexpr u32 kMutexHasWaiters = 0x40000000; // waiter flag in a user-space mutex word

struct KernelOptions {
    u64 slice_instructions = 20000;
    u64 random_seed = 0x4E455855535345ull; // svcGetInfo RandomEntropy and csrng draw from this (deterministic runs)
    bool core_threads = false; // a host thread per emulated core, in real time (not deterministic)
    // Goes on after something NEXUS does not have: each is told once (Kernel::on_notice), a service's command and a
    // system call answer with the console's "not known", a graphics or copy command is left out. Off: the program stops there.
    bool keep_going = false;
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
    // One line for each thread: what it does or waits for, and where it was called from. While no guest code runs.
    std::vector<std::string> DescribeThreads() const;
    std::string WaitText(const Thread& t) const;
    std::function<std::string()> gpu_waits; // what the graphics processor does and waits for, for the trail
    // Where the time went, for the report: the requests that took the services longest, and where in the program slices ended.
    std::vector<std::string> DescribeWork() const;
    void CountRequest(const char* service, u32 command, u64 ns) { auto& c = request_costs_[{service, command}]; ++c.first; c.second += ns; }
    static std::string CallersOf(const cpu::State& s, GuestMemory& memory);
    // A fault of thread t: the program's own handler runs (true), or there is none to run.
    bool EnterUserException(const std::shared_ptr<Thread>& t, Process& p, const GuestExit& e, const std::string& what);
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
    // `domain`: the session is a clone of one that was made a domain, and reaches the same objects.
    Handle AddSessionHandle(Process& p, std::shared_ptr<ServiceObject> s, std::shared_ptr<Domain> domain = nullptr);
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
    // `t` waits until the data is in the client's memory.
    void ReadSlowly(Process& p, Thread& t, SlowRead r);
    void HoldBack(Thread& t, i64 ns) { Block(t, WaitKind::Sleep, ns); } // a reply that is already there
    struct ReadStats { std::atomic<u64> bytes{0}, ns{0}, worst_ns{0}; }; // of those; the time is what threads waited
    const ReadStats& read_stats() const { return read_stats_; }
    // From other host threads: runs `fn` on this kernel's thread before the next guest slice, and ends the
    // wait of an idle kernel (`idler`).
    void Post(std::function<void()> fn);
    // Waits up to `time` for something posted; true if there is.
    bool WaitForPost(std::chrono::microseconds time);
    // The emulated time as other host threads may read it (up to date between slices).
    u64 SharedTicks() const { return opt_.core_threads ? WallTicks() : shared_ticks_.load(std::memory_order_relaxed); }
    bool core_threads() const { return opt_.core_threads; }
    // Called first when the kernel goes away, to stop host threads that use it.
    void AtShutdown(std::function<void()> fn) { at_shutdown_.push_back(std::move(fn)); }
    // With a host thread that posts: called instead of jumping to `until` (19.2 MHz ticks) when no guest
    // thread can run. It waits until the wall clock is there or something was posted, and returns the emulated time
    // it is then (at most `until`).
    std::function<u64(u64 until)> idler;
    // What led to the end of a program that gives up (svcBreak): the last system calls with their arguments and results, and text that its
    // registers and stack point to, such as the condition that did not hold. Told as trace lines.
    void DescribeBreak(const cpu::State& s, GuestMemory& memory, const Thread* t);
    void TraceSteps(const Thread& t, u64 most);
    static std::string NamesOf(const Process& p, const cpu::State& s, GuestMemory& memory); // of the functions it is in, from the innermost
    void Trace(std::string_view s) { if (on_trace) on_trace(s); }
    // Something that did not work as on the console, though the program goes on.
    std::function<void(std::string_view)> on_notice;
    void Notice(std::string_view s) { // (the same text once)
        if (notices_.size() >= 1000 || !notices_.emplace(s).second) return;
        Trace(s);
        if (on_notice) on_notice(s);
    }
    const std::set<std::string, std::less<>>& notices() const { return notices_; }
    bool keep_going() const { return opt_.keep_going; }
    // Runs `fn` while no core is inside the kernel (from the pacer).
    void Locked(const std::function<void()>& fn);
    // For a service that has to wait for something outside of the kernel while it answers `t`: without the kernel's lock, so that the
    // other cores go on. The thread stays where it is meanwhile. What `fn` takes, it must let go again: whoever waits for the
    // kernel's lock may hold nothing that the holder of that lock can want.
    void Outside(Thread& t, const std::function<void()>& fn);
    std::string LockUse() const; // what the kernel's lock was held for
    // With core_threads: called about every millisecond on the thread that called Run, outside of the kernel's lock (see Locked):
    // reading the controllers and the window's messages takes milliseconds now and then. Otherwise: called by Run after each scheduling round with the emulated time (19.2 MHz ticks): hosts
    // that run in real time sleep here while emulated time is ahead of the wall clock. Returning
    // false ends this Run (RunResult::InstructionLimit), so a host can stop or pause a session.
    std::function<bool(u64 ticks)> pacer;

private:
    struct SvcNote { u64 thread = 0, ticks = 0, in[4] = {}, x0 = 0, x1 = 0; u32 id = 0, times = 0; bool done = false; };
    std::array<SvcNote, 256> svc_notes_{}; // the last calls
    u32 svc_refusals_ = 0; // told so far
    std::atomic<i64> steps_budget_{3'000'000}; // instructions noted one by one (Thread::steps), over the whole run
    cpu::HaltInfo NoteSteps(Thread& t, cpu::Interpreter& cpu);
    size_t svc_noted_ = 0;
    ReadStats read_stats_;
    std::map<std::pair<std::string, u32>, std::pair<u64, u64>> request_costs_; // how often, ns
    std::unordered_map<u64, u32> places_; // of slices' ends: pc / 64
    struct Readers;
    std::shared_ptr<Readers> readers_; // host threads, once there is something to read
    friend struct SvcImpl;
    struct CoreRunner;

    // scheduling
    void Requeue(Thread& t) { t.enqueue_seq = ++seq_; t.turn_ticks = t.turn_instructions = 0; Kick(t); }  // to the back of its priority level
    std::shared_ptr<Thread> Pick(u32 core);
    void Pin(Thread& t, Process& p, u32 core, u64 ticks); // at the end of a slice of `ticks`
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
public:
    // The recompiled code of a program (jit/ahead.h): what earlier runs came to is translated before this one needs it; and what this
    // one came to, from the `from`th block on (any thread). `identity`: of the program's code and where it is.
    void TranslateAhead(Process& p, std::vector<u64> keys);
    std::vector<u64> CodeUsed(Process& p, size_t from);
    u64 CodeAheadMade(Process& p);
    static u64 CodeIdentity(const Process& p);

private:
    static jit::JitOptions OptionsFor(const Process& p);
    struct ProcessCode; // a process's recompilers and their memory observer (kernel.cpp)
    std::map<const Process*, std::unique_ptr<ProcessCode>> jits_;
    ProcessCode& CodeOf(Process& p);
    jit::Jit& JitFor(Process& p, u32 core); // without core_threads the one of core 0 runs all

    // ---- a host thread per core (cores.cpp) ----
    struct Core {
        std::shared_ptr<Thread> current;    // whose code runs (lock_)
        std::atomic<bool> reschedule{false}; // come back into the kernel after this slice
        std::atomic<bool> idle{false};
        HostSleeper sleep;
    };
    std::array<Core, kCoreCount> host_cores_;
    u32 cores_in_use_ = 4; // 6 once a program for the Switch 2 runs (Run)
    KernelLock lock_;                       // the kernel's: everything but guest code
    std::atomic<bool> halt_{false};         // this Run ends
    std::atomic<u64> next_deadline_{~0ull}; // no later than the first deadline or timer
    std::atomic<u64> ran_{0};               // guest instructions in this Run
    RunResult result_;                      // why it ends (lock_)
    std::atomic<u64> clock_base_{0};        // emulated ticks when this Run started
    std::atomic<i64> clock_start_{-1};      // the wall clock's nanoseconds then; -1: stopped
    u64 WallTicks() const;
    RunResult RunCores(u64 max_instructions);
    void CoreMain(u32 core, u64 max_instructions);
    void Poke(u32 core);                    // from any thread: the core looks at the kernel again soon
    void PokeAfter(u32 core) { host_cores_[core].reschedule = true; pokes_ |= 1u << core; } // the same, once lock_ is free (lock_)
    void Enter(u32 what = KernelLock::Other); // takes lock_
    void Leave();                           // gives it up, then wakes the cores that PokeAfter named
    u32 pokes_ = 0;                         // (lock_)
    void Kick(Thread& t);                   // `t` may run: wakes or interrupts a core for it
    void KickAll();
    void Halt(RunResult::Kind kind, std::string message); // (lock_)
    std::shared_ptr<Thread> PickForCore(u32 core);
    bool Stuck();                           // nothing can wake any thread any more (lock_; all cores idle)
    void WaitUntilOffCore(Thread& t, u64 cores = ~0ull); // off all of `cores`; gives lock_ up meanwhile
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
    std::set<std::string, std::less<>> notices_;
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
