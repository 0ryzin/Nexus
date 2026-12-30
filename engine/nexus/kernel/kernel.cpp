// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): processes, threads, the deterministic scheduler and the run loop.
// Original NEXUS code; design in docs/stage2/KERNEL.md.
#include "common/host_stats.h"
#include "kernel/kernel.h"

#include "jit/ahead.h"
#include "kernel/svc32.h"

#include <set>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <algorithm>
#include <cstdio>
#include <limits>

#include "kernel/memory_state.h"

namespace nexus::kernel {

namespace {
// Virtual time: the A57 runs at a nominal 1020 MHz; CNTVCT_EL0 counts at 19.2 MHz.
// ticks = cycles * 19.2 / 1020 = cycles * 8 / 425;  ticks = ns * 19.2 / 1000 = ns * 12 / 625.
constexpr u64 kNoDeadline = std::numeric_limits<u64>::max();
u64 CyclesToTicks(u64 c) { return c / 425 * 8 + (c % 425) * 8 / 425; }
u64 TicksToCyclesCeil(u64 t) {
    if (t > kNoDeadline / 425) return kNoDeadline;
    return (t * 425 + 7) / 8;
}
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}
} // namespace

void RegisterSvcs(Kernel& k, SvcTable& t); // svc_impl.cpp

struct SvcImpl; // friend, defined in svc_impl.cpp

Kernel::Kernel(KernelOptions opt) : opt_(opt), rng_(opt.random_seed ? opt.random_seed : 1) { RegisterSvcs(*this, svcs_); }
Kernel::~Kernel() {
    while (!at_shutdown_.empty()) { // the last one first
        const auto fn = std::move(at_shutdown_.back());
        at_shutdown_.pop_back();
        fn();
    }
}

void Kernel::Post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> g(post_lock_);
        posts_.push_back(std::move(fn));
        any_posts_ = true;
    }
    posted_.notify_all();
    if (opt_.core_threads)
        for (u32 c = 0; c < cores_in_use_; ++c) if (host_cores_[c].idle) { Poke(c); return; } // (a busy core looks after its slice)
}
bool Kernel::WaitForPost(std::chrono::microseconds time) {
    std::unique_lock<std::mutex> l(post_lock_);
    return posted_.wait_for(l, time, [this] { return !posts_.empty(); });
}
void Kernel::RunPosts() {
    std::vector<std::function<void()>> now;
    {
        std::lock_guard<std::mutex> g(post_lock_);
        now.swap(posts_);
        any_posts_ = false;
    }
    for (auto& fn : now) fn();
}

struct Kernel::Readers {
    std::mutex m;
    std::condition_variable any;
    std::deque<std::function<void()>> jobs;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    void Main() {
        std::unique_lock<std::mutex> l(m);
        for (;;) {
            any.wait(l, [&] { return stop || !jobs.empty(); });
            if (stop) return;
            const std::function<void()> job = std::move(jobs.front());
            jobs.pop_front();
            l.unlock();
            job();
            l.lock();
        }
    }
};
void Kernel::ReadSlowly(Process& p, Thread& t, SlowRead r) {
    if (!readers_) {
        readers_ = std::make_shared<Readers>();
        for (unsigned k = 0; k < std::clamp(std::thread::hardware_concurrency() / 2, 4u, 8u); ++k) readers_->threads.emplace_back([q = readers_.get()] { q->Main(); });
        AtShutdown([q = readers_] {
            { std::lock_guard<std::mutex> l(q->m); q->stop = true; q->jobs.clear(); }
            q->any.notify_all();
            for (std::thread& h : q->threads) h.join();
        });
    }
    Block(t, WaitKind::Data, -1);
    ++host_work;
    // The pieces are read by as many threads as are free, and each writes its own into the client's memory, as programs and the GPU
    // do. (That was done with the kernel's lock held, a mebibyte at a time.) Who writes the last one wakes the client.
    struct Whole {
        SlowRead r;
        std::shared_ptr<Thread> thread;
        std::shared_ptr<Process> process;
        std::chrono::steady_clock::time_point from;
        std::atomic<u64> next{0}, left{0};
        std::mutex m;
        std::string failed;
    };
    constexpr u64 kPiece = 1u << 20;
    const auto w = std::make_shared<Whole>();
    w->r = std::move(r);
    w->thread = std::static_pointer_cast<Thread>(t.shared_from_this());
    w->process = std::static_pointer_cast<Process>(p.shared_from_this());
    w->from = std::chrono::steady_clock::now();
    const u64 pieces = (w->r.size + kPiece - 1) / kPiece;
    w->left = pieces;
    const std::function<void()> job = [this, q = readers_.get(), w, pieces, kPiece] {
        std::vector<u8> piece;
        for (u64 k; (k = w->next.fetch_add(1)) < pieces;) {
            const u64 at = k * kPiece, n = std::min(kPiece, w->r.size - at);
            std::string why;
            { std::lock_guard<std::mutex> l(w->m); why = w->failed; }
            if (why.empty() && !q->stop) {
                piece.resize(static_cast<size_t>(n));
                if (!w->r.read(at, piece.data(), piece.size())) why = w->r.what;
                else if (w->process->memory->Write(w->r.address + at, piece.data(), piece.size()) != MemFault::None) why = w->r.what + ": the program's buffer is not writable";
                if (!why.empty()) { std::lock_guard<std::mutex> l(w->m); w->failed = why; }
            }
            if (w->left.fetch_sub(1) != 1) continue;
            Post([this, w] {
                --host_work;
                if (w->process->state != ProcessState::Running || w->thread->state != ThreadState::Waiting || w->thread->wait.kind != WaitKind::Data) return;
                std::string why_not;
                { std::lock_guard<std::mutex> l(w->m); why_not = w->failed; }
                if (!why_not.empty()) { StopProcess(*w->process, why_not); return; }
                const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w->from).count());
                read_stats_.bytes += w->r.size;
                read_stats_.ns += ns;
                Work::Did(Work::Files, ns, w->r.size);
                read_stats_.worst_ns = std::max<u64>(read_stats_.worst_ns, ns);
                Wake(*w->thread, result::Success, -1, false); // (the reply is there already)
            });
        }
    };
    const size_t helpers = static_cast<size_t>(std::min<u64>(pieces, readers_->threads.size()));
    { std::lock_guard<std::mutex> l(readers_->m); for (size_t k = 0; k < helpers; ++k) readers_->jobs.push_back(job); }
    if (helpers > 1) readers_->any.notify_all(); else readers_->any.notify_one();
}

u64 Kernel::NextRandom() { // xorshift64*: deterministic for a given seed
    rng_ ^= rng_ >> 12;
    rng_ ^= rng_ << 25;
    rng_ ^= rng_ >> 27;
    return rng_ * 0x2545F4914F6CDD1Dull;
}

u64 Kernel::Ticks() const {
    if (opt_.core_threads) return WallTicks();
    u64 c = cycles_;
    if (running_) c += running_() - slice_start_;
    return CyclesToTicks(c);
}

u64 Kernel::DeadlineAfterNs(i64 ns) const {
    if (ns < 0) return 0;
    const u64 un = static_cast<u64>(ns);
    if (un > (kNoDeadline - 624) / 12) return kNoDeadline; // effectively never
    return Ticks() + (un * 12 + 624) / 625;
}

std::shared_ptr<Process> Kernel::CreateProcess(std::string name, const Layout& layout, const Capabilities& caps,
                                               u64 program_id, u64 total_memory) {
    auto p = std::make_shared<Process>(caps.handle_table_size);
    p->name = std::move(name);
    p->process_id = next_pid_++;
    p->program_id = program_id;
    p->layout = layout;
    p->caps = caps;
    p->memory = std::make_shared<mem::AddressSpace>(layout.address_bits);
    p->total_memory = total_memory;
    p->tls_next = layout.tls.base;
    processes_.push_back(p);
    Trace("kernel: created process " + p->name + " pid " + std::to_string(p->process_id));
    return p;
}

Result Kernel::MapNew(Process& p, u64 addr, u64 size, u32 state, u8 perm) {
    switch (p.memory->MapNew(addr, size, perm, memstate::TagOf(state, 0))) {
    case mem::Result::Ok: p.used_memory += size; return result::Success;
    case mem::Result::Misaligned: return result::InvalidAddress;
    case mem::Result::OutOfRange: return result::InvalidMemoryRegion;
    default: return result::InvalidCurrentMemory;
    }
}

// Thread-local storage: 0x200-byte slots carved from ThreadLocal pages in the TLS region.
Result Kernel::AllocateTls(Process& p, u64& tls) {
    if (!p.tls_free.empty()) {
        tls = p.tls_free.back();
        p.tls_free.pop_back();
        const u8 zero[kTlsSize] = {};
        p.memory->Write(tls, zero, kTlsSize);
        return result::Success;
    }
    if (!p.layout.tls.Contains(p.tls_next, kTlsSize)) return result::OutOfResource;
    if ((p.tls_next & mem::kPageMask) == 0) {
        const Result r = MapNew(p, p.tls_next, mem::kPageSize, memstate::ThreadLocal, mem::PermRW);
        if (!r.ok()) return result::OutOfMemory;
    }
    tls = p.tls_next;
    p.tls_next += kTlsSize;
    return result::Success;
}

Result Kernel::CreateThread(Process& p, u64 entry, u64 arg, u64 stack_top, i32 priority, i32 core,
                            std::shared_ptr<Thread>* out, Handle* out_handle) {
    if (priority < 0 || priority > 63 || priority < p.caps.highest_priority || priority > p.caps.lowest_priority)
        return result::InvalidPriority;
    if (core == -2) core = p.caps.default_core;
    if (core < 0 || core >= static_cast<i32>(p.Cores()) || !((p.caps.core_mask >> core) & 1)) return result::InvalidCoreId;
    u64 tls = 0;
    if (const Result r = AllocateTls(p, tls); !r.ok()) return r;
    auto t = std::make_shared<Thread>();
    t->thread_id = next_tid_++;
    t->owner = std::static_pointer_cast<Process>(p.shared_from_this());
    t->context.x[0] = arg;
    if (p.layout.address_bits == 32) { // AArch32 thread: SP is R13, bit 0 of the entry selects Thumb
        t->context.aarch32 = true;
        t->context.thumb = entry & 1;
        t->context.pc = entry & ~u64{1};
        t->context.x[13] = static_cast<u32>(stack_top);
    } else {
        t->context.pc = entry;
        t->context.sp = stack_top;
    }
    t->context.tpidrro_el0 = tls;
    t->context.cntfrq_el0 = p.CounterHz();
    t->tls_address = tls;
    t->priority = priority;
    t->ideal_core = core;
    t->affinity_mask = u64{1} << core;
    Handle h = 0;
    if (const Result r = p.handles.Add(t, &h); !r.ok()) {
        p.tls_free.push_back(tls);
        return r;
    }
    // The thread's own handle, which the console's newer kernels leave in its local region (fact from Lichii: k_process.cpp, svc_thread.cpp).
    // The Switch 2's SDK has the owner of every mutex from there.
    if (p.switch2) p.memory->Write(tls + 0x110, &h, 4); // (homebrew for the first console has that place for itself)
    p.threads.push_back(t);
    if (out) *out = t;
    if (out_handle) *out_handle = h;
    Trace("kernel: thread " + std::to_string(t->thread_id) + " created (entry " + Hex(entry) + ", priority " +
          std::to_string(priority) + ", core " + std::to_string(core) + ")");
    return result::Success;
}

void Kernel::StartThread(Thread& t) {
    t.state = ThreadState::Runnable;
    Requeue(t);
    if (auto p = t.owner.lock(); p && p->state == ProcessState::Created) p->state = ProcessState::Running;
}

void Kernel::RegisterNamedPort(const std::string& name, ServiceFactory f) { named_ports_[name] = std::move(f); }
void Kernel::RegisterService(const std::string& name, ServiceFactory f) { services_[name] = std::move(f); }
ServiceFactory Kernel::FindService(const std::string& name) const {
    auto it = services_.find(name);
    return it == services_.end() ? ServiceFactory{} : it->second;
}

ServiceFactory Kernel::FindNamedPort(const std::string& name) const {
    auto it = named_ports_.find(name);
    return it == named_ports_.end() ? ServiceFactory{} : it->second;
}

Handle Kernel::AddSessionHandle(Process& p, std::shared_ptr<ServiceObject> s, std::shared_ptr<Domain> domain) {
    auto cs = std::make_shared<ClientSession>();
    cs->service = std::move(s);
    cs->domain = std::move(domain);
    Handle h = 0;
    return p.handles.Add(cs, &h).ok() ? h : 0;
}

// ---- scheduling ----

// A program that takes a lock for a moment counts up the u16 at 0x100 of its thread's memory first: until it counts it down again no
// other thread has this core. If one would have had it, the kernel sets the u16 at 0x102, and the program calls
// SynchronizePreemptionState when it is done. (Facts: the layout of the thread-local region, Atmosphere's documentation and
// switchbrew. Ocarina of Time hung in its first seconds without it: a thread was switched out inside such a lock, and a more urgent
// one of the same core waited for the lock for ever.)
void Kernel::Pin(Thread& t, Process& p, u32 core, u64 ticks) {
    u16 count = 0;
    if (p.memory->Read(t.tls_address + 0x100, &count, 2) != MemFault::None || !count) { t.pinned_core = -1; t.pinned_ticks = 0; return; }
    // (such parts take microseconds; old homebrew keeps other things there, and no thread has a core for itself for that)
    t.pinned_ticks += ticks;
    if (t.pinned_ticks > 19'200'000) { t.pinned_core = -1; return; }
    if (t.pinned_core >= 0) return;
    t.pinned_core = static_cast<i32>(core);
    const u16 wanted = 1;
    p.memory->Write(t.tls_address + 0x102, &wanted, 2);
}

std::shared_ptr<Thread> Kernel::Pick(u32 core) {
    std::shared_ptr<Thread> best;
    for (auto& p : processes_) {
        if (p->state != ProcessState::Running) continue;
        for (auto& t : p->threads) {
            if (t->state != ThreadState::Runnable || t->paused || t->ideal_core != static_cast<i32>(core)) continue;
            if (t->pinned_core == static_cast<i32>(core)) return t;
            if (!best || t->priority < best->priority ||
                (t->priority == best->priority && t->enqueue_seq < best->enqueue_seq))
                best = t;
        }
    }
    return best;
}

void Kernel::Block(Thread& t, WaitKind kind, i64 timeout_ns) {
    t.state = ThreadState::Waiting;
    t.wait.kind = kind;
    t.wait.deadline = timeout_ns < 0 ? 0 : DeadlineAfterNs(timeout_ns);
    if (t.wait.deadline && t.wait.deadline < next_deadline_) next_deadline_ = t.wait.deadline;
    if (kind == WaitKind::Sync) {
        auto self = std::static_pointer_cast<Thread>(t.shared_from_this());
        for (auto& o : t.wait.objects) o->waiters.push_back(self);
    }
}

void Kernel::Wake(Thread& t, Result r, int index, bool write_result) {
    if (write_result) {
        t.context.x[0] = r.raw();
        if (index >= 0) t.context.x[1] = static_cast<u32>(index);
    }
    t.state = ThreadState::Runnable;
    t.wait.kind = WaitKind::None;
    t.wait.objects.clear();
    t.wait.deadline = 0;
    Requeue(t);
}

void Kernel::Notify(SyncObject& o) {
    if (!o.IsSignaled()) return;
    auto list = std::move(o.waiters);
    o.waiters.clear();
    for (auto& w : list) {
        auto t = w.lock();
        if (!t || t->state != ThreadState::Waiting || t->wait.kind != WaitKind::Sync) continue;
        for (size_t i = 0; i < t->wait.objects.size(); ++i)
            if (t->wait.objects[i].get() == &o) {
                Wake(*t, result::Success, static_cast<int>(i));
                break;
            }
    }
}

u64 Kernel::NextThreadDeadline() const {
    u64 d = kNoDeadline;
    for (auto& p : processes_)
        for (auto& t : p->threads)
            if (t->state == ThreadState::Waiting && t->wait.deadline) d = std::min(d, t->wait.deadline);
    return d;
}

u64 Kernel::NextDeadline() const {
    u64 d = NextThreadDeadline();
    for (const auto& tm : timers_) d = std::min(d, tm.next);
    return d;
}

void Kernel::AddHostTimer(u64 period_ticks, std::function<void()> fn) {
    timers_.push_back({Ticks() + std::max<u64>(period_ticks, 1), std::max<u64>(period_ticks, 1), std::move(fn)});
    if (timers_.back().next < next_deadline_) next_deadline_ = timers_.back().next;
}

void Kernel::FireTimers(u64 now) {
    constexpr u64 kFarBehind = 1'920'000; // 100 ms: in real time, what was missed that long ago is not made up
    if (opt_.core_threads)
        for (HostTimer& t : timers_) if (t.next + kFarBehind < now) t.next = now;
    for (size_t i = 0; i < timers_.size(); ++i) // (a callback may add timers)
        while (timers_[i].next <= now) {
            timers_[i].next += timers_[i].period;
            auto fn = timers_[i].fn;
            fn();
        }
}

void Kernel::AdvanceTime(u64 ticks) {
    if (any_posts_.load(std::memory_order_acquire)) RunPosts();
    if (opt_.core_threads) clock_base_ += ticks;
    else cycles_ = TicksToCyclesCeil(Ticks() + ticks);
    WakeExpired();
}

void Kernel::SignalEvent(ReadableEvent& e) {
    e.signaled = true;
    Notify(e);
}

void Kernel::WakeExpired() {
    const u64 now = Ticks();
    FireTimers(now);
    for (auto& p : processes_)
        for (auto& t : p->threads) {
            if (t->state != ThreadState::Waiting || !t->wait.deadline || t->wait.deadline > now) continue;
            // SleepThread returns nothing; every other timed wait returns TimedOut.
            Wake(*t, result::TimedOut, -1, t->wait.kind != WaitKind::Sleep);
        }
}

void Kernel::ExitThread(Thread& t) {
    t.state = ThreadState::Terminated;
    t.wait = {};
    auto p = t.owner.lock();
    if (p) p->tls_free.push_back(t.tls_address);
    Trace("kernel: thread " + std::to_string(t.thread_id) + " exited");
    Notify(t);
    if (p) {
        bool live = false;
        for (auto& o : p->threads) live |= o->state == ThreadState::Runnable || o->state == ThreadState::Waiting;
        if (!live) FinishProcess(*p);
    }
}

void Kernel::FinishProcess(Process& p) {
    if (p.state == ProcessState::Exited) return;
    for (auto& t : p.threads)
        if (t->state != ThreadState::Terminated) { t->state = ThreadState::Terminated; t->wait = {}; }
    for (auto& t : p.threads) Notify(*t);
    p.state = ProcessState::Exited;
    p.state_changed = true;
    KickAll(); // (its threads on other cores)
    Trace("kernel: process " + p.name + " exited");
    Notify(p);
}

void Kernel::StopProcess(Process& p, const std::string& why) {
    if (!stopped_) stop_message_ = "process " + p.name + ": " + why + (p.exception.empty() || why == p.exception ? "" : "; before that, handled by the program itself: " + p.exception);
    stopped_ = true;
    FinishProcess(p);
}

cpu::Interpreter& Kernel::InterpreterFor(Process& p, u32 core) {
    auto& slots = cores_[&p];
    if (!slots[core]) {
        slots[core] = std::make_unique<cpu::Interpreter>(*p.memory);
        slots[core]->features = {.a78c = p.switch2, .fp16 = p.switch2};
        slots[core]->read_counter = [this, &p] { return p.GuestTicks(Ticks()); };
    }
    return *slots[core];
}

// A process's recompilers: one per host thread that runs guest code. All of its threads share them, whatever they
// run. Writes by the kernel, its services or a device, unmaps and permission changes reach them through the address
// space's write observer; what a guest core writes itself, when it invalidates the instruction cache there (as the
// architecture asks), and at once in the recompiler it runs on.
struct Kernel::ProcessCode final : mem::WriteObserver {
    std::shared_ptr<mem::AddressSpace> memory;
    jit::SharedCode shared;
    std::array<std::unique_ptr<jit::Jit>, kCoreCount> jits;
    std::unique_ptr<jit::CodeAhead> ahead;
    void OnGuestWrite(u64 addr, size_t n) override { shared.Changed(addr, n); }
    ~ProcessCode() override { shared.SetAhead(nullptr); ahead.reset(); memory->RemoveWriteObserver(this); }
};

Kernel::ProcessCode& Kernel::CodeOf(Process& p) {
    auto& code = jits_[&p];
    if (!code) {
        code = std::make_unique<ProcessCode>();
        code->memory = p.memory;
        p.memory->AddWriteObserver(code.get());
    }
    return *code;
}
jit::JitOptions Kernel::OptionsFor(const Process& p) {
    jit::JitOptions o;
    o.translate.a78c = p.switch2;
    // for all of the cores together (memory is only taken as it fills); code that is full is made anew as it is used
    const u64 ram = HostStats::Installed() >> 30;
    o.code_capacity = size_t{ram && ram < 11 ? 256u : 512u} << 20;
    return o;
}
void Kernel::TranslateAhead(Process& p, std::vector<u64> keys) {
    if (!opt_.use_jit || !opt_.core_threads || keys.empty()) return;
    ProcessCode& code = CodeOf(p);
    const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 3, 1u, 5u);
    code.ahead = std::make_unique<jit::CodeAhead>(code.shared, *p.memory, OptionsFor(p), std::move(keys), threads);
    code.shared.SetAhead(code.ahead.get());
}
std::vector<u64> Kernel::CodeUsed(Process& p, size_t from) { return opt_.use_jit ? CodeOf(p).shared.Used(from) : std::vector<u64>{}; }
u64 Kernel::CodeAheadMade(Process& p) { const auto& a = CodeOf(p).ahead; return a ? a->made() : 0; }
u64 Kernel::CodeIdentity(const Process& p) { // some of each module's code, and where it is
    u64 h = 0xCBF29CE484222325ull;
    const auto mix = [&h](u64 v) { h = (h ^ v) * 0x100000001B3ull; h ^= h >> 29; };
    for (u64 at = 0; at < p.memory->limit();) {
        const mem::RegionInfo r = p.memory->QueryRegion(at);
        if (!r.size) break;
        if (r.perm & mem::PermX) {
            mix(r.base);
            mix(r.size);
            for (u64 k = 0; k < r.size; k += 0x4000) { u64 v = 0; if (p.memory->Read(r.base + k, &v, 8, Access::Execute) == MemFault::None) mix(v); }
        }
        at = r.base + r.size;
    }
    return h;
}

jit::Jit& Kernel::JitFor(Process& p, u32 core) {
    if (!opt_.core_threads) core = 0;
    ProcessCode* const code = &CodeOf(p);
    auto& j = code->jits[core];
    if (!j) {
        j = std::make_unique<jit::Jit>(*p.memory, OptionsFor(p));
        j->read_counter = [this, &p] { return p.GuestTicks(Ticks()); };
        j->on_icache_invalidate = [c = code](u64 addr) { c->shared.Changed(addr & ~u64{63}, 64); };
        j->Share(code->shared);
    }
    return *j;
}

cpu::A32Interpreter& Kernel::Interpreter32For(Process& p, u32 core) {
    auto& slots = cores32_[&p];
    if (!slots[core]) {
        slots[core] = std::make_unique<cpu::A32Interpreter>(*p.memory);
        slots[core]->read_counter = [this] { return Ticks(); };
    }
    return *slots[core];
}

void Kernel::HandleExit(const std::shared_ptr<Thread>& t, Process& p, const GuestExit& e, u32 core) {
    (void)core;
    switch (e.event) {
    case GuestEvent::SliceEnd:
        Requeue(*t); // round-robin among equal priorities
        return;
    case GuestEvent::Svc: {
        const u32 id = e.halt.imm;
        if (id >= SvcTable::kCount || !p.caps.allowed_svcs.test(id)) {
            StopProcess(p, "SVC " + Hex(id) + " is not permitted by the process capabilities (pc " + Hex(t->context.pc - 4) + ")");
            return;
        }
        ++svc_counts_[id];
        const bool a32 = t->context.aarch32;
        Svc32Saved saved;
        if (a32) Svc32Enter(id, t->context, saved);
        SvcCall call(id, t->context, t.get());
        svc_gap_.clear();
        SvcNote* note = nullptr;
        if (on_trace) {
            const cpu::State& s = t->context;
            SvcNote& before = svc_notes_[(svc_noted_ + svc_notes_.size() - 1) % svc_notes_.size()];
            if (before.times && before.id == id && before.thread == t->thread_id && before.in[0] == s.x[0] && before.in[1] == s.x[1] && before.in[2] == s.x[2]) note = &before;
            else {
                note = &svc_notes_[svc_noted_++ % svc_notes_.size()];
                *note = {t->thread_id, 0, {s.x[0], s.x[1], s.x[2], s.x[3]}, 0, 0, id, 0, false};
            }
            ++note->times;
            note->ticks = Ticks();
        }
        t->quiet_ticks = 0;
        const std::array<u64, 4> given{t->context.x[0], t->context.x[1], t->context.x[2], t->context.x[3]};
        const SvcStatus st = svcs_.Dispatch(call);
        // (0xEA01 and 0xEC01: a wait that ended without what it waited for)
        if (const u32 r = static_cast<u32>(t->context.x[0]); on_trace && st == SvcStatus::Done && r && id != 0x0B && id != 0x10 && id != 0x1E && id != 0x1D && r != 0xEA01 && r != 0xEC01 && r != 0xFA01 && svc_refusals_ < 200)
            ++svc_refusals_, Trace("svc: thread " + std::to_string(t->thread_id) + ": " + SvcName(id) + "(" + Hex(given[0]) + ", " + Hex(given[1]) + ", " + Hex(given[2]) + ", " + Hex(given[3]) + ") -> " + Hex(r));
        if (note) { note->done = st == SvcStatus::Done; note->x0 = t->context.x[0]; note->x1 = t->context.x[1]; }
        if (a32) Svc32Leave(id, t->context, saved);
        // (what follows a new heap decides whether a Switch 2 program starts at all; otherwise a little after each call)
        else if (on_trace && p.note_steps && steps_budget_.load(std::memory_order_relaxed) > 0) t->steps_left = id == 0x01 && p.switch2 ? 3'000'000 : 600;
        switch (st) {
        case SvcStatus::Done:
        case SvcStatus::Blocked: return;
        case SvcStatus::ExitThread: ExitThread(*t); return;
        case SvcStatus::ExitProcess: FinishProcess(p); return;
        case SvcStatus::Break: StopProcess(p, svc_gap_); return;
        case SvcStatus::NotImplemented:
            if (opt_.keep_going) {
                Notice(svc_gap_.empty() ? "SVC " + Hex(id) + " (" + SvcName(id) + ") is not implemented in NEXUS" : svc_gap_);
                call.SetResult(result::NotImplemented);
                return;
            }
            StopProcess(p, svc_gap_.empty() ? "SVC " + Hex(id) + " (" + SvcName(id) + ") is not implemented in NEXUS"
                                            : svc_gap_);
            return;
        }
        return;
    }
    default: {
        const std::string what = std::string(GuestEventName(e.event)) + " at pc " + Hex(t->context.pc) +
                                 (e.event == GuestEvent::DataAbort || e.event == GuestEvent::InstructionAbort
                                      ? ", address " + Hex(e.halt.addr)
                                      : "") +
                                 (e.halt.what && *e.halt.what ? std::string(" (") + e.halt.what + ")" : "") + CallersOf(t->context, *p.memory);
        if (!EnterUserException(t, p, e, what)) StopProcess(p, what);
        return;
    }
    }
}

std::vector<std::string> Kernel::DescribeWork() const {
    std::vector<std::string> out;
    std::vector<std::pair<std::pair<std::string, u32>, std::pair<u64, u64>>> c(request_costs_.begin(), request_costs_.end());
    std::sort(c.begin(), c.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
    for (size_t k = 0; k < std::min<size_t>(c.size(), 12); ++k)
        out.push_back("requests: " + c[k].first.first + " command " + std::to_string(c[k].first.second) + ": " + std::to_string(c[k].second.first) + " times, " + std::to_string(c[k].second.second / 1'000'000) + " ms in the service");
    out.push_back("reads by another thread: " + std::to_string(read_stats_.bytes / 1024) + " KiB, " + std::to_string(read_stats_.ns / 1'000'000) + " ms waited");
    std::vector<std::pair<u64, u32>> p(places_.begin(), places_.end());
    std::sort(p.begin(), p.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    u64 all = 0;
    for (const auto& x : p) all += x.second;
    for (size_t k = 0; k < std::min<size_t>(p.size(), 20); ++k) out.push_back("code: " + Hex(p[k].first * 64) + ": " + std::to_string(p[k].second) + " of " + std::to_string(all) + " looks");
    for (const auto& pr : processes_)
        for (const auto& t : pr->threads) if (t->cpu_cycles / 1'020'000 >= 100) out.push_back("thread " + std::to_string(t->thread_id) + " ran " + std::to_string(t->cpu_cycles / 1'020'000) + " ms");
    return out;
}

// What it waits for, and until when.
std::string Kernel::WaitText(const Thread& t) const {
    if (t.state != ThreadState::Waiting) return "";
    static const char* const types[] = {"process", "thread", "event", "event", "port", "port", "session", "session"};
    std::string out;
    if (t.wait.address) out += " " + Hex(t.wait.address);
    for (size_t k = 0; k < std::min<size_t>(t.wait.objects.size(), 6); ++k) {
        const auto type = static_cast<size_t>(t.wait.objects[k]->type());
        out += (k ? ", " : " (") + std::string(type < std::size(types) ? types[type] : "?");
    }
    if (!t.wait.objects.empty()) out += ")";
    if (const u64 now = Ticks(); t.wait.deadline > now && t.wait.deadline != kNoDeadline) out += ", for " + std::to_string((t.wait.deadline - now) / 19200) + " ms more";
    return out;
}

std::vector<std::string> Kernel::DescribeThreads() const {
    static const char* const states[] = {"created", "runnable", "waiting", "ended"};
    static const char* const waits[] = {"", " for objects", " (sleep)", " for a mutex", " for a condition variable", " for an address", " for data"};
    std::vector<std::string> out;
    for (const auto& p : processes_)
        for (const auto& t : p->threads) {
            if (!t || t->state == ThreadState::Terminated) continue;
            out.push_back("thread " + std::to_string(t->thread_id) + " " + states[static_cast<unsigned>(t->state)] + (t->state == ThreadState::Waiting ? waits[static_cast<unsigned>(t->wait.kind)] : "") + WaitText(*t) +
                          (t->paused ? ", paused" : "") + ", priority " + std::to_string(t->priority) + ", core " + std::to_string(t->ideal_core) + ", pc " + Hex(t->context.pc) + CallersOf(t->context, *p->memory));
            if (const std::string names = NamesOf(*p, t->context, *p->memory); !names.empty()) out.back() += "\n    in " + names;
        }
    return out;
}

// Where the function that stopped was called from, as far as the chain of frame records (X29) tells.
std::string Kernel::CallersOf(const cpu::State& s, GuestMemory& memory) {
    if (s.aarch32) return ", called from " + Hex(static_cast<u32>(s.x[14]));
    std::string out = ", called from " + Hex(s.x[30]);
    u64 frame[2], at = s.x[29], last = s.x[30];
    for (int k = 0; k < 12 && at && !(at & 7) && memory.Read(at, frame, sizeof frame, Access::Read) == MemFault::None; ++k) {
        if (frame[1] && frame[1] != last) out += " " + Hex(last = frame[1]);
        if (frame[0] <= at) break; // (the stack grows down)
        at = frame[0];
    }
    return out;
}

// The last instructions: address, then the register that changed and its value, then the flags if they did.
void Kernel::TraceSteps(const Thread& t, u64 most) {
    if (!t.stepped) return;
    const u64 count = std::min<u64>({t.stepped, Thread::kSteps, most});
    std::string line;
    u8 flags = 0xFF;
    for (u64 k = t.stepped - count; k < t.stepped; ++k) {
        const Thread::Step& e = t.steps[k % Thread::kSteps];
        line += " " + Hex(e.pc).substr(2);
        for (int i = 0; i < 2; ++i) if (e.reg[i] != 0xFF) line += (e.reg[i] == 31 ? std::string(":sp=") : e.reg[i] >= 32 ? ":d" + std::to_string(e.reg[i] - 32) + "=" : ":x" + std::to_string(e.reg[i]) + "=") + Hex(e.value[i]).substr(2);
        if (e.flags != flags) line += ":f" + std::to_string(flags = e.flags);
        if (line.size() > 350) { Trace("steps:" + line); line.clear(); }
    }
    if (!line.empty()) Trace("steps:" + line);
    Trace("steps: " + std::to_string(t.stepped) + " noted in all" + (t.steps_left ? "" : "; the last ones before the end are not among them"));
}

std::string Kernel::NamesOf(const Process& p, const cpu::State& s, GuestMemory& memory) {
    if (p.symbols.empty() || s.aarch32) return "";
    std::string out;
    const auto name = [&](u64 at) {
        auto it = std::upper_bound(p.symbols.begin(), p.symbols.end(), at, [](u64 v, const auto& e) { return v < e.first; });
        out += out.empty() ? "" : " < ";
        if (it == p.symbols.begin() || at - (--it)->first > 0x8000) out += "?";
        else out += it->second.substr(0, 120) + "+" + Hex(at - it->first);
    };
    name(s.pc);
    u64 frame[2], at = s.x[29], last = 0;
    if (s.x[30]) name(last = s.x[30]);
    for (int k = 0; k < 12 && at && !(at & 7) && memory.Read(at, frame, sizeof frame, Access::Read) == MemFault::None; ++k) {
        if (frame[1] && frame[1] != last) name(last = frame[1]);
        if (frame[0] <= at) break;
        at = frame[0];
    }
    return out;
}

void Kernel::DescribeBreak(const cpu::State& s, GuestMemory& memory, const Thread* t) {
    if (!on_trace) return;
    const size_t n = std::min(svc_noted_, svc_notes_.size());
    const u64 now = Ticks();
    for (size_t k = svc_noted_ - n; k < svc_noted_; ++k) {
        const SvcNote& c = svc_notes_[k % svc_notes_.size()];
        char ago[32];
        std::snprintf(ago, sizeof ago, "%.2f", static_cast<double>(now - c.ticks) / 19200.0);
        std::string line = "before the end: " + std::string(ago) + " ms, thread " + std::to_string(c.thread) + ", " + SvcName(c.id) + "(" + Hex(c.in[0]) + ", " + Hex(c.in[1]) + ", " + Hex(c.in[2]) + ", " + Hex(c.in[3]) + ")";
        line += c.done ? " = " + Hex(static_cast<u32>(c.x0)) + ", " + Hex(c.x1) : std::string(" (waited)");
        if (c.times > 1) line += ", " + std::to_string(c.times) + " times";
        Trace(line);
    }
    if (s.aarch32) return;
    std::string regs = "registers at the end:";
    for (int k = 0; k < 31; ++k) regs += " " + Hex(s.x[k]);
    Trace(regs);
    if (t) TraceSteps(*t, Thread::kSteps);
    std::string stack = "stack at the end:";
    for (u64 k = 0; k < 160; ++k) {
        u64 v = 0;
        if (memory.Read(s.sp + 8 * k, &v, 8, Access::Read) != MemFault::None) break;
        stack += " " + Hex(v).substr(2);
    }
    Trace(stack);
    // Readable text, at most 200 characters of it, that a register or the stack points to (one step further for the start of an object)
    std::set<u64> seen;
    int left = 60;
    const auto text = [&](u64 at, const std::string& where) {
        char b[200];
        size_t got = 0;
        while (got < sizeof b - 1 && memory.Read(at + got, b + got, 1, Access::Read) == MemFault::None && static_cast<u8>(b[got]) >= 0x20 && static_cast<u8>(b[got]) < 0x7F) ++got;
        if (got == 1) { // text of two bytes a character (Unreal Engine's)
            u16 c = 0;
            for (got = 0; got < sizeof b - 1 && memory.Read(at + 2 * got, &c, 2, Access::Read) == MemFault::None && c >= 0x20 && c < 0x7F; ++got) b[got] = static_cast<char>(c);
            b[got] = 0;
        }
        if (got < 6 || (got < sizeof b - 1 && b[got] != 0 && b[got] != '\n')) return false;
        Trace("text near the end (" + where + "): " + std::string(b, got));
        --left;
        return true;
    };
    const auto look = [&](u64 v, const std::string& where) {
        if (left <= 0 || v < 0x1000 || !seen.insert(v).second || text(v, where)) return;
        u64 inner = 0;
        if (!(v & 7) && memory.Read(v, &inner, 8, Access::Read) == MemFault::None && inner >= 0x1000 && seen.insert(inner).second) text(inner, where + ", by a pointer");
    };
    for (int k = 0; k < 31; ++k) look(s.x[k], "X" + std::to_string(k));
    for (u64 k = 0; k < 1024 && left > 0; ++k) {
        u64 v = 0;
        if (memory.Read(s.sp + 8 * k, &v, 8, Access::Read) != MemFault::None) break;
        look(v, "stack + " + Hex(8 * k));
    }
}

// What Horizon does with a fault (facts: Atmosphere's kern_exception_handlers.cpp, svc_types_common.hpp; switchbrew):
// the thread goes on at the program's entry point with the kind of fault in X0 and, in X1, the address of a record in
// the process local region, on a small stack there. svcReturnFromException puts back what the record then holds, or
// ends the program. A program's entry tells the two ways in apart by X0 (the SDK's and libnx's do).
bool Kernel::EnterUserException(const std::shared_ptr<Thread>& t, Process& p, const GuestExit& e, const std::string& what) {
    if (e.event == GuestEvent::NotImplementedInstruction || !p.entry) return false;
    if (auto other = p.exception_thread.lock()) {
        if (other == t) return false; // a fault in the handler
        Requeue(*t);                  // one at a time: the instruction is tried, and fails, again
        return true;
    }
    if (!p.exception_context && !AllocateTls(p, p.exception_context).ok()) return false;
    cpu::State& s = t->context;
    // The kind (instruction abort for BRK and undefined instructions too) and ESR: its class, "a 32-bit instruction", details.
    u32 type = 0x100, esr = 1u << 25;
    const u32 level3 = e.halt.fault == MemFault::Permission ? 0xF : 0x7; // permission or translation fault
    switch (e.event) {
    case GuestEvent::Breakpoint: esr |= (s.aarch32 ? 0x38u : 0x3Cu) << 26 | (e.halt.imm & 0xFFFF); break;
    case GuestEvent::InstructionAbort:
        if (s.pc & 3 && !s.thumb) { type = 0x102; esr |= 0x22u << 26; }
        else esr |= 0x20u << 26 | level3;
        break;
    case GuestEvent::DataAbort:
        type = e.halt.fault == MemFault::Alignment ? 0x103 : 0x101;
        esr |= 0x24u << 26 | (e.halt.access == Access::Write ? 1u << 6 : 0) | (type == 0x103 ? 0x21 : level3);
        break;
    default: break; // (class 0: unknown)
    }
    const u32 flags = u32{s.n} << 31 | u32{s.z} << 30 | u32{s.c} << 29 | u32{s.v} << 28;
    if (!s.aarch32) {
        struct { u64 r[9], lr, sp, pc; u32 pstate, afsr0, afsr1, esr; u64 far; } info = {};
        static_assert(sizeof info == 0x78);
        std::copy_n(s.x, 9, info.r);
        info.lr = s.x[30]; info.sp = s.sp; info.pc = s.pc; info.pstate = flags; info.esr = esr; info.far = e.halt.addr;
        const u64 at = p.exception_context + 0x1C0 - sizeof info;
        if (p.memory->Write(at, &info, sizeof info) != MemFault::None) return false;
        s.x[1] = at;
        s.sp = at & ~u64{15};
    } else {
        struct { u32 r[8], sp, lr, pc, flags, pstate, afsr0, afsr1, esr, far, pad; } info = {};
        static_assert(sizeof info == 0x48);
        for (int k = 0; k < 8; ++k) info.r[k] = static_cast<u32>(s.x[k]);
        info.sp = static_cast<u32>(s.x[13]); info.lr = static_cast<u32>(s.x[14]); info.pc = static_cast<u32>(s.pc); info.flags = 1;
        info.pstate = flags | 0x10 | u32{s.thumb} << 5 | u32{s.q} << 27 | u32{s.ge} << 16 | (s.itstate & 3u) << 25 | (s.itstate >> 2 & 0x3Fu) << 10;
        info.esr = esr; info.far = static_cast<u32>(e.halt.addr);
        const u64 at = p.exception_context + 0x1C0 - sizeof info;
        if (p.memory->Write(at, &info, sizeof info) != MemFault::None) return false;
        s.x[1] = at;
        s.x[13] = at & ~u64{7};
        s.thumb = p.entry & 1;
        s.itstate = 0; s.q = false; s.ge = 0;
    }
    s.n = s.z = s.c = s.v = false;
    s.x[0] = type;
    s.pc = s.aarch32 ? p.entry & ~u64{1} : p.entry;
    p.exception_thread = t;
    p.exception = what;
    Trace("kernel: the program's exception handler is entered: " + what);
    return true;
}

RunResult Kernel::Run(u64 max_instructions) {
    cores_in_use_ = 4;
    for (const auto& p : processes_) cores_in_use_ = std::max(cores_in_use_, p->Cores());
    if (opt_.core_threads) return RunCores(max_instructions);
    RunResult res;
    stopped_ = false;
    stop_message_.clear();
    while (res.instructions < max_instructions) {
        shared_ticks_.store(Ticks(), std::memory_order_relaxed);
        if (any_posts_.load(std::memory_order_acquire)) RunPosts();
        WakeExpired();
        u64 round_max = 0;
        bool ran = false;
        for (u32 core = 0; core < cores_in_use_ && !stopped_; ++core) {
            auto t = Pick(core);
            if (!t) continue;
            auto p = t->owner.lock();
            u64 budget = std::min(opt_.slice_instructions, max_instructions - res.instructions);
            if (const u64 d = NextDeadline(); d != kNoDeadline) {
                const u64 dc = TicksToCyclesCeil(d);
                if (dc > cycles_) budget = std::min(budget, dc - cycles_);
            }
            if (budget == 0) budget = 1;
            GuestExit e;
            u64 n;
            running_core_ = core;
            if (t->context.aarch32 && !opt_.use_jit) {
                cpu::A32Interpreter& cpu = Interpreter32For(*p, core);
                running_ = [&cpu] { return cpu.instructions(); };
                slice_start_ = cpu.instructions();
                e = RunSlice(cpu, t->context, budget);
                n = cpu.instructions() - slice_start_;
            } else if (opt_.use_jit) {
                jit::Jit& cpu = JitFor(*p, core);
                running_ = [&cpu] { return cpu.instructions(); };
                slice_start_ = cpu.instructions();
                e = RunSlice(cpu, t->context, budget);
                n = cpu.instructions() - slice_start_;
            } else {
                cpu::Interpreter& cpu = InterpreterFor(*p, core);
                running_ = [&cpu] { return cpu.instructions(); };
                slice_start_ = cpu.instructions();
                e = RunSlice(cpu, t->context, budget);
                n = cpu.instructions() - slice_start_;
            }
            running_ = nullptr;
            // SVC handlers run "at" the end of this slice: let Ticks() include it while they run.
            const u64 saved = cycles_;
            cycles_ += n;
            t->cpu_cycles += n;
            busy_cycles_[core] += n;
            t->turn_instructions += n;
            if (e.event == GuestEvent::SliceEnd) Pin(*t, *p, core, n * 8 / 425);
            HandleExit(t, *p, e, core);
            // (a thread that calls the kernel all the time never comes to the end of a slice)
            if (t->state == ThreadState::Runnable && t->turn_instructions >= opt_.slice_instructions) Requeue(*t);
            cycles_ = saved;
            res.instructions += n;
            round_max = std::max(round_max, n);
            ran = true;
        }
        if (stopped_) {
            res.kind = RunResult::Stopped;
            res.message = stop_message_;
            return res;
        }
        if (ran) {
            cycles_ += round_max;
            idle_since_ = kNoDeadline;
            if (pacer && !pacer(Ticks())) break;
            continue;
        }
        bool live = false;
        for (auto& p : processes_) live |= p->state == ProcessState::Running;
        if (!live) {
            res.kind = RunResult::AllExited;
            return res;
        }
        const u64 td = NextThreadDeadline();
        if (td == kNoDeadline && !timers_.empty() && idle_since_ == kNoDeadline) idle_since_ = Ticks();
        if (td != kNoDeadline) idle_since_ = kNoDeadline;
        const bool host = host_input || host_work;
        if (host) idle_since_ = kNoDeadline;
        const bool only_timers = td == kNoDeadline && !host && (timers_.empty() || Ticks() - idle_since_ >= 10ull * 19'200'000ull);
        const u64 d = NextDeadline();
        if (d == kNoDeadline && host) { WaitForPost(std::chrono::milliseconds(5)); if (pacer && !pacer(Ticks())) break; continue; }
        if (only_timers || d == kNoDeadline) {
            res.kind = RunResult::Deadlock;
            res.message = "every thread is waiting with no timeout:";
            for (auto& p : processes_)
                for (auto& t : p->threads)
                    if (t->state == ThreadState::Waiting)
                        res.message += " thread " + std::to_string(t->thread_id) + " (wait kind " +
                                       std::to_string(static_cast<int>(t->wait.kind)) + ", pc " + Hex(t->context.pc) + ")";
            return res;
        }
        if (idler) { // idle, with host threads that may end it
            cycles_ = std::max(cycles_, TicksToCyclesCeil(std::min(idler(d), d)));
            if (pacer && !pacer(Ticks())) break;
            continue;
        }
        cycles_ = std::max(cycles_, TicksToCyclesCeil(d)); // idle: jump to the next timer
        if (pacer && !pacer(Ticks())) break;
    }
    res.kind = RunResult::InstructionLimit;
    return res;
}

} // namespace nexus::kernel
