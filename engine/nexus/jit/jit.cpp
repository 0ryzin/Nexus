// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS dynamic recompiler (see jit.h).
#include "jit/jit.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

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

const Helpers Jit::kHelpers{&Jit::HLoad, &Jit::HStore, &Jit::HLoadV, &Jit::HStoreV, &Jit::HStoreExcl, &Jit::HInterp};

Jit::Jit(GuestMemory& mem, const JitOptions& opt) : mem_(mem), opt_(opt), interp_(watch_), arena_(opt.code_capacity) {
    dump_ir_ = std::getenv("NEXUS_JIT_DUMP") != nullptr; // diagnostics: print every block's IR to stderr
    ctx_.owner = this;
    if (opt_.translate.a78c) interp_.features = {.a78c = true, .fp16 = true};
    FillSimdConsts(ctx_.consts);
    if (opt_.native_simd && !opt_.translate.simd) opt_.translate.simd = opt_.isa == HostIsa::X64 ? &SimdSupportX64 : opt_.isa == HostIsa::A64 ? &SimdSupportA64 : nullptr;
    if (opt_.native_simd && !opt_.translate.simd32) opt_.translate.simd32 = opt_.isa == HostIsa::X64 ? &SimdFormSupportX64 : opt_.isa == HostIsa::A64 ? &SimdFormSupportA64 : nullptr;
    ctx_.fast = fast_.data();
    MakeStub();
    interp_.read_counter = [this]() -> u64 { return read_counter ? read_counter() : interp_.state().cntvct_el0; };
    interp_.on_icache_invalidate = [this](u64 addr) {
        InvalidateRange(addr & ~u64{63}, 64); // IC IVAU works on one cache line (64 bytes on the A57)
        if (on_icache_invalidate) on_icache_invalidate(addr);
    };
    a32_.read_counter = interp_.read_counter;
    a32_.on_icache_invalidate = interp_.on_icache_invalidate; // ICIMVAU
}

Jit::~Jit() { if (shared_) shared_->Remove(*this); }

unsigned SharedCode::Add(Jit& j) {
    std::lock_guard<std::mutex> g(lock_);
    jits_.push_back(&j);
    return static_cast<unsigned>(jits_.size() - 1);
}
void SharedCode::Remove(Jit& j) {
    std::lock_guard<std::mutex> g(lock_);
    std::replace(jits_.begin(), jits_.end(), &j, static_cast<Jit*>(nullptr));
}
void SharedCode::Translating(unsigned who, u64 page) {
    std::lock_guard<std::mutex> g(lock_);
    pages_[page] |= 1u << who;
}
void SharedCode::Changed(u64 addr, u64 size) {
    if (!size) return;
    bool any = false;
    {
        std::lock_guard<std::mutex> g(lock_);
        const u64 first = addr >> 12, last = (addr + size - 1) >> 12;
        const auto tell = [&](u64 page, u32 who) {
            for (size_t i = 0; i < jits_.size(); ++i) if (who >> i & 1 && jits_[i]) { jits_[i]->InvalidateLater(page << 12, 0x1000); any = true; }
        };
        if (last - first >= pages_.size()) {
            for (auto it = pages_.begin(); it != pages_.end();) {
                if (it->first < first || it->first > last) { ++it; continue; }
                tell(it->first, it->second);
                it = pages_.erase(it);
            }
        } else for (u64 p = first; p <= last; ++p)
            if (const auto it = pages_.find(p); it != pages_.end()) { tell(p, it->second); pages_.erase(it); }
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
        for (const auto& [a, n] : now) InvalidateRange(a, n);
        dropped = true;
    });
    return dropped;
}

void Jit::MakeStub() {
    size_t leave = 0;
    const void* code = nullptr;
    if (opt_.isa == HostIsa::X64) {
        x64::Emitter e;
        StubX64(e, leave);
        code = arena_.Commit(e.code().data(), e.code().size());
    } else if (opt_.isa == HostIsa::A64) {
        a64::Emitter e;
        StubA64(e, leave);
        code = arena_.Commit(reinterpret_cast<const u8*>(e.code().data()), e.code().size() * 4);
    }
    enter_ = reinterpret_cast<EnterFn>(const_cast<void*>(code));
    no_link_.code = ctx_.leave = code ? static_cast<const u8*>(code) + leave : nullptr;
    // an empty entry leads out: a computed branch to ~0 finds one
    for (FastEntry& fe : fast_) fe = {~u64{0}, ctx_.leave};
}

const Link* Jit::LinkTo(u64 key) {
    std::unique_ptr<Link>& l = links_[key];
    if (!l) {
        l = std::make_unique<Link>();
        const auto it = cache_.find(key);
        l->code = it != cache_.end() ? it->second : ctx_.leave;
    }
    return l.get();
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
    ++j.stats_.interp_fallback_insts;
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
    const bool a32 = (key >> 62) & 1, other_fpcr = (key & kOtherFpcr) != 0;
    const u64 pc = a32 ? key & 0xFFFFFFFFu : key & ~kOtherFpcr;
    if (shared_) {
        shared_->Translating(index_, pc >> 12);
        if (a32 && (pc & 0xFFF) > 0xFFC) shared_->Translating(index_, (pc + 3) >> 12);
    }
    TranslateOptions topt = opt_.translate;
    topt.nearest = !other_fpcr;
    if (other_fpcr && opt_.isa == HostIsa::X64) { topt.simd = nullptr; topt.vfp = false; } // the interpreter knows every rounding mode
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
    // decoded fallback instructions move to storage that lives as long as the code (until the arena
    // resets): a block invalidated while it runs may still call the interpreter for them
    for (Inst& x : b.code)
        if ((x.op == Opc::Simd || x.op == Opc::SimdIn || x.op == Opc::SimdOut) && x.aux & 2) {
            form_pool_.push_back(b.forms[x.imm - 1]);
            x.imm = reinterpret_cast<u64>(&form_pool_.back());
        } else if (!a32 && (x.op == Opc::Interp || x.op == Opc::InterpIf || x.op == Opc::Simd || x.op == Opc::SimdIn || x.op == Opc::SimdOut) && x.imm) {
            decoded_pool_.push_back(b.decoded[x.imm - 1]);
            x.imm = reinterpret_cast<u64>(&decoded_pool_.back());
        }
    BlockEnv env;
    env.helpers = kHelpers;
    // an address with a high bit set would alias another key: it leaves, and the interpreter reports the fetch
    env.link = [&](u64 target) { return a32 ? LinkTo((target & 0xFFFFFFFFu) | (key & (u64{3} << 61 | kOtherFpcr))) : target >> 60 ? &no_link_ : LinkTo(target | (key & kOtherFpcr)); };
    env.link_computed = a32 || !other_fpcr;
    env.key_low = other_fpcr;
    env.aarch32 = a32;
    const void* code = nullptr;
    size_t bytes = 0;
    if (opt_.isa == HostIsa::X64) {
        x64::Emitter e;
        if (!CompileX64(b, env, e).empty()) return nullptr;
        code = arena_.Commit(e.code().data(), bytes = e.code().size());
    } else {
        a64::Emitter e;
        if (!CompileA64(b, env, e).empty()) return nullptr;
        code = arena_.Commit(reinterpret_cast<const u8*>(e.code().data()), bytes = e.code().size() * 4);
    }
    if (!code) {
        reset_pending_ = true; // arena full: start over at the next block boundary
        return nullptr;
    }
    ++stats_.blocks_compiled;
    stats_.guest_insts_compiled += b.guest_insts;
    stats_.ir_insts += b.code.size();
    stats_.host_bytes += bytes;
    stats_.compile_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    // A block never crosses a page, except an AArch32 block's first instruction when it straddles
    // one (run by the interpreter): register every page the block's bytes touch.
    const u64 last = a32 ? std::min<u64>(pc + 3, 0xFFFFFFFFu) : pc;
    for (u64 p = pc >> 12; p <= last >> 12; ++p) {
        by_page_[p].push_back(key);
        FlushTlbPage(p << 12); // the page now holds code: drop its write fast path
    }
    cache_[key] = code;
    fast_[FastIndex(key)] = {key, code};
    if (const auto l = links_.find(key); l != links_.end()) l->second->code = code; // blocks that go here now go directly
    return code;
}

void Jit::Forget(u64 key) {
    cache_.erase(key);
    FastEntry& fe = fast_[FastIndex(key)];
    if (fe.key == key) fe = {~u64{0}, ctx_.leave};
    if (const auto l = links_.find(key); l != links_.end()) l->second->code = ctx_.leave;
}
void Jit::Clear() {
    cache_.clear();
    by_page_.clear();
    for (FastEntry& fe : fast_) fe = {~u64{0}, ctx_.leave};
    for (auto& [key, l] : links_) l->code = ctx_.leave;
}

void Jit::InvalidateRange(u64 addr, u64 size) {
    if (size == 0) return;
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
    reset_pending_ = true; // the arena is reset outside of block execution
}

cpu::HaltInfo Jit::Step() {
    const cpu::HaltInfo h = state().aarch32 ? a32_.Step() : interp_.Step();
    if (h.reason == cpu::Halt::None || h.reason == cpu::Halt::Svc) ++count_;
    ++stats_.interp_steps;
    return h;
}

cpu::HaltInfo Jit::Run(u64 max_steps) {
    GuestFpMode mode;
    u64 left = max_steps;
    while (left > 0) {
        if (reset_pending_) {
            Clear();
            arena_.Reset();
            links_.clear();
            MakeStub();
            form_pool_.clear();
            decoded_pool_.clear(); // no code that refers to it remains
            ++stats_.arena_resets;
            reset_pending_ = false;
        }
        const cpu::State& st = state();
        // AArch32 blocks are only entered outside IT blocks (their translation assumes CPSR.IT == 0).
        // An AArch64 PC with any of bits 63..60 set cannot be a key (and cannot be fetched: those are
        // never mapped); the interpreter reports it.
        const bool enter = st.aarch32 ? st.itstate == 0 : (st.pc >> 60) == 0;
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
