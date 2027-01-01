// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS dynamic recompiler (see jit.h).
#include "jit/jit.h"

#include "jit/ahead.h"

#include <string>
#include <atomic>
#include <array>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "common/work.h"
#include "cpu/a64_decode.h"
#include "jit/host_fp.h"
#include "jit/simd_a64.h"
#include "jit/simd_x64.h"
#include "jit/a64_backend.h"
#include "jit/x64_backend.h"

namespace nexus::jit {

namespace {
cpu::HaltInfo FaultInfo(GuestMemory& mem, u64 pc, MemFault f, u64 addr, Access a) {
    // the same HaltInfo the interpreter's Fault() builds for the instruction at pc
    u32 word = 0;
    mem.ReadValue(pc, word, Access::Execute);
    const cpu::Inst i = cpu::Decode(word);
    cpu::HaltInfo h;
    h.reason = cpu::Halt::MemoryFault;
    h.word = i.raw;
    h.addr = addr;
    h.fault = f;
    h.access = a;
    h.what = i.name;
    return h;
}
} // namespace

namespace {
struct NotedOne { std::atomic<const char*> name{nullptr}; std::atomic<u64> times[2]{}; };
std::array<NotedOne, 256>& NotedOnes() { static std::array<NotedOne, 256> n; return n; }
void NoteOneByOne(const char* name, bool mode) { // (names are constants: a pointer says which)
    auto& all = NotedOnes();
    for (size_t at = reinterpret_cast<uintptr_t>(name) * 0x9E3779B97F4A7C15ull >> 56, k = 0; k < all.size(); ++k, at = (at + 1) % all.size()) {
        const char* there = all[at].name.load(std::memory_order_relaxed);
        if (!there && all[at].name.compare_exchange_strong(there, name, std::memory_order_relaxed)) there = name;
        if (there != name) continue;
        all[at].times[mode].fetch_add(64, std::memory_order_relaxed);
        return;
    }
}
} // namespace
std::string OneByOne(unsigned most) {
    std::vector<std::pair<u64, std::string>> v;
    for (const NotedOne& n : NotedOnes())
        for (const bool mode : {false, true})
            if (const u64 t = n.times[mode].load(std::memory_order_relaxed)) {
                const char* const name = n.name.load(std::memory_order_relaxed);
                v.emplace_back(t, std::string(*name ? name : "others") + (mode ? " [mode]" : ""));
            }
    std::sort(v.rbegin(), v.rend());
    std::string s;
    char b[40];
    for (size_t k = 0; k < v.size() && k < most; ++k) { std::snprintf(b, sizeof b, " %.2f million", static_cast<double>(v[k].first) / 1e6); s += (k ? ", " : "") + v[k].second + b; }
    return s;
}

const Helpers Jit::kHelpers{&Jit::HLoad, &Jit::HStore, &Jit::HLoadV, &Jit::HStoreV, &Jit::HStoreExcl, &Jit::HInterp};

Jit::Jit(GuestMemory& mem, const JitOptions& opt) : mem_(mem), opt_(opt), interp_(watch_), own_(std::make_unique<SharedCode>()), shared_(own_.get()) {
    dump_ir_ = std::getenv("NEXUS_JIT_DUMP") != nullptr; // diagnostics: print every block's IR to stderr
    ctx_.owner = this;
    if (opt_.translate.a78c) interp_.features = {.a78c = true, .fp16 = true};
    FillSimdConsts(ctx_.consts);
    for (u32 k = 0; k < 512; ++k) {
        u32 v = k & 255;
        for (int b = 0; b < 8; ++b) v = v >> 1 ^ (v & 1 ? (k & 256 ? 0x82F63B78u : 0xEDB88320u) : 0);
        ctx_.crc[k >> 8][k & 255] = v;
    }
    if (opt_.native_simd && !opt_.translate.simd) opt_.translate.simd = opt_.isa == HostIsa::X64 ? &SimdSupportX64 : opt_.isa == HostIsa::A64 ? &SimdSupportA64 : nullptr;
    if (opt_.native_simd && !opt_.translate.simd32) opt_.translate.simd32 = opt_.isa == HostIsa::X64 ? &SimdFormSupportX64 : opt_.isa == HostIsa::A64 ? &SimdFormSupportA64 : nullptr;
    opt_.translate.crc = opt_.isa == HostIsa::X64;
    ctx_.fast = fast_.data();
    Attach();
    interp_.read_counter = [this]() -> u64 { return read_counter ? read_counter() : interp_.state().cntvct_el0; };
    interp_.on_icache_invalidate = [this](u64 addr) {
        InvalidateRange(addr & ~u64{63}, 64); // IC IVAU works on one cache line (64 bytes on the A57)
        if (on_icache_invalidate) on_icache_invalidate(addr);
    };
    a32_.read_counter = interp_.read_counter;
    a32_.on_icache_invalidate = interp_.on_icache_invalidate; // ICIMVAU
}

Jit::~Jit() { shared_->Remove(*this); }

void Jit::Attach() {
    index_ = shared_->Add(*this, opt_);
    enter_ = shared_->enter_;
    ctx_.leave = shared_->leave_;
    std::copy(std::begin(shared_->thunks_), std::end(shared_->thunks_), ctx_.thunks);
    restarts_ = shared_->restarts_;
    Clear(); // (an empty entry leads out: a computed branch to ~0 finds one)
}
void Jit::Share(SharedCode& s) {
    shared_->Remove(*this);
    shared_ = &s;
    own_.reset();
    Attach();
}

unsigned SharedCode::Add(Jit& j, const JitOptions& opt) {
    std::lock_guard<std::mutex> g(lock_);
    jits_.push_back(&j);
    if (!stub_) {
        capacity_ = opt.code_capacity;
        stub_ = std::make_unique<ExecArena>(1);
        parts_ = std::max(opt.code_parts, 1u);
        Begin();
        size_t leave = 0, thunks[kThunks] = {};
        const void* code = nullptr;
        if (opt.isa == HostIsa::X64) {
            x64::Emitter e;
            StubX64(e, leave, Jit::kHelpers, thunks);
            code = stub_->Commit(e.code().data(), e.code().size());
        } else if (opt.isa == HostIsa::A64) {
            a64::Emitter e;
            StubA64(e, leave);
            code = stub_->Commit(reinterpret_cast<const u8*>(e.code().data()), e.code().size() * 4);
        }
        if (!now_.arena->ok()) code = nullptr;
        enter_ = reinterpret_cast<EnterFn>(const_cast<void*>(code));
        leave_ = nowhere_.code = code ? static_cast<const u8*>(code) + leave : nullptr;
        for (unsigned k = 0; k < kThunks; ++k) thunks_[k] = code ? static_cast<const u8*>(code) + thunks[k] : nullptr;
    }
    return static_cast<unsigned>(jits_.size() - 1);
}
void SharedCode::Remove(Jit& j) {
    std::lock_guard<std::mutex> g(lock_);
    std::replace(jits_.begin(), jits_.end(), &j, static_cast<Jit*>(nullptr));
}
static void Lead(Link& l, const void* to) { __atomic_store_n(&l.code, to, __ATOMIC_RELEASE); } // (other cores jump through it meanwhile)

const void* SharedCode::Find(unsigned who, u64 key, u64 first, u64 last, u32 version[2]) {
    std::lock_guard<std::mutex> g(lock_);
    if (!old_.empty()) FreeOld();
    for (u64 p = first; p <= last; ++p) {
        Page& page = PageAt(p);
        if (who < 32) page.who |= 1u << who;
        version[p - first] = page.version;
    }
    const auto it = cache_.find(key);
    if (it == cache_.end()) return nullptr;
    if (who < 32 && !it->second.used) { it->second.used = true; used_.push_back(key); }
    return it->second.code;
}
const void* SharedCode::Publish(unsigned who, u64 key, u64 first, u64 last, const u32 version[2], const u8* code, size_t n, std::unique_ptr<Kept> kept, bool& full, bool& ours) {
    std::lock_guard<std::mutex> g(lock_);
    for (u64 p = first; p <= last; ++p) if (pages_[p].version != version[p - first]) return nullptr;
    const bool core = who < 32; // (not one that translates ahead)
    if (core) for (u64 p = first; p <= last; ++p) pages_[p].who |= 1u << who;
    if (const auto it = cache_.find(key); it != cache_.end()) {
        if (core && !it->second.used) { it->second.used = true; used_.push_back(key); }
        return it->second.code;
    }
    const void* at = now_.arena->Commit(code, n);
    if (!at && full_.size() + 1 < parts_) { // the next part
        full_.push_back(std::move(now_));
        Begin(n);
        at = now_.arena->Commit(code, n);
    }
    if (!at) { full = true; return nullptr; }
    ours = true;
    now_.keys.push_back(key);
    if (kept) now_.kept.push_back(std::move(kept));
    for (u64 p = first; p <= last; ++p) pages_[p].keys.push_back(key);
    cache_[key] = {at, core};
    if (core) used_.push_back(key);
    if (const auto l = links_.find(key); l != links_.end()) Lead(*l->second, at); // blocks that go here now go directly
    return at;
}
const Link* SharedCode::LinkTo(u64 key) {
    std::lock_guard<std::mutex> g(lock_);
    std::unique_ptr<Link>& l = links_[key];
    if (!l) {
        l = std::make_unique<Link>();
        const auto it = cache_.find(key);
        l->code = it != cache_.end() ? it->second.code : leave_;
    }
    return l.get();
}
void SharedCode::Forget(Page& p) {
    ++p.version;
    for (const u64 key : p.keys) {
        cache_.erase(key);
        if (const auto l = links_.find(key); l != links_.end()) Lead(*l->second, leave_);
    }
    p.keys.clear();
}
void SharedCode::Drop(u64 addr, u64 size) {
    if (!size) return;
    std::lock_guard<std::mutex> g(lock_);
    const u64 first = addr >> 12, last = (addr + size - 1) >> 12;
    if (last - first >= pages_.size()) {
        for (auto& [at, p] : pages_) if (at >= first && at <= last) Forget(p);
    } else for (u64 p = first; p <= last; ++p)
        if (const auto it = pages_.find(p); it != pages_.end()) Forget(it->second);
}
void SharedCode::Begin(size_t least) {
    now_ = Chunk{};
    now_.arena = std::make_unique<ExecArena>(std::max(capacity_ / parts_, least + 64));
}
void SharedCode::Restart(u64 seen, bool all) {
    std::lock_guard<std::mutex> g(lock_);
    if (restarts_ != seen) return; // (another core has just done it)
    if (!all && !full_.empty()) {
        // Only the oldest part goes. All of it at once would have to be translated again while the game waits: in Final Fantasy
        // Resonance that was half a gigabyte, in the middle of a battle. (The pages keep the keys: what is made again there is the same.)
        Chunk& c = full_.front();
        for (const u64 key : c.keys)
            if (const auto it = cache_.find(key); it != cache_.end() && c.arena->Has(it->second.code)) {
                cache_.erase(it);
                if (const auto l = links_.find(key); l != links_.end()) Lead(*l->second, leave_);
            }
        c.retired = ++restarts_;
        old_.push_back(std::move(c));
        full_.pop_front();
        full_.push_back(std::move(now_));
    } else {
        for (auto& [at, p] : pages_) { ++p.version; p.keys.clear(); }
        cache_.clear();
        for (auto& [key, l] : links_) Lead(*l, leave_);
        full_.push_back(std::move(now_));
        ++restarts_;
        for (Chunk& c : full_) { c.retired = restarts_; old_.push_back(std::move(c)); }
        full_.clear();
    }
    Begin();
    FreeOld();
}
void SharedCode::FreeOld() {
    std::erase_if(old_, [&](const Chunk& c) { return std::all_of(jits_.begin(), jits_.end(), [&](const Jit* j) { return !j || j->inside_ >= c.retired; }); });
}

void SharedCode::Changed(u64 addr, u64 size) {
    if (!size) return;
    if (const u64 first = addr >> 12, last = (addr + size - 1) >> 12; last - first < 16) {
        std::atomic_thread_fence(std::memory_order_seq_cst); // (what was written is there for who reads code after this)
        bool may = false;
        for (u64 p = first; p <= last; ++p) may |= may_have_[p & 0xFFFF].load(std::memory_order_seq_cst) != 0;
        if (!may) return;
    }
    bool any = false;
    {
        std::lock_guard<std::mutex> g(lock_);
        const u64 first = addr >> 12, last = (addr + size - 1) >> 12;
        const auto tell = [&](u64 page, Page& p) {
            any |= !p.keys.empty() || p.who;
            for (size_t i = 0; i < jits_.size(); ++i) if (p.who >> i & 1 && jits_[i]) jits_[i]->InvalidateLater(page << 12, 0x1000);
            p.who = 0;
            Forget(p);
        };
        if (last - first >= pages_.size()) {
            for (auto& [at, p] : pages_) if (at >= first && at <= last) tell(at, p);
        } else for (u64 p = first; p <= last; ++p)
            if (const auto it = pages_.find(p); it != pages_.end()) tell(p, it->second);
    }
    if (any) GuestCore::WaitForAll(AccessChanges::Raise({AccessChange::Nothing, 0, {}})); // (InvalidateLater has what is to go)
}

void Jit::InvalidateLater(u64 addr, u64 size) {
    std::lock_guard<std::mutex> g(later_lock_);
    later_.push_back({addr, size});
    any_later_.store(true, std::memory_order_release);
}

bool Jit::EnterCode() {
    bool dropped = false;
    core_.Enter(access_epoch_, [&](u64 from, u64 to) {
        Ended(from, to);
        if (!any_later_.load(std::memory_order_acquire)) return;
        std::vector<std::pair<u64, u64>> now;
        { std::lock_guard<std::mutex> g(later_lock_); now.swap(later_); any_later_.store(false, std::memory_order_relaxed); }
        for (const auto& [a, n] : now) DropOwn(a, n);
        dropped = true;
    });
    return dropped;
}

MemFault Jit::Watch::Write(u64 addr, const void* src, size_t n) {
    const MemFault f = j_.mem_.Write(addr, src, n);
    if (f == MemFault::None && n) Wrote(addr, n);
    return f;
}
MemFault Jit::Watch::CompareExchange(u64 addr, const void* expected, const void* desired, size_t n, bool& stored) {
    const MemFault f = j_.mem_.CompareExchange(addr, expected, desired, n, stored);
    if (stored) Wrote(addr, n);
    return f;
}
void Jit::Watch::Wrote(u64 addr, size_t n) {
    if (j_.by_page_.empty()) return;
    const u64 first = addr >> 12, last = (addr + n - 1) >> 12;
    for (u64 p = first; p <= last; ++p) {
        if (!j_.by_page_.count(p)) continue;
        ++j_.stats_.code_writes;
        j_.InvalidateRange(p << 12, 0x1000);
        j_.ctx_.code_written = 1;
    }
}

void Jit::FlushTlbPage(u64 page) {
    const unsigned i = static_cast<unsigned>(page >> 12) & (kTlbEntries - 1);
    if (ctx_.tlb_read[i].page == page) ctx_.tlb_read[i] = TlbEntry{};
    if (ctx_.tlb_write[i].page == page) ctx_.tlb_write[i] = TlbEntry{};
}

void Jit::FlushTlb() {
    for (unsigned i = 0; i < kTlbEntries; ++i) ctx_.tlb_read[i] = ctx_.tlb_write[i] = TlbEntry{};
}
void Jit::Ended(u64 from, u64 to) {
    if (to - from > 512) return FlushTlb();
    for (u64 e = from + 1; e <= to; ++e) {
        AccessChange c;
        if (!AccessChanges::Get(e, c) || c.what == AccessChange::Everything) return FlushTlb();
        if (c.what == AccessChange::Nothing) continue;
        for (u32 k = 0; k < c.n; ++k) {
            const u64 lo = c.range[k].lo >> 12, hi = (c.range[k].hi + 0xFFF) >> 12;
            if (hi - lo > kTlbEntries / 2) return FlushTlb();
            for (u64 p = lo; p < hi; ++p) {
                if (c.what == AccessChange::GuestRange) { FlushTlbPage(p << 12); continue; }
                for (const bool write : {false, true}) {
                    if (!write && c.what == AccessChange::HostWrites) continue;
                    TlbEntry& t = (write ? ctx_.tlb_write : ctx_.tlb_read)[by_host_[write][p & (kTlbEntries - 1)]];
                    if ((t.page + t.offset) >> 12 == p) t = TlbEntry{};
                }
            }
        }
    }
}

void Jit::FillTlb(u64 addr, bool write) {
    const u64 page = addr & ~u64{0xFFF};
    if (write && by_page_.count(page >> 12)) return; // code page: writes stay on the watched path
    if (mem_.HeldBeside(page)) return;
    u8* host = mem_.HostPage(page, write);
    if (!host) return;
    TlbEntry& e = (write ? ctx_.tlb_write : ctx_.tlb_read)[static_cast<unsigned>(page >> 12) & (kTlbEntries - 1)];
    const u64 at = reinterpret_cast<u64>(host);
    e.page = page;
    e.offset = at - page;
    u16& place = by_host_[write][(at >> 12) & (kTlbEntries - 1)];
    TlbEntry& before = (write ? ctx_.tlb_write : ctx_.tlb_read)[place];
    if (&before != &e && before.page != ~u64{0} && (((before.page + before.offset) ^ at) >> 12 & (kTlbEntries - 1)) == 0) before = TlbEntry{};
    place = static_cast<u16>(&e - (write ? ctx_.tlb_write : ctx_.tlb_read));
}

cpu::HaltInfo Jit::MakeFault(u64 pc, MemFault f, u64 addr, Access a) {
    if (!state().aarch32) return FaultInfo(mem_, pc, f, addr, a);
    // as A32Exec::Fault: the instruction word (T32 32-bit: hw1 << 16 | hw2), "load" or "store"
    u32 word = 0;
    if (state().thumb) {
        u16 h1 = 0, h2 = 0;
        mem_.ReadValue(pc, h1, Access::Execute);
        word = h1;
        if ((h1 >> 11) >= 0x1D) { mem_.ReadValue(pc + 2, h2, Access::Execute); word = (u32{h1} << 16) | h2; }
    } else {
        mem_.ReadValue(pc, word, Access::Execute);
    }
    cpu::HaltInfo h;
    h.reason = cpu::Halt::MemoryFault;
    h.word = word;
    h.addr = addr;
    h.fault = f;
    h.access = a;
    h.what = a == Access::Write ? "store" : "load";
    return h;
}

// The helpers keep the host's floating-point flags as the generated code has them: they are the guest's.
u64 Jit::HLoad(JitContext* c, u64 addr, u64 log2) {
    const KeepHostFpFlags keep;
    Jit& j = *static_cast<Jit*>(c->owner);
    const Outside outside(j);
    u64 v = 0;
    if (const auto f = j.watch_.Read(addr, &v, size_t{1} << log2, Access::Read); f != MemFault::None) {
        c->stop = 1;
        c->halt = j.MakeFault(c->cur_pc, f, addr, Access::Read);
        j.state().pc = c->cur_pc;
        return 0;
    }
    j.FillTlb(addr, false);
    return v;
}

void Jit::HStore(JitContext* c, u64 addr, u64 value, u64 log2) {
    const KeepHostFpFlags keep;
    Jit& j = *static_cast<Jit*>(c->owner);
    const Outside outside(j);
    if (const auto f = j.watch_.Write(addr, &value, size_t{1} << log2); f != MemFault::None) {
        c->stop = 1;
        c->halt = j.MakeFault(c->cur_pc, f, addr, Access::Write);
        j.state().pc = c->cur_pc;
        return;
    }
    j.FillTlb(addr, true);
}

void Jit::HLoadV(JitContext* c, u64 addr, u64* to) {
    const KeepHostFpFlags keep;
    Jit& j = *static_cast<Jit*>(c->owner);
    const Outside outside(j);
    u64 v[2];
    if (const auto f = j.watch_.Read(addr, v, 16, Access::Read); f != MemFault::None) {
        c->stop = 1;
        c->halt = j.MakeFault(c->cur_pc, f, addr, Access::Read);
        j.state().pc = c->cur_pc;
        return;
    }
    to[0] = v[0];
    to[1] = v[1];
    j.FillTlb(addr, false);
}
void Jit::HStoreV(JitContext* c, u64 addr, const u64* from) {
    const KeepHostFpFlags keep;
    Jit& j = *static_cast<Jit*>(c->owner);
    const Outside outside(j);
    if (const auto f = j.watch_.Write(addr, from, 16); f != MemFault::None) {
        c->stop = 1;
        c->halt = j.MakeFault(c->cur_pc, f, addr, Access::Write);
        j.state().pc = c->cur_pc;
        return;
    }
    j.FillTlb(addr, true);
}

u64 Jit::HStoreExcl(JitContext* c, u64 addr, u64 value, u64 log2) {
    const KeepHostFpFlags keep;
    Jit& j = *static_cast<Jit*>(c->owner);
    const Outside outside(j);
    bool stored = false;
    if (const auto f = j.watch_.CompareExchange(addr, j.state().excl_value, &value, size_t{1} << log2, stored); f != MemFault::None) {
        c->stop = 1;
        c->halt = j.MakeFault(c->cur_pc, f, addr, Access::Write);
        j.state().pc = c->cur_pc;
        return 0;
    }
    j.FillTlb(addr, true);
    return stored;
}

u64 Jit::HInterp(JitContext* c) {
    Jit& j = *static_cast<Jit*>(c->owner);
    const Outside outside(j);
    cpu::State& s = j.state();
    s.fpsr |= TakeHostFpFlags(); // the interpreter may read or write FPSR
    const ClearHostFpFlags clear;
    s.pc = c->cur_pc;
    if (!(++j.stats_.interp_fallback_insts & 63)) NoteOneByOne(c->cur_inst && !s.aarch32 ? c->cur_inst->name : "", s.fpcr && !(FpcrBits(s.fpcr) & kNativeFpcr));
    if (s.aarch32) {
        // the immediate: A32InterpArg (see a32_translate.h)
        const u64 arg = reinterpret_cast<u64>(c->cur_inst);
        const bool thumb = (arg & kA32InterpThumb) != 0;
        const cpu::HaltInfo h = j.a32_.Step();
        if (h.reason == cpu::Halt::None) {
            // continue only if execution simply moved on, in the same state and where the block has it in an IT block
            if (s.pc == ((c->cur_pc + (arg & 0xFF)) & 0xFFFFFFFFu) && s.thumb == thumb && s.itstate == (arg >> 16 & 0xFF)) return 0;
            c->halt = h;
            return 2;
        }
        c->halt = h;
        return h.reason == cpu::Halt::Svc ? 2 : 1;
    }
    const cpu::HaltInfo h = c->cur_inst ? j.interp_.ExecuteDecoded(*c->cur_inst) : j.interp_.Step();
    if (h.reason == cpu::Halt::None) {
        if (s.pc == c->cur_pc + 4) return 0; // continue with the next instruction of the block
        c->halt = h;
        return 2;                             // the instruction retired and changed the PC
    }
    c->halt = h;
    return h.reason == cpu::Halt::Svc ? 2 : 1; // SVC retires (as the interpreter counts it)
}

bool Jit::HostSupported() {
    return kHostIsa != HostIsa::None;
}

const void* Jit::Lookup(u64 key) {
    if (!enter_) return nullptr;
    FastEntry& fe = fast_[FastIndex(key)];
    if (fe.key == key) { ++stats_.cache_hits; return fe.code; } // (no key is ~0, an empty entry's)
    if (auto it = cache_.find(key); it != cache_.end()) { ++stats_.cache_hits; fe = {key, it->second}; return it->second; }
    ++stats_.cache_misses;
    const KeepHostFpFlags keep;
    const auto t0 = std::chrono::steady_clock::now();
    // A block never crosses a page, except an AArch32 block's first instruction when it straddles
    // one (run by the interpreter): every page the block's bytes touch counts.
    const bool a32 = (key >> 62) & 1;
    const u64 pc = a32 ? key & 0xFFFFFFFFu : key & ~kFpcrBits;
    const u64 first = pc >> 12, last = (a32 ? std::min<u64>(pc + 3, 0xFFFFFFFFu) : pc) >> 12;
    const void* code = nullptr;
    for (bool again = true; !code && again;) {
        u32 version[2] = {};
        code = shared_->Find(index_, key, first, last, version);
        if (code) break;
        if (CodeAhead* const a = shared_->ahead_.load(std::memory_order_acquire)) a->Near(key); // (the others begin while this one is made)
        code = Translate(key, first, last, version, again);
        if (!code && !again) return nullptr;
        if (shared_->restarts_ != restarts_) return nullptr; // (all the code was dropped meanwhile: Run begins with it)
    }
    if (CodeAhead* const a = shared_->ahead_.load(std::memory_order_acquire)) a->Near(key);
    const auto took = std::chrono::steady_clock::now() - t0;
    stats_.compile_seconds += std::chrono::duration<double>(took).count();
    Work::Did(Work::Code, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count()));
    for (u64 p = first; p <= last; ++p) {
        by_page_[p].push_back(key);
        FlushTlbPage(p << 12); // the page now holds code: drop its write fast path
    }
    cache_[key] = code;
    fast_[FastIndex(key)] = {key, code};
    return code;
}

bool Jit::Prepare(u64 key) {
    if (!enter_) return false;
    const bool a32 = (key >> 62) & 1;
    const u64 pc = a32 ? key & 0xFFFFFFFFu : key & ~kFpcrBits;
    const u64 first = pc >> 12, last = (a32 ? std::min<u64>(pc + 3, 0xFFFFFFFFu) : pc) >> 12;
    u32 word = 0, version[2] = {};
    if (a32 ? mem_.Read(pc, &word, 2, Access::Execute) != MemFault::None : (pc & 3) || mem_.Read(pc, &word, 4, Access::Execute) != MemFault::None) return false; // (a module that is not there yet)
    if (shared_->Find(~0u, key, first, last, version)) return false;
    preparing_ = true;
    bool again = false;
    return Translate(key, first, last, version, again) != nullptr;
}

// Null: `again` says whether to try once more (the bytes changed under it); if not, the interpreter runs the instruction.
const void* Jit::Translate(u64 key, u64 first, u64 last, const u32 version[2], bool& again) {
    again = false;
    const bool a32 = (key >> 62) & 1, other_fpcr = (key & kOtherFpcr) != 0;
    const u64 pc = a32 ? key & 0xFFFFFFFFu : key & ~kFpcrBits;
    TranslateOptions topt = opt_.translate;
    topt.nearest = !other_fpcr;
    if (other_fpcr && opt_.isa == HostIsa::X64) { // the interpreter knows every rounding mode
        if (a32 || !(key & kNativeFpcr)) topt.simd = nullptr;
        topt.vfp = false;
    }
    Block b = a32 ? TranslateA32(mem_, static_cast<u32>(pc), (key >> 61) & 1, topt) : TranslateA64(mem_, pc, topt);
    if (opt_.optimize) {
        FoldConstants(b);
        RemoveRedundantState(b);
        EliminateDeadCode(b);
    }
    if (const std::string err = Validate(b); !err.empty()) {
        std::fprintf(stderr, "NEXUS JIT internal error: invalid IR for block 0x%llx: %s\n%s", (unsigned long long)pc, err.c_str(), Print(b).c_str());
        return nullptr; // the caller steps the interpreter instead
    }
    if (dump_ir_) std::fprintf(stderr, "%s", Print(b).c_str());
    // decoded fallback instructions move to storage that lives as long as the code: a block invalidated while it runs may still call the interpreter for them
    auto kept = b.forms.empty() && b.decoded.empty() ? nullptr : std::make_unique<SharedCode::Kept>();
    for (Inst& x : b.code)
        if ((x.op == Opc::Simd || x.op == Opc::SimdIn || x.op == Opc::SimdOut) && x.aux & 2) {
            kept->forms.push_back(b.forms[x.imm - 1]);
            x.imm = reinterpret_cast<u64>(&kept->forms.back());
        } else if (!a32 && (x.op == Opc::Interp || x.op == Opc::Atomic || x.op == Opc::InterpIf || x.op == Opc::Simd || x.op == Opc::SimdIn || x.op == Opc::SimdOut) && x.imm) {
            kept->decoded.push_back(b.decoded[x.imm - 1]);
            x.imm = reinterpret_cast<u64>(&kept->decoded.back());
        }
    BlockEnv env;
    env.helpers = kHelpers;
    // an address with a high bit set would alias another key: it leaves, and the interpreter reports the fetch
    env.link = [&](u64 target) {
        return a32 ? shared_->LinkTo((target & 0xFFFFFFFFu) | (key & (u64{3} << 61 | kOtherFpcr))) : target >> 58 ? &shared_->nowhere_ : shared_->LinkTo(target | (key & kFpcrBits));
    };
    env.link_computed = a32 || !other_fpcr || opt_.isa == HostIsa::X64;
    env.key_high = a32 ? 0 : key & kFpcrBits;
    env.flush = !a32 && key & kFlushFpcr;
    env.key_low = other_fpcr;
    env.aarch32 = a32;
    const void* code = nullptr;
    size_t bytes = 0;
    bool full = false, ours = false;
    if (opt_.isa == HostIsa::X64) {
        x64::Emitter e;
        if (!CompileX64(b, env, e).empty()) return nullptr;
        code = shared_->Publish(preparing_ ? ~0u : index_, key, first, last, version, e.code().data(), bytes = e.code().size(), std::move(kept), full, ours);
    } else {
        a64::Emitter e;
        if (!CompileA64(b, env, e).empty()) return nullptr;
        code = shared_->Publish(preparing_ ? ~0u : index_, key, first, last, version, reinterpret_cast<const u8*>(e.code().data()), bytes = e.code().size() * 4, std::move(kept), full, ours);
    }
    if (full && preparing_) return nullptr; // (the cores decide)
    if (full) { // start over
        shared_->Restart(restarts_, false);
        ++stats_.arena_resets;
        return nullptr;
    }
    if (!code) { again = true; return nullptr; }
    if (!ours) return code; // (another core was faster)
    ++stats_.blocks_compiled;
    stats_.guest_insts_compiled += b.guest_insts;
    stats_.ir_insts += b.code.size();
    stats_.host_bytes += bytes;
    return code;
}

void Jit::Forget(u64 key) {
    cache_.erase(key);
    FastEntry& fe = fast_[FastIndex(key)];
    if (fe.key == key) fe = {~u64{0}, ctx_.leave};
}
void Jit::Clear() {
    cache_.clear();
    by_page_.clear();
    for (FastEntry& fe : fast_) fe = {~u64{0}, ctx_.leave};
}

void Jit::InvalidateRange(u64 addr, u64 size) {
    if (size == 0) return;
    shared_->Drop(addr, size);
    DropOwn(addr, size);
}
void Jit::DropOwn(u64 addr, u64 size) {
    const u64 first = addr >> 12, last = (addr + size - 1) >> 12;
    if (last - first > by_page_.size() + kTlbEntries) { // a large range: by what there is, not by its pages
        FlushTlb();
        for (auto it = by_page_.begin(); it != by_page_.end();) {
            if (it->first < first || it->first > last) { ++it; continue; }
            for (u64 key : it->second) Forget(key);
            stats_.invalidations += it->second.size();
            it = by_page_.erase(it);
        }
        return;
    }
    for (u64 p = first; p <= last; ++p) {
        FlushTlbPage(p << 12); // unmapped / reprotected / rewritten: the host pointer must be re-checked
        auto it = by_page_.find(p);
        if (it == by_page_.end()) continue;
        for (u64 key : it->second) Forget(key);
        stats_.invalidations += it->second.size();
        by_page_.erase(it);
    }
}

void Jit::InvalidateAll() {
    FlushTlb();
    stats_.invalidations += cache_.size();
    Clear();
    shared_->Restart(shared_->restarts_);
}

cpu::HaltInfo Jit::Step() {
    const cpu::HaltInfo h = state().aarch32 ? a32_.Step() : interp_.Step();
    if (h.reason == cpu::Halt::None || h.reason == cpu::Halt::Svc) ++count_;
    ++stats_.interp_steps;
    return h;
}

cpu::HaltInfo Jit::Run(u64 max_steps) {
    GuestFpMode mode;
    struct Outer { Jit& j; ~Outer() { j.inside_ = ~u64{0}; } } outer{*this};
    u64 left = max_steps;
    while (left > 0) {
        // The code that this core may run from here on is of this restart: what was there before goes when every core says so.
        for (u64 now = shared_->restarts_; now != inside_ || now != restarts_; now = shared_->restarts_) {
            if (now != restarts_) { Clear(); restarts_ = now; }
            inside_ = now;
        }
        const cpu::State& st = state();
        // AArch32 blocks are only entered outside IT blocks (their translation assumes CPSR.IT == 0).
        // An AArch64 PC with any of bits 63..58 set cannot be a key (and cannot be fetched: those are
        // never mapped); the interpreter reports it.
        const bool enter = st.aarch32 ? st.itstate == 0 : (st.pc >> 58) == 0;
        const void* code = enter ? Lookup(Key(st)) : nullptr;
        u64 done = 0;
        if (code) {
            ctx_.stop = 0;
            ctx_.code_written = 0;
            ctx_.halt = cpu::HaltInfo{};
            ctx_.left = left;
            ++stats_.block_runs;
            if (EnterCode()) { core_.Leave(); --stats_.block_runs; continue; } // (host addresses of pages that a device has begun to watch or hold are forgotten)
            if (opt_.run_block) opt_.run_block(enter_, &state(), &ctx_, code, kHelpers);
            else {
                mode.Set(state().fpcr);
                enter_(&state(), &ctx_, code);
            }
            core_.Leave();
            state().fpsr |= TakeHostFpFlags(); // (a simulated host has none of its own here)
            done = left - ctx_.left;
            count_ += done;
            left = ctx_.left;
        }
        if (!code || (!done && ctx_.halt.reason == cpu::Halt::None)) { // no translation, or not enough budget left for the whole block
            const cpu::HaltInfo h = Step();
            if (h.reason != cpu::Halt::None) return h;
            --left;
            continue;
        }
        if (ctx_.halt.reason != cpu::Halt::None) return ctx_.halt;
    }
    cpu::HaltInfo h;
    h.reason = cpu::Halt::StepLimit;
    return h;
}

} // namespace nexus::jit
