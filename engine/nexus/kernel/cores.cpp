// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): a host thread per emulated core. Original NEXUS code; design in
// docs/stage2/THREADS.md.
//
// A core's host thread holds the kernel's lock (`lock_`) except while it runs guest code or sleeps. It picks the
// core's best thread, runs its code without the lock, slice by slice, and comes back when the code calls the
// kernel, faults, was asked to (`reschedule`), a deadline is due, or the thread has had its time and an equal one
// waits. SVCs and services are the same as in the deterministic scheduler (kernel.cpp).
#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>
#include <utility>

#include "common/named_thread.h"
#include "kernel/kernel.h"

namespace nexus::kernel {

namespace {
constexpr u64 kNoDeadline = std::numeric_limits<u64>::max();
constexpr u64 kQuantum = 192'000; // ticks (10 ms) before a thread of the same priority has its turn
constexpr u64 kStuckAfter = 10ull * 19'200'000ull; // as in Kernel::Run: every thread waits, only timers run

i64 WallNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
u64 NsToTicks(u64 ns) { return ns / 625 * 12 + ns % 625 * 12 / 625; }
u64 TicksToCycles(u64 t) { return t * 425 / 8; }
// Whether waiting a few microseconds in place is cheaper than a sleep: only when the host has processors to spare
// (four cores, the GPU's thread, the window's).
bool HostHasRoom() { static const bool room = std::thread::hardware_concurrency() >= 6; return room; }
void Pause() {
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}
} // namespace

u64 Kernel::WallTicks() const {
    const i64 start = clock_start_.load(std::memory_order_acquire);
    const u64 base = clock_base_.load(std::memory_order_relaxed);
    return start < 0 ? base : base + NsToTicks(static_cast<u64>(std::max<i64>(WallNs() - start, 0)));
}

void Kernel::Poke(u32 core) {
    Core& c = host_cores_[core];
    c.reschedule = true;
    c.sleep.Wake();
}
void Kernel::KickAll() {
    if (!opt_.core_threads) return;
    for (u32 c = 0; c < cores_in_use_; ++c) PokeAfter(c);
}
void Kernel::Enter(u32 what) { lock_.Lock(what); }
void Kernel::Locked(const std::function<void()>& fn) {
    if (!opt_.core_threads) return fn();
    Enter(KernelLock::Host);
    fn();
    Leave();
}
void Kernel::Outside(Thread& t, const std::function<void()>& fn) {
    if (!opt_.core_threads || t.on_core >= 0) return fn();
    const u32 core = running_core_;
    t.on_core = static_cast<i32>(core); // (nobody else takes it for one that waits for its turn)
    Leave();
    fn();
    Enter(0x21); // SendSyncRequest
    t.on_core = -1;
    running_core_ = core;
}
std::string Kernel::LockUse() const { return lock_.Text(&SvcName); }
void Kernel::Leave() {
    // (a core that is woken while the lock is held would only wait for the lock)
    const u32 wake = std::exchange(pokes_, 0);
    lock_.Unlock();
    for (u32 c = 0; c < cores_in_use_; ++c) if (wake >> c & 1) Poke(c);
}

// A thread became runnable, or more urgent, or its cores changed.
void Kernel::Kick(Thread& t) {
    if (!opt_.core_threads || t.state != ThreadState::Runnable || t.paused || t.on_core >= 0) return;
    const auto wants = [&](u32 c) { const auto& now = host_cores_[c].current; return !now || t.priority < now->priority; };
    const u32 ideal = static_cast<u32>(t.ideal_core) % kCoreCount;
    if (wants(ideal)) { PokeAfter(ideal); return; }
    for (u32 c = 0; c < cores_in_use_; ++c) // another core it may run on that has nothing to do
        if ((t.affinity_mask >> c & 1) && host_cores_[c].idle) { PokeAfter(c); return; }
}

// The core's own best thread; without one, a thread that waits for its turn on another core and may run here.
std::shared_ptr<Thread> Kernel::PickForCore(u32 core) {
    std::shared_ptr<Thread> best, other;
    const auto better = [](const Thread& a, const std::shared_ptr<Thread>& b) {
        return !b || a.priority < b->priority || (a.priority == b->priority && a.enqueue_seq < b->enqueue_seq);
    };
    for (auto& p : processes_) {
        if (p->state != ProcessState::Running) continue;
        for (auto& t : p->threads) {
            if (t->state != ThreadState::Runnable || t->paused || t->on_core >= 0) continue;
            if (t->pinned_core >= 0) { if (t->pinned_core == static_cast<i32>(core)) return t; continue; }
            if (t->ideal_core == static_cast<i32>(core)) { if (better(*t, best)) best = t; }
            else if ((t->affinity_mask >> core & 1) && host_cores_[static_cast<u32>(t->ideal_core) % kCoreCount].current && better(*t, other)) other = t;
        }
    }
    return best ? best : other;
}

void Kernel::Halt(RunResult::Kind kind, std::string message) {
    if (halt_) return;
    result_.kind = kind;
    result_.message = std::move(message);
    halt_ = true;
    KickAll();
}

void Kernel::WaitUntilOffCore(Thread& t, u64 cores) {
    while (t.on_core >= 0 && (cores >> t.on_core & 1)) {
        PokeAfter(static_cast<u32>(t.on_core));
        Leave();
        std::this_thread::yield();
        Enter();
    }
}

bool Kernel::Stuck() {
    for (const Core& c : host_cores_) if (c.current || !c.idle) return false;
    if (NextThreadDeadline() != kNoDeadline || host_input || host_work || any_posts_.load(std::memory_order_acquire)) { idle_since_ = kNoDeadline; return false; }
    for (auto& p : processes_) // one that was woken a moment ago, which its core has not picked up yet
        for (auto& t : p->threads)
            if (p->state == ProcessState::Running && t->state == ThreadState::Runnable && !t->paused) return false;
    if (timers_.empty()) return true;
    const u64 now = Ticks();
    if (idle_since_ == kNoDeadline) idle_since_ = now;
    return now - idle_since_ >= kStuckAfter;
}

// The program's next instructions one by one, by the interpreter, with a note of what each changed.
cpu::HaltInfo Kernel::NoteSteps(Thread& t, cpu::Interpreter& cpu) {
    if (t.steps.empty()) t.steps.resize(Thread::kSteps);
    cpu::State& s = cpu.state();
    cpu::HaltInfo h;
    u64 old[64];
    const auto registers = [&](u64* to) { std::copy(s.x, s.x + 31, to); to[31] = s.sp; for (int r = 0; r < 32; ++r) to[32 + r] = s.vreg[r][0]; };
    registers(old);
    i64 count = 0;
    while (t.steps_left && h.reason == cpu::Halt::None) {
        --t.steps_left;
        ++count;
        Thread::Step& note = t.steps[t.stepped++ % Thread::kSteps];
        note = {s.pc, {}, {0xFF, 0xFF}, 0};
        h = cpu.Step();
        u64 now[64];
        registers(now);
        for (u8 r = 0; r < 64; ++r) if (now[r] != old[r]) { const int at = note.reg[0] != 0xFF; note.reg[at] = r; note.value[at] = old[r] = now[r]; }
        note.flags = static_cast<u8>(s.n << 3 | s.z << 2 | s.c << 1 | s.v);
    }
    steps_budget_.fetch_sub(count, std::memory_order_relaxed);
    if (h.reason == cpu::Halt::None) h.reason = cpu::Halt::StepLimit;
    return h;
}

void Kernel::CoreMain(u32 index, u64 max_instructions) {
    Core& core = host_cores_[index];
    Enter();
    while (!halt_) {
        core.sleep.Reset();
        core.reschedule = false;
        core.idle = true; // (before the posts are looked at: Post pokes an idle core)
        if (any_posts_.load()) { lock_.Now(KernelLock::Posts); RunPosts(); }
        if (Ticks() >= next_deadline_) {
            lock_.Now(KernelLock::Timers);
            next_deadline_ = kNoDeadline; // (what is added meanwhile lowers it again)
            WakeExpired();
            next_deadline_ = std::min<u64>(next_deadline_, NextDeadline());
        }
        lock_.Now(KernelLock::Choosing);
        const std::shared_ptr<Thread> t = PickForCore(index);
        if (!t) {
            bool live = false;
            for (auto& p : processes_) live |= p->state == ProcessState::Running;
            if (!live) { Halt(RunResult::AllExited, ""); break; }
            if (Stuck()) {
                std::string m = "every thread is waiting with no timeout:";
                for (auto& p : processes_)
                    for (auto& w : p->threads)
                        if (w->state == ThreadState::Waiting) m += " thread " + std::to_string(w->thread_id) + " (wait kind " + std::to_string(static_cast<int>(w->wait.kind)) + ")";
                Halt(RunResult::Deadlock, m);
                break;
            }
            const u64 now = Ticks(), until = next_deadline_;
            u64 ns = until <= now ? 0 : until == kNoDeadline ? 5'000'000 : std::min<u64>((until - now) * 625 / 12 + 1, 5'000'000);
            Leave();
            for (int spins = HostHasRoom() ? 300 : 0; spins && ns && !core.reschedule; --spins) Pause();
            if (ns && !core.reschedule) core.sleep.Sleep(ns);
            Enter();
            continue;
        }
        core.idle = false;
        idle_since_ = kNoDeadline;

        const auto p = t->owner.lock();
        t->on_core = static_cast<i32>(index);
        core.current = t;
        u64 started = Ticks();
        // For the SDK's own reckoning of a thread's processor time: this, plus the clock when it asks (Lichii: k_thread.cpp, thread_cpu_time)
        if (p->switch2) {
            const u64 spent = p->GuestTicks(t->cpu_ticks) - p->GuestTicks(started);
            p->memory->Write(t->tls_address + 0x108, &spent, 8);
        }
        cpu::HaltInfo h;
        u64 n = 0;
        bool handled = false; // the call that `h` is was carried out
        const bool a32 = t->context.aarch32;
        bool turn_over = false;
        // The time since `started`, as the thread's.
        const auto spent = [&] {
            const u64 now = Ticks(), ran = now - started, cycles = TicksToCycles(ran);
            started = now;
            t->turn_ticks += ran;
            t->cpu_ticks += ran;
            t->quiet_ticks += std::min<u64>(ran, 1'920'000); // (a slice is far shorter: the computer did something else meanwhile)
            t->cpu_cycles += cycles;
            busy_cycles_[index] += cycles;
            result_.instructions += n;
            return ran;
        };
        const auto run = [&](auto& cpu) {
          for (;;) {
            cpu.state() = t->context;
            cpu.state().excl_valid = false;
            const u64 before = cpu.instructions();
            Leave();
            for (u64 at = before;;) {
                h = cpu.Run(opt_.slice_instructions);
                if (h.reason != cpu::Halt::StepLimit) break;
                const u64 count = cpu.instructions(), now = WallTicks();
                const u64 total = ran_.fetch_add(count - at, std::memory_order_relaxed) + (count - at);
                at = count;
                if (t->turn_ticks + (now - started) >= kQuantum) { turn_over = true; break; }
                if (core.reschedule || halt_ || any_posts_.load(std::memory_order_relaxed) || now >= next_deadline_ || total >= max_instructions) break;
            }
            t->context = cpu.state(); // (its own until it is let go: on_core)
            const bool call = h.reason == cpu::Halt::Svc;
            Enter(call ? h.imm & 0xFF : u32{KernelLock::Other});
            n = cpu.instructions() - before;
            if (!call || h.imm == 0x0B || t->state != ThreadState::Runnable || t->steps_left || t->tell_steps) return;
            // A call of the kernel after which the same thread goes on, as most do, is all there is to it: no thread is
            // chosen anew, as nothing has asked for that.
            spent();
            n = 0;
            t->on_core = -1;
            running_core_ = index;
            const u64 id = h.imm;
            const bool waits = id == 0x18 || id == 0x1A || id == 0x1C || id == 0x21 || id == 0x22 || id == 0x34 || id == 0x43 || id == 0x44;
            if (waits) core.current.reset(); // (whom it wakes may have this core)
            HandleExit(t, *p, Classify(h), index);
            handled = true;
            if (stopped_ || halt_ || t->state != ThreadState::Runnable || t->paused || t->on_core >= 0 || t->pinned_core >= 0 || t->steps_left || t->context.aarch32 != a32 || p->state != ProcessState::Running ||
                t->turn_ticks >= kQuantum || core.reschedule || any_posts_.load(std::memory_order_relaxed) || result_.instructions >= max_instructions || WallTicks() >= next_deadline_ ||
                !(t->affinity_mask >> index & 1)) return;
            handled = false;
            t->on_core = static_cast<i32>(index);
            if (waits) core.current = t;
          }
        };
        if (t->steps_left && !t->context.aarch32) {
            cpu::Interpreter& cpu = InterpreterFor(*p, index);
            const u64 before = cpu.instructions();
            cpu.state() = t->context;
            cpu.state().excl_valid = false;
            Leave();
            h = NoteSteps(*t, cpu);
            Enter();
            n = cpu.instructions() - before;
            t->context = cpu.state();
        } else if (opt_.use_jit) run(JitFor(*p, index));
        else if (t->context.aarch32) run(Interpreter32For(*p, index));
        else run(InterpreterFor(*p, index));

        t->on_core = -1;
        core.current.reset();
        const u64 ran = spent();
        if (t->tell_steps && !t->steps_left) {
            t->tell_steps = false;
            Trace("loop: thread " + std::to_string(t->thread_id) + " has run for " + std::to_string(t->quiet_ticks / 19'200'000) + " s without a call of the kernel, in " + NamesOf(*p, t->context, *p->memory));
            TraceSteps(*t, 600);
        } else if (on_trace && p->note_steps && !t->context.aarch32 && t->quiet_told < 2 && ran < u64{19'200'000} && t->quiet_ticks > (t->quiet_told ? u64{8} : u64{3}) * 19'200'000) {
            // What does it do? A few steps are noted. (Once these were 40 million, by the interpreter alone: the computer had stood
            // still for 29 seconds, the thread was only copying a film, and from then on it ran at a crawl.)
            ++t->quiet_told;
            t->steps_left = 4'000;
            t->tell_steps = true;
        }
        if (result_.instructions >= max_instructions) Halt(RunResult::InstructionLimit, "");
        if (handled) {
            if (stopped_) Halt(RunResult::Stopped, stop_message_);
            if (t->state == ThreadState::Runnable && t->turn_ticks >= kQuantum) Requeue(*t);
            continue;
        }
        if (t->state != ThreadState::Runnable) continue; // its process ended meanwhile
        const GuestExit e = Classify(h);
        if (e.event == GuestEvent::SliceEnd) {
            Pin(*t, *p, index, ran);
            if (places_.size() < 100'000 && n > Thread::kSteps) ++places_[t->context.pc / 64];
            if (turn_over) Requeue(*t);
            continue;
        }
        running_core_ = index;
        HandleExit(t, *p, e, index);
        if (stopped_) Halt(RunResult::Stopped, stop_message_);
        // (a thread that calls the kernel all the time never comes to the end of a slice)
        if (t->state == ThreadState::Runnable && t->turn_ticks >= kQuantum) Requeue(*t);
        if (e.event == GuestEvent::Svc && e.halt.imm == 0x0B && t->state == ThreadState::Runnable) {
            // SleepThread that only yields: the thread waits for something another core does. That core may be waiting
            // for this lock, or for a host processor (where every core has its own, only for the lock).
            // One that does nothing else for milliseconds (Ocarina of Time has such a thread, of the lowest priority) lets the host's
            // processor go in between, as an idle core does: it took all of one, and the lock 40,000 times a second.
            const u64 now = Ticks();
            if (!t->yielding || ran > 1'920) t->yielding = now; // (100 us of work: it is not only waiting)
            const u64 deadline = next_deadline_;
            const bool long_since = now - t->yielding > 38'400 && now < deadline; // 2 ms
            if (long_since) { core.sleep.Reset(); core.reschedule = false; }
            Leave();
            if (long_since) { if (!any_posts_.load(std::memory_order_relaxed) && !core.reschedule) core.sleep.Sleep(std::min<u64>((deadline - now) * 625 / 12 + 1, 100'000)); }
            else if (HostHasRoom()) for (int i = 0; i < 50; ++i) Pause();
            else std::this_thread::yield();
            Enter();
        } else {
            t->yielding = 0;
        }
    }
    core.idle = false;
    Leave();
}

RunResult Kernel::RunCores(u64 max_instructions) {
    stopped_ = false;
    stop_message_.clear();
    halt_ = false;
    ran_ = 0;
    result_ = {RunResult::InstructionLimit, "", 0};
    idle_since_ = kNoDeadline;
    next_deadline_ = 0; // looked at first
    clock_start_.store(WallNs(), std::memory_order_release);
    const HostTimerPeriod fine;
    std::array<std::thread, kCoreCount> threads;
    for (u32 c = 0; c < cores_in_use_; ++c) threads[c] = std::thread([this, c, max_instructions] { const NamedThread mine("core " + std::to_string(c)); CoreMain(c, max_instructions); });
    while (!halt_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (pacer && !halt_ && !pacer(Ticks())) Locked([this] { Halt(RunResult::InstructionLimit, ""); });
    }
    for (auto& t : threads) if (t.joinable()) t.join();
    const u64 now = WallTicks();
    clock_start_.store(-1, std::memory_order_release);
    clock_base_.store(now, std::memory_order_relaxed);
    return result_;
}

} // namespace nexus::kernel
